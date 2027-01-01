# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Mutation proof for the production interpreter CALL/RETURN boundary.

Each mutant is applied only to a temporary copy of the production dispatch or
interpreter source.  The source-owned dispatch-isolation selftest must compile
cleanly and then fail on the semantic assertion; a compiler failure is reported
as a test failure rather than accepted as a kill.
"""

from __future__ import annotations

import dataclasses
import hashlib
import os
import re
import shutil
import signal
import struct
import subprocess
import sys
import threading
import unittest
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

try:
    import scratch_dir
except ModuleNotFoundError:
    from tools import scratch_dir


ROOT = Path(__file__).resolve().parent.parent
CC = shutil.which("gcc")
SELFTEST = ROOT / "tests" / "native" / "dispatch_isolation_selftest.c"
RECOMP = ROOT / "src" / "rt" / "recomp.c"
RECOMP_H = ROOT / "src" / "rt" / "recomp.h"
GUEST_INTERP = ROOT / "src" / "rt" / "guest_interp.c"
SR_CORO = ROOT / "src" / "rt" / "sr_coro.c"
PERF = ROOT / "src" / "rt" / "perf.c"
TITLE_CONFIG_TOOL = ROOT / "tools" / "title_runtime_config.py"
CODEGEN_TOOL = ROOT / "tools" / "codegen.py"

# The crashes an overrun past a removed host-stack check ends with. Windows reports
# STATUS_STACK_OVERFLOW (0xC00000FD) or, when the fiber's guard page is reached another way,
# STATUS_ACCESS_VIOLATION (0xC0000005); POSIX reports the signal as a negative return code.
# Any other crash (abort, illegal instruction, a probe setup code) is a different ending.
_STACK_FAULT_CODES = frozenset({
    0xC00000FD,
    0xC0000005,
    *(-getattr(signal, name) for name in ("SIGSEGV", "SIGBUS") if hasattr(signal, name)),
})


def _is_host_stack_fault(rc: int) -> bool:
    """True when ``rc`` is the host stack fault an overrun produces, not just any crash."""
    return rc in _STACK_FAULT_CODES or (rc & 0xFFFFFFFF) in _STACK_FAULT_CODES


#: The depth probe's flushed line once a frame has less than half the entry check's margin left:
#: past the window low, deeper than any run the check stops can reach (it stops with all of it).
_PAST_WINDOW = "DEPTH_PAST_WINDOW "


def _overran_the_window(rc: int, output: str) -> bool:
    """The overrun signature: a frame passed the window low, then the host stack faulted with
    no named stop. Any other crash, or a fault before the window, is not this overrun."""
    return (_is_host_stack_fault(rc) and _PAST_WINDOW in output
            and "host-fiber-stack-exhausted" not in output)


def _write_minimal_elf(
    path: Path, words: tuple[int, ...], *, base: int = 0x1000,
    exported_entries: tuple[int, ...] = (), text_words: int | None = None,
    data: tuple[int, int] | None = None,
) -> None:
    """Write a source-owned ELF32 fixture, optionally declaring external entry points.

    ``text_words`` is how many of ``words`` the .text section of such a fixture names, and
    ``data`` the first word and the word count of a .rodata section behind it; the rest are
    executable bytes that no section names."""
    phnum = 2 if exported_entries else 1
    shnum = 0 if not exported_entries else 4 if data is None else 5
    payload_off = 52 + 32 * phnum
    filesz = len(words) * 4
    metadata = b""
    shoff = 0
    end = payload_off + filesz
    if exported_entries:
        # An exception handler is entered by the CPU, not a reached JAL. Declare its
        # entry through the analyzer's supported exports, outside executable bytes.
        metadata_addr = base + filesz
        metadata = struct.pack("<IHHBBHI", 0, 0, 0, 4, 0, len(exported_entries), metadata_addr + 16)
        metadata += b"".join(struct.pack("<I", i) for i in range(len(exported_entries)))
        metadata += b"".join(struct.pack("<I", addr) for addr in exported_entries)
        names = b"\0.text\0.lib.ent\0.shstrtab\0" + (b"" if data is None else b".rodata\0")
        names_off = end + len(metadata)
        shoff = (names_off + len(names) + 3) & ~3
        end = shoff + shnum * 40
    blob = bytearray(end)
    blob[:8] = b"\x7fELF\x01\x01\x01\x00"
    struct.pack_into(
        "<HHIIIIIHHHHHH", blob, 16,
        2, 8, 1, base, 52, shoff, 0, 52, 32, phnum,
        40 if shnum else 0, shnum, 3 if shnum else 0,
    )
    struct.pack_into(
        "<8I", blob, 52,
        1, payload_off, base, base, filesz, filesz, 5, 4,
    )
    for index, word in enumerate(words):
        struct.pack_into("<I", blob, payload_off + index * 4, word & 0xFFFFFFFF)
    if exported_entries:
        metadata_off = payload_off + filesz
        struct.pack_into("<8I", blob, 84, 1, metadata_off, metadata_addr, metadata_addr,
                         len(metadata), len(metadata), 4, 4)
        blob[metadata_off:metadata_off + len(metadata)] = metadata
        blob[names_off:names_off + len(names)] = names
        struct.pack_into("<10I", blob, shoff + 40,
                         1, 1, 6, base, payload_off,
                         filesz if text_words is None else 4 * text_words, 0, 0, 4, 0)
        struct.pack_into("<10I", blob, shoff + 80,
                         names.index(b".lib.ent"), 1, 2, metadata_addr, metadata_off, 16, 0, 0, 4, 0)
        struct.pack_into("<10I", blob, shoff + 120,
                         names.index(b".shstrtab"), 3, 0, 0, names_off, len(names), 0, 0, 1, 0)
        if data is not None:
            struct.pack_into("<10I", blob, shoff + 160,
                             names.index(b".rodata"), 1, 2, base + 4 * data[0],
                             payload_off + 4 * data[0], 4 * data[1], 0, 0, 4, 0)
    path.write_bytes(blob)


def _build_and_run_stack_census(
    words: tuple[int, ...], expected_status: str, *,
    codegen_args: tuple[str, ...] = (), expected_final_sp: int = 0x2000,
    post_call_probe: str = "", extra_words: tuple[int, ...] | None = None,
    generated_body_prefix: str = "", codegen_mutation: tuple[str, str] | None = None,
) -> tuple[int, str, int, str]:
    """Generate and execute a real codegen entry wrapper against recomp.c."""
    assert CC is not None
    with scratch_dir.TemporaryDirectory(prefix="stack_census_pipeline_") as tmp:
        work = Path(tmp)
        codegen_tool = _mutated_copy(CODEGEN_TOOL, work, codegen_mutation)
        census_env = dict(os.environ)
        census_env["PYTHONPATH"] = str(ROOT / "tools") + os.pathsep + census_env.get("PYTHONPATH", "")
        elf = work / "fixture.elf"
        _write_minimal_elf(elf, words)
        generated = work / "census.c"
        extra_codegen_args = []
        if extra_words is not None:
            extra_elf = work / "extra.elf"
            _write_minimal_elf(extra_elf, extra_words, base=0)
            extra_codegen_args.append(f"--extra-elf={extra_elf}@0x2000")
        codegen = subprocess.run(
            [
                sys.executable, str(codegen_tool), str(elf), str(generated),
                "--base=0", "--profile=none", "--funcs-per-chunk=2000",
                "--stack-census", *codegen_args, *extra_codegen_args,
            ],
            cwd=ROOT, capture_output=True, text=True, env=census_env,
        )
        if codegen.returncode != 0:
            return codegen.returncode, codegen.stderr + codegen.stdout, 1, ""
        if generated_body_prefix:
            generated_body = work / "census_0.c"
            generated_text = generated_body.read_text(encoding="utf-8")
            marker = "static void _sr_stack_census_body_00001000(CpuState *s) {\n"
            if generated_text.count(marker) != 1:
                return 2, "frame-leak mutation did not find one generated callable body", 1, ""
            generated_body.write_text(
                generated_text.replace(marker, marker + generated_body_prefix, 1),
                encoding="utf-8",
                newline="\n",
            )

        config = _SHARED_OBJECTS.title_config(work)
        if config.returncode != 0:
            return config.returncode, config.stderr + config.stdout, 1, ""

        harness = work / "stack_census_harness.c"
        harness.write_text(
            "#define main embedded_dispatch_isolation_main\n"
            "#include \"dispatch_isolation_selftest.c\"\n"
            "#undef main\n"
            "extern void sr_register_all(void);\n"
            "int main(void) {\n"
            "    CpuState s = {0};\n"
            "    s.r[29] = 0x2000u;\n"
            "    s.r[31] = SR_HOST_RETURN_PC;  /* a host entry's return address (#1375) */\n"
            "    s.cop0[SR_CP0_EPC] = 0x00001000u;\n"
            "    sr_register_all();\n"
            "    if (sr_stack_census_status() != SR_STACK_CENSUS_NOT_OBSERVED) return 2;\n"
            "    RecompFn fn = sr_lookup(0x00001000u);\n"
            "    if (!fn) return 3;\n"
            "    fn(&s);\n"
            f"{post_call_probe}"
            "    sr_register_all();\n"
            "    SrStackCensusStatus status = sr_stack_census_status();\n"
            "    sr_stack_census_report();\n"
            f"    if (s.r[29] != 0x{expected_final_sp:08x}u) return 4;\n"
            "    if (status != EXPECTED_STACK_CENSUS_STATUS) return 5;\n"
            "    return 0;\n"
            "}\n".replace(
                "EXPECTED_STACK_CENSUS_STATUS", "SR_STACK_CENSUS_EXPECTED_STATUS"
            ),
            encoding="utf-8",
            newline="\n",
        )
        # The harness status is selected per test case through a compile-time define.
        exe = work / "stack_census_harness.exe"
        compile_result = _compile_and_link(
            [
                "-std=c11", "-O0", "-fno-strict-aliasing",
                "-Wall", "-Wextra", "-DSR_SDL3VK", "-D_CRT_SECURE_NO_WARNINGS",
                "-DSR_STACK_CENSUS_ENABLED",
                f"-DSR_STACK_CENSUS_EXPECTED_STATUS={expected_status}",
                "-I", str(work), "-I", str(ROOT / "src" / "rt"), "-I", str(ROOT / "tests" / "native"),
            ],
            [
                harness, generated, work / "census_0.c",
                GUEST_INTERP, PERF,
                ROOT / "src" / "rt" / "sr_coro.c",
                ROOT / "src" / "rt" / "cpu_lle.c",
                ROOT / "src" / "rt" / "domain_mode.c",
                ROOT / "src" / "rt" / "stale_code.c",
                ROOT / "src" / "rt" / "title_config.c",
                ROOT / "src" / "rt" / "vfpu_tables.c",
            ],
            exe, work,
        )
        if compile_result.returncode != 0:
            return compile_result.returncode, compile_result.stderr + compile_result.stdout, 1, ""
        run_result = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True)
        return 0, compile_result.stderr + compile_result.stdout, run_result.returncode, run_result.stderr + run_result.stdout


# --- generated-code call depth on a guest fiber ----------------------------------
# A tiny Allegrex encoder for source-owned fixtures. Registers: zero 0, v0 2, a0 4,
# t9 25, sp 29, ra 31.
def _i(op: int, rs: int, rt: int, imm: int) -> int:
    return (op << 26) | (rs << 21) | (rt << 16) | (imm & 0xFFFF)


def _addiu(rt: int, rs: int, imm: int) -> int: return _i(0x09, rs, rt, imm)
def _ori(rt: int, rs: int, imm: int) -> int: return _i(0x0D, rs, rt, imm)
def _lui(rt: int, imm: int) -> int: return _i(0x0F, 0, rt, imm)
def _sw(rt: int, off: int, base: int) -> int: return _i(0x2B, base, rt, off)
def _lw(rt: int, off: int, base: int) -> int: return _i(0x23, base, rt, off)
def _beq(rs: int, rt: int, here: int, target: int) -> int:
    return _i(0x04, rs, rt, (target - (here + 4)) >> 2)
def _j(target: int) -> int: return (0x02 << 26) | ((target >> 2) & 0x03FFFFFF)
def _jal(target: int) -> int: return (0x03 << 26) | ((target >> 2) & 0x03FFFFFF)
def _jr(rs: int) -> int: return (rs << 21) | 0x08
def _mfc0(rt: int, rd: int) -> int: return 0x40000000 | (rt << 16) | (rd << 11)
def _mtc0(rt: int, rd: int) -> int: return 0x40800000 | (rt << 16) | (rd << 11)
_BREAK, _ERET, _K0, _CP0_EPC = 0x0000000D, 0x42000018, 26, 14
def _addu(rd: int, rs: int, rt: int) -> int: return (rs << 21) | (rt << 16) | (rd << 11) | 0x21
def _subu(rd: int, rs: int, rt: int) -> int: return (rs << 21) | (rt << 16) | (rd << 11) | 0x23


_NOP = 0
_V0, _V1, _A0, _T8, _T9, _SP, _FP, _RA = 2, 3, 4, 24, 25, 29, 30, 31
_PROBE_BASE = 0x1000
_PROBE_SP = 0x09F00000


# Observe the drain before the checked call applies the guest's return note.
# A correct note can mask a broken drain (#6201). This only adds output in scratch builds.
_OBSERVE_DRAIN = (
    "    if (actual_target == boundary->resume_pc) {",
    '    if (actual_target == boundary->resume_pc) {\n'
    '        printf("PROBE_REGS drain=%u split=%u\\n", s->r[29], !!(boundary->flags & SR_BOUNDARY_SP_SPLIT));',
)


def _probe_program(body: list[int]) -> tuple[int, ...]:
    """Entry at 0x1000 links into the cell at 0x1010 and returns to the harness.

    The return's delay slot copies $sp to $v1, so the SP the call left behind is
    observable before the entry body's own entry-SP restore masks it.
    """
    entry = [_jal(0x1010), _NOP, _jr(_RA), _addu(_V1, _SP, 0)]
    return tuple(entry + body)


def _direct_tail_cycle() -> tuple[int, ...]:
    """A and B hand control to each other with `j`: guest call depth stays at one."""
    a, done, b = 0x1010, 0x1024, 0x102C
    body = [
        _beq(_A0, 0, a, done), _NOP,          # 0x1010
        _addiu(_A0, _A0, -1), _j(b), _NOP,     # 0x1018 .. 0x1020
        _jr(_RA), _NOP,                        # 0x1024 done
        _j(a), _addiu(_V0, _V0, 1),            # 0x102C B (count in the slot)
    ]
    return _probe_program(body)


def _computed_tail_cycle() -> tuple[int, ...]:
    """The same cycle through `jr $t9`, the shape of a computed tail transfer."""
    a, done, b = 0x1010, 0x102C, 0x1034
    body = [
        _beq(_A0, 0, a, done), _NOP,                           # 0x1010
        _addiu(_A0, _A0, -1), _lui(_T9, 0), _ori(_T9, _T9, b),  # 0x1018 .. 0x1020
        _jr(_T9), _NOP,                                        # 0x1024
        _jr(_RA), _NOP,                                        # 0x102C done
        _lui(_T9, 0), _ori(_T9, _T9, a),                       # 0x1034 B
        _jr(_T9), _addiu(_V0, _V0, 1),
    ]
    return _probe_program(body)


def _tails_per_call_recursion(tails: int) -> tuple[int, ...]:
    """Valid recursion whose every level reaches the next through `tails` direct tails.

    A: if (a0 == 0) return; push ra; a0--; jal T1; pop ra; return.
    T1 -> ... -> Tk each `j` onward and the last `j A`, so a level is one CALL plus
    `tails` TAIL transfers. Native depth must follow the CALLs alone.
    """
    a, done = 0x1010, 0x1034
    first_tail = 0x103C
    call_target = first_tail if tails else a
    body = [
        _beq(_A0, 0, a, done), _NOP,                       # 0x1010
        _addiu(_SP, _SP, -8), _sw(_RA, 0, _SP),             # 0x1018
        _addiu(_A0, _A0, -1),                              # 0x1020
        _jal(call_target), _addiu(_V0, _V0, 1),            # 0x1024
        _lw(_RA, 0, _SP), _addiu(_SP, _SP, 8),              # 0x102C
        _jr(_RA), _NOP,                                    # 0x1034 done
    ]
    for index in range(tails):
        here = first_tail + 8 * index
        onward = here + 8 if index + 1 < tails else a
        body += [_j(onward), _NOP]
        assert here == _PROBE_BASE + 4 * (4 + len(body) - 2)
    return _probe_program(body)


_CHAIN_MARK = 0x5A5A


def _entry_tail_program() -> tuple[int, ...]:
    """The entry itself ends in a direct TAIL, so whoever invoked it must drain.

    0x1000 `j 0x1018` copies $sp to $v1 in its slot. The dead JAL at 0x1008 names 0x1018
    as a translated body, with its own distinct return point at 0x1010. The TAIL's
    destination sets v0 = 7 and returns to the harness.
    """
    return (
        _j(0x1018), _addu(_V1, _SP, 0),           # 0x1000 entry: tail to 0x1018
        _jal(0x1018), _NOP,                       # 0x1008 discovery anchor (dead)
        _jr(_RA), _NOP,                           # 0x1010 anchor's return point
        _addiu(_V0, 0, 7), _jr(_RA), _NOP,        # 0x1018
    )


def _segment_chain() -> tuple[int, ...]:
    """C1 -> computed H -> direct X -> computed F, with $sp lowered by C1 and by H.

    H's direct tail to X used to nest inside H's dispatch, and X's computed tail to F nested
    inside X: F ran at the live SP (two frames down) and wrote it to v0. Only after F
    returned did X, H and C1 restore in turn, leaving C1's entry SP for the caller.
    """
    c1, h, x, f = 0x1010, 0x102C, 0x1040, 0x1058
    body = [
        _addiu(_SP, _SP, -16), _lui(_T9, 0), _ori(_T9, _T9, h),   # 0x1010 C1
        _jr(_T9), _NOP,                                           # 0x101C
        _jr(_RA), _NOP,                                           # 0x1024 anchor
        _addiu(_SP, _SP, -16), _j(x), _NOP,                       # 0x102C H
        _jr(_RA), _NOP,                                           # 0x1038 anchor
        _lui(_T9, 0), _ori(_T9, _T9, f), _jr(_T9), _NOP,          # 0x1040 X
        _jr(_RA), _NOP,                                           # 0x1050 anchor
        _addu(_V0, _SP, 0), _jr(_RA), _NOP,                       # 0x1058 F
    ]
    assert c1 == 0x1010 and _PROBE_BASE + 4 * (4 + 18) == f
    return _probe_program(body)


def _frame_sharing_tail() -> tuple[int, ...]:
    """C1 opens a frame, stores a mark in it and tails to C2 without its epilogue.

    C2 runs in C1's frame (a jump-table case body does exactly this) and reads the mark
    through $sp. The chain then ends, and the owner's entry SP is restored afterwards.
    """
    c1, c2 = 0x1010, 0x102C
    body = [
        _addiu(_SP, _SP, -16),                             # 0x1010 C1
        _addiu(_T9, 0, _CHAIN_MARK), _sw(_T9, 4, _SP),      # 0x1014
        _j(c2), _NOP,                                      # 0x101C
        _jr(_RA), _NOP,                                    # 0x1024 (anchor for C2)
        _NOP,                                              # 0x1028
        _lw(_V0, 4, _SP),                                  # 0x102C C2: read C1's slot
        _jr(_RA), _NOP,                                    # 0x1030
    ]
    assert c1 == 0x1010
    return _probe_program(body)


def _three_body_chain() -> tuple[int, ...]:
    """C1 -> C2 -> C3, each tail taken with a different $sp; C3 returns.

    The nested returns restored C3's, then C2's, then C1's entry SP; only C1's survives,
    so the caller sees its own SP back. C2 and C3 count into v0.
    """
    c1, c2, c3 = 0x1010, 0x1024, 0x1038
    body = [
        _addiu(_SP, _SP, -16), _j(c2), _NOP,               # 0x1010 C1
        _jr(_RA), _NOP,                                    # 0x101C anchor
        _addiu(_SP, _SP, -16), _j(c3),                     # 0x1024 C2
        _addiu(_V0, _V0, 1),                               # 0x102C slot
        _jr(_RA), _NOP,                                    # 0x1030 anchor
        _addiu(_V0, _V0, 2), _jr(_RA), _NOP,               # 0x1038 C3
    ]
    assert c1 == 0x1010
    return _probe_program(body)


def _linked_recursion() -> tuple[int, ...]:
    """Control: a valid recursive `jal` that saves `$ra` on the guest stack.

    Guest call depth really grows with the iteration count, so native depth must too.
    """
    a, done = 0x1010, 0x1034
    body = [
        _beq(_A0, 0, a, done), _NOP,                       # 0x1010
        _addiu(_SP, _SP, -8), _sw(_RA, 0, _SP),             # 0x1018
        _addiu(_A0, _A0, -1),                              # 0x1020
        _jal(a), _addiu(_V0, _V0, 1),                      # 0x1024
        _lw(_RA, 0, _SP), _addiu(_SP, _SP, 8),              # 0x102C
        _jr(_RA), _NOP,                                    # 0x1034 done
    ]
    return _probe_program(body)


def _interpreted_caller_of_compiled_callee() -> tuple[int, ...]:
    """C (interpreted when omitted) calls compiled leaf L, then adds 5 to v0."""
    leaf = 0x1034
    body = [
        _addiu(_SP, _SP, -8), _sw(_RA, 0, _SP),            # 0x1010 C
        _jal(leaf), _NOP,                                  # 0x1018
        _addiu(_V0, _V0, 5),                               # 0x1020 continuation
        _lw(_RA, 0, _SP), _addiu(_SP, _SP, 8),              # 0x1024
        _jr(_RA), _NOP,                                    # 0x102C
        _jr(_RA), _addiu(_V0, _V0, 1),                     # 0x1034 L
    ]
    return _probe_program(body)


# #968: a linked conditional branch (bal is bgezal $zero; bltzal) whose target is
# another module's code, so it is never a label of the caller's body. The caller keeps
# the issue's shape and makes each effect countable: the slot adds 100, the leaf adds
# 1, the continuation at the link adds 10 and copies the live $ra into a0.
_MODULE_BASE = 0x2000
_BAL, _BLTZAL = 0x11, 0x10
_LEAF = (_addiu(_V0, _V0, 1), _jr(_RA), _NOP)


def _regimm(selector: int, rs: int, here: int, target: int) -> int:
    return _i(0x01, rs, selector, (target - (here + 4)) >> 2)


def _linked_caller(at: int, selector: int, callee: int) -> tuple[int, ...]:
    return (
        _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),           # at
        _regimm(selector, 0, at + 8, callee),              # at + 8: bal / bltzal $zero
        _addiu(_V0, _V0, 100),                             # delay slot: once per path
        _addiu(_V0, _V0, 10),                              # at + 16: the link
        _addu(_A0, _RA, 0),
        _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16),
    )


def _linked_branch_into_module(selector: int) -> tuple[tuple[int, ...], tuple[int, ...]]:
    """The primary cell at 0x1010 links to a native leaf that a second module owns."""
    return _probe_program(list(_linked_caller(0x1010, selector, _MODULE_BASE))), _LEAF


def _linked_branch_into_interpreted_body() -> tuple[tuple[int, ...], tuple[int, ...]]:
    """The module's cell links back to a primary leaf at 0x1010 omitted from AOT."""
    primary = (_jal(_MODULE_BASE), _NOP, _jr(_RA), _addu(_V1, _SP, 0), *_LEAF)
    return primary, _linked_caller(_MODULE_BASE, _BAL, 0x1010)


# #968 in the body: the same linked call when the target lies inside the caller's own
# span, where both the analyzer and codegen used to make it an interior label. The
# callee's `jr $ra` then became the caller's host return and the continuation at the
# link never ran. The REGIMM leaf is a callee the production interpreter refuses
# (classify_control rejects every REGIMM branch), so a callee that discovery loses
# cannot be rescued by the dispatch fallback: it fails closed instead.
_T0 = 8
_INBODY_LEAF = 0x1010 + 4 * 9    # right after _linked_caller's nine words
_LEAF_REGIMM = (_i(0x01, 0, 0x01, 1), _NOP, *_LEAF)   # bgez $zero, .+8; nop; leaf


def _issue_968_fixture() -> tuple[int, ...]:
    """Issue #968's program verbatim: the callee at 0x1030 follows the caller's return."""
    return _probe_program([
        _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),          # 0x1010
        _regimm(_BAL, 0, 0x1018, 0x1030), _NOP,            # 0x1018 bal 0x1030
        _addiu(_V0, _V0, 10),                              # 0x1020 the continuation
        _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16),
        _addiu(_V0, _V0, 1), _jr(_RA), _NOP,               # 0x1030 the callee
    ])


def _linked_branch_in_body(selector: int, leaf: tuple[int, ...] = _LEAF) -> tuple[int, ...]:
    """#984's countable caller with its leaf placed right after its own return."""
    return _probe_program([*_linked_caller(0x1010, selector, _INBODY_LEAF), *leaf])


def _linked_callee_also_fallen_into() -> tuple[int, ...]:
    """The callee is also the caller's linear tail once the caller has unwound its frame.

    Hardware: slot +100, call +1, link +10, then the caller falls into the same code
    (+1) and returns through it: v0 = 112.
    """
    return _probe_program([
        _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),          # 0x1010
        _regimm(_BAL, 0, 0x1018, 0x102C),                  # 0x1018 bal 0x102c
        _addiu(_V0, _V0, 100),                             # 0x101c slot
        _addiu(_V0, _V0, 10),                              # 0x1020 the link
        _lw(_RA, 0, _SP), _addiu(_SP, _SP, 16),            # 0x1024 unwind, fall through
        *_LEAF,                                            # 0x102c callee and tail
    ])


def _linked_callee_also_branched_to() -> tuple[int, ...]:
    """An ordinary branch labels the same leaf: a0 != 0 enters it without a frame.

    a0 == 0: the linked call, v0 = 111. a0 != 0: the leaf is the caller's own tail
    (its `jr $ra` returns for the caller), v0 = 1.
    """
    leaf = 0x1038
    return _probe_program([
        _i(0x05, _A0, 0, (leaf - 0x1014) >> 2), _NOP,      # 0x1010 bne a0, zero, leaf
        _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),          # 0x1018
        _regimm(_BAL, 0, 0x1020, leaf),                    # 0x1020 bal leaf
        _addiu(_V0, _V0, 100),                             # 0x1024 slot
        _addiu(_V0, _V0, 10),                              # 0x1028 the link
        _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16),  # 0x102c
        *_LEAF,                                            # 0x1038
    ])


def _linked_branch_into_own_tail() -> tuple[int, ...]:
    """A jump with a link into the caller's own frame-releasing tail, over inline data.

    The target 0x1024 releases a frame it never allocated (a continuation), so its
    `jr $ra` returns for the caller and the link 0x1020 is only a pointer to the data
    word there, which the hardware never executes: v0 = 100, a0 = 0x1020.
    """
    return _probe_program([
        _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),          # 0x1010
        _regimm(_BAL, 0, 0x1018, 0x1024),                  # 0x1018 bal 0x1024
        _addiu(_V0, _V0, 100),                             # 0x101c slot
        _addiu(_V0, _V0, 0x4000),                          # 0x1020 inline data, never run
        _addu(_A0, _RA, 0),                                # 0x1024 a0 = the data address
        _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16),
    ])


_A1 = 5


def _longjmp_into_live_frame(*, saves_through_its_base: bool = False,
                             rebinds_fp: bool = False,
                             tail_called_from_alloca: bool = False,
                             tail_called_plainly: bool = False,
                             through_a_piece: bool = False,
                             called_from_a_piece: bool = False,
                             eret_into: str | None = None) -> tuple[int, ...]:
    """setjmp in F, longjmp from G called by F: F's setjmp returns again, v0 = 0x107.

    F saves $sp and $ra in a two-word jmp_buf on its frame, then calls G, which calls
    longjmp(buf, 7). longjmp reloads $sp and $ra and returns to the word after F's setjmp
    call with v0 = 7, a call that returned long before; F adds 0x100 and returns. The word
    after `jal G` (v0 = 0xde0) runs only if G returns normally. With
    ``saves_through_its_base``, longjmp first stores $sp through a0 at the offset it loads
    from, with a0 pointing elsewhere: the same base and offset, but not the same memory.
    With ``rebinds_fp``, longjmp binds $fp from $sp, saves $sp through it, then points $fp at
    the jmp_buf and loads through it: the same base and offset again, in other memory. With
    ``tail_called_from_alloca``, G calls H, which frees an alloca, releases its frame and
    tail-calls longjmp. With ``tail_called_plainly``, H has a frame and no alloca, and
    tail-calls longjmp the same way. With ``through_a_piece``, H lowers $sp and hands its
    live frame to P with `j`; P, an entry of its own, tail-calls longjmp. With
    ``called_from_a_piece``, P calls longjmp instead: P's call site clears longjmp's note
    that it left its frame, and H's chain ends above H's record. With ``eret_into``,
    H lowers $sp and executes `break`; the handler at _ERET_VECTOR(...) steps EPC past it and
    erets into M, the rest of H and an entry of its own. M releases H's frame and returns
    ("returns": G returns normally, v0 = 0xee0) or tail-calls longjmp ("longjmp").
    """
    t, g, setjmp, longjmp, done = 0x1020, 0x1044, 0x1060, 0x1070, 0x1034
    saves = ([_addu(_T8, _A0, 0), _addiu(_A0, _A0, 8), _sw(_SP, 0, _A0), _addu(_A0, _T8, 0)]
             if saves_through_its_base else [])
    loads = [_lw(_SP, 0, _A0), _lw(_RA, 4, _A0)]
    if rebinds_fp:
        saves = [_addiu(_FP, _SP, -8), _sw(_SP, 0, _FP), _addu(_FP, _A0, 0)]
        loads = [_lw(_SP, 0, _FP), _lw(_RA, 4, _FP)]
    h = longjmp + 4 * (len(saves) + 4)
    frees_alloca_then_tail_calls = [
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # H
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        _sw(_SP, 0x10, _FP), _addiu(_SP, _SP, -0x30),
        _lw(_SP, 0x10, _FP), _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _addiu(_SP, _SP, 0x20), _j(longjmp), _NOP,
    ] if tail_called_from_alloca else [
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # H
        _lw(_RA, 0x1C, _SP), _j(longjmp), _addiu(_SP, _SP, 0x20),
    ] if tail_called_plainly else [
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # H
        _j(longjmp + 4 * (len(saves) + 8)), _NOP,            # j P
        _j(longjmp), _NOP,                                   # P
        _jal(longjmp + 4 * (len(saves) + 8)), _NOP,          # never run: makes P an entry
    ] if through_a_piece else [
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # H
        _j(longjmp + 4 * (len(saves) + 8)), _NOP,            # j P
        _jal(longjmp), _NOP,                                 # P: never returns
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(longjmp + 4 * (len(saves) + 8)), _NOP,          # never run: makes P an entry
    ] if called_from_a_piece else [
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # H
        _BREAK,
        *({"returns": [_lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20)],   # M
           "longjmp": [_j(longjmp), _NOP, _NOP]}[eret_into]),
        _mfc0(_K0, _CP0_EPC), _addiu(_K0, _K0, 4),           # the vector
        _mtc0(_K0, _CP0_EPC), _ERET,
    ] if eret_into else []
    words = _probe_program([
        _addiu(_SP, _SP, -0x40), _sw(_RA, 0x3C, _SP),        # 0x1010 F
        _jal(setjmp), _addiu(_A0, _SP, 0x10),                # 0x1018 setjmp(&buf)
        _i(0x05, _V0, 0, (done - (t + 4)) >> 2), _NOP,       # 0x1020 bne v0, zero, done
        _jal(g), _addiu(_A0, _SP, 0x10),                     # 0x1028 G(&buf)
        _addiu(_V0, 0, 0x0DE0),                              # 0x1030 only if G returned
        _addiu(_V0, _V0, 0x100),                             # 0x1034 done
        _lw(_RA, 0x3C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x40),
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1044 G
        _jal(h if tail_called_from_alloca or tail_called_plainly or through_a_piece
             or called_from_a_piece or eret_into else longjmp),  # 0x104c
        _addiu(_A1, 0, 7),
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _sw(_SP, 0, _A0), _sw(_RA, 4, _A0),                  # 0x1060 setjmp
        _jr(_RA), _addu(_V0, 0, 0),
        *saves,                                              # 0x1070 longjmp
        *loads,
        _jr(_RA), _addu(_V0, _A1, 0),
        *frees_alloca_then_tail_calls,
    ])
    assert len(words) == (h + 4 * len(frees_alloca_then_tail_calls) - _PROBE_BASE) // 4, (
        "the fixture's labels moved")
    return words


def _eret_vector(words: tuple[int, ...]) -> int:
    """The exception vector of _longjmp_into_live_frame(eret_into=...): its handler."""
    return _PROBE_BASE + 4 * (len(words) - 4)


def _jalr(rs: int) -> int: return (rs << 21) | (_RA << 11) | 0x09


def _longjmp_through_a_computed_call() -> tuple[int, ...]:
    """_longjmp_into_live_frame with F calling G through `jalr $t9`: a generated dispatch site.

    G is native, so it runs under the site's own boundary; G calls longjmp, whose return
    lands in F's setjmp call, past the dispatch site. Natively F's setjmp returns again:
    v0 = 0x107. The `jal G` after longjmp is never run: it makes G an entry.
    """
    t, g, setjmp, longjmp, done = 0x1020, 0x104C, 0x1068, 0x1078, 0x103C
    words = _probe_program([
        _addiu(_SP, _SP, -0x40), _sw(_RA, 0x3C, _SP),        # 0x1010 F
        _jal(setjmp), _addiu(_A0, _SP, 0x10),                # 0x1018 setjmp(&buf)
        _i(0x05, _V0, 0, (done - (t + 4)) >> 2), _NOP,       # 0x1020 bne v0, zero, done
        _lui(_T9, 0), _ori(_T9, _T9, g),                     # 0x1028
        _jalr(_T9), _addiu(_A0, _SP, 0x10),                  # 0x1030 G(&buf), computed
        _addiu(_V0, 0, 0x0DE0),                              # 0x1038 only if G returned
        _addiu(_V0, _V0, 0x100),                             # 0x103c done
        _lw(_RA, 0x3C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x40),
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x104c G
        _jal(longjmp), _addiu(_A1, 0, 7),                    # 0x1054
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _sw(_SP, 0, _A0), _sw(_RA, 4, _A0),                  # 0x1068 setjmp
        _jr(_RA), _addu(_V0, 0, 0),
        _lw(_SP, 0, _A0), _lw(_RA, 4, _A0),                  # 0x1078 longjmp
        _jr(_RA), _addu(_V0, _A1, 0),
        _jal(g), _NOP,                                       # 0x1088 never run
    ])
    assert len(words) == (0x1090 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


# _eh_return_into_a_landing_pad: F's try, its landing pad L, T (__cxa_throw), U (the unwinder).
_EH_F, _EH_L, _EH_DONE, _EH_T = 0x1010, 0x1028, 0x102C, 0x1038


def _eh_return_into_a_landing_pad(*, computed_call: bool = False,
                                  seeded: bool = True) -> tuple[int, tuple[int, ...]]:
    """A throw caught in F: U returns into F's landing pad L through GCC's eh_return epilogue.

    F lowers $sp by 0x40 and calls T; T lowers it by 0x20 and calls U. U lowers it by 0x30,
    installs L as its own return address, sets a0 = 7 (the exception data) and loads the
    adjustment 0x20 (T's frame) from memory into v1, then runs eh_return's epilogue:
    `lw ra; addiu sp, 0x30; jr ra; addu sp, sp, v1`. L lands on F's live frame, sets
    v0 = a0 + 0x100 and runs F's epilogue: natively v0 = 0x107, v1 = the harness $sp. The
    word after F's `jal T` (v0 = 0xde0) runs only if T returns. L is the word after F's `j DONE`
    delay slot, so discovery registers it as a body of its own either way. With ``seeded``, U
    builds L as a constant (lui/ori); without it, U reads F's return address from T's frame and
    adds the pad's offset, as the unwinder does from the call-site table. With
    ``computed_call``, T calls U through `jalr $t9`. Returns (U's address, words).
    """
    t_body = ([_addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),
               _lui(_T9, 0), _ori(_T9, _T9, 0), _jalr(_T9), _NOP]
              if computed_call else
              [_addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP), _jal(0), _NOP])
    u = _EH_T + 4 * (len(t_body) + 3)
    if computed_call:
        t_body[3] = _ori(_T9, _T9, u)
    else:
        t_body[2] = _jal(u)
    words = _probe_program([
        _addiu(_SP, _SP, -0x40), _sw(_RA, 0x3C, _SP),        # 0x1010 F (the try)
        _jal(_EH_T), _NOP,                                   # 0x1018 the throw
        _j(_EH_DONE), _addiu(_V0, 0, 0x0DE0),                # 0x1020 only if T returned
        _addiu(_V0, _A0, 0x100),                             # 0x1028 L: the landing pad
        _lw(_RA, 0x3C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x40),  # 0x102c DONE
        *t_body,                                             # 0x1038 T
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addiu(_SP, _SP, -0x30), _sw(_RA, 0x2C, _SP),        # U
        *([_lui(_T8, 0), _ori(_T8, _T8, _EH_L)] if seeded else
          [_lw(_T8, 0x30 + 0x1C, _SP), _addiu(_T8, _T8, _EH_L - 0x1020)]),
        _sw(_T8, 0x2C, _SP),                                 # L as U's return address
        _addiu(_T9, 0, 0x20), _sw(_T9, 0x10, _SP),           # the adjustment, in memory
        _addiu(_A0, 0, 7), _lw(_V1, 0x10, _SP),
        _lw(_RA, 0x2C, _SP), _addiu(_SP, _SP, 0x30),
        _jr(_RA), _addu(_SP, _SP, _V1),                      # eh_return's epilogue
        *([_jal(u), _NOP] if computed_call else []),         # never run: makes U an entry
    ])
    return u, words


def _throw_through_cleanups(levels: int = 1, *, loops: bool = False, pad_throws: bool = False,
                            pad_catches: bool = False, over_release: int = 0,
                            pad_recurses: int = 0) -> tuple[dict[str, int], tuple[int, ...]]:
    """A throw that passes ``levels`` frames with a destructor before F catches it (#4301).

    F (frame 0x40) calls M1, M1 calls M2, the last M calls T, and T calls the unwinder U, which
    sets a0 = 7 and returns into the last M's cleanup pad LC through eh_return's epilogue, as in
    _eh_return_into_a_landing_pad. Each pad adds 0x10 to a0 and calls its own R
    (_Unwind_Resume), whose eh_return epilogue returns into the pad of the frame outside it,
    M1's into F's landing pad L (v0 = a0 + 0x100). So v0 = 0x107 + 0x10 * levels and
    v1 = _PROBE_SP. With one level the labels are the ones #4301 names.

    ``loops``: F throws and catches again until it did so a0 times (at least once).
    ``pad_throws``: M1's pad calls T2, whose unwinder U2 throws a new exception, a0 = 0x20, to L.
    ``pad_catches``: the same throw lands in a second pad of M1, which then calls R1: M1's
    frame is landed in twice. ``over_release``: R1 also releases that many bytes above F's
    frame. ``pad_recurses``: M1's pad first calls D, which calls itself that many times.
    Returns (labels, words).
    """
    labels: dict[str, int] = {}
    s0 = 16
    for _pass in range(2):   # the first pass places the labels, the second uses them
        at = labels.get
        words: list[int] = []

        def here(name: str | None = None, words: list[int] = words) -> int:
            address = 0x1010 + 4 * len(words)
            if name is not None:
                labels[name] = address
            return address

        def enter(frame: int, words: list[int] = words) -> None:
            words.extend([_addiu(_SP, _SP, -frame), _sw(_RA, frame - 4, _SP)])

        def leave(frame: int, words: list[int] = words) -> None:
            words.extend([_lw(_RA, frame - 4, _SP), _jr(_RA), _addiu(_SP, _SP, frame)])

        def unwinder(name: str, pad: str, exception: int | None, moves: int,
                     words: list[int] = words) -> None:
            here(name)
            enter(0x30)
            words.extend([_lui(_T8, 0), _ori(_T8, _T8, labels.get(pad, 0)), _sw(_T8, 0x2C, _SP),
                          _addiu(_T9, 0, moves), _sw(_T9, 0x10, _SP)])
            if exception is not None:
                words.append(_addiu(_A0, 0, exception))
            words.extend([_lw(_V1, 0x10, _SP), _lw(_RA, 0x2C, _SP), _addiu(_SP, _SP, 0x30),
                          _jr(_RA), _addu(_SP, _SP, _V1)])

        here("F")
        enter(0x40)
        if loops:
            words.append(_addu(s0, _A0, 0))
        again = here()
        words.extend([_jal(at("M1", 0)), _NOP, _j(at("DONE", 0)), _addiu(_V0, 0, 0x0DE0)])
        here("L")
        if loops:
            words.append(_addiu(s0, s0, -1))
            words.extend([_i(0x07, s0, 0, (again - (here() + 4)) >> 2), _NOP])   # bgtz s0, again
        words.append(_addiu(_V0, _A0, 0x100))
        here("DONE")
        leave(0x40)
        for level in range(1, levels + 1):
            here(f"M{level}")
            enter(0x20)
            words.extend([_jal(at("T" if level == levels else f"M{level + 1}", 0)), _NOP])
            leave(0x20)
            here(f"LC{level}")
            if level == 1 and (pad_throws or pad_catches):
                words.extend([_jal(at("T2", 0)), _NOP, _BREAK, _NOP])
                here("LC1B")
            if level == 1 and pad_recurses:
                words.extend([_jal(at("D", 0)), _addiu(_A1, 0, pad_recurses)])
            words.extend([_addiu(_A0, _A0, 0x10), _jal(at(f"R{level}", 0)), _NOP, _BREAK, _NOP])
        thrower = [("T", "U", f"LC{levels}", 7, 0x20)]
        if pad_throws or pad_catches:
            thrower.append(("T2", "U2", "LC1B" if pad_catches else "L", 0x20,
                            0x20 if pad_catches else 0x40))
        for t, u, pad, exception, moves in thrower:
            here(t)
            enter(0x20)
            words.extend([_jal(at(u, 0)), _NOP])
            leave(0x20)
            unwinder(u, pad, exception, moves)
        for level in range(1, levels + 1):
            unwinder(f"R{level}", "L" if level == 1 else f"LC{level - 1}", None,
                     0x20 + (over_release if level == 1 else 0))
        if pad_recurses:
            here("D")
            enter(0x10)
            words.extend([_i(0x06, _A1, 0, 3), _addiu(_A1, _A1, -1),   # blez a1, the end
                          _jal(at("D", 0)), _NOP])
            leave(0x10)
    return labels, _probe_program(words)


# _inline_call_into_a_piece: H's `jal K` (K unregistered, so the interpreter runs it inline),
# K's `j P` (P native) and P's return into the rest of H, at H's resume after `jal K`.
_INLINE_H, _INLINE_K, _INLINE_P = 0x1030, 0x1050, 0x1058


def _inline_call_into_a_piece() -> tuple[int, ...]:
    """H calls K inline, K hands H's frame to the native piece P, and P returns into H.

    G calls H (G native, H omitted: a checked dispatch site), or the host enters H directly
    (the probe's "host-entry" mode, as thread start does). H lowers $sp, calls K, adds 0x10
    and returns; K does `j P`; P adds 1 and returns to H's resume after `jal K`, a PC no
    call boundary holds. Natively that is H's own continuation (G sees v0 = 0x111, the host
    0x11). The runtime cannot resume interpreted H there, so it must stop by name. Before
    (#1935): P ran under no resume check, the interpreter handed back as if H had returned,
    and the rest of H was dropped (v0 = 0x101, or 0x1 at the host).
    """
    h, k, p = _INLINE_H, _INLINE_K, _INLINE_P
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 G
        _jal(h), _NOP,                                       # 0x1018
        _addiu(_V0, _V0, 0x100),                             # 0x1020 G's continuation
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1030 H
        _jal(k), _NOP,
        _addiu(_V0, _V0, 0x10),                              # 0x1040 the rest of H
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _j(p), _NOP,                                         # 0x1050 K
        _addiu(_V0, _V0, 1), _jr(_RA), _NOP,                 # 0x1058 P
        _jal(p), _NOP,                                       # never run: makes P an entry
    ])
    assert words[(k - _PROBE_BASE) // 4] == _j(p) and words[(p - _PROBE_BASE) // 4] == \
        _addiu(_V0, _V0, 1), "the fixture's labels moved"
    return words


def _frameless_inline_call() -> tuple[int, ...]:
    """F calls H; H has no frame and calls K, which returns into H at H's entry $sp.

    H keeps its return address in t0 and leaves by `jr $t0`. K's `jr $ra` lands at H's
    entry $sp, as a return out of H would, but it returns from a call H made. v0 = 0x111.
    """
    h, k = 0x102C, 0x1040
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _jal(h), _addiu(_V0, 0, 1),                          # 0x1018
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addu(_T0, _RA, 0),                                  # 0x102c H
        _jal(k), _NOP,                                       # 0x1030
        _jr(_T0), _addiu(_V0, _V0, 0x100),                   # 0x1038
        _addiu(_V0, _V0, 0x10), _jr(_RA), _NOP,              # 0x1040 K
    ])
    assert len(words) == (k + 12 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _alloca_switch_chain(*, reach: str) -> tuple[int, ...]:
    """A function that frees an alloca from memory, entered through a switch case.

    F saves $sp in its frame, lowers $sp and computes a jump to CASE, the way a switch over
    a jump table reaches its cases. CASE is an entry of its own, entered at the lowered $sp,
    and it does not load $sp: it hands its chain to EXIT, which does, and which returns to
    F's caller with the frame released. F branches to EXIT too, so F's body holds the load.
    It reloads its own slot, so F still owes its entry $sp and records it at the switch.
    CASE reaches EXIT by ``reach``: `j`, a computed `jr` or falling through a continuation.
    The `jal` after the return is never run: it makes EXIT an entry in every shape.
    """
    case = 0x1048
    exit_body = 0x104C + {"fall": 0, "j": 8, "computed": 16}[reach]
    to_exit = {
        "fall": [],
        "j": [_j(exit_body), _NOP],
        "computed": [_lui(_T9, 0), _ori(_T9, _T9, exit_body), _jr(_T9), _NOP],
    }[reach]
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),             # 0x1018
        _sw(_SP, 0x10, _FP),                                 # 0x1020 save $sp
        _i(0x05, _A0, 0, (exit_body - 0x1028) >> 2), _NOP,   # 0x1024 bne a0, zero, EXIT
        _addiu(_SP, _SP, -0x30),                             # 0x102C alloca
        _lui(_T8, 0), _ori(_T8, _T8, exit_body),             # 0x1030
        _lui(_T9, 0), _ori(_T9, _T9, case),                  # 0x1038
        _jr(_T9), _NOP,                                      # 0x1040 the switch
        _addiu(_V0, 0, 0x56),                                # 0x1048 CASE
        *to_exit,
        _lw(_SP, 0x10, _FP), _addu(_SP, _FP, 0),             # EXIT: reload the saved $sp
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(exit_body), _NOP,
    ])
    assert len(words) == (exit_body + 0x20 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _switch_chain_with_another_way_out(*, other: str) -> tuple[int, ...]:
    """_alloca_switch_chain(reach="j") with one more way out of F, which a0 >= 0 never takes.

    "sibcall" releases F's frame and tail-calls through a register; "foreign" loads $sp
    through a1 and returns, as a longjmp does. Neither is the switch's path, so F still owes
    its entry $sp there. CASE frees the alloca through $fp and returns for F, and its own
    return writes back the lowered $sp it was entered at: only F's record gives F's caller
    the $sp F was called with.
    """
    other_at = 0x1050
    shapes: dict[str, list[int | None]] = {
        "sibcall": [_lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP), _lui(_T9, 0), None,
                    _jr(_T9), _addiu(_SP, _SP, 0x20)],
        "foreign": [_lw(_SP, 0, _A1), _jr(_RA), _NOP],
    }
    case = other_at + 4 * len(shapes[other])
    exit_body = case + 24
    other_words = [_ori(_T9, _T9, case) if word is None else word for word in shapes[other]]
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),             # 0x1018
        _sw(_SP, 0x10, _FP),                                 # 0x1020 save $sp
        _i(0x05, _A0, 0, (exit_body - 0x1028) >> 2), _NOP,   # 0x1024 bne a0, zero, EXIT
        _regimm(0x00, _A0, 0x102C, other_at), _NOP,          # 0x102C bltz a0, OTHER
        _addiu(_SP, _SP, -0x30),                             # 0x1034 alloca
        _lui(_T8, 0), _ori(_T8, _T8, exit_body),             # 0x1038
        _lui(_T9, 0), _ori(_T9, _T9, case),                  # 0x1040
        _jr(_T9), _NOP,                                      # 0x1048 the switch
        *other_words,                                        # 0x1050 OTHER
        _addiu(_V0, 0, 0x56), _addu(_SP, _FP, 0),            # CASE
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _lw(_SP, 0x10, _FP), _addu(_SP, _FP, 0),             # EXIT: reload the saved $sp
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(exit_body), _NOP, _jal(case), _NOP,
    ])
    assert len(words) == (exit_body + 0x28 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _call_into_a_live_frame_tail() -> tuple[int, ...]:
    """G calls F, which lowers $sp and hands its live frame to TAIL, an entry of its own.

    TAIL releases F's frame and returns for F, and its own return writes back the lowered
    $sp it was entered at. The drain at G's call site applies F's record before G goes on,
    so G reads back the word it saved in its own frame: v0 = 0x57 + 0x100.
    """
    f, tail = 0x103C, 0x1054
    words = _probe_program([
        _addiu(_SP, _SP, -0x10), _sw(_RA, 0x0C, _SP),        # 0x1010 G
        _addiu(_T0, 0, 0x100), _sw(_T0, 0x08, _SP),          # 0x1018
        _jal(f), _NOP,                                       # 0x1020
        _lw(_T0, 0x08, _SP), _addu(_V0, _V0, _T0),           # 0x1028
        _lw(_RA, 0x0C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x10),  # 0x1030
        _addiu(_SP, _SP, -0x20), _sw(_FP, 0x18, _SP),        # 0x103C F
        _addu(_FP, _SP, 0), _addiu(_V0, 0, 0x57),            # 0x1044
        _j(tail), _NOP,                                      # 0x104C
        _addu(_SP, _FP, 0), _lw(_FP, 0x18, _SP),             # 0x1054 TAIL
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(tail), _NOP,                                    # TAIL is an entry
    ])
    assert len(words) == (tail + 0x18 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


_S0 = 16
_CENSUS = ("--stack-census",)


def _native_head_into_an_alloca_tail_end(*, crossing: str, frame: int = _FP) -> tuple[int, ...]:
    """H reaches F of _alloca_tail_end by a sibcall ("tail") or a linked call ("call").

    F hands its live frame to TAIL, a native entry entered at F's lowered $sp, whose own
    return writes that $sp back. Through $s0 (`frame`) F's alloca free is a $sp load the
    frame walk does not own, so every exit of F is the guest's and F records nothing.
    Either way the record of the body that entered F must give H's caller its $sp back.
    """
    head = {
        "tail": [_j(0), _NOP],
        "call": [_addiu(_SP, _SP, -0x10), _sw(_RA, 0x0C, _SP), _jal(0), _NOP,
                 _lw(_RA, 0x0C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x10)],
    }[crossing]
    f = 0x1010 + 4 * len(head)
    tail = f + 0x24
    head = [(_jal(f) if crossing == "call" else _j(f)) if word in (_j(0), _jal(0)) else word
            for word in head]
    words = _probe_program([
        *head,                                               # 0x1010 H
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # F
        _sw(frame, 0x18, _SP), _addu(frame, _SP, 0),
        _sw(_SP, 0x10, frame), _addiu(_SP, _SP, -0x30),      # save $sp, alloca
        _addiu(_V0, 0, 0x57),
        _j(tail), _lw(_SP, 0x10, frame),                     # free it in the slot
        _addu(_SP, frame, 0),                                # TAIL
        _lw(_RA, 0x1C, _SP), _lw(frame, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(tail), _NOP, _jal(f), _NOP,                     # both are entries
    ])
    assert len(words) == (tail + 0x24 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _switch_to_a_lower_stack() -> tuple[int, ...]:
    """F loads $sp from memory, below where it was, and hands on to T there by `j`.

    The shape of a context switch: the load leaves F's frame, as the interpreter decides it
    (sp_load_leaves_frame), so F owes no restore. T, an entry of its own, returns to F's
    caller on the stack F switched to: v0 = 0x5A, v1 = _PROBE_SP - 0x60.
    """
    t = 0x1024
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x40),    # 0x1010 F
        _sw(_T8, 0x10, _SP), _j(t), _lw(_SP, 0x10, _SP),     # 0x1018 switch in the slot
        _addiu(_V0, 0, 0x5A), _jr(_RA), _NOP,                # 0x1024 T
        _jal(t), _NOP,                                       # T is an entry
    ])
    assert len(words) == (t + 0x14 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_piece_that_releases_a_guest_bodys_frame() -> tuple[int, ...]:
    """F, a guest-$sp body, hands its live frame to the piece P by a computed TAIL.

    F reloads $sp through a copy, a load the frame walk does not own, so it checks the load
    when it runs (sp_load_leaves_frame): the load leaves $sp where it was, inside F's frame,
    and F records its entry $sp. P releases F's frame in the slot of a sibcall to the leaf N. P was entered at F's
    lowered $sp; once the chain completes, $sp must be the released one, F's entry $sp.
    """
    piece, leaf = 0x1030, 0x103C
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_SP, 0x10, _SP), _addu(_T8, _SP, 0),
        _lw(_SP, 0x10, _T8),                                 # a $sp load the walk does not own
        _addiu(_T9, 0, piece),
        _jr(_T9), _NOP,                                      # computed TAIL to P
        _lw(_RA, 0x1C, _SP),                                 # 0x1030 P
        _j(leaf), _addiu(_SP, _SP, 0x20),                    # release F's frame in the slot
        _addiu(_V0, 0, 0x58),                                # 0x103C N
        _jr(_RA), _NOP,
        _jal(piece), _NOP, _jal(leaf), _NOP,                 # both are entries
    ])
    assert len(words) == (leaf + 0x1C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _switch_then_a_sibcall_into_a_guest_sp_body() -> tuple[int, ...]:
    """H switches to a lower stack, as _switch_to_a_lower_stack's F does, and sibcalls F there.

    H's load leaves its frame, so H owes no restore. F is
    _native_head_into_an_alloca_tail_end's F through $s0: its alloca free is a load that
    stays in its frame, so F owes the $sp it was entered at, the stack H switched to, and
    hands its live frame to TAIL, whose own return writes back F's lowered $sp. F's record
    is the chain's only restore: v0 = 0x57, v1 = _PROBE_SP - 0x60.
    """
    f, tail = 0x1024, 0x1048
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x40),    # 0x1010 H
        _sw(_T8, 0x10, _SP), _j(f), _lw(_SP, 0x10, _SP),     # 0x1018 switch in the slot
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1024 F
        _sw(_S0, 0x18, _SP), _addu(_S0, _SP, 0),
        _sw(_SP, 0x10, _S0), _addiu(_SP, _SP, -0x30),        # save $sp, alloca
        _addiu(_V0, 0, 0x57),
        _j(tail), _lw(_SP, 0x10, _S0),                       # free it in the slot
        _addu(_SP, _S0, 0),                                  # 0x1048 TAIL
        _lw(_RA, 0x1C, _SP), _lw(_S0, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(tail), _NOP, _jal(f), _NOP,                     # both are entries
    ])
    assert len(words) == (tail + 0x24 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_load_above_the_entry_then_a_live_frame_tail(*, head: str) -> tuple[int, ...]:
    """F loads $sp from memory 0x40 above its entry $sp, as a longjmp to an outer frame does.

    The load leaves F's frame upwards (the `>= entry` part of sp_load_leaves_frame and of
    _sp_load_check), so F owes no restore. F hands on by `j` to G there, a plain body that
    lowers $sp and hands its live frame to PIECE, whose own return writes back G's lowered
    $sp. G's record is the chain's restore and gives G's caller the stack F loaded:
    v0 = 0x5B, v1 = F's entry $sp + 0x40. A record of F's entry $sp would come first and
    leave PIECE's write-back, 0x20 below. ``head`` "switch" puts
    _switch_then_a_sibcall_into_a_guest_sp_body's H in front, which owes no restore and
    reaches F by a sibcall on the stack it switched to (F's entry $sp _PROBE_SP - 0x60), so
    F, interpreted, runs as a TAIL step. "owing" puts a plain H in front that sibcalls F at
    its entry $sp and so owes it: H's record comes first, and F's release voids it (#1949's
    limit 2). "none" has no head.
    """
    lead = {
        "none": [],
        "switch": [_addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x40),
                   _sw(_T8, 0x10, _SP), _j(0x1024), _lw(_SP, 0x10, _SP)],
        "owing": [_j(0x1018), _NOP],
    }[head]
    f = 0x1010 + 4 * len(lead)
    g = f + 0x14
    piece = g + 0x1C
    words = _probe_program([
        *lead,                                               # 0x1010 H
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, 0x60),     # F
        _sw(_T8, 0x10, _SP), _j(g), _lw(_SP, 0x10, _SP),     # the load in the slot
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # G
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        _addiu(_V0, 0, 0x5B),
        _j(piece), _NOP,
        _addu(_SP, _FP, 0), _lw(_RA, 0x1C, _SP),             # PIECE
        _lw(_FP, 0x18, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(piece), _NOP, _jal(g), _NOP, _jal(f), _NOP,     # all are entries
    ])
    assert len(words) == (piece + 0x2C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_register_sp_write_above_the_entry_then_a_live_frame_tail(*, head: str,
                                                               form: str = "addu",
                                                               in_slot: bool = True) -> tuple[int, ...]:
    """_a_load_above_the_entry_then_a_live_frame_tail with F's $sp load replaced by the write
    of GCC's eh_return epilogue (#3576): `addu sp, sp, t8` in the slot of F's `j G` moves $sp
    0x40 above F's entry $sp, into an outer frame, as the unwinder's adjustment does.

    The write leaves F's frame upwards, so F owes no restore and releases the ones recorded
    before it; G's record is the chain's restore and gives G's caller the stack F moved to:
    v0 = 0x5B, v1 = F's entry $sp + 0x40. Before #3576's run-time check F's record owed its
    entry $sp and came first. ``head`` "owing" puts a plain H in front that sibcalls F at its
    entry $sp and owes it, so F's release must void H's record too; "none" has no head.

    ``form`` "subu" makes the same move as `subu sp, sp, t8` with t8 = -0x60 (#3858): a
    subtraction of a register known to be negative, which moves $sp up as the `addu` does.
    "subu-lui" sets the same t8 by `lui`/`ori` instead of `addiu`.
    """
    lead = {"none": [], "owing": [_j(0x1018), _NOP]}[head]
    t8, write = {
        "addu": ([_addiu(_T8, 0, 0x60), _NOP], _addu(_SP, _SP, _T8)),
        "subu": ([_addiu(_T8, 0, -0x60), _NOP], _subu(_SP, _SP, _T8)),
        "subu-lui": ([_lui(_T8, 0xFFFF), _ori(_T8, _T8, 0xFFA0)], _subu(_SP, _SP, _T8)),
    }[form]
    f = 0x1010 + 4 * len(lead)
    g = f + (0x14 if in_slot else 0x18)
    piece = g + 0x1C
    transfer = [_j(g), write] if in_slot else [write, _j(g), _NOP]
    words = _probe_program([
        *lead,                                               # 0x1010 H
        _addiu(_SP, _SP, -0x20), *t8,                        # F: t8 = the move
        *transfer,
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # G
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        _addiu(_V0, 0, 0x5B),
        _j(piece), _NOP,
        _addu(_SP, _FP, 0), _lw(_RA, 0x1C, _SP),             # PIECE
        _lw(_FP, 0x18, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(piece), _NOP, _jal(g), _NOP, _jal(f), _NOP,     # all are entries
    ])
    assert len(words) == (piece + 0x2C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _an_alloca_by_register_then_its_frame_handed_on(*, reach: str,
                                                    form: str = "subu") -> tuple[int, ...]:
    """F allocates by `subu sp, sp, t8`, as GCC does for alloca and VLAs, and hands its live
    frame to P, an entry entered at the lowered $sp (review of #3589, finding 1).

    ``form`` "addu" makes the same alloca as `addu sp, sp, t8` with t8 = -0x10 (third review
    of #3589): a write that moves $sp by a register, checked as it runs, which stays in F's
    frame because it moves $sp down. "subu-stale" sets t8 to -0x10 first, then overwrites it
    with `ori t8, a0, 0x10`, a value the walk does not know (a0 is 0 here): the subu is the
    same alloca, and the -0x10 the walk knew before must not make it raise $sp (#3858).
    "subu-free" allocates 0x20 and then frees 0x10 of it by `subu sp, sp, t8` with t8 = -0x10,
    a move up the walk knows; "addu-free" frees it by `addu sp, sp, t8` with t8 = 0x10. Both
    leave $sp 0x10 below F's frame, as the other forms do, and must behave alike (#3858).
    "subu-join" sets t8 to -0x10 on a branch's fall-through and to 0x10 on its taken path,
    which runs and comes back by `b`: the paths join before the subu, which is the alloca at
    run time, and the walk reaches the join first by the fall-through (review of #3873).

    ``reach`` "j" hands on by `j P` with the subu in its slot; "switch" by a computed `jr`, a
    jump-table switch, with the subu before it. P frees through the $fp F bound and returns
    to F's caller: v0 = 0x57 with F's entry $sp. The subu is an alloca, an ordinary frame
    adjustment, so F records its entry $sp, and under the census its wrapper restores it.
    Read as a switch, the subu released that restore and left P's write-back of the lowered
    $sp, 0x30 below; made a guest exit, it left F unwrapped under the census with nothing to
    restore it.
    """
    alloca, size = {
        "subu": (_subu(_SP, _SP, _T8), [_addiu(_T8, 0, 0x10)]),
        "addu": (_addu(_SP, _SP, _T8), [_addiu(_T8, 0, -0x10)]),
        "subu-stale": (_subu(_SP, _SP, _T8), [_addiu(_T8, 0, -0x10), _ori(_T8, _A0, 0x10)]),
        "subu-free": (_subu(_SP, _SP, _T8), [_addiu(_T8, 0, 0x20), _subu(_SP, _SP, _T8),
                                             _addiu(_T8, 0, -0x10)]),
        "addu-free": (_addu(_SP, _SP, _T8), [_addiu(_T8, 0, 0x20), _subu(_SP, _SP, _T8),
                                             _addiu(_T8, 0, 0x10)]),
        "subu-join": (_subu(_SP, _SP, _T8), []),
    }[form]
    to_p = {
        "j": lambda p: [_addiu(_V0, 0, 0x57), _j(p), alloca],
        "switch": lambda p: [alloca, _addiu(_V0, 0, 0x57),
                             _lui(_T9, 0), _ori(_T9, _T9, p), _jr(_T9), _NOP],
    }[reach]
    taken = []
    if form == "subu-join":
        join = 0x1020 + 4 * 3
        there = join + 4 * len(to_p(0))
        size = [_beq(_A0, 0, 0x1020, there), _NOP, _addiu(_T8, 0, -0x10)]
        taken = [_addiu(_T8, 0, 0x10), _beq(0, 0, there + 4, join), _NOP]
    p = 0x1020 + 4 * len(size) + 4 * len(to_p(0)) + 4 * len(taken)
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        *size,                                               # 0x1020 the alloca's size
        *to_p(p),
        *taken,                                              # subu-join's taken path
        _addu(_SP, _FP, 0), _lw(_RA, 0x1C, _SP),             # P: free through $fp
        _lw(_FP, 0x18, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(p), _NOP,                                       # P is an entry
    ])
    assert len(words) == (p + 0x1C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_piece_frees_an_alloca_then_hands_the_frame_on() -> tuple[int, ...]:
    """_alloca_tail_end with its alloca and free in a piece of F (#1935, review B1 of #2238).

    F binds $fp and hands its live frame to P. P saves $sp through F's $fp, allocates and
    frees through it in the slot of `j TAIL`: a load the walk does not own, which P checks,
    and which lands on P's entry $sp, inside F's frame. TAIL, the epilogue, returns to F's
    caller, v0 = 0x56, with F's entry $sp. F owes that restore; P's load leaves P's own
    frame upwards but stays below F's restore, so it keeps it. All three are entries.
    """
    p, tail = 0x1028, 0x103C
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        _j(p), _NOP,
        _sw(_SP, 0x10, _FP), _addiu(_SP, _SP, -0x30),        # 0x1028 P: save, alloca
        _addiu(_V0, 0, 0x56),
        _j(tail), _lw(_SP, 0x10, _FP),                       # free it in the slot
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),            # 0x103C TAIL
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(p), _NOP, _jal(tail), _NOP,
    ])
    assert len(words) == (tail + 0x20 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_piece_frees_an_alloca_reached_by_jr(*, hands_on_by_jr: bool) -> tuple[int, ...]:
    """_a_piece_frees_an_alloca_then_hands_the_frame_on with F reaching P by a computed `jr`.

    P is then a computed step, and its direct transfer to TAIL runs in the step's segment,
    whose drain hands P's bounded release to the enclosing drain at its end. With
    ``hands_on_by_jr`` P reaches TAIL by a computed `jr` too, so the segment hands that
    transfer on with its release (review S1 of #2238 at 73d86c32c). P and TAIL are entries.
    """
    p = 0x1030
    if hands_on_by_jr:
        tail = p + 4 * 7
        piece_out = [_lui(_T9, 0), _ori(_T9, _T9, tail), _jr(_T9), _lw(_SP, 0x10, _FP)]
    else:
        tail = p + 4 * 5
        piece_out = [_j(tail), _lw(_SP, 0x10, _FP)]
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),
        _lui(_T9, 0), _ori(_T9, _T9, p), _jr(_T9), _NOP,
        _sw(_SP, 0x10, _FP), _addiu(_SP, _SP, -0x30),        # 0x1030 P: save, alloca
        _addiu(_V0, 0, 0x56),
        *piece_out,                                          # free it in the slot
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),            # TAIL
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(p), _NOP, _jal(tail), _NOP,
    ])
    assert len(words) == (tail + 0x20 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_switch_then_a_live_frame_piece_frees_it() -> tuple[int, ...]:
    """A frame allocated on a switched stack and freed by a plain piece (#1935).

    F switches to S = _PROBE_SP - 0x60 (a load below where $sp was: a release), allocates a
    frame on S and hands it live to P. P is plain: it records its entry $sp, S - 0x20, and
    frees the frame in the slot of `j N`. N, a leaf, returns, v0 = 0x5D, and writes back S.
    The chain ends above P's restore with no $sp load of its own, so only the drain's
    raise-only rule leaves $sp at S. P and N are entries.
    """
    p, n = 0x1030, 0x103C
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x40),    # 0x1010 F
        _sw(_T8, 0x10, _SP), _lw(_SP, 0x10, _SP),            # switch to S
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # a frame on S
        _j(p), _NOP,
        _lw(_RA, 0x1C, _SP), _j(n), _addiu(_SP, _SP, 0x20),  # 0x1030 P
        _addiu(_V0, 0, 0x5D), _jr(_RA), _NOP,                # 0x103C N
        _jal(p), _NOP, _jal(n), _NOP,
    ])
    assert len(words) == (n + 0x1C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _an_owing_head_into_a_switch_to_a_lower_stack(*, way_out: str,
                                                  reach: str = "j") -> tuple[int, ...]:
    """H sibcalls F at its entry $sp, so H owes it; F switches to a lower stack (#1949 limit 2).

    F is _switch_to_a_lower_stack's F: its $sp load leaves its frame downwards, a context
    switch. H reaches F by ``reach``: `j`, or a computed `jr`, which makes F a computed step
    of H's drain (dispatch_tail_step) whose own segment drains F's chain. F leaves by
    ``way_out``: "tail" hands on by `j` to T, an entry of its own, which returns on the stack
    F loaded; "return" returns itself, with the load in the slot; "computed" hands on by `j`
    to T, which hands on by a computed `jr` to U, which returns. H's record comes first in
    the chain, and F's switch voids it: v0 = 0x5A, v1 = _PROBE_SP - 0x60. Keeping H's
    record would raise $sp back to _PROBE_SP.
    """
    head = {"j": [_j(0), _NOP],
            "computed": [_lui(_T9, 0), _ori(_T9, _T9, 0), _jr(_T9), _NOP]}[reach]
    f = 0x1010 + 4 * len(head)
    head = [_j(f) if word == _j(0) else _ori(_T9, _T9, f) if word == _ori(_T9, _T9, 0) else word
            for word in head]
    t_at = f + 0x14
    u_at = t_at + 0x10
    tail = {
        "tail": [_sw(_T8, 0x10, _SP), _j(t_at), _lw(_SP, 0x10, _SP),        # switch in the slot
                 _addiu(_V0, 0, 0x5A), _jr(_RA), _NOP,                      # T
                 _jal(t_at), _NOP],                                         # T is an entry
        "return": [_sw(_T8, 0x10, _SP), _addiu(_V0, 0, 0x5A),
                   _jr(_RA), _lw(_SP, 0x10, _SP)],                          # switch in the slot
        "computed": [_sw(_T8, 0x10, _SP), _j(t_at), _lw(_SP, 0x10, _SP),    # switch in the slot
                     _lui(_T9, 0), _ori(_T9, _T9, u_at), _jr(_T9), _NOP,    # T
                     _addiu(_V0, 0, 0x5A), _jr(_RA), _NOP,                  # U
                     _jal(t_at), _NOP, _jal(u_at), _NOP],                   # both are entries
    }[way_out]
    return _probe_program([
        *head,                                               # 0x1010 H
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x40),    # F
        *tail,
        _jal(f), _NOP,                                       # F is an entry
    ])


def _a_coroutine_switch_from_a_yield() -> tuple[int, ...]:
    """A cooperative yield: H hands its live frame to SWITCH, a swapcontext-style routine.

    H keeps two contexts in its frame: the one it leaves (at 0x10) and the one it resumes
    (at 0x18), whose stack is 0x100 below H's frame and whose return address is H's own, so
    the resumed coroutine returns to H's caller. SWITCH saves $sp and $ra in the first,
    loads $ra and $sp from the second, which leaves its frame downwards, and returns into
    the resumed coroutine. H's sibcall owes H's entry $sp and its record comes first in
    the chain; SWITCH's load voids it: v0 = 0x5C, v1 = _PROBE_SP - 0x120.
    """
    switch = 0x1030
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _addiu(_T8, _SP, -0x100),   # 0x1010 H
        _sw(_T8, 0x18, _SP), _sw(_RA, 0x1C, _SP),            # the context it resumes
        _addiu(_A0, _SP, 0x10), _addiu(_A1, _SP, 0x18),      # 0x1020
        _j(switch), _addiu(_V0, 0, 0x5C),                    # 0x1028
        _sw(_SP, 0, _A0), _sw(_RA, 4, _A0),                  # 0x1030 SWITCH: save
        _lw(_RA, 4, _A1), _lw(_SP, 0, _A1),                  # 0x1038 load: leaves the frame
        _jr(_RA), _NOP,                                      # 0x1040 into the coroutine
        _jal(switch), _NOP,                                  # SWITCH is an entry
    ])
    assert len(words) == (switch + 0x20 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_jump_onto_a_resume_pc_inside_the_callee() -> tuple[int, ...]:
    """G, called by F at 0x101C, jumps through a register to F's resume PC (0x1024) with its
    own frame still allocated, the way a jump table reaches the word after a recursive call.

    That is ordinary control flow, not G's return: the word runs inside G (a0 = 1), adds 1
    and goes to G's epilogue, whose `jr $ra` is the real return to 0x1024; F adds 1 again
    and returns: v0 = 2, v1 = _PROBE_SP. Read as G's return, F would go on at 0x1024 with
    a0 = 1 and leave through G's epilogue on F's frame: v0 = 1, v1 = _PROBE_SP - 0x10.
    """
    resume, inner, g = 0x1024, 0x103C, 0x104C
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_RA, 0x0C, _SP),
        _jal(g), _addu(_A0, 0, 0),                           # 0x101C
        _addiu(_V0, _V0, 1),                                 # 0x1024 F's resume PC
        _i(0x05, _A0, 0, (inner - (resume + 8)) >> 2), _NOP,  # bne a0, zero, inner
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addu(_A0, 0, 0),                                    # 0x103C G's epilogue
        _lw(_RA, 0x0C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x10),
        _addiu(_SP, _SP, -0x10), _sw(_RA, 0x0C, _SP),        # 0x104C G
        _addiu(_A0, 0, 1), _lw(_T9, 0x0C, _SP),
        _jr(_T9), _NOP,                                      # onto F's resume PC
    ])
    assert len(words) == (g + 0x18 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_jump_onto_a_resume_pc_above_the_entry_sp() -> tuple[int, ...]:
    """As _a_jump_onto_a_resume_pc_inside_the_callee, with G's $sp above F's: G frees 0x10 of
    F's frame before its jump, and the word it reaches takes it back before G returns. The
    word runs once inside G and once in F: v0 = 2, v1 = _PROBE_SP."""
    resume, inner, g = 0x1020, 0x1038 + 0x18, 0x1038
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _jal(g), _addu(_A0, 0, 0),                           # 0x1018
        _addiu(_V0, _V0, 1),                                 # 0x1020 F's resume PC
        _i(0x05, _A0, 0, (inner - (resume + 8)) >> 2), _NOP,  # bne a0, zero, inner
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addiu(_A0, 0, 1), _addu(_T9, _RA, 0),               # 0x1038 G
        _addiu(_SP, _SP, 0x10), _jr(_T9), _NOP, _NOP,        # onto F's resume PC
        _addu(_A0, 0, 0), _jr(_RA), _addiu(_SP, _SP, -0x10),  # 0x1050 G's epilogue
    ])
    assert len(words) == (inner + 0xC - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_call_site_reached_again_inside_the_callee(*, lower_return: bool = False) -> tuple[int, ...]:
    """G, called by F at 0x1020, jumps back to that `jal G` with its own frame still
    allocated, and the inner G returns at once by `jr $ra`.

    The inner call has the outer one's resume PC (0x1028), 0x10 lower in the stack. Its return
    runs that word inside the outer G (t8 = 1), which goes to G's epilogue, whose `jr $ra` is
    the outer return: v0 = 2, v1 = _PROBE_SP. With ``lower_return`` the outer G keeps its frame
    allocated as it returns, so only the count of outstanding inner calls tells its `jr $ra`
    from theirs; F finds its own frame through $fp.
    """
    site, resume, inner, g, leaf = 0x1020, 0x1028, 0x1044, 0x1054, 0x1078
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _addu(_FP, _SP, 0), _addu(_T8, 0, 0),
        _jal(g), _NOP,                                       # 0x1020
        _addiu(_V0, _V0, 1),                                 # 0x1028 the resume PC
        _i(0x05, _T8, 0, (inner - (resume + 8)) >> 2), _NOP,  # bne t8, zero, inner
        _addu(_SP, _FP, 0), _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addu(_T8, 0, 0), _lw(_RA, 0x0C, _SP),               # 0x1044 G's epilogue
        _jr(_RA), _NOP if lower_return else _addiu(_SP, _SP, 0x10),
        _i(0x05, _T8, 0, (leaf - (g + 4)) >> 2), _NOP,       # 0x1054 G: bne t8, zero, leaf
        _addiu(_SP, _SP, -0x10), _sw(_RA, 0x0C, _SP),
        _addiu(_T8, 0, 1), _lui(_T9, 0), _ori(_T9, _T9, site),
        _jr(_T9), _NOP,                                      # back onto F's call
        _jr(_RA), _NOP,                                      # 0x1078 leaf
    ])
    assert len(words) == (leaf + 8 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _a_body_that_writes_sp_and_hands_on(*writes: int, lead: tuple[int, ...] = ()) -> tuple[int, ...]:
    """F runs ``writes``, allocates 0x20 and hands its live frame to G by `j G`; G returns
    without freeing it: v0 = 0x5B, and v1 is the $sp the chain gives F's caller.

    With no $sp write that leaves F's frame F owes its entry $sp, so v1 = _PROBE_SP. A write
    that leaves it voids the restores its bound covers, and v1 is the guest's own $sp.
    ``lead`` is code in front that hands on to F at 0x1010 + its size.
    """
    f = 0x1010 + 4 * len(lead)
    g = f + 4 * (len(writes) + 4)
    return _probe_program([
        *lead, *writes, _addiu(_SP, _SP, -0x20), _j(g), _NOP, _NOP,
        _addiu(_V0, 0, 0x5B), _jr(_RA), _NOP,                # G
        _jal(g), _NOP, _jal(f), _NOP,                        # both are entries
    ])


def _an_interpreted_body_hands_on_to_a_break() -> tuple[tuple[int, ...], int]:
    """F calls H, which allocates 0x10 and hands its live frame to N by `j N`. N's `break`
    enters the exception vector, which resumes after it by `eret`: with H interpreted, N's
    rest runs as H's continuation and frees the frame. It returns by `jr $t8`, which is H's
    return only at H's entry $sp: v0 = 0x55, v1 = _PROBE_SP. Returns the words and the vector's
    address."""
    h, n = 0x102C, 0x1038
    vector = [_mfc0(_K0, _CP0_EPC), _addiu(_K0, _K0, 4), _mtc0(_K0, _CP0_EPC), _ERET]
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP), _jal(h), _NOP,       # 0x1010 F
        _lw(_RA, 0x1C, _SP), _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addiu(_SP, _SP, -0x10), _j(n), _NOP,                              # 0x102C H
        _BREAK, _addiu(_V0, 0, 0x55), _addu(_T8, _RA, 0),                  # 0x1038 N
        _jr(_T8), _addiu(_SP, _SP, 0x10),
        _jal(n), _NOP, *vector,
    ])
    return words, _PROBE_BASE + 4 * (len(words) - len(vector))


#: The coroutine scheduler's labels: _a_scheduler_resuming_a_coroutine.
_CORO_SCHED, _CORO_LOOP, _CORO_SWAP, _CORO_BODY = 0x1010, 0x103C, 0x1060, 0x1098
#: Its two globals, in RAM below the probe's stack: the saved other $sp, and the
#: coroutine's first context (its resume address and its stack).
_CORO_OTHER_SP, _CORO_CONTEXT = _PROBE_SP - 0x800, _PROBE_SP - 0x400


_SAVE, _LOAD, _SWAP = 0x1400, 0x1500, 0x1600
_RESUME, _BODY, _YIELD, _DEEP = 0x1100, 0x1200, 0x1300, 0x1340


def _stack_coroutines(kind: str, *, above: bool = False, pc_read: int = 0) -> tuple[int, ...]:
    """Synthetic guest based on the project's #4937 Save/Load/Swap trace, not a PSP measurement.

    Each context holds parent and own register sets, then stack top, count and finishes.
    s0 points to it. A and B share every instruction. k0 collects register differences.
    """
    s1, s2, s3 = 17, 18, 19
    a, b = 0x09EF0000, 0x09EF0200
    stacks = (_PROBE_SP + 0x8000 if above else _PROBE_SP - 0x8000,
              _PROBE_SP - (0x4000 if kind == "nested" else 0xC000))
    enter = [_addiu(_SP, _SP, -16), _sw(_RA, 0, _SP)]
    leave = [_lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16)]
    words = [*enter, _addu(s1, _A0, 0), _lui(_S0, a >> 16)]

    def here() -> int:
        return 0x1010 + 4 * len(words)

    def at(pc: int) -> None:
        assert here() <= pc
        words.extend([_NOP] * ((pc - here()) // 4))

    for offset, top in zip((0, b - a), stacks, strict=True):
        words.extend([_lui(_T8, top >> 16), _ori(_T8, _T8, top), _sw(_T8, offset + 256, _S0)])
    if kind == "alternating":
        words.extend([_ori(_T8, 0, 7), _sw(_T8, b - a + 260, _S0)])  # distinct counters and lo
    loop = here()
    words.extend([_jal(_RESUME), _addu(_A0, _S0, 0)])
    if kind == "reuse":
        words.append(_sw(0, 128, _S0))  # start a fresh body on the suspended stack
    if kind == "stray":
        words.extend([_ori(_T8, 0, 0x1800), _sw(_T8, 132, _S0)])
    if kind == "alternating":
        words.extend([_jal(_RESUME), _addiu(_A0, _S0, b - a)])
    words.append(_addiu(s1, s1, -1))
    words.extend([_i(5, s1, 0, (loop - here() - 4) // 4), _NOP,
                  _lw(_V0, 260, _S0), _lw(8, b - a + 260, _S0), _lw(9, 264, _S0), *leave])

    at(_RESUME)
    words.extend([*enter, _sw(_S0, 4, _SP), _jal(_SAVE), _addu(_S0, _A0, 0),
                  _i(5, _V0, 0, 13), _NOP,                     # second return
                  _lw(_T8, 128, _S0), _i(4, _T8, 0, 3), _NOP,
                  _jal(_LOAD), _addiu(_A0, _S0, 128),          # resume
                  _lw(_T8, 256, _S0), _ori(_T9, 0, _BODY),
                  _addu(_SP, _T8, 0), _jalr(_T9), _NOP,        # first entry
                  _jal(_LOAD), _addu(_A0, _S0, 0),             # body finished
                  _lw(_S0, 4, _SP), *leave, _jal(_BODY), _NOP, _jal(0x1380), _NOP])

    at(_BODY)
    words.extend([*enter, _lw(s2, 260, _S0), _addu(s3, _S0, 0),
                  0x44800000 | (_S0 << 16) | (20 << 11),       # mtc1 s0, f20
                  (_S0 << 21) | 0x11, (s2 << 21) | 0x13])     # mthi, mtlo
    again = here()
    if kind == "reuse":
        words.extend([_i(4, s2, 0, 4), _NOP, *leave])  # the replacement ends at once
    if kind.startswith("nested"):
        words.extend([_i(12, _S0, _T8, b - a), _i(5, _T8, 0, 5), _NOP,
                      _jal(_RESUME), _addiu(_A0, _S0, b - a),
                      _jal(_RESUME), _addiu(_A0, _S0, b - a)])
    words.extend([_addiu(s2, s2, 1), _sw(s2, 260, _S0), (s2 << 21) | 0x13,
                  _jal(_DEEP if kind == "deep" else _YIELD), _NOP,
                  0x44000000 | (10 << 16) | (20 << 11),       # mfc1 t2, f20
                  (11 << 11) | 0x10, (12 << 11) | 0x12,       # mfhi, mflo
                  _lw(13, 256, _S0), _addiu(13, 13, -16), _addiu(14, 0, 1)])
    for actual, expected in ((s3, _S0), (10, _S0), (11, _S0), (12, s2), (13, _SP), (14, _V0)):
        words.extend([_subu(_T8, actual, expected), (_K0 << 21) | (_T8 << 16) | (_K0 << 11) | 0x25])
    if kind == "finish":
        words.extend([_sw(0, 128, _S0), _lw(_T8, 264, _S0), _addiu(_T8, _T8, 1),
                      _sw(_T8, 264, _S0), *leave])
    else:
        words.extend([_j(again), _NOP])
    at(_YIELD)
    words.extend([*enter, _addiu(_A0, _S0, 128), _jal(_SWAP), _addu(_A1, _S0, 0), *leave])
    for pc, callee in ((_DEEP, _DEEP + 32), (_DEEP + 32, _YIELD)):
        at(pc)
        words.extend([*enter, _jal(callee), _NOP, *leave])
    at(0x1380)  # callback attempts to resume the interrupted thread's coroutine
    words.extend([*enter, _jal(_LOAD), _addiu(_A0, _S0, 128), *leave])

    regs = [_SP, _RA, 28, _FP, *range(16, 24)]
    save = [_sw(r, 4 * i, _A0) for i, r in enumerate(regs)]
    load = [_lw(r, 4 * i, _A0) for i, r in enumerate(regs)]
    for f in range(20, 32):
        save.append(_i(0x39, _A0, f, 48 + 4 * (f - 20)))
        load.append(_i(0x31, _A0, f, 48 + 4 * (f - 20)))
    for off, op in ((96, 0x10), (100, 0x12)):
        save.extend([(_T8 << 11) | op, _sw(_T8, off, _A0)])
        load.extend([_lw(_T8, off, _A0), (_T8 << 21) | (op + 1)])
    at(_SAVE)
    words.extend([*save, _jr(_RA), _addiu(_V0, 0, 0)])
    at(_LOAD)
    if pc_read:
        words.append(pc_read)  # lw sp,0(a0) runs in the slot
    words.extend([*load, _jr(_RA), _addiu(_V0, 0, 1)])
    at(_SWAP)
    words.extend([*save, _addu(_A0, _A1, 0), *load, _jr(_RA), _addiu(_V0, 0, 2)])
    if pc_read:
        at(0x1800)
        words.extend([_ori(_K0, 0, 0x55), _j(_YIELD + 20), _NOP])
    return _probe_program(words)


def _a_scheduler_resuming_a_coroutine() -> tuple[int, ...]:
    """SCHED resumes the coroutine CO n times (a0) through SWAP, a swapcontext-style switch.

    SWAP saves $ra and $s0 in a small frame, reads the other context's $sp from a global
    into a1 and moves it into $sp (a $sp load in two steps), stores the $sp it left in the
    global, then loads $ra and the resume address from the new stack and ends in `jr a1`
    with its frame freed in the slot. The first switch enters CO at its start; each of CO's
    yields (a linked call of SWAP) switches back, and the computed `jr a1` lands on SCHED's
    resume PC after its `jal SWAP`: that transfer is SCHED's call returning, not a jump
    nested in CO's run. Each of SCHED's resumes of CO returns at CO's resume PC in turn.
    CO counts in v0; SCHED returns on its own stack: v0 = n, v1 = _PROBE_SP.
    """
    loop, swap, co = _CORO_LOOP, _CORO_SWAP, _CORO_BODY   # SCHED is the probe's callee, 0x1010
    other, context = _CORO_OTHER_SP, _CORO_CONTEXT
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 SCHED
        _sw(_S0, 0x18, _SP), _addu(_S0, _A0, 0),             # n resumes
        _lui(_T9, context >> 16), _ori(_T9, _T9, context & 0xFFFF),
        _ori(_T8, 0, co), _sw(_T8, 0, _T9),                  # CO's context resumes at CO
        _lui(_A0, other >> 16), _ori(_A0, _A0, other & 0xFFFF),
        _sw(_T9, 0, _A0),                                    # the other $sp: CO's context
        _jal(swap), _NOP,                                    # 0x103C loop: resume CO
        _addiu(_S0, _S0, -1),
        _i(0x05, _S0, 0, (loop - (loop + 0x10)) >> 2), _NOP,  # bne s0, zero, loop
        _lw(_RA, 0x1C, _SP), _lw(_S0, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _addiu(_SP, _SP, -0x10), _sw(_RA, 0, _SP),           # 0x1060 SWAP
        _sw(_S0, 4, _SP), _addu(_T8, _SP, 0),
        _lui(_T9, other >> 16), _ori(_T9, _T9, other & 0xFFFF),
        _lw(_A1, 0, _T9),                                    # the other $sp
        _addu(_SP, _A1, 0),                                  # move sp, a1: switch stacks
        _sw(_T8, 0, _T9),                                    # the $sp it left
        _lw(_A1, 0, _SP), _lw(_RA, 0, _SP), _lw(_S0, 4, _SP),
        _jr(_A1), _addiu(_SP, _SP, 0x10),                    # resume the other context
        _addiu(_SP, _SP, -0x20),                             # 0x1098 CO
        _addiu(_V0, _V0, 1),                                 # count a resume
        _jal(swap), _NOP,                                    # yield to SCHED
        _j(co + 4), _NOP,
        _jal(co), _NOP,                                      # CO is an entry
    ])
    assert len(words) == (co + 0x20 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _alloca_tail_end(*, saved_through_a_copy: bool = False, then: int | None = None) -> tuple[int, ...]:
    """A function that frees an alloca in the delay slot of a `j` to its own epilogue.

    TAIL is an entry of its own and does not load $sp. It sets $sp from $fp, entered at a
    $sp that is not its caller's, so only F's record can give F's caller its $sp back. ``then``
    is a word F runs once it has saved its $sp.
    """
    save = ([_addu(_T8, _SP, 0), _sw(_T8, 0x10, _FP)] if saved_through_a_copy
            else [_sw(_SP, 0x10, _FP)])
    if then is not None:
        save.append(then)
    tail = 0x1030 + 4 * len(save)
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),             # 0x1018
        *save,                                               # 0x1020 save $sp
        _addiu(_SP, _SP, -0x30),                             # alloca
        _addiu(_V0, 0, 0x57),
        _j(tail), _lw(_SP, 0x10, _FP),                       # free it in the slot
        _addu(_SP, _FP, 0),                                  # TAIL
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(tail), _NOP,                                    # TAIL is an entry
    ])
    assert len(words) == (tail + 0x1C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _scoped_arrays_function(*, sibcall_on_error: bool = False) -> tuple[int, ...]:
    """The shape a compiler gives a function with variable-length arrays in an inner scope.

    F keeps its frame through $fp, calls a helper and leaves early through its shared
    epilogue if a0 is zero. Otherwise it saves $sp for the scope, carves three arrays below
    it, the last by a run-time size, keeps their addresses in frame slots, fills them in a
    loop, calls again and frees them all with one load in the delay slot of the `j` to the
    epilogue. The epilogue is an entry of its own, entered at a $sp that is not F's caller's.
    A VFPU word stands where such code keeps its prefix setup: it writes no GPR. With
    ``sibcall_on_error``, F leaves on a negative a0 by releasing its frame and tail-calling
    the helper, as an optimizing compiler emits a call in return position.
    """
    shift = 8 if sibcall_on_error else 0
    tail, helper, loop = 0x1090 + shift, 0x10A8 + shift, 0x1060 + shift
    err = helper + 8
    on_error = [_regimm(0x00, _A0, 0x1030, err), _NOP] if sibcall_on_error else []
    error_path = [
        _lw(_RA, 0x54, _SP), _lw(_FP, 0x50, _SP),            # ERR
        _lw(16, 0x30, _SP), _j(helper), _addiu(_SP, _SP, 0x80),
    ] if sibcall_on_error else []
    s0, t1 = 16, 9
    subu_sp_t0 = (_SP << 21) | (_T0 << 16) | (_SP << 11) | 0x23
    vpfxs_identity = 0xDC00E4E4
    words = _probe_program([
        _addiu(_SP, _SP, -0x80), _sw(_FP, 0x50, _SP),        # 0x1010 F
        _addu(_FP, _SP, 0), _sw(_RA, 0x54, _SP),             # 0x1018
        _sw(s0, 0x30, _SP),                                  # 0x1020
        _jal(helper), _sw(_A0, 0x10, _FP),                   # 0x1024
        _lw(_A0, 0x10, _FP),                                 # 0x102C
        *on_error,                                           # bltz a0, ERR
        _i(0x04, _A0, 0, (tail - 0x1034 - shift) >> 2),      # beq a0, zero, TAIL
        _addiu(_V0, 0, 0x59),                                # 0x1034
        _sw(_SP, 0x0C, _FP), _addiu(_SP, _SP, -0x20),        # 0x1038 the scope
        _sw(_SP, 0x14, _FP), _addiu(_SP, _SP, -0x20),        # 0x1040
        _sw(_SP, 0x18, _FP), _addiu(_T0, 0, 0x20),           # 0x1048
        subu_sp_t0, vpfxs_identity,                          # 0x1050
        _addu(s0, _SP, 0), _addu(t1, 0, 0),                  # 0x1058
        _lw(_A1, 0x14, _FP), _sw(0, 0, _A1),                 # 0x1060 loop
        _lw(_A1, 0x18, _FP), _sw(0, 0, _A1),                 # 0x1068
        _sw(s0, 0, _FP), _addiu(t1, t1, 1),                  # 0x1070 a slot beside the save
        _i(0x05, t1, _A0, (loop - 0x107C - shift) >> 2), _NOP,  # bne t1, a0, loop
        _jal(helper), _addiu(_V0, 0, 0x58),                  # 0x1080
        _j(tail), _lw(_SP, 0x0C, _FP),                       # 0x1088 free them all
        _addu(_SP, _FP, 0), _lw(_RA, 0x54, _SP),             # 0x1090 TAIL
        _lw(_FP, 0x50, _SP), _lw(s0, 0x30, _SP),             # 0x1098
        _jr(_RA), _addiu(_SP, _SP, 0x80),                    # 0x10A0
        _jr(_RA), _NOP,                                      # helper
        *error_path,
        _jal(tail), _NOP,                                    # TAIL is an entry
    ])
    assert len(words) == (err + 4 * len(error_path) + 8 - _PROBE_BASE) // 4, (
        "the fixture's labels moved")
    return words


def _piece_on_a_frame_it_did_not_bind(*, head: str) -> tuple[int, ...]:
    """P frees an alloca and releases a frame that F allocated and bound $fp to.

    P is an entry of its own, entered at F's lowered $sp, and it never binds $fp. ``head``
    is how F reaches it: "direct" by `j`, "computed" by `jr`, "foreign" by `jr` in a body
    with a `lw sp, 0(a1)` on another path, so that F records no restore of its own.
    """
    p = {"direct": 0x1028, "computed": 0x1030, "foreign": 0x1044}[head]
    to_p = [_lui(_T9, 0), _ori(_T9, _T9, p), _jr(_T9), _NOP]
    reach = {
        "direct": [_j(p), _NOP],
        "computed": to_p,
        "foreign": [_i(0x05, _A0, 0, (0x1038 - 0x1024) >> 2), _NOP, *to_p,
                    _lw(_SP, 0, _A1), _jr(_RA), _NOP],
    }[head]
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _sw(_FP, 0x18, _SP), _addu(_FP, _SP, 0),             # 0x1018
        *reach,
        _sw(_SP, 0x10, _FP), _addiu(_SP, _SP, -0x30),        # P
        _addiu(_V0, 0, 0x56), _lw(_SP, 0x10, _FP),
        _lw(_RA, 0x1C, _SP), _lw(_FP, 0x18, _SP),
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _jal(p), _NOP,                                       # P is an entry
    ])
    assert len(words) == (p + 0x28 - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _balanced_with_a_load_on_one_path(*, computed: bool) -> tuple[int, ...]:
    """A balanced function that reaches a foreign $sp load only on its error path.

    CASE runs in F's frame and returns for it, and only F's record gives F's caller its $sp
    back. The load on the other path changes nothing about this one.
    """
    case, loader = 0x103C, 0x104C
    to_case = ([_lui(_T9, 0), _ori(_T9, _T9, case), _jr(_T9), _NOP] if computed
               else [_j(case), _NOP, _NOP, _NOP])
    words = _probe_program([
        _addiu(_SP, _SP, -0x20), _sw(_RA, 0x1C, _SP),        # 0x1010 F
        _i(0x05, _A0, 0, (0x1030 - 0x101C) >> 2), _NOP,      # 0x1018 bne a0, zero, FAIL
        *to_case,                                            # 0x1020
        _addiu(_SP, _SP, 0x20), _j(loader), _NOP,            # 0x1030 FAIL
        _addiu(_V0, 0, 0x56), _lw(_RA, 0x1C, _SP),           # 0x103C CASE
        _jr(_RA), _addiu(_SP, _SP, 0x20),
        _sw(_SP, -4, _SP), _lw(_SP, -4, _SP),                # 0x104C LOADER
        _jr(_RA), _addiu(_V0, 0, 0x57),
        _jal(case), _NOP, _jal(loader), _NOP,                # 0x105C both are entries
    ])
    assert len(words) == (0x106C - _PROBE_BASE) // 4, "the fixture's labels moved"
    return words


def _read_the_pc() -> tuple[int, ...]:
    """`bal .+8` in a frameless body: it only reads the PC (a0 = 0x101c), v0 = 110."""
    return _probe_program([
        _addu(_T0, _RA, 0),                                # 0x1010 keep the return address
        _regimm(_BAL, 0, 0x1014, 0x101C),                  # 0x1014 bal .+8
        _addiu(_V0, _V0, 100),                             # 0x1018 slot
        _addu(_A0, _RA, 0),                                # 0x101c a0 = the PC
        _addu(_RA, _T0, 0), _jr(_RA), _addiu(_V0, _V0, 10),
    ])


def _jal_read_the_pc(independent_entry: bool = False) -> tuple[int, ...]:
    """The delay slot sees the new link, then the body continues once."""
    body_start = 0x1018 if independent_entry else 0x1010
    link = body_start + 12
    body = [
        _addu(_T0, _RA, 0),
        _jal(link), _addu(_A0, _RA, 0),
        _addiu(_V0, _V0, 100),
        _addu(_RA, _T0, 0), _jr(_RA), _addiu(_V0, _V0, 10),
    ]
    if not independent_entry:
        return _probe_program(body)
    # The unused nonzero-a0 route calls the link address independently.
    # Save the host return address and pass the real call's link in t0.
    entry = [
        _i(0x05, _A0, 0, (0x1034 - 0x1004) >> 2), _NOP,
        _jal(body_start), _NOP,
        _jr(_RA), _addu(_V1, _SP, 0),
    ]
    another_call = [
        _addiu(_SP, _SP, -8), _sw(_RA, 0, _SP),
        _jal(link), _addu(_T0, _RA, 0),
        _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 8),
    ]
    return tuple(entry + body + another_call)


_DEPTH_PROBE_HARNESS = r"""
#define sr_yield isolation_sr_yield
#define main embedded_dispatch_isolation_main
#include "dispatch_isolation_selftest.c"
#undef main
#undef sr_yield
#include <stdio.h>
extern void sr_register_all(void);
/* The fixture's words, from the build's probe_image.c (_PROBE_IMAGE). */
extern const uint32_t probe_image[];
extern const size_t probe_image_words;

/* How many guest instructions the interpreter floor ran, printed at exit on its own line
 * (a named stop exits without a DEPTH_PROBE line): a call into a body codegen translated
 * runs none. */
static void probe_report_interp(void) {
    printf("INTERP_PROBE interp=%llu\n", (unsigned long long)sr_exec_interp_instructions);
}

/* Every generated body begins with SR_YIELD; with a timeslice of one it calls
 * sr_yield at each guest function entry, which samples the fiber's remaining
 * host stack. The probe is the production stack-bounds query. */
static size_t g_probe_min = (size_t)-1;
static unsigned long g_probe_samples;
static int g_probe_past_window;
static uint32_t g_stack_callback;
static int g_handler;
static int g_stack_lane, g_describe;
void sr_yield(CpuState *s) {
    size_t remaining;
    (void)s;
#ifdef SR_TAIL_DRAIN
    /* Production sr_yield refuses a live tail transfer (#855); so does the probe. */
    sr_tail_assert_empty("tail-transfer-live-at-yield");
#endif
    if (g_describe && s->r[29] != PROBE_SP) {
        SrAotReturnBoundaryStack parked = {0};
        SrResumeFrame frames[4];
        sr_aot_return_boundary_stack_swap(&parked);
        char detail[160];
        const SrResumeStatus status = sr_resume_describe(&parked, s, frames, 4, NULL, detail, sizeof detail);
        sr_aot_return_boundary_stack_swap(&parked);
        printf("PARKED %x %s %s\n", s->pc, sr_resume_status_name(status), detail);
    }
    if (g_handler && s->pc == (s->r[4] ? 0x1060u : 0x1010u)) {
        CpuState interrupted = *s;
        SrAotReturnBoundaryStack parked = {0};
        const int busy = sr_aot_return_boundary_returns_into(NULL, 0x1030u, 0x1034u);
        sr_aot_return_boundary_stack_swap(&parked);
        printf("PROBE_REGS links=%zu busy=%d parked=%d other=%d\n", parked.inline_calls.count, busy,
               sr_aot_return_boundary_returns_into(&parked, 0x1030u, 0x1034u),
               sr_aot_return_boundary_returns_into(NULL, 0x1030u, 0x1034u));
        sr_aot_return_boundary_stack_swap(&parked);
        SrAotReturnBoundaryScope scope, inner;
        const int kind = g_handler;
        g_handler = 0;
        if (kind == 2) s->r[29] = 0x08300000u;       /* sched.c, SR_VBLANK_STACK_TOP */
        if (kind > 2) s->r[29] = PROBE_SP + 0x10000u;   /* a stack above the thread's */
        sr_aot_return_boundary_scope_begin(&scope, interrupted.r[29], s->r[29]);
        if (kind > 2) {   /* 0x100 further down there a callback or an interrupt comes */
            const uint32_t outer = s->r[29] - 0x100u;
            s->r[29] = kind == 3 ? outer : 0x08300000u;
            sr_aot_return_boundary_scope_begin(&inner, outer, s->r[29]);
            if (kind == 5) {   /* the inner one has ended, the outer one goes on */
                if (sr_aot_return_boundary_scope_end(s, &inner, "inner handler")) exit(27);
                s->r[29] = outer;
            }
        }
        s->r[31] = SR_HOST_RETURN_PC;
        dispatch_from_host(s, 0x1080u);
        if (kind > 2 && kind != 5 && sr_aot_return_boundary_scope_end(s, &inner, "probe inner handler")) exit(26);
        if (sr_aot_return_boundary_scope_end(s, &scope, "probe handler")) exit(26);
        printf("PROBE_REGS handler=%u\n", s->r[2]);
        *s = interrupted;
    }
    if (g_stack_callback && s->r[29] == PROBE_SP - 16u && MEM_R32(0x09ef0104u) == 1u) {
        const uint32_t entry = g_stack_callback;
        g_stack_callback = 0;
        SrAotReturnBoundaryStack parked = {0};
        sr_aot_return_boundary_stack_swap(&parked);
        const SrResumeStatus status = sr_resume_describe(&parked, s, NULL, 0, NULL, NULL, 0);
        printf("PARKED %s\n", sr_resume_status_name(status));
        sr_aot_return_boundary_stack_swap(&parked);
        CpuState interrupted = *s;
        SrAotReturnBoundaryScope scope;
        if (g_stack_lane) sr_guest_lane_hold.held = 1;
        else sr_aot_return_boundary_scope_begin(&scope, 0u, 0u);
        s->r[31] = SR_HOST_RETURN_PC;
        s->r[4] = PROBE_SP - 512u;
        dispatch_from_host(s, entry);
        if (g_stack_lane) sr_guest_lane_hold.held = 0;
        else if (sr_aot_return_boundary_scope_end(s, &scope, "stack callback")) exit(26);
        printf("CALLBACK returned\n");
        *s = interrupted;
    }
    if (sr_coro_stack_remaining(&remaining)) {
        if (remaining < g_probe_min) g_probe_min = remaining;
        g_probe_samples++;
        /* The entry check stops a body while the whole margin remains; half of it left means a
         * frame passed the window low. Said once, flushed before the overrun can fault. */
        if (remaining < SR_DISPATCH_STACK_SAFETY_MARGIN / 2 && !g_probe_past_window) {
            g_probe_past_window = 1;
            fprintf(stderr, "DEPTH_PAST_WINDOW remaining=%zu samples=%lu\n", remaining,
                    g_probe_samples);
            fflush(stderr);
        }
    }
    atomic_store_explicit(&sr_timeslice, 1, memory_order_relaxed);
}

static SrCoro *g_probe_main;
static CpuState g_probe_state;
static size_t g_probe_top;
static int g_probe_ran;
static uint32_t g_probe_host_entry;
static int g_probe_in_callback;

/* "neighbour": the second stack runs once, to its first switch, and records its top, so the
 * probe can report whether that stack lies directly below its own (0: not measured). */
static uintptr_t g_neighbour_top;
static void neighbour_body(void *arg) {
    (void)arg;
    if (!sr_coro_stack_top(&g_neighbour_top)) g_neighbour_top = 0;
    for (;;) sr_coro_switch(g_probe_main);
}

static void probe_body(void *arg) {
    (void)arg;
    RecompFn fn = sr_lookup(PROBE_BASE);
    if (g_probe_host_entry) {
        /* "host-entry ADDR": enter ADDR as thread start does, whichever tier runs it. */
        if (sr_coro_stack_remaining(&g_probe_top)) {
            SrAotReturnBoundaryScope scope;
            if (g_probe_in_callback) {
                /* "callback ADDR": as the kernel runs a callback over an interrupted thread.
                 * The thread is inside a call its code at PROBE_BASE made, in a frame of 0x40. */
                if (sr_aot_return_boundary_begin(&g_probe_state, PROBE_BASE + 8u, PROBE_BASE, 1u))
                    exit(25);
                g_probe_state.r[29] -= 0x40u;
                sr_aot_return_boundary_scope_begin(&scope, 0u, 0u);
            }
            dispatch_from_host(&g_probe_state, g_probe_host_entry);
            if (g_probe_in_callback &&
                sr_aot_return_boundary_scope_end(&g_probe_state, &scope, "probe callback"))
                exit(26);
            g_probe_ran = 1;
        }
    } else if (sr_coro_stack_remaining(&g_probe_top) && fn) {
        if (g_neighbour_top) {
            /* Where this stack's usable range ends, before anything can overrun it. */
            fprintf(stderr, "NEIGHBOUR_LAYOUT probe_low=0x%llx neighbour_top=0x%llx\n",
                    (unsigned long long)((uintptr_t)&fn - g_probe_top),
                    (unsigned long long)g_neighbour_top);
            fflush(stderr);
        }
#ifdef SR_TAIL_DRAIN
        sr_call_body(fn, &g_probe_state);   /* complete the entry's TAIL chain (#855) */
#else
        fn(&g_probe_state);                 /* runtimes before the TAIL protocol */
#endif
        g_probe_ran = 1;
    }
    sr_coro_switch(g_probe_main);
    for (;;) sr_coro_switch(g_probe_main);
}

/* "pair-low-first" / "pair-high-first": two guest-size fibers. The first to run makes a
 * shallow recursion, which leaves the host-stack window measured on its own stack (#855);
 * the other then runs n levels. Low first, the second fiber lies above the first, so a window
 * that bounded only the low end would pass its frames there. Where the host puts the two stacks
 * can differ from one process to the next, so each fiber first records its stack's top and the
 * run goes by those addresses, never by creation order (#4191). */
static unsigned long g_pair_n[2];
static int g_pair_ran[2];
static uintptr_t g_pair_top[2];
static void pair_body(void *arg) {
    const int i = arg ? 1 : 0;   /* A is created with a NULL argument, B with a non-NULL one */
    RecompFn fn = sr_lookup(PROBE_BASE);
    if (!sr_coro_stack_top(&g_pair_top[i])) g_pair_top[i] = 0;
    sr_coro_switch(g_probe_main);
    memset(&g_probe_state, 0, sizeof g_probe_state);
    g_probe_state.r[29] = PROBE_SP;
    g_probe_state.r[31] = SR_HOST_RETURN_PC;   /* a host entry's return address (#1375) */
    g_probe_state.r[4] = (uint32_t)g_pair_n[i];
    if (fn) {
#ifdef SR_TAIL_DRAIN
        sr_call_body(fn, &g_probe_state);
#else
        fn(&g_probe_state);
#endif
        g_pair_ran[i] = 1;
    }
    sr_coro_switch(g_probe_main);
    for (;;) sr_coro_switch(g_probe_main);
}

int main(int argc, char **argv) {
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
    unsigned long n = argc > 1 ? strtoul(argv[1], NULL, 0) : 0ul;
    atexit(probe_report_interp);
    sr_mem_init();
    /* The loader's job: the interpreter tier executes guest memory, so the image
     * must be there, exactly as the translated bodies were generated from it. The
     * fixture's words come from probe_image.c, so this harness is the same for every
     * fixture and is compiled once per run and flag set (#3932). */
    for (size_t i = 0; i < probe_image_words; i++)
        MEM_W32(PROBE_BASE + 4u * (uint32_t)i, probe_image[i]);
    sr_register_all();
#ifdef PROBE_VECTOR
    sr_cpu_lle_set_vectors(PROBE_VECTOR, PROBE_VECTOR, PROBE_VECTOR);
#endif
    memset(&g_probe_state, 0, sizeof g_probe_state);
    g_probe_state.r[29] = PROBE_SP;
    g_probe_state.r[31] = SR_HOST_RETURN_PC;   /* a host entry's return address (#1375) */
    g_probe_state.r[4] = (uint32_t)n;
    const int neighbour = argc > 2 && strcmp(argv[2], "neighbour") == 0;
    const int high_first = argc > 2 && strcmp(argv[2], "pair-high-first") == 0;
    const int pair = high_first || (argc > 2 && strcmp(argv[2], "pair-low-first") == 0);
    /* "no-bounds": the scheduler is on but no stack-bounds query is installed. */
    const int no_bounds = argc > 2 && strcmp(argv[2], "no-bounds") == 0;
    g_probe_in_callback = argc > 3 && strcmp(argv[2], "callback") == 0;
    if (argc > 3 && strcmp(argv[2], "handler") == 0) {
        g_handler = atoi(argv[3]);
        g_probe_state.r[5] = PROBE_SP - 32u;
    }
    g_describe = argc > 3 && strcmp(argv[2], "describe") == 0;
    g_stack_lane = argc > 3 && strcmp(argv[2], "stack-lane") == 0;
    if (g_stack_lane || (argc > 3 && strcmp(argv[2], "stack-callback") == 0))
        g_stack_callback = (uint32_t)strtoul(argv[3], NULL, 0);
    g_probe_host_entry = argc > 3 && (g_probe_in_callback || g_describe || strcmp(argv[2], "host-entry") == 0)
        ? (uint32_t)strtoul(argv[3], NULL, 0) : 0u;
    if (g_handler) {
        SrAotReturnBoundaryStack thread = { .guest_top = PROBE_SP };
        sr_aot_return_boundary_stack_swap(&thread);
        g_probe_host_entry = PROBE_BASE + 8u;
    }
#ifdef PROBE_RUNTIME_MODULE
    const SrModuleCode *module = sr_module_code_at(0);
    SrModuleBindDetail detail;
    if (!g_probe_host_entry || !module ||
        sr_module_code_bind(module, g_probe_host_entry - PROBE_MODULE_OFFSET, &detail)
            != SR_MODULE_BIND_OK ||
        !sr_lookup(g_probe_host_entry)) {
        fprintf(stderr, "runtime module probe did not bind its generated body\n");
        return 31;
    }
    static const uint32_t module_words[] = { PROBE_MODULE_WORDS };
    for (size_t i = 0; i < sizeof module_words / sizeof module_words[0]; i++)
        MEM_W32(g_probe_host_entry + (uint32_t)(4u * i), module_words[i]);
    if (g_probe_host_entry + 12u != PROBE_MODULE_TARGET) {
        /* A distinct, interpreter-owned leaf when the runtime link does not match. */
        if (!sr_exec_span_register(PROBE_MODULE_TARGET, PROBE_MODULE_TARGET + 8u)) return 32;
        MEM_W32(PROBE_MODULE_TARGET, 0x03e00008u);  /* jr ra */
        MEM_W32(PROBE_MODULE_TARGET + 4u, 0x24420001u);  /* addiu v0, v0, 1 */
    }
#endif
#ifdef SR_TAIL_DRAIN
    if (argc > 2 && !neighbour && !pair && !no_bounds && !g_probe_host_entry && !g_stack_callback) {
        CpuState other;
        memset(&other, 0, sizeof other);
        if (strcmp(argv[2], "recorded-twice") == 0) {
            sr_tail_record(&g_probe_state, 0x00001010u, NULL, 0u, 0u);
            sr_tail_record(&g_probe_state, 0x00001010u, NULL, 0u, 0u);
        } else if (strcmp(argv[2], "live-at-dispatch") == 0) {
            sr_tail_record(&g_probe_state, 0x00001010u, NULL, 0u, 0u);
            dispatch(&g_probe_state, 0x00001010u);
        } else if (strcmp(argv[2], "foreign-state") == 0) {
            sr_tail_record(&other, 0x00001010u, NULL, 0u, 0u);
            sr_tail_drain(&g_probe_state);
        }
        return 30;   /* reaching here means the fault did not stop the run */
    }
#endif
    g_probe_main = sr_coro_main();
    if (!g_probe_main) return 20;
    if (!no_bounds) {
        sr_dispatch_host_stack_remaining = sr_coro_stack_remaining;
#ifdef SR_HOST_STACK_CHECK
        sr_dispatch_host_stack_top = sr_coro_stack_top;   /* as sched_init installs it (#855) */
#endif
    }
    sr_sched_on = 1;
    atomic_store_explicit(&sr_timeslice, 1, memory_order_relaxed);
    if (pair) {
        /* "swapped": B is created first, so the host's own order puts the stacks the other way
         * round and both placements run on a host that places them alike in every process. */
        const int swapped = argc > 3 && strcmp(argv[3], "swapped") == 0;
        SrCoro *coro[2];
        coro[swapped] = sr_coro_create(pair_body, swapped ? &g_pair_ran[1] : NULL,
                                       SR_GUEST_CORO_STACK_SIZE);
        coro[!swapped] = sr_coro_create(pair_body, swapped ? NULL : &g_pair_ran[1],
                                        SR_GUEST_CORO_STACK_SIZE);
        if (!coro[0] || !coro[1]) return 24;
        sr_coro_switch(coro[0]);   /* each records its top and parks */
        sr_coro_switch(coro[1]);
        if (!g_pair_top[0] || !g_pair_top[1]) return 25;
        const int low = g_pair_top[1] < g_pair_top[0];
        const int first = high_first ? !low : low;
        g_pair_n[first] = 1000ul;   /* the first fiber to run: shallow */
        g_pair_n[!first] = n;       /* then the other: n levels */
        sr_coro_switch(coro[first]);
        sr_coro_switch(coro[!first]);
        sr_sched_on = 0;
        if (!g_pair_ran[0] || !g_pair_ran[1]) return 22;
        printf("DEPTH_PROBE n=%lu v0=%u sp=0x%08x\n",
               n, (unsigned)g_probe_state.r[2], (unsigned)g_probe_state.r[29]);
        return 0;
    }
    SrCoro *fiber = sr_coro_create(probe_body, NULL, SR_GUEST_CORO_STACK_SIZE);
    if (!fiber) return 21;
    /* "neighbour": a second guest-size stack created after the probe's, as the scheduler
     * creates one per guest thread. POSIX mmap is top-down, so it usually lands directly
     * below the probe's stack, where an overrun of the probe's stack would write. */
    if (neighbour) {
        SrCoro *next = sr_coro_create(neighbour_body, NULL, SR_GUEST_CORO_STACK_SIZE);
        if (!next) return 23;
        sr_coro_switch(next);   /* parks at its first switch, as a waiting guest thread does */
    }
    sr_coro_switch(fiber);
    sr_sched_on = 0;
    sr_dispatch_host_stack_remaining = NULL;
    if (!g_probe_ran) return 22;
    printf("PROBE_REGS saved=%d\n", sr_aot_return_boundary_returns_into(NULL, 0x1314u, 0x1318u));
    printf("PROBE_REGS after=%d\n", sr_aot_return_boundary_returns_into(NULL, 0x1030u, 0x1034u));
    printf("DEPTH_PROBE n=%lu native_bytes=%zu samples=%lu v0=%u v1=0x%08x a0=%u sp=0x%08x "
           "unwinds=%lu fatal=%d\n",
           n, g_probe_top > g_probe_min ? g_probe_top - g_probe_min : (size_t)0,
           g_probe_samples, (unsigned)g_probe_state.r[2], (unsigned)g_probe_state.r[3],
           (unsigned)g_probe_state.r[4], (unsigned)g_probe_state.r[29],
           (unsigned long)sr_aot_return_unwind_count(),
           g_probe_state.flow_kind == SR_FLOW_FATAL);
    printf("PROBE_REGS hi=0x%08x lo=0x%08x", (unsigned)g_probe_state.hi, (unsigned)g_probe_state.lo);
    for (int r = 0; r < 32; r++) printf(" r%d=0x%08x", r, (unsigned)g_probe_state.r[r]);
    printf("\n");
    return 0;
}
"""

#: The fixture's words, written per build beside the harness: the loader copies them into guest
#: memory before the bodies generated from them run (the harness's ``probe_image``).
_PROBE_IMAGE = """#include <stddef.h>
#include <stdint.h>
const uint32_t probe_image[] = { PROBE_WORDS };
const size_t probe_image_words = sizeof probe_image / sizeof probe_image[0];
"""


def _mutated_copy(source: Path, work: Path, mutation: tuple[str, str] | None) -> Path:
    """A scratch copy of ``source`` with one exact replacement, or the source itself."""
    if mutation is None:
        return source
    old, new = mutation
    text = source.read_text(encoding="utf-8")
    if text.count(old) != 1:
        raise AssertionError(f"mutation anchor drifted in {source.name}: {old[:60]!r}")
    copy = work / source.name
    copy.write_text(text.replace(old, new), encoding="utf-8", newline="\n")
    return copy


#: The runtime units every build in this module links beside its harness and generated code.
#: An unmutated one is compiled once per run and flag set and linked as an object (#3932); a
#: mutated scratch copy (``_mutated_copy``) is never one of these paths, so it is compiled by
#: the build that mutated it.
_RUNTIME_UNITS = frozenset({
    GUEST_INTERP, PERF, SR_CORO,
    ROOT / "src" / "rt" / "cpu_lle.c",
    ROOT / "src" / "rt" / "domain_mode.c",
    ROOT / "src" / "rt" / "stale_code.c",
    ROOT / "src" / "rt" / "title_config.c",
    ROOT / "src" / "rt" / "vfpu_tables.c",
})
#: The one file of a build's scratch folder an unmutated runtime unit reads: title_config.c's
#: generated ``sr_title_config.h``. A shared object is keyed on its bytes.
_WORK_HEADER = "sr_title_config.h"
#: The harnesses a build writes into its scratch folder (``_build_and_run``'s is its copy of
#: dispatch_isolation_selftest.c). An unmutated one is compiled once per run, text and flag set
#: and linked as an object (#3932).
_HARNESSES = frozenset({"depth_probe_harness.c", "stack_census_harness.c", SELFTEST.name})
#: The sources a harness reaches through quoted includes (harness -> dispatch_isolation_selftest.c
#: -> recomp.c -> recomp.h), which search the including file's own folder first: a copy of one in
#: the build's folder is what the harness reads. A build whose copy differs from the source (a
#: mutation) compiles its harness itself; an unmutated copy is copied beside the shared compile.
_HARNESS_SOURCES = {SELFTEST.name: SELFTEST, RECOMP.name: RECOMP, RECOMP_H.name: RECOMP_H}
#: What ``title_runtime_config.py`` reads to write the generic header: itself and the manifest
#: module it imports. The builds run it with no manifest, so these are its only inputs.
_TITLE_CONFIG_INPUTS = (TITLE_CONFIG_TOOL, ROOT / "tools" / "title_manifest.py")
#: Every compiler command line this module runs, in order (read by the tests below).
_GCC_COMMANDS: list[list[str]] = []


def _digest(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class _SharedObjects:
    """What every build would otherwise redo from the same input, made once per run in one
    scratch folder outside the checkout (#3932): the objects of the unmutated runtime units and
    harnesses, and the generated ``sr_title_config.h``.

    An object is compiled with the build's own flags, word for word, with the build's scratch
    folder replaced by a folder holding the same ``sr_title_config.h`` bytes (and, for a harness,
    the same harness text and the same unmutated copies of ``_HARNESS_SOURCES``), plus ``-c`` and
    ``-o``. It is keyed on those flags, the unit's bytes, that header's bytes and, for a harness,
    which copies the build's folder holds and the bytes of the sources they copy, so a build
    reuses an object only when it would have compiled the same unit from the same input the same
    way. The folder is removed at the end of the module (``tearDownModule``). A lock makes the
    cache safe for the builds a test runs at once.
    """

    def __init__(self) -> None:
        self._folder: scratch_dir.TemporaryDirectory | None = None
        #: key -> (object, its record, or None when its compile left none that can be trusted)
        self._objects: dict[tuple[object, ...], tuple[Path, _ObjectRecord | None]] = {}
        self._sets = 0
        self._config: tuple[tuple[str, ...], subprocess.CompletedProcess[str], bytes] | None = None
        self._lock = threading.Lock()

    def cleanup(self) -> None:
        if self._folder is not None:
            self._folder.cleanup()
        self._folder = None
        self._objects.clear()
        self._config = None

    def _new_folder(self) -> Path:
        if self._folder is None:
            self._folder = scratch_dir.TemporaryDirectory(prefix="dispatch_call_boundary_objects_")
        folder = Path(self._folder.name) / f"set{self._sets}"
        self._sets += 1
        folder.mkdir()
        return folder

    def title_config(self, work: Path) -> subprocess.CompletedProcess[str]:
        """Write the generic ``sr_title_config.h`` into *work*, as
        ``title_runtime_config.py --output work/sr_title_config.h`` does, and return that run.

        The generator runs once per run of its inputs (``_TITLE_CONFIG_INPUTS``) and its bytes
        are copied into each build. A failed run is not kept, so every build reports it."""
        key = tuple(_digest(path.read_bytes()) for path in _TITLE_CONFIG_INPUTS)
        with self._lock:
            if self._config is None or self._config[0] != key:
                folder = self._new_folder()
                result = subprocess.run(
                    [sys.executable, str(TITLE_CONFIG_TOOL), "--output", str(folder / _WORK_HEADER)],
                    cwd=ROOT, capture_output=True, text=True,
                )
                if result.returncode != 0:
                    return result
                self._config = (key, result, (folder / _WORK_HEADER).read_bytes())
            _key, result, header = self._config
        (work / _WORK_HEADER).write_bytes(header)
        return result

    def object_for(self, unit: Path, flags: list[str], work: Path) -> Path | None:
        """The object of *unit* built with *flags* (which name *work*), or None to compile it."""
        copies: dict[str, bytes] = {}
        if unit in _RUNTIME_UNITS:
            label: object = unit
            sources = ""
        elif unit.parent == work and unit.name in _HARNESSES:
            copies = {name: (work / name).read_bytes() for name in sorted(_HARNESS_SOURCES)
                      if (work / name).is_file()}
            originals = {name: path.read_bytes() for name, path in _HARNESS_SOURCES.items()}
            if any(data != originals[name] for name, data in copies.items()):
                return None   # a mutated copy: the build compiles its harness from it itself
            label = unit.name
            sources = "".join(_digest(originals[name]) for name in sorted(originals))
        else:
            return None
        header = (work / _WORK_HEADER).read_bytes()
        source = unit.read_bytes()
        keyed = tuple("<work>" if flag == str(work) else flag for flag in flags)
        key = (label, keyed, _digest(source), _digest(header), tuple(copies), sources)
        with self._lock:
            found = self._objects.get(key)
            if found is not None and found[1] is not None:
                record = found[1]
                expected = _object_command(_shared_flags(keyed, record.obj.parent), record.depfile,
                                           record.unit, record.obj)
                if _record_trusted(record, expected):
                    return found[0]
            # No object yet, or its record is not one to trust (see ``_record_trusted``): compile it.
            folder = self._new_folder()
            (folder / _WORK_HEADER).write_bytes(header)
            compiled = unit
            if unit not in _RUNTIME_UNITS:
                for name, data in copies.items():
                    (folder / name).write_bytes(data)
                compiled = folder / unit.name
                compiled.write_bytes(source)
            obj = folder / (unit.stem + ".o")
            depfile = folder / (unit.stem + ".d")
            command = _object_command(_shared_flags(keyed, folder), depfile, compiled, obj)
            result = _gcc(command)
            if result.returncode != 0 or not obj.is_file():
                return None   # the build compiles the unit itself and reports the compiler's error
            # A compile whose record cannot be trusted still yields its object for this build, but
            # nothing is kept that a later build could take for current.
            self._objects[key] = (obj, _record_object(obj, compiled, command, depfile))
            return obj


_SHARED_OBJECTS = _SharedObjects()


def _make_words(text: str) -> list[str] | None:
    """The words of a make rule as gcc writes it with ``-MD``, each with gcc's escapes undone.

    gcc escapes a prerequisite's name for make: a space or tab gets a backslash (and each backslash
    before it is doubled), a ``#`` gets a backslash, a ``$`` is doubled, and a rule continues past
    a backslash at the end of a line. Anything else, a drive letter's colon included, is written as
    it is. Text that holds something gcc does not write (a ``#`` or ``$`` outside those escapes) is
    not read at all: None, so the caller does not trust the list."""
    words: list[str] = []
    word: list[str] = []
    started = False

    def end_word() -> None:
        nonlocal started
        if started:
            words.append("".join(word))
            word.clear()
            started = False

    index, size = 0, len(text)
    while index < size:
        char = text[index]
        if char == "\\":
            end = index
            while end < size and text[end] == "\\":
                end += 1
            run, following = end - index, (text[end] if end < size else "")
            if following in "\r\n" and following and run == 1:
                end_word()   # a continuation line
                index = end
                while index < size and text[index] in "\r\n":
                    index += 1
                continue
            if following in " \t" and following and run % 2 == 1:
                word.append("\\" * ((run - 1) // 2) + following)   # an escaped space or tab
                started = True
                index = end + 1
            elif following == "#":
                word.append("\\" * (run - 1) + "#")   # an escaped `#`: the last backslash is the escape
                started = True
                index = end + 1
            else:
                word.append("\\" * run)
                started = True
                index = end
        elif char == "$":
            if text[index + 1:index + 2] != "$":
                return None
            word.append("$")
            started = True
            index += 2
        elif char == "#":
            return None
        elif char in " \t\r\n":
            end_word()
            index += 1
        else:
            word.append(char)
            started = True
            index += 1
    end_word()
    return words


def _shared_flags(keyed: tuple[str, ...], folder: Path) -> list[str]:
    """The build's flags with its scratch folder replaced by the shared object's own folder."""
    return [str(folder) if flag == "<work>" else flag for flag in keyed]


def _object_command(shared_flags: list[str], depfile: Path, compiled: Path, obj: Path) -> list[str]:
    """The one compiler command line that makes a shared object and its dependency record."""
    return [CC or "gcc", *shared_flags, "-MD", "-MF", str(depfile), "-c", str(compiled), "-o", str(obj)]


#: Environment variables that change what a compiler driver reads or runs without appearing on its command
#: line (the include and library search paths, where its own programs live, the SDK root, option overrides).
#: Their values are part of the identity, so a build under another value never reuses an object.
_DRIVER_ENVIRONMENT = ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH", "LIBRARY_PATH",
                       "GCC_EXEC_PREFIX", "COMPILER_PATH", "SDKROOT", "CCC_OVERRIDE_OPTIONS")
#: (command, resolved driver, size, mtime_ns) -> (``--version`` text digest, the driver's own cc1 path):
#: asked of the compiler again only when the file the command resolves to changes.
_DRIVER_FACTS: dict[tuple[str, str, int, int], tuple[str, str]] = {}


def _compiler_identity() -> str:
    """Which compiler this run uses, derived from the live driver each time it is asked.

    The command is resolved to the file it runs now (``shutil.which`` then ``realpath``, so a symlink
    follows to its target). Its size and modification time key what ``--version`` and ``-print-prog-name=cc1``
    said, which are asked again only when that key changes; the identity also holds the size, time and (for a
    wrapper script or a driver, however large) the content digest of the driver file read now, the size and time
    of the ``cc1`` it names,
    and the values of ``_DRIVER_ENVIRONMENT``. Out of scope: what a wrapper dispatches to by its own
    environment or by a file it reads (``--version`` is asked when the wrapper itself changes, not when
    that changes), and a compiler installation changed in place under unchanged driver and ``cc1`` files."""
    cc = CC or "gcc"
    found = shutil.which(cc)
    if found is None:
        return f"no-compiler|{cc}"
    driver = os.path.realpath(found)
    stat = Path(driver).stat()
    key = (cc, driver, stat.st_size, stat.st_mtime_ns)
    if key not in _DRIVER_FACTS:
        version = subprocess.run([cc, "--version"], capture_output=True, text=True)
        prog = subprocess.run([cc, "-print-prog-name=cc1"], capture_output=True, text=True).stdout.strip()
        _DRIVER_FACTS[key] = (_digest((version.stdout + version.stderr).encode("utf-8")), prog)
    version_digest, prog = _DRIVER_FACTS[key]
    own = _digest(Path(driver).read_bytes())   # never keyed on size and time alone: an edit may keep both
    cc1 = ""
    if prog and Path(prog).is_file():
        cc1_stat = Path(prog).stat()
        cc1 = f"{os.path.realpath(prog)}:{cc1_stat.st_size}:{cc1_stat.st_mtime_ns}"
    environment = ";".join(f"{name}={os.environ.get(name, '')}" for name in _DRIVER_ENVIRONMENT)
    return "|".join((driver, str(stat.st_size), str(stat.st_mtime_ns), own, version_digest, cc1, environment))


_INCLUDE_FLAGS = ("-I", "-isystem", "-iquote", "-idirafter")
_INCLUDE_ENVIRONMENT = ("CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "OBJC_INCLUDE_PATH")


def _include_directories(flags: list[str] | tuple[str, ...]) -> list[str]:
    """The directories a compile with *flags* searches for headers, in command-line order, then the
    environment's (``<work>``, a build's own scratch folder, is not one: its files are the build's)."""
    found: list[str] = []
    words = iter(flags)
    for word in words:
        if word in _INCLUDE_FLAGS:
            word = next(words, "")
            if word:
                found.append(word)
        elif word.startswith("-I") and len(word) > 2:
            found.append(word[2:])
        elif word.startswith("-isystem") and len(word) > 8:
            found.append(word[8:])
    for name in _INCLUDE_ENVIRONMENT:
        found.extend(entry for entry in os.environ.get(name, "").split(os.pathsep) if entry)
    return [entry for entry in found if entry != "<work>"]


def _search_state(flags: list[str] | tuple[str, ...], listed: tuple[str, ...] = ()) -> str:
    """What decides which file each ``#include`` resolves to, beyond the files a compile read: every file
    name beneath each include directory (a header added to an earlier directory shadows the one found in
    a later one) and the names beside each file the compile listed (a quoted include looks beside the
    including file first). Digested, so a record holds one string."""
    parts: list[str] = []
    for directory in _include_directories(flags):
        names = sorted(
            os.path.relpath(os.path.join(base, name), directory)
            for base, _folders, files in os.walk(directory) for name in files
        )
        parts.append(f"{directory}|{'/'.join(names)}")
    for parent in sorted({os.path.dirname(os.path.abspath(name)) for name in listed}):
        try:
            names = sorted(entry.name for entry in os.scandir(parent) if entry.is_file())
        except OSError:
            names = ["unreadable"]
        parts.append(f"{parent}|{'/'.join(names)}")
    return _digest("\n".join(parts).encode("utf-8"))


@dataclasses.dataclass(frozen=True)
class _ObjectRecord:
    """What a shared object was made from, kept beside it (#3932): trusted only while all of it holds."""

    obj: Path
    unit: Path                              # the translation unit the compile read
    depfile: Path
    command: tuple[str, ...]                # the exact command line of the compile that made it
    compiler: str                           # that compile's compiler (``_compiler_identity``)
    obj_digest: str                         # the object's own bytes
    files: tuple[tuple[str, str], ...]      # every file the compile listed, with its digest then
    search: str                             # ``_search_state`` of its flags and listed files then


def _dependency_rule(depfile: Path, check_exist: bool = True) -> tuple[str, tuple[str, ...]] | None:
    """(target, prerequisites) of the one make rule ``-MD -MF`` wrote, or None when that file cannot
    be read completely: it is missing, not UTF-8, empty, cut off (no final newline, or a line that
    continues into nothing), holds make syntax gcc does not write, is not one ``target:`` rule, or
    (``check_exist``) names a file that is not there after a compile that succeeded."""
    try:
        text = depfile.read_bytes().decode("utf-8")
    except (OSError, UnicodeDecodeError):
        return None
    if not text.endswith("\n") or re.search(r"\\\r?\n\Z", text):
        return None
    words = _make_words(text)
    if not words:
        return None
    if words[0].endswith(":") and len(words[0]) > 1:
        target, prerequisites = words[0][:-1], words[1:]
    elif len(words) > 2 and words[1] == ":":
        target, prerequisites = words[0], words[2:]
    else:
        return None
    if check_exist and not all(Path(name).is_file() for name in prerequisites):
        return None
    return target, tuple(sorted(set(prerequisites)))


def _dependency_files(depfile: Path, check_exist: bool = True) -> tuple[str, ...] | None:
    """The files a compile read, or None when the record is unreadable or lists none."""
    rule = _dependency_rule(depfile, check_exist)
    return rule[1] if rule is not None and rule[1] else None


def _record_object(obj: Path, unit: Path, command: list[str], depfile: Path) -> _ObjectRecord | None:
    """The record of a compile that just succeeded, or None if its dependency file cannot vouch for it.

    It must parse completely, name exactly *obj* as its target, list at least one file and the
    translation unit itself (compared as resolved paths), and every listed file must exist."""
    rule = _dependency_rule(depfile)
    if rule is None:
        return None
    target, prerequisites = rule
    if Path(target).resolve() != obj.resolve():
        return None
    if not prerequisites or unit.resolve() not in {Path(name).resolve() for name in prerequisites}:
        return None
    return _ObjectRecord(
        obj=obj, unit=unit, depfile=depfile, command=tuple(command), compiler=_compiler_identity(),
        obj_digest=_digest(obj.read_bytes()),
        files=tuple((name, _digest(Path(name).read_bytes())) for name in prerequisites),
        search=_search_state(command, prerequisites),
    )


def _record_trusted(record: _ObjectRecord, command: list[str]) -> bool:
    """THE validation: whether a shared object is still what the same compile would make from what is on disk
    now. The only artefact this module keeps across builds is an object (``_SharedObjects.object_for``), and
    it is served only through this function. There is no finished-build cache above it: a build links its
    shared objects with the units it compiles itself, every time, so nothing above this function can answer
    from an input it did not validate.

    The same command and the live compiler (``_compiler_identity``, derived now); the object unchanged byte
    for byte; every file its compile listed present with the digest it had; the include search state
    unchanged (a header that now shadows another). Anything else compiles again."""
    if record.command != tuple(command) or record.compiler != _compiler_identity():
        return False
    if not record.obj.is_file() or _digest(record.obj.read_bytes()) != record.obj_digest:
        return False
    if not all(Path(name).is_file() and _digest(Path(name).read_bytes()) == digest for name, digest in record.files):
        return False
    return _search_state(command, tuple(name for name, _digest_ in record.files)) == record.search


def tearDownModule() -> None:  # noqa: N802 -- unittest's hook name
    _SHARED_OBJECTS.cleanup()


def _gcc(command: list[str]) -> subprocess.CompletedProcess[str]:
    _GCC_COMMANDS.append(list(command))
    return subprocess.run(command, cwd=ROOT, capture_output=True, text=True)


def _compile_and_link(flags: list[str], inputs: list[Path], exe: Path, work: Path
                      ) -> subprocess.CompletedProcess[str]:
    """``CC flags inputs -lm -o exe``, as one call, with each unmutated runtime unit and harness
    in *inputs* replaced in place by its shared object. Everything else (the generated code, the
    fixture's words, a mutated copy, a harness that reads one) is compiled here exactly as before."""
    linked = [_SHARED_OBJECTS.object_for(path, flags, work) or path for path in inputs]
    return _gcc([CC or "gcc", *flags, *(str(path) for path in linked), "-lm", "-o", str(exe)])


def _build_depth_probe(
    words: tuple[int, ...], work: Path, *, codegen_args: tuple[str, ...] = (),
    mutate: dict[str, tuple[str, str]] | None = None, vector: int | None = None,
    runtime_module: tuple[int, int, tuple[int, ...]] | None = None, base: int = _PROBE_BASE,
    text_words: int | None = None, data: tuple[int, int] | None = None,
) -> tuple[Path | None, str]:
    """Translate a source-owned fixture and link it into the depth-probe harness.

    ``mutate`` maps ``codegen.py``, ``analyze.py``, ``entry_frame_balance.py``,
    ``recomp.c``, ``recomp.h``, ``guest_interp.c`` or ``sr_coro.c`` to one exact
    replacement applied to a scratch copy, so a mutant is generated, compiled and run
    through the same production path as the unmutated build. ``vector`` points every LLE
    exception vector at that guest address. ``text_words`` ends the .text section after that
    many words and ``data`` names .rodata (_write_minimal_elf), in an image that exports its
    first word.
    """
    assert CC is not None
    mutate = mutate or {}
    unknown = set(mutate) - {
        "codegen.py", "analyze.py", "entry_frame_balance.py",
        "recomp.c", "recomp.h", "guest_interp.c", "sr_coro.c",
    }
    if unknown:
        raise AssertionError(f"unsupported mutation target(s): {sorted(unknown)}")
    elf = work / "fixture.elf"
    _write_minimal_elf(elf, words, base=base,
                       exported_entries=(vector,) if vector is not None else
                       (base,) if text_words is not None else (), text_words=text_words,
                       data=data)
    generated = work / "probe.c"
    codegen_tool = _mutated_copy(CODEGEN_TOOL, work, mutate.get("codegen.py"))
    analysis = [name for name in ("analyze.py", "entry_frame_balance.py") if name in mutate]
    if analysis:
        # A script's own directory leads its import path, so codegen runs from the
        # scratch directory and imports the mutated analysis copies from there.
        for name in analysis:
            _mutated_copy(ROOT / "tools" / name, work, mutate[name])
        if codegen_tool == CODEGEN_TOOL:
            codegen_tool = work / CODEGEN_TOOL.name
            codegen_tool.write_text(
                CODEGEN_TOOL.read_text(encoding="utf-8"), encoding="utf-8", newline="\n"
            )
    env = dict(os.environ)
    # A mutated codegen.py copy still imports its siblings from tools/.
    env["PYTHONPATH"] = str(ROOT / "tools") + os.pathsep + env.get("PYTHONPATH", "")
    codegen = subprocess.run(
        [
            sys.executable, str(codegen_tool), str(elf), str(generated),
            "--base=0", "--profile=none", "--funcs-per-chunk=2000", *codegen_args,
        ],
        cwd=ROOT, capture_output=True, text=True, env=env,
    )
    if codegen.returncode != 0:
        return None, codegen.stderr + codegen.stdout
    config = _SHARED_OBJECTS.title_config(work)
    if config.returncode != 0:
        return None, config.stderr + config.stdout
    harness = work / "depth_probe_harness.c"
    image = work / "probe_image.c"
    image.write_text(
        _PROBE_IMAGE.replace("PROBE_WORDS", ", ".join(f"0x{w & 0xFFFFFFFF:08x}u" for w in words)),
        encoding="utf-8", newline="\n",
    )
    fixture = (_DEPTH_PROBE_HARNESS.replace("PROBE_SP", f"0x{_PROBE_SP:08x}u")
               .replace("PROBE_BASE", f"0x{base:08x}u"))
    if runtime_module is not None:
        offset, target, module_words = runtime_module
        fixture = (f"#define PROBE_RUNTIME_MODULE\n#define PROBE_MODULE_OFFSET {offset}u\n"
                   f"#define PROBE_MODULE_TARGET {target}u\n"
                   f"#define PROBE_MODULE_WORDS {', '.join(f'0x{w:08x}u' for w in module_words)}\n"
                   + fixture)
    harness.write_text(fixture, encoding="utf-8", newline="\n")
    if "recomp.c" in mutate or "recomp.h" in mutate:
        # The harness reaches recomp.c and recomp.h through dispatch_isolation_selftest.c's
        # quoted includes, which search the including file's directory first; copy them.
        if "recomp.c" in mutate:
            _mutated_copy(RECOMP, work, mutate["recomp.c"])
        else:   # recomp.c's own quoted include of recomp.h must find the mutated copy
            (work / RECOMP.name).write_text(
                RECOMP.read_text(encoding="utf-8"), encoding="utf-8", newline="\n"
            )
        if "recomp.h" in mutate:
            _mutated_copy(RECOMP_H, work, mutate["recomp.h"])
        (work / SELFTEST.name).write_text(
            SELFTEST.read_text(encoding="utf-8"), encoding="utf-8", newline="\n"
        )
    guest_interp = _mutated_copy(GUEST_INTERP, work, mutate.get("guest_interp.c"))
    sr_coro = _mutated_copy(SR_CORO, work, mutate.get("sr_coro.c"))
    exe = work / "depth_probe.exe"
    flags = [
        "-std=c11", "-O0", "-fno-strict-aliasing",
        "-Wall", "-Wextra", "-DSR_SDL3VK", "-D_CRT_SECURE_NO_WARNINGS",
        *(("-DSR_STACK_CENSUS_ENABLED",) if "--stack-census" in codegen_args else ()),
        *((f"-DPROBE_VECTOR=0x{vector:08x}u",) if vector is not None else ()),
        "-I", str(work), "-I", str(ROOT / "src" / "rt"), "-I", str(ROOT / "tests" / "native"),
    ]
    compile_result = _compile_and_link(
        flags,
        [
            harness, image, generated, work / "probe_0.c",
            *sorted(work.glob("nk_lib_*.c")),
            guest_interp, PERF,
            sr_coro,
            ROOT / "src" / "rt" / "cpu_lle.c",
            ROOT / "src" / "rt" / "domain_mode.c",
            ROOT / "src" / "rt" / "stale_code.c",
            ROOT / "src" / "rt" / "title_config.c",
            ROOT / "src" / "rt" / "vfpu_tables.c",
        ],
        exe, work,
    )
    if compile_result.returncode != 0:
        return None, compile_result.stderr + compile_result.stdout
    return exe, compile_result.stderr + compile_result.stdout


def _run_depth_probe(exe: Path, iterations: int,
                     *mode: str, timeout: int = 120) -> tuple[int, str, dict[str, int]]:
    """Run the probe. A run that does not stop within ``timeout`` seconds is a failed run
    (rc -1, ``PROBE_NO_STOP``), so a hang fails its test instead of erroring it (#2016)."""
    try:
        run = subprocess.run(
            [str(exe), str(iterations), *mode],
            cwd=ROOT, capture_output=True, text=True, timeout=timeout,
        )
    except subprocess.TimeoutExpired:
        return -1, f"PROBE_NO_STOP: the run did not stop within {timeout} s", {}
    fields: dict[str, int] = {}
    for line in run.stdout.splitlines():
        if line.startswith(("DEPTH_PROBE ", "INTERP_PROBE ", "PROBE_REGS ")):
            for item in line.split()[1:]:
                key, _, value = item.partition("=")
                fields[key] = int(value, 0)
    return run.returncode, run.stdout + run.stderr, fields


def _build_and_run(mutated_recomp: str | None = None,
                   mutated_interp: str | None = None) -> tuple[int, str, int, str]:
    """Build and run the real selftest against temporary source copies."""
    assert CC is not None
    with scratch_dir.TemporaryDirectory(prefix="dispatch_call_boundary_mut_") as tmp:
        work = Path(tmp)
        (work / "dispatch_isolation_selftest.c").write_text(
            SELFTEST.read_text(encoding="utf-8"), encoding="utf-8", newline="\n"
        )
        (work / "recomp.c").write_text(
            mutated_recomp if mutated_recomp is not None
            else RECOMP.read_text(encoding="utf-8"),
            encoding="utf-8", newline="\n",
        )
        interp_path = work / "guest_interp.c"
        interp_path.write_text(
            mutated_interp if mutated_interp is not None
            else GUEST_INTERP.read_text(encoding="utf-8"),
            encoding="utf-8", newline="\n",
        )
        config = _SHARED_OBJECTS.title_config(work)
        if config.returncode != 0:
            return config.returncode, config.stderr + config.stdout, 1, ""

        exe = work / "dispatch_isolation_selftest.exe"
        compile_result = _compile_and_link(
            [
                "-std=c11", "-O0", "-fno-strict-aliasing",
                "-Wall", "-Wextra", "-DSR_SDL3VK", "-D_CRT_SECURE_NO_WARNINGS",
                "-I", str(work), "-I", str(ROOT / "src" / "rt"), "-I", str(ROOT / "tests" / "native"),
            ],
            [
                work / "dispatch_isolation_selftest.c", interp_path,
                ROOT / "src" / "rt" / "sr_coro.c",
                PERF,
                ROOT / "src" / "rt" / "cpu_lle.c",
                ROOT / "src" / "rt" / "domain_mode.c",
                ROOT / "src" / "rt" / "stale_code.c",
                ROOT / "src" / "rt" / "title_config.c",
                ROOT / "src" / "rt" / "vfpu_tables.c",
            ],
            exe, work,
        )
        if compile_result.returncode != 0:
            return compile_result.returncode, compile_result.stderr + compile_result.stdout, 1, ""
        run_result = subprocess.run([str(exe)], cwd=ROOT, capture_output=True, text=True)
        return 0, compile_result.stderr + compile_result.stdout, run_result.returncode, run_result.stderr + run_result.stdout


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the compiled mutation proof")
class DispatchCallBoundaryMutationTests(unittest.TestCase):
    """The CALL contract must be load-bearing, not just source decoration."""

    def assert_killed(self, name: str, *, recomp_old: str | None = None,
                      recomp_new: str | None = None,
                      interp_old: str | None = None,
                      interp_new: str | None = None,
                      diagnostic: str) -> None:
        original_recomp = RECOMP.read_text(encoding="utf-8")
        original_interp = GUEST_INTERP.read_text(encoding="utf-8")
        if recomp_old is not None:
            self.assertIsNotNone(recomp_new)
            assert recomp_new is not None
            self.assertIn(recomp_old, original_recomp, f"{name}: recomp mutation anchor drifted")
            mutated_recomp = original_recomp.replace(recomp_old, recomp_new, 1)
        else:
            mutated_recomp = None
        if interp_old is not None:
            self.assertIsNotNone(interp_new)
            assert interp_new is not None
            self.assertIn(interp_old, original_interp, f"{name}: interpreter mutation anchor drifted")
            mutated_interp = original_interp.replace(interp_old, interp_new, 1)
        else:
            mutated_interp = None

        compile_rc, compile_output, run_rc, run_output = _build_and_run(
            mutated_recomp=mutated_recomp, mutated_interp=mutated_interp
        )
        self.assertEqual(
            compile_rc, 0,
            f"{name}: MUTANT_BUILD_FAILED (not a semantic kill)\n{compile_output}",
        )
        self.assertNotEqual(
            run_rc, 0,
            f"{name}: MUTANT_SURVIVED the production selftest\n{run_output}",
        )
        self.assertIn(
            diagnostic, run_output,
            f"{name}: failure did not identify the intended boundary semantic\n{run_output}",
        )
        print(f"{name}: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def test_pristine_production_selftest_passes(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run()
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("dispatch-isolation-selftest: OK", run_output)

    def test_late_import_cache_mutation_survives_registry_retirement(self):
        anchor = "                target = resolved;  /* use resolved target for logging below */"
        self.assert_killed(
            "late-import-persistent-alias",
            recomp_old=anchor,
            recomp_new="                sr_register(target, fn);\n" + anchor,
            diagnostic="retired late import executed a stale body or changed guest state",
        )

    def test_M1_untyped_interpreter_dispatch_reexecutes_native_continuation(self):
        self.assert_killed(
            "M1-untyped-dispatch",
            recomp_old=(
                "SrGuestInterpResult interp_result = call_boundary\n"
                "        ? sr_guest_interp_run_with_boundary(s, target, call_boundary, &fault)\n"
                "        : drain == SR_DRAIN_SEGMENT ? sr_guest_interp_run_tail_step(s, target, &fault)\n"
                "        : sr_guest_interp_run(s, target, &fault);"
            ),
            recomp_new="SrGuestInterpResult interp_result = sr_guest_interp_run(s, target, &fault);",
            diagnostic="CALL boundary handed the interpreted callee through the native outer return",
        )

    def test_M2_resume_boundary_one_instruction_early_skips_return(self):
        self.assert_killed(
            "M2-early-resume",
            interp_old="pc == boundary->resume_pc;",
            interp_new="pc == boundary->resume_pc - 4u;",
            # The callee's TAIL handoff restores the $sp it was called with (#1935), so the
            # frame comes out right; the early resume shows as the native outer return run.
            diagnostic="CALL boundary handed the interpreted callee through the native outer return",
        )

    def test_M3_resume_boundary_one_instruction_late_executes_continuation(self):
        self.assert_killed(
            "M3-late-resume",
            interp_old="pc == boundary->resume_pc;",
            interp_new="pc == boundary->resume_pc + 4u;",
            diagnostic="AOT continuation observed wrong caller-saved/store state",
        )

    def test_M4_live_ra_instead_of_explicit_boundary_is_wrong(self):
        self.assert_killed(
            "M4-live-ra-boundary",
            interp_old="pc == boundary->resume_pc;",
            interp_new="pc == s->r[31];",
            diagnostic="AOT continuation observed wrong caller-saved/store state",
        )

    def test_M5_return_delay_slot_is_skipped(self):
        self.assert_killed(
            "M5-skip-return-delay",
            # The interpreter reports each instruction's guest store back to its
            # caller (so sr_end() can record it in the canonical trace), so this
            # call carries the store out-params too. The mutation is unchanged:
            # feed the slot a nop instead of the word that was fetched for it.
            interp_old=(
                "SrGuestInterpResult delay_result = execute_noncontrol(\n"
                "                s, s->vfpuCtrl[3], pc + 4u, delay_opcode, &delay_store_address, "
                "&delay_store_size, fault);"
            ),
            interp_new=(
                "SrGuestInterpResult delay_result = execute_noncontrol(\n"
                "                s, s->vfpuCtrl[3], pc + 4u, 0x24000000u, &delay_store_address, "
                "&delay_store_size, fault);"
            ),
            diagnostic="return delay slot did not execute exactly once",
        )

    def test_M6_return_delay_slot_executes_twice(self):
        self.assert_killed(
            "M6-duplicate-return-delay",
            interp_old=(
                "            instruction_count += 2u;\n"
                "            if (sr_perf_enabled) sr_perf_interp_instruction();\n"
                "            if (sr_perf_enabled) sr_perf_interp_instruction();\n"
            ),
            interp_new=(
                "            (void)execute_noncontrol(s, s->vfpuCtrl[3], pc + 4u, delay_opcode,\n"
                "                                     &delay_store_address, "
                "&delay_store_size, fault);\n"
                "            instruction_count += 2u;\n"
                "            if (sr_perf_enabled) sr_perf_interp_instruction();\n"
                "            if (sr_perf_enabled) sr_perf_interp_instruction();\n"
            ),
            diagnostic="return delay slot did not execute exactly once",
        )


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated stack-census proof")
class StackCensusPipelineTests(unittest.TestCase):
    """Generated callable wrappers must measure real CpuState stack values."""

    def test_generated_balanced_leaf_reports_complete(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_COMPLETE",
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("STACK_CENSUS status=COMPLETE entries=1 returns=1", run_output)

    def test_generated_stack_leak_reports_failure(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x27BDFFF0, 0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_FAILED",
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("STACK_CENSUS status=FAILED", run_output)
        self.assertIn("mismatches=1", run_output)

    def test_generated_frame_leak_mutant_is_caught(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_FAILED",
            generated_body_prefix="    s->r[29] -= 16u; /* injected frame leak */\n",
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("STACK_CENSUS status=FAILED", run_output)
        self.assertIn("mismatches=1", run_output)

    def test_generated_fallthrough_stack_leak_reports_failure(self):
        # The entry calls B at 0x1014, then lowers $sp and runs on into B, which returns.
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (_addu(_T9, _RA, 0), _jal(0x1014), _NOP, _addu(_RA, _T9, 0), _addiu(_SP, _SP, -16),
             _jr(_RA), _NOP),
            "SR_STACK_CENSUS_FAILED",
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("STACK_CENSUS status=FAILED", run_output)
        self.assertIn("mismatches=1", run_output)

    def test_generated_eret_preserves_guest_sp_and_reports_partial(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x27BDFFE0, 0x42000018),
            "SR_STACK_CENSUS_PARTIAL",
            codegen_args=("--lle-cpu",),
            expected_final_sp=0x1FE0,
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn("STACK_CENSUS status=PARTIAL entries=1 returns=1 excluded=1", run_output)

    def test_unexpected_entry_is_counted_once_per_invocation(self):
        # One unexpected invocation (enter + exit, as the generated wrapper does)
        # must read as unexpected=1, not one count per census hook.
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_PARTIAL",
            post_call_probe=(
                "    sr_stack_census_enter(0x00009990u);\n"
                "    sr_stack_census_exit(0x00009990u, 0x2000u, 0x2000u, 0u);\n"
                "    SrStackCensusSummary probe;\n"
                "    sr_stack_census_snapshot(&probe);\n"
                "    if (probe.unexpected != 1u) return 6;\n"
            ),
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn(
            "STACK_CENSUS status=PARTIAL entries=2 returns=2 excluded=0 unexpected=1",
            run_output,
        )

    # 0x1000 `j 0x1010` is the entry body's TAIL; the `jr ra` anchor at 0x1008 ends that body,
    # so 0x1010 (v0 = 7; return) is its own translated body. The entry's census wrapper must
    # drain the transfer before its census exit.
    _TAIL_WORDS = (
        0x08000404, 0x00000000,               # 0x1000 j 0x1010
        0x03E00008, 0x00000000,               # 0x1008 anchor
        0x24020007, 0x03E00008, 0x00000000,   # 0x1010
    )
    _TAIL_PROBE = ('    if (s.r[2] != 7u) return 6;\n'
                   '    sr_tail_assert_empty("census-probe");\n')

    def test_generated_wrapper_completes_its_body_tail_chain(self):
        # #855: a census body records its TAIL and its wrapper drains it before census exit.
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            self._TAIL_WORDS, "SR_STACK_CENSUS_COMPLETE", post_call_probe=self._TAIL_PROBE,
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)

    def test_census_wrapper_that_does_not_drain_is_caught(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            self._TAIL_WORDS, "SR_STACK_CENSUS_COMPLETE", post_call_probe=self._TAIL_PROBE,
            codegen_mutation=('        "    SR_TAIL_DRAIN(s);\\n"\n'
                              '        f"    sr_stack_census_exit(',
                              '        f"    sr_stack_census_exit('),
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 6, f"MUTANT_SURVIVED rc={run_rc}\n{run_output}")
        print("C1-census-wrapper-does-not-drain: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def test_unobserved_generated_callable_reports_partial(self):
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_PARTIAL",
            extra_words=(0x03E00008, 0x00000000),
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn(
            "STACK_CENSUS status=PARTIAL entries=1 returns=1 excluded=0 unexpected=0",
            run_output,
        )
        self.assertIn("unobserved=1 unwrapped=0", run_output)

    def test_unwrapped_guest_sp_body_is_reported_apart_from_unobserved(self):
        # 0x2000 loads $sp, so the census leaves it unwrapped and no wrapper can observe it.
        # Every wrapped body balanced: the report must say unobserved=0 and name the gap as
        # unwrapped=1, and the status stays PARTIAL because that body was never checked.
        compile_rc, compile_output, run_rc, run_output = _build_and_run_stack_census(
            (0x03E00008, 0x00000000),
            "SR_STACK_CENSUS_PARTIAL",
            extra_words=(
                (0x23 << 26) | (4 << 21) | (29 << 16),  # lw sp, 0(a0)
                0x03E00008, 0x00000000,
            ),
            post_call_probe=(
                "    SrStackCensusSummary probe;\n"
                "    sr_stack_census_snapshot(&probe);\n"
                "    if (probe.unobserved != 0u || probe.unwrapped != 1u) return 6;\n"
            ),
        )
        self.assertEqual(compile_rc, 0, compile_output)
        self.assertEqual(run_rc, 0, run_output)
        self.assertIn(
            "STACK_CENSUS status=PARTIAL entries=1 returns=1 excluded=0 unexpected=0 "
            "mismatches=0 unobserved=0 unwrapped=1",
            run_output,
        )


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the generated depth probe")
class GeneratedCallDepthTests(unittest.TestCase):
    """Generated code on a production-size guest fiber, measured at each guest entry."""

    def _probe(self, words, iterations, *, codegen_args=(), vector=None, timeout=120, mode=()):
        with scratch_dir.TemporaryDirectory(prefix="depth_probe_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(words, work, codegen_args=codegen_args,
                                             vector=vector)
            self.assertIsNotNone(exe, output)
            generated = (work / "probe_0.c").read_text(encoding="utf-8")
            results = [_run_depth_probe(exe, n, *mode, timeout=timeout) for n in iterations]
        return generated, results

    def test_linked_recursion_native_depth_tracks_guest_depth(self):
        # Control for the probe itself: a valid recursion really nests guest calls,
        # so the measured native depth must grow with it.
        _generated, results = self._probe(_linked_recursion(), (16, 2048))
        for (rc, output, fields), n in zip(results, (16, 2048), strict=True):
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), n, output)
            self.assertEqual(fields.get("a0"), 0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        growth = results[1][2]["native_bytes"] - results[0][2]["native_bytes"]
        self.assertGreater(growth, 2032 * 16, f"probe did not see real nesting: {results}")

    # --- #855: TAIL transfers return to a drain instead of nesting native calls ---------

    _TAIL_BOUND = 16 * 1024   # native growth allowed from n=16 to n=2048 for a tail cycle

    def _assert_cycle(self, results, iterations):
        for (rc, output, fields), n in zip(results, iterations, strict=True):
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), n, output)
            self.assertEqual(fields.get("a0"), 0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_direct_tail_cycle_runs_in_constant_native_depth(self):
        # A <-> B through `j` at guest call depth one. Before #855 each transfer nested a
        # native call (2,256 B at n=16, 262,352 B at n=2048 on Windows/gcc -O0).
        _generated, results = self._probe(_direct_tail_cycle(), (16, 2048))
        self._assert_cycle(results, (16, 2048))
        growth = results[1][2]["native_bytes"] - results[0][2]["native_bytes"]
        self.assertLess(growth, self._TAIL_BOUND, f"direct tail transfers nest: {results}")

    def test_computed_tail_cycle_runs_in_constant_native_depth(self):
        # The same cycle through `jr $t9`; before #855 each transfer cost a whole
        # dispatch chain (~544 B), the shape issue #855 measured at ~516 B.
        _generated, results = self._probe(_computed_tail_cycle(), (16, 2048))
        self._assert_cycle(results, (16, 2048))
        growth = results[1][2]["native_bytes"] - results[0][2]["native_bytes"]
        self.assertLess(growth, self._TAIL_BOUND, f"computed tail transfers nest: {results}")

    def test_long_tail_cycles_complete(self):
        # Before #855: 300,000 computed transfers stop at host-fiber-stack-exhausted and
        # 600,000 direct ones overflow the fiber outright (no preflight on that path).
        for words, n in ((_computed_tail_cycle(), 300_000), (_direct_tail_cycle(), 600_000)):
            with self.subTest(n=n):
                _generated, results = self._probe(words, (n,))
                self._assert_cycle(results, (n,))

    def test_native_depth_follows_calls_not_tail_transfers(self):
        # A recursion d levels deep where each level reaches the next through t direct
        # tails: native depth must not depend on t (before #855: 131,280 B for t=1 and
        # 262,352 B for t=3 at d=1024).
        depth = 1024
        measured = {}
        for tails in (1, 3):
            _generated, results = self._probe(_tails_per_call_recursion(tails), (depth,))
            rc, output, fields = results[0]
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), depth, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)
            measured[tails] = fields["native_bytes"]
        self.assertLess(abs(measured[3] - measured[1]), 4096, f"depth follows tails: {measured}")

    def test_frame_sharing_tail_keeps_the_frame_until_the_chain_ends(self):
        # C2 runs inside C1's frame; the owner's entry SP is restored only afterwards.
        _generated, results = self._probe(_frame_sharing_tail(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), _CHAIN_MARK, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_tail_chain_restores_the_outermost_callable_entry_sp(self):
        _generated, results = self._probe(_three_body_chain(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 3, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_native_head_into_an_interpreted_body_keeps_its_callers_sp(self):
        # 94c278ec9 recorded nothing at a sibcall made at the entry $sp, and an interpreted
        # body entered by a TAIL owes nothing, so TAIL's lowered entry $sp reached H's caller.
        # A linked call into the interpreter owes its entry $sp.
        for crossing in ("tail", "call"):
            words = _native_head_into_an_alloca_tail_end(crossing=crossing)
            f = 0x1010 + (8 if crossing == "tail" else 0x1C)
            for codegen_args in ((), (f"--omit-aot=0x{f:08x}",)):
                with self.subTest(crossing=crossing, interpreted=bool(codegen_args)):
                    _generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x57, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        # A1 (a transfer at the entry $sp records nothing, as on 94c278ec9) no longer changes
        # this chain: F, native or interpreted as a TAIL step, records the same entry $sp H's
        # sibcall would have (#1935), so the run cannot tell the two rules apart.

    def test_a_sibcall_into_a_guest_sp_body_keeps_the_callers_sp(self):
        # F frees its alloca through $s0, a $sp load the frame walk does not own. On
        # 9832da426 H's sibcall at its entry $sp recorded nothing, and natively TAIL's
        # lowered entry $sp reached H's caller (v1=0x09efffe0); interpreted, F owed it. By a
        # linked call F interpreted owes its caller's $sp; BASE_SHA lost it there as well.
        # Before (#1935): native F took every exit as the guest's and recorded nothing, so by
        # a linked call TAIL's write-back of F's lowered $sp reached H, which returned through
        # a null $ra; with H interpreted, for either crossing, H's caller went on at that $sp
        # (v1=0x09efffe0 by a sibcall). Now F checks the load when it runs, as the interpreter
        # does (sp_load_leaves_frame): it stayed in F's frame, so F's record owes its entry
        # $sp and the drain raises TAIL's write-back to it.
        for crossing in ("tail", "call"):
            words = _native_head_into_an_alloca_tail_end(crossing=crossing, frame=_S0)
            f = 0x1010 + (8 if crossing == "tail" else 0x1C)
            for omitted in (None, 0x1010, f):
                codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
                with self.subTest(crossing=crossing, omitted=omitted):
                    generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x57, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                    if omitted != f:
                        body = generated[generated.index(f"void f_{f:08x}(CpuState *s) {{"):]
                        body = body[:body.index("\n}")]
                        self.assertIn("_sp_named, _sp_kept); return;", body, "F's record")
        # K2: every checked $sp load counts as leaving the frame: F records nothing again.
        self._assert_mutant_fails(
            "K2-a-checked-sp-load-always-leaves-the-frame",
            _native_head_into_an_alloca_tail_end(crossing="call", frame=_S0), (0,),
            {"codegen.py": ("if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {{",
                            "if (1) {{")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
        )
        # A1 (H's sibcall at its entry $sp records nothing) no longer changes this chain in
        # any tier: F's own record, native or interpreted as a TAIL step, gives the same $sp.

    def test_a_switch_to_a_lower_stack_keeps_the_stack_it_loaded(self):
        # F's $sp load leaves its frame downwards, as a context switch does, so F owes no
        # restore: T returns to F's caller on the stack F loaded, in every tier.
        for codegen_args in ((), ("--omit-aot=0x00001010",), ("--omit-aot=0x00001024",)):
            with self.subTest(omitted=codegen_args):
                _generated, results = self._probe(
                    _switch_to_a_lower_stack(), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5A, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP - 0x60, output)
        # K1: the check never clears the verdict: F's record raises $sp back to its entry.
        self._assert_mutant_fails(
            "K1-a-checked-sp-load-never-leaves-the-frame", _switch_to_a_lower_stack(), (0,),
            {"codegen.py": ("if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {{",
                            "(void)_sp_load; if (0) {{")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP - 0x60,
        )

    # A move of a loaded word into $sp (the two-step $sp load) is tested in a module of its
    # own, built on this module's probe, which keeps this one inside its time limit.

    def test_a_jump_onto_a_resume_pc_inside_the_callee_is_no_return(self):
        # G jumps through a register to F's resume PC with its own frame still allocated:
        # ordinary control flow. Only a jump there at exactly the call's entry $sp is the
        # call's return (sr_aot_return_boundary_capture_tail_return), so the word runs inside
        # G and G returns normally: v0 = 2, v1 = _PROBE_SP, in each tier (#3730).
        for codegen_args in ((), ("--omit-aot=0x00001010",), ("--omit-aot=0x0000104c",)):
            with self.subTest(omitted=codegen_args):
                _generated, results = self._probe(
                    _a_jump_onto_a_resume_pc_inside_the_callee(), (0,),
                    codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 2, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertEqual(fields.get("unwinds"), 0, output)
        # Dropping either tier's check makes F go on in G's place (v0 = 1).
        for codegen_args in ((), ("--omit-aot=0x00001010",)):
            self._assert_mutant_fails(
                "S14-a-jump-onto-a-resume-pc-at-any-sp-is-a-return",
                _a_jump_onto_a_resume_pc_inside_the_callee(), (0,),
                {"recomp.c": ("            if (enclosing->call_sp != s->r[29]) return 0;",
                              "            (void)0;")},
                lambda r: r[0][0] != 0 or r[0][2].get("v0") != 2,
                codegen_args=codegen_args,
            )
        self._assert_mutant_fails(
            "S15-the-interpreter-returns-to-its-resume-pc-at-any-sp",
            _a_jump_onto_a_resume_pc_inside_the_callee(), (0,),
            {"guest_interp.c": ("at_resume_pc && s->r[29] == boundary->entry_sp;", "at_resume_pc;")},
            lambda r: r[0][2].get("v0") == 1,
            codegen_args=("--omit-aot=0x0000104c",),
        )
        # The same jump with $sp above the call's entry is no return either.
        above = _a_jump_onto_a_resume_pc_above_the_entry_sp()
        for codegen_args in ((), ("--omit-aot=0x00001038",)):
            with self.subTest(above_the_entry=True, omitted=codegen_args):
                _generated, results = self._probe(above, (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 2, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self._assert_mutant_fails(
            "S16-the-interpreter-returns-to-its-resume-pc-above-its-entry-sp", above, (0,),
            {"guest_interp.c": ("at_resume_pc && s->r[29] == boundary->entry_sp;",
                                "at_resume_pc && s->r[29] >= boundary->entry_sp;")},
            lambda r: r[0][0] != 0 or r[0][2].get("v0") != 2,
            codegen_args=("--omit-aot=0x00001038",),
        )

    def test_an_interpreted_jr_ra_returns_at_any_sp(self):
        # `jr $ra` onto the resume PC of the interpreter's own call ends the call whatever $sp
        # is, as sr_aot_return_boundary_end ends a native one: a callee may switch stacks. With
        # the exact $sp asked of every arrival (first form of #3730's fix) a host-entered body
        # stopped with target-not-executable at SR_HOST_RETURN_PC, and the others ran their
        # native caller's continuation inside the callee.
        any_sp = {"guest_interp.c": ("(at_resume_pc && reached_by_return && !inner_return)", "0")}
        host_entered = _probe_program([_addiu(_V0, 0, 0x42), _jr(_RA), _addiu(_SP, _SP, -0x10)])
        for codegen_args in ((), ("--omit-aot=0x00001010",)):
            with self.subTest(shape="host entry", omitted=codegen_args):
                _generated, results = self._probe(host_entered, (0,), codegen_args=codegen_args,
                                                  mode=("host-entry", "0x1010"))
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x42, output)
        for shape, words, omitted, v0, v1 in (
            ("coroutine", _a_coroutine_switch_from_a_yield(), (0x1010, 0x1030), 0x5C, -0x120),
            ("lower stack", _switch_to_a_lower_stack(), (0x1010, 0x1024), 0x5A, -0x60),
            ("load above", _a_load_above_the_entry_then_a_live_frame_tail(head="none"),
             (0x1010, 0x1024, 0x1040), 0x5B, 0x40),
            ("eh_return", _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head="none"),
             (0x1010, 0x1024, 0x1040), 0x5B, 0x40),
        ):
            for bodies in ((), omitted):
                with self.subTest(shape=shape, omitted=bodies):
                    _generated, results = self._probe(
                        words, (0,), timeout=20,
                        codegen_args=tuple(f"--omit-aot=0x{pc:08x}" for pc in bodies))
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), v0, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP + v1, output)
        # S17: without that rule the callee runs on past its return. The probe's entry returns
        # through the $ra its own `jal` left, so inside the callee it never ends.
        self._assert_mutant_fails(
            "S17-an-interpreted-jr-ra-needs-the-entry-sp", _switch_to_a_lower_stack(), (0,),
            any_sp, lambda r: r[0][0] == -1, timeout=5, may_end={"hang"},
            codegen_args=("--omit-aot=0x00001010", "--omit-aot=0x00001024"))

        # G interpreted reaches its own call site again and makes the call inline: the inner
        # `jr $ra`, lower in the stack, returns the inner call.
        again = {lower: _a_call_site_reached_again_inside_the_callee(lower_return=lower)
                 for lower in (False, True)}
        for lower, words in again.items():
            for bodies in ((0x1054,), (0x1010, 0x1054)):
                with self.subTest(shape="call site reached again", lower=lower, omitted=bodies):
                    _generated, results = self._probe(
                        words, (0,), timeout=20,
                        codegen_args=tuple(f"--omit-aot=0x{pc:08x}" for pc in bodies))
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 2, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                    self.assertEqual(fields.get("unwinds"), 0, output)
        # Without the count F's rest runs inside G; with S19's stuck count it does too, and
        # only the unwind to F's own caller puts the result right.
        for name, lower, mutation in (
            ("S18-an-inline-call-of-the-same-site-is-not-counted", False,
             ("pc + 8u == boundary->resume_pc) inline_site_calls++;", "0) inline_site_calls++;")),
            ("S19-the-inner-return-is-not-taken-off", True,
             ("if (inner_return) inline_site_calls--;", "(void)0;")),
        ):
            self._assert_mutant_fails(
                name, again[lower], (0,), {"guest_interp.c": mutation},
                lambda r: (r[0][0] != 0 or r[0][2].get("v0") != 2 or r[0][2].get("v1") != _PROBE_SP
                           or r[0][2].get("unwinds") != 0),
                codegen_args=("--omit-aot=0x00001054",), timeout=5, may_end={"hang"})

    def test_an_interpreted_continuation_keeps_its_calls_entry_sp(self):
        # The rest of a native body an interpreted call handed its frame to runs under the
        # call's own boundary (dispatch_call_continue), so a `jr $t8` at the entry $sp is the
        # call's return there too.
        words, vector = _an_interpreted_body_hands_on_to_a_break()
        args = ("--lle-cpu", "--omit-aot=0x0000102c")
        _generated, results = self._probe(words, (0,), codegen_args=args, vector=vector)
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x55, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertEqual(fields.get("unwinds"), 0, output)
        # C1: F's rest runs inside the continuation, and F's return unwinds out of it.
        self._assert_mutant_fails(
            "C1-a-continuation-forgets-its-calls-entry-sp", words, (0,),
            {"recomp.c": (".resume_pc = call->resume_pc, .entry_sp = call->entry_sp,",
                          ".resume_pc = call->resume_pc,")},
            lambda r: r[0][0] == 0 and r[0][2].get("unwinds") == 1,
            codegen_args=args, vector=vector)

    def test_register_sp_writes_get_one_verdict_in_both_tiers(self):
        # The edges of #3595's rule: which register writes of $sp leave F's frame, and how far
        # the release reaches. B4 changes the drain before the return note restores v1.
        def sub(word):   # the trapping form: ADDU/SUBU to ADD/SUB
            return word & ~1

        owing = (_j(0x1018), _NOP)                                  # H sibcalls F at 0x1018
        live = (_addiu(_SP, _SP, -0x100), _j(0x101C), _NOP)         # H hands F a live frame
        other = [_lui(_T8, 0x09E0), _addiu(_T9, 0, 0x40), _addu(_SP, _T8, _T9)]
        operands = "if (rs == 29u || (fn <= 0x21u && rt == 29u)) return SR_SP_WRITE_ADJUST;"
        verdict = "if (adjusts) return frame_sp == NULL || (after >= *frame_sp && (adds || after > before));"
        every = "|| after < *frame_sp ? SR_TAIL_RELEASES_ALL"
        kept = -0x60                                                # the alloca's $sp, handed out
        rows = (
            ("alloca subu", (), [_addiu(_T8, 0, 0x40), _subu(_SP, _SP, _T8)], 0, (
                ("W1", (operands, operands.replace("rs == 29u || ", "")), kept),
                ("W8", (operands, operands.replace("ADJUST", "REPLACE")), kept),
                ("B2", (verdict, "if (adjusts) return 1;"), kept))),
            ("alloca addu, $sp first", (), [_addiu(_T8, 0, -0x40), _addu(_SP, _SP, _T8)], 0, ()),
            ("alloca addu, $sp second", (), [_addiu(_T8, 0, -0x40), _addu(_SP, _T8, _SP)], 0, (
                ("W2", (operands, "if (rs == 29u) return SR_SP_WRITE_ADJUST;"), kept),)),
            ("subu from another register", (), [_lui(_T8, 0x1300), _subu(_SP, _T8, _SP)],
             0x13000000 - 2 * _PROBE_SP - 0x20, (
                ("W3", (operands, operands.replace("fn <= 0x21u && ", "")), 0),)),
            ("two other registers", (), other, 0x09E00020 - _PROBE_SP, (
                ("W4", ("return SR_SP_WRITE_REPLACE;", "return SR_SP_WRITE_NONE;"), 0),)),
            ("two other registers, owing head", owing, other, 0x09E00020 - _PROBE_SP, (
                ("B4", (every, every.replace("after < *", "loads && after < *")), 0),)),
            ("trapping add up", (), [_addiu(_T8, 0, 0x40), sub(_addu(_SP, _SP, _T8))], 0x20, (
                ("W7", ("fn < 0x20u || fn > 0x23u", "fn < 0x21u || fn > 0x23u"), 0),)),
            ("free to the entry", (),
             [_addiu(_SP, _SP, -0x80), _addiu(_T8, 0, 0x80), _addu(_SP, _SP, _T8)], -0x20, (
                ("B1", (verdict, verdict.replace(">= *frame_sp", "> *frame_sp")), 0),)),
            ("alloca of no bytes at the entry", (), [_lw(_T8, -8, _SP), _subu(_SP, _SP, _T8)], 0, (
                ("B7", (verdict, verdict.replace("(adds || after > before)", "1")), -0x20),)),
            ("up, then down in a live outer frame", live,
             [_addiu(_T8, 0, 0x80), _addu(_SP, _SP, _T8),
              _addiu(_T8, 0, -0x40), _addu(_SP, _SP, _T8)], 0, (
                ("B6", (every, every.replace("*frame_sp", "before")), -0xE0),)),
        )
        for shape, lead, writes, moved, mutants in rows:
            words = _a_body_that_writes_sp_and_hands_on(*writes, lead=lead)
            interpreted = (f"--omit-aot=0x{0x1010 + 4 * len(lead):08x}",)
            for codegen_args in ((), interpreted):
                with self.subTest(shape=shape, omitted=codegen_args):
                    _generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x5B, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP + moved, output)
            for name, mutation, wrong in mutants:
                changes = {"guest_interp.c": mutation}
                field = "v1"
                if name == "B4":
                    changes["recomp.c"] = _OBSERVE_DRAIN
                    field = "drain"
                self._assert_mutant_fails(
                    f"{name}-{shape}", words, (0,), changes,
                    lambda r, wrong=wrong, field=field: r[0][0] == 0 and r[0][2][field] == _PROBE_SP + wrong,
                    codegen_args=interpreted)

    def test_a_piece_that_releases_its_frame_keeps_the_released_sp(self):
        # P records its lowered entry $sp, and the chain ends above it at F's entry $sp.
        # Before (BASE_SHA, 9832da426): natively the drain lowered $sp to P's record. On
        # 9832da426, interpreted, P's run owed the $sp it started at and wrote it back.
        # F's load stays in its frame, so since #1935 F's record of its entry $sp comes
        # first and is the chain's restore: R1 (the drain lowers $sp to its restore) no longer
        # changes this chain in any tier, and
        # test_a_frame_freed_after_a_switch_keeps_the_switched_stack kills it.
        for codegen_args in ((), ("--omit-aot=0x00001030",)):
            with self.subTest(interpreted=bool(codegen_args)):
                _generated, results = self._probe(
                    _a_piece_that_releases_a_guest_bodys_frame(), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x58, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_sibcall_after_a_stack_switch_keeps_the_switched_sp(self):
        # Before (#1935, review F1 of #2084): F interpreted ran as a TAIL step with no frame
        # of its own and handed TAIL a nested dispatch with no record, so TAIL's write-back
        # of F's lowered $sp reached H's caller (v1=0x09efff80); F native records its entry
        # $sp (0x09efffa0). Now the interpreted step records what a native body entered
        # there records. With H interpreted too, one run covers H and F and the runtime does
        # not know where F begins, so that tier stays open on #1935.
        for omitted in (None, 0x1010, 0x1024, 0x1048):
            codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
            with self.subTest(omitted=omitted):
                _generated, results = self._probe(
                    _switch_then_a_sibcall_into_a_guest_sp_body(), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x57, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP - 0x60, output)
        # TS1: the interpreted TAIL step records its transfer but owes no restore.
        self._assert_mutant_fails(
            "TS1-an-interpreted-tail-step-owes-no-restore",
            _switch_then_a_sibcall_into_a_guest_sp_body(), (0,),
            {"recomp.c": _OBSERVE_DRAIN, "guest_interp.c": (
                "loaded_sp ? SR_TAIL_RELEASES : SR_TAIL_OWES);",
                "0u); (void)tail_entry_sp;")},
            lambda r: r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP - 0x80,
            codegen_args=("--omit-aot=0x00001024",),
        )

    def test_a_load_above_the_entry_leaves_the_frame_in_every_tier(self):
        # F's $sp load lands 0x40 above its entry $sp. Native, interpreted by a linked call
        # and interpreted as a TAIL step, F owes no restore and G's record gives back the
        # stack F loaded. Before #1935's review F2 no fixture ran this part of the check.
        # With both H and F interpreted one run covers both (see the test above): not here.
        cases = (("none", None), ("none", 0x1010), ("switch", None), ("switch", 0x1010),
                 ("switch", 0x1024))
        for head, omitted in cases:
            loaded = (_PROBE_SP - 0x60 if head == "switch" else _PROBE_SP) + 0x40
            codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
            with self.subTest(head=head, omitted=omitted):
                _generated, results = self._probe(
                    _a_load_above_the_entry_then_a_live_frame_tail(head=head), (0,),
                    codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5B, output)
                self.assertEqual(fields.get("v1"), loaded, output)

        def stays(r):
            return r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP + 0x20

        self._assert_mutant_fails(
            "a-switch-into-the-old-frame-always-restores", _a_load_above_the_entry_then_a_live_frame_tail(
                head="switch"), (0,),
            {"recomp.c": ("s->r[29] = boundary->left_sp;", "s->r[29] = boundary->call_sp;")},
            lambda r: r[0][0] == 0 and r[0][2]["v1"] == _PROBE_SP)

        # U1: generated code's check drops its `>= _sp_entry` part: F's record comes first.
        self._assert_mutant_fails(
            "U1-a-checked-sp-load-above-the-entry-stays-in-the-frame",
            _a_load_above_the_entry_then_a_live_frame_tail(head="none"), (0,),
            {"recomp.c": _OBSERVE_DRAIN, "codegen.py": ("if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {{",
                            "if (s->r[29] < _sp_load) {{")},
            stays,
        )
        # U2: the interpreter's rule drops the same part, by a linked call and as a TAIL step.
        interp_upward = {"recomp.c": _OBSERVE_DRAIN, "guest_interp.c": (
            "return frame_sp == NULL || after < before || after >= *frame_sp;",
            "return frame_sp == NULL || after < before;")}
        # With the head "switch" the call keeps the guest's own $sp (#6201), whatever this check says.
        self._assert_mutant_fails(
            "U2-an-interpreted-sp-load-above-the-entry-stays-in-the-frame",
            _a_load_above_the_entry_then_a_live_frame_tail(head="none"), (0,),
            interp_upward, lambda r: r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP,
            codegen_args=("--omit-aot=0x00001010",),
        )

    def test_a_register_sp_write_above_the_entry_leaves_the_frame(self):
        # #3576: F's `addu sp, sp, t8` lands 0x40 above its entry $sp, as eh_return's
        # adjustment does. Generated code checks the write when it runs, as it checks a $sp
        # load, so F's record owes no restore and G's gives back the stack F moved to. Before
        # the check (base 0d88c59, and #3589's first commit) F owed its entry $sp, and its
        # record came first: v1 was PIECE's write-back, 0x20 below.
        for head in ("none", "owing"):
            with self.subTest(head=head):
                generated, results = self._probe(
                    _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head=head), (0,))
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5B, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP + 0x40, output)
                f = 0x1010 if head == "none" else 0x1018
                body = generated[generated.index(f"void f_{f:08x}(CpuState *s) {{"):]
                body = body[:body.index("\n}")]
                self.assertIn("_sp_named = sr_tail_release_bound(_sp_named, s->r[29], s->r[29]);",
                              body, "F checks its write as a move by a register")
        for head, pc in (("none", 0x1010), ("owing", 0x1018)):
            for form, in_slot in (("addu", True), ("subu", False)):
                with self.subTest(head=head, form=form, in_slot=in_slot, interpreted=True):
                    _generated, results = self._probe(
                        _a_register_sp_write_above_the_entry_then_a_live_frame_tail(
                            head=head, form=form, in_slot=in_slot), (0,),
                        codegen_args=(f"--omit-aot=0x{pc:08x}",))
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x5B, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP + 0x40, output)

        # Under the stack census F is unwrapped and, as a body that moves $sp by a register,
        # keeps the run-time verdict (third review of #3589). Behind an owing head the census
        # still ends at H's entry $sp, as on base: H's wrapper restores it after its drain.
        generated, results = self._probe(
            _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head="none"), (0,),
            codegen_args=("--stack-census",))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP + 0x40, output)

        def stays(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP + 0x40

        for name, head, mutation in (
            # W1: the walk checks no register write in a delay slot: F owes its entry $sp.
            ("W1-a-register-sp-write-in-a-slot-is-not-checked", "none", {"codegen.py": (
                "if _loads_foreign_sp(slot, regs, slots) or _writes_sp_from_registers(slot, before):",
                "if _loads_foreign_sp(slot, regs, slots):")}),
            # W2: a register write leaves no exit to the guest, as before #3576.
            ("W2-a-register-sp-write-keeps-the-contract", "none", {"codegen.py": (
                "        if raises_sp:\n            regs.pop(_HELD_SP, None)",
                "        if False:\n            regs.pop(_HELD_SP, None)")}),
            # W3: a move by a register never leaves the frame, so a write upwards stays.
            ("W3-a-checked-sp-write-above-the-entry-stays-in-the-frame", "owing", {"codegen.py": (
                "if (s->r[29] >= _sp_entry) {{ _sp_kept",
                "if (0) {{ _sp_kept")}),
            # W4: the guest exit's record owes the entry $sp whatever the check says.
            ("W4-a-guest-tail-owes-the-entry-sp", "owing", {"codegen.py": (
                'return f"sr_tail_record(s, {target_expr}, {fn}, _sp_named, _sp_kept); return;{suffix}"',
                'return f"sr_tail_record(s, {target_expr}, {fn}, _sp_entry, 1u); return;{suffix}"')}),
        ):
            self._assert_mutant_fails(
                name, _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head=head),
                (0,), mutation, stays)
        self._assert_mutant_fails(
            "W5-the-interpreter-keeps-the-frame-after-a-register-adjustment",
            _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head="none"), (0,),
            {"guest_interp.c": ("const SrRegisterSpWrite write = register_sp_write(opcode);",
                                "const SrRegisterSpWrite write = (register_sp_write(opcode), SR_SP_WRITE_NONE);")},
            lambda r: r[0][0] == 0 and r[0][2].get("v1") == _PROBE_SP,
            codegen_args=("--omit-aot=0x00001010",),
        )

    def test_an_alloca_by_register_keeps_the_restore_of_its_frame(self):
        # Reviews of #3589: an alloca's `subu sp, sp, t8` is an ordinary frame adjustment, so
        # F's tail into P keeps F's restore, with and without the stack census. At 63a8860
        # the subu was a checked register write and read as a switch; at 6cbb327 it was a
        # guest exit, so the census left F unwrapped and nothing restored it. Both ended at
        # P's write-back, _PROBE_SP - 0x30. A title has this shape: a VLA function whose
        # jump-table switch is a computed tail to its cases.
        for census in (False, True):
            args = ("--stack-census",) if census else ()
            for reach in ("j", "switch"):
                with self.subTest(census=census, reach=reach):
                    generated, results = self._probe(
                        _an_alloca_by_register_then_its_frame_handed_on(reach=reach), (0,),
                        codegen_args=args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x57, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                    body = generated[generated.index("void f_00001010(CpuState *s) {"):]
                    body = body[:body.index("\n}")]
                    self.assertNotIn("_sp_load", body, "the alloca is not checked")
                    if not census:
                        self.assertIn("_sp_entry, 1u", body, "F records its entry $sp")

        def released(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP

        # A1: an alloca's subu is a register write of $sp, as at 6cbb327 (and, checked as a
        # load, at 63a8860).
        alloca_is_a_write = {"codegen.py": (
            "            and not (rs(w) == 29 and w & 0x3F in (0x22, 0x23)))",
            "            and True)")}
        for census, reach in ((False, "switch"), (True, "j")):
            self._assert_mutant_fails(
                f"A1-an-alloca-subu-is-a-register-sp-write-census-{census}",
                _an_alloca_by_register_then_its_frame_handed_on(reach=reach), (0,),
                alloca_is_a_write, released,
                codegen_args=("--stack-census",) if census else ())

    def test_an_alloca_by_a_negative_register_keeps_the_restore_of_its_frame(self):
        # Third review of #3589 (at b62a3f4): the same alloca written `addu sp, sp, t8` with
        # t8 = -0x10. Static analysis cannot tell it from eh_return's `addu sp, sp, v1`, so it
        # is checked as it runs, and a move down stays in F's frame. At b62a3f4 the check read
        # it as a switch, and the census left F unwrapped with a TAIL that records no restore:
        # both ended at P's write-back, _PROBE_SP - 0x30 (0x09efffd0).
        for census in (False, True):
            args = ("--stack-census",) if census else ()
            for reach in ("j", "switch"):
                with self.subTest(census=census, reach=reach):
                    generated, results = self._probe(
                        _an_alloca_by_register_then_its_frame_handed_on(reach=reach, form="addu"),
                        (0,), codegen_args=args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x57, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                    body = generated[generated.index("void f_00001010(CpuState *s) {"):]
                    body = body[:body.index("\n}")]
                    self.assertIn("if (s->r[29] >= _sp_entry) { _sp_kept", body,
                                  "the move is checked on its own terms")
                    self.assertIn("_sp_named, _sp_kept", body, "F's TAIL carries the verdict")

        def released(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP

        # A3: a move by a register gets a load's verdict, as at b62a3f4.
        full_verdict = {"codegen.py": ("    if adjust:\n", "    if False:\n")}
        # A4: the census keeps its static verdict for such a body, as at b62a3f4.
        census_static = {"codegen.py": (
            "sp_kept = bool(guest_exits) and (not stack_census or any(",
            "sp_kept = bool(guest_exits) and (not stack_census or False and any(")}
        for name, mutation, census, reach in (
                ("A3-a-register-move-gets-a-loads-verdict", full_verdict, False, "j"),
                ("A3-a-register-move-gets-a-loads-verdict", full_verdict, True, "switch"),
                ("A4-the-census-keeps-the-static-verdict", census_static, True, "j"),
                ("A4-the-census-keeps-the-static-verdict", census_static, True, "switch")):
            self._assert_mutant_fails(
                f"{name}-census-{census}-{reach}",
                _an_alloca_by_register_then_its_frame_handed_on(reach=reach, form="addu"), (0,),
                mutation, released, codegen_args=("--stack-census",) if census else ())

    def test_a_subu_of_a_negative_register_above_the_entry_leaves_the_frame(self):
        # #3858: `subu sp, sp, t8` with t8 = -0x60 makes the same move as #3576's
        # `addu sp, sp, t8` with t8 = 0x60: 0x40 above F's entry $sp, then a tail into G's live
        # frame. The walk knows t8, by `addiu` or by `lui`/`ori`, so the subu is a register
        # write of $sp, checked as a load is. Before (main 14df41b) it was read as an
        # alloca: F owed its entry $sp and its record came first, v1 = 0x09f00020; the census
        # wrapped F and restored its entry $sp, 0x09f00000. Each form ends where the `addu`
        # does, with and without the census, with and without an owing head.
        for census in (False, True):
            args = ("--stack-census",) if census else ()
            for head in ("none", "owing"):
                _generated, results = self._probe(
                    _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head=head),
                    (0,), codegen_args=args)
                control = results[0][2].get("v1")
                if not census:
                    self.assertEqual(control, _PROBE_SP + 0x40, results[0][1])
                for form in ("subu", "subu-lui"):
                    with self.subTest(form=form, head=head, census=census):
                        generated, results = self._probe(
                            _a_register_sp_write_above_the_entry_then_a_live_frame_tail(
                                head=head, form=form), (0,), codegen_args=args)
                        rc, output, fields = results[0]
                        self.assertEqual(rc, 0, output)
                        self.assertEqual(fields.get("v0"), 0x5B, output)
                        self.assertEqual(fields.get("v1"), control, output)
                        f = 0x1010 if head == "none" else 0x1018
                        body = generated[generated.index(f"void f_{f:08x}(CpuState *s) {{"):]
                        body = body[:body.index("\n}")]
                        self.assertIn(
                            "if (s->r[29] < _sp_load || s->r[29] >= _sp_entry) {", body,
                            "F checks its subu as it runs")

        def stays(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP + 0x40

        for name, form, census, mutation in (
            # K1: a subu is an alloca whatever the walk knows of its register, as on main.
            ("K1-a-known-negative-subu-is-an-alloca", "subu", False, {"codegen.py": (
                "and regs.get(_KNOWN + rt(w), 0) & 0x80000000 != 0)", "and False)")}),
            ("K1-a-known-negative-subu-is-an-alloca", "subu", True, {"codegen.py": (
                "and regs.get(_KNOWN + rt(w), 0) & 0x80000000 != 0)", "and False)")}),
            # K2: the walk skips a body whose only $sp write is a subu.
            ("K2-the-walk-skips-a-subu-only-body", "subu", False, {"codegen.py": (
                "            or _may_raise_sp_by_a_known_register(elf, insns)):",
                "            or False):")}),
            # K3: `addiu` gives no known value.
            ("K3-addiu-gives-no-known-value", "subu", False, {"codegen.py": (
                "known = (source + s16(w)) & 0xFFFFFFFF", "known = None")}),
            # K4: `lui` gives no known value.
            ("K4-lui-gives-no-known-value", "subu-lui", False, {"codegen.py": (
                "known = (w & 0xFFFF) << 16", "known = None")}),
            # K5: `ori` drops its source's known bits: t8 reads as 0xffa0, positive.
            ("K5-ori-drops-its-source", "subu-lui", False, {"codegen.py": (
                "known = source | (w & 0xFFFF)", "known = w & 0xFFFF")}),
        ):
            self._assert_mutant_fails(
                f"{name}-census-{census}",
                _a_register_sp_write_above_the_entry_then_a_live_frame_tail(head="none", form=form),
                (0,), mutation, stays, codegen_args=("--stack-census",) if census else ())

    def test_an_alloca_by_a_register_the_walk_no_longer_knows_keeps_its_restore(self):
        # #3858: t8 is -0x10, then `ori t8, a0, 0x10`, a value the walk does not know, then the
        # alloca's `subu sp, sp, t8` (t8 = 0x10 at run time). Or t8 is -0x10 on one path and
        # 0x10 on the other, which runs (review of #3873). The subu is an alloca, so F keeps
        # its restore with and without the census, and nothing is checked.
        for census in (False, True):
            args = ("--stack-census",) if census else ()
            for reach in ("j", "switch"):
                for form in ("subu-stale", "subu-join"):
                    with self.subTest(census=census, reach=reach, form=form):
                        generated, results = self._probe(
                            _an_alloca_by_register_then_its_frame_handed_on(
                                reach=reach, form=form), (0,), codegen_args=args)
                        rc, output, fields = results[0]
                        self.assertEqual(rc, 0, output)
                        self.assertEqual(fields.get("v0"), 0x57, output)
                        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                        body = generated[generated.index("void f_00001010(CpuState *s) {"):]
                        body = body[:body.index("\n}")]
                        self.assertNotIn("_sp_load", body, "the alloca is not checked")

        def released(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP

        # K8: the walk decides the subu by what it knows on its first visit, before the meet.
        first_visit = {"codegen.py": (
            "        before = fixed(1, addr, regs)",
            "        fixed(1, addr, regs); before = regs")}
        for census in (False, True):
            self._assert_mutant_fails(
                f"K8-a-subu-decided-before-the-meet-census-{census}",
                _an_alloca_by_register_then_its_frame_handed_on(reach="j", form="subu-join"),
                (0,), first_visit, released, codegen_args=("--stack-census",) if census else ())

        # K6: a register keeps the value the walk knew after a word overwrites it.
        stale = {"codegen.py": ("        regs.pop(_KNOWN + reg, None)\n", "")}
        for census, reach in ((False, "j"), (True, "switch")):
            self._assert_mutant_fails(
                f"K6-an-overwritten-register-keeps-its-known-value-census-{census}",
                _an_alloca_by_register_then_its_frame_handed_on(reach=reach, form="subu-stale"),
                (0,), stale, released, codegen_args=("--stack-census",) if census else ())

    def test_a_partial_alloca_free_by_a_known_negative_subu_keeps_the_restore(self):
        # #3858, review of 0c2b9a2: F allocates 0x20 and frees 0x10 of it, by `subu sp, sp, t8`
        # with t8 = -0x10 or by `addu sp, sp, t8` with t8 = 0x10, then hands its frame to P.
        # The free stays in F's frame, so F keeps its restore whichever form, direct or
        # computed, with and without the census. At 0c2b9a2 the census kept the subu's static
        # verdict: F was unwrapped and its TAIL recorded no restore, so the subu form ended at
        # P's write-back, _PROBE_SP - 0x30, where the addu form ended at _PROBE_SP.
        for census in (False, True):
            args = ("--stack-census",) if census else ()
            for reach in ("j", "switch"):
                for form in ("addu-free", "subu-free"):
                    with self.subTest(census=census, reach=reach, form=form):
                        _generated, results = self._probe(
                            _an_alloca_by_register_then_its_frame_handed_on(
                                reach=reach, form=form), (0,), codegen_args=args)
                        rc, output, fields = results[0]
                        self.assertEqual(rc, 0, output)
                        self.assertEqual(fields.get("v0"), 0x57, output)
                        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

        def released(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP

        # K7: a checked subu keeps the census's static verdict, as at 0c2b9a2.
        static = {"codegen.py": (
            "_adjusts_sp_by_register(read32(elf, a)) or _subtracts_from_sp(read32(elf, a))",
            "_adjusts_sp_by_register(read32(elf, a))")}
        for reach in ("j", "switch"):
            self._assert_mutant_fails(
                f"K7-a-checked-subu-keeps-the-census-static-verdict-{reach}",
                _an_alloca_by_register_then_its_frame_handed_on(reach=reach, form="subu-free"),
                (0,), static, released, codegen_args=("--stack-census",))

    def test_a_switch_after_an_owing_head_keeps_the_stack_it_loaded(self):
        # #1949's limit 2 (#1935): H owes its entry $sp and its record comes first in the
        # chain; F's $sp load then leaves F's frame downwards, a context switch. Before
        # (base 9b69a1d27) the drain raised the switched $sp back to H's record natively
        # (v1=0x09f00000); the switch voids every restore recorded before it.
        h, f = 0x1010, 0x1018
        shapes = (
            ("tail", "j", (None, h, f, f + 0x14)),
            ("return", "j", (None, h, f)),
            ("tail", "computed", (None, 0x1020, 0x1020 + 0x14)),
            ("computed", "computed", (None, 0x1020, 0x1020 + 0x14, 0x1020 + 0x24)),
            ("computed", "j", (None, f + 0x14, f + 0x24)),
        )
        for way_out, reach, omitted_set in shapes:
            for omitted in omitted_set:
                codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
                with self.subTest(way_out=way_out, reach=reach, omitted=omitted):
                    _generated, results = self._probe(
                        _an_owing_head_into_a_switch_to_a_lower_stack(
                            way_out=way_out, reach=reach),
                        (0,), codegen_args=codegen_args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x5A, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP - 0x60, output)

        def raised(r):
            return r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP

        mutants = (
            # S1: the drain keeps the restore recorded before a release.
            ("S1-a-release-record-keeps-the-earlier-restore", "tail", "j", (), {
                "guest_interp.c": (
                    "if (next.has_restore & SR_TAIL_RELEASES) sr_tail_chain_release(&chain, next.release_sp);",
                    "(void)0;")}),
            # S2: generated code's check records "owes nothing", as before #1935's limit 2.
            ("S2-a-checked-sp-load-out-of-the-frame-owes-nothing", "tail", "j", (), {
                "codegen.py": ("|| s->r[29] >= _sp_entry) {{ _sp_kept = SR_TAIL_RELEASES;",
                               "|| s->r[29] >= _sp_entry) {{ _sp_kept = 0u;")}),
            # S3: a guest exit that returns says nothing to the drain.
            ("S3-a-returning-guest-exit-keeps-the-earlier-restore", "return", "j", (), {
                "codegen.py": ('return "sr_tail_note_exit(_sp_kept, _sp_named); return;"',
                               'return "return;"')}),
            # S4: the drain ignores a body that returned out of its frame.
            ("S4-the-drain-ignores-a-returned-release", "return", "j", (), {
                "guest_interp.c": ("if (sr_tail_transfer.released) {", "if (0) {")}),
            # S5: a computed step's segment that ends after a release says nothing.
            ("S5-a-segment-ending-after-a-release-says-nothing", "tail", "computed", (), {
                "guest_interp.c": ("    if (chain.released) {", "    if (0) {")}),
            # S6: a segment hands on a computed transfer without its release.
            ("S6-a-segment-hands-on-without-its-release", "computed", "computed", (), {
                "guest_interp.c": ("(chain.released ? SR_TAIL_RELEASES : 0u)", "0u")}),
            # S7: an interpreted TAIL step records "owes nothing" after leaving its frame.
            ("S7-an-interpreted-tail-step-out-of-its-frame-owes-nothing", "tail", "j",
             ("--omit-aot=0x00001018",), {
                 "guest_interp.c": ("loaded_sp ? SR_TAIL_RELEASES : SR_TAIL_OWES",
                                    "loaded_sp ? 0u : SR_TAIL_OWES")}),
            # S8: an interpreted TAIL step that returns out of its frame says nothing.
            ("S8-an-interpreted-tail-step-return-says-nothing", "return", "j",
             ("--omit-aot=0x00001018",), {
                 "guest_interp.c": (
                     "if (tail_step && loaded_sp) sr_tail_note_exit(SR_TAIL_RELEASES, release_sp);",
                     "(void)loaded_sp;")}),
        )
        for name, way_out, reach, codegen_args, mutation in mutants:
            self._assert_mutant_fails(
                name, _an_owing_head_into_a_switch_to_a_lower_stack(way_out=way_out, reach=reach),
                (0,), {**mutation, "recomp.c": _OBSERVE_DRAIN}, raised, codegen_args=codegen_args)

    def test_a_load_above_the_entry_after_an_owing_head_keeps_the_later_restore(self):
        # #1949's limit 2 (#1935): H owes its entry $sp and its record comes first; F's $sp
        # load leaves its frame upwards, and G's record of the stack F loaded is the one
        # PIECE's write-back needs. Before (base 9b69a1d27) H's record shadowed G's and
        # PIECE's write-back, 0x20 below, reached H's caller (v1=0x09f00020).
        for omitted in (None, 0x1010, 0x1018, 0x102C):
            codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
            with self.subTest(omitted=omitted):
                _generated, results = self._probe(
                    _a_load_above_the_entry_then_a_live_frame_tail(head="owing"), (0,),
                    codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5B, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP + 0x40, output)
        # S9: the drain keeps the restore recorded before a release.
        self._assert_mutant_fails(
            "S9-a-release-record-keeps-the-earlier-restore-upwards",
            _a_load_above_the_entry_then_a_live_frame_tail(head="owing"), (0,),
            {"recomp.c": _OBSERVE_DRAIN, "guest_interp.c": (
                "if (next.has_restore & SR_TAIL_RELEASES) sr_tail_chain_release(&chain, next.release_sp);",
                "(void)0;")},
            lambda r: r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP + 0x20,
        )

    def test_a_coroutine_switch_from_a_yield_resumes_on_the_other_stack(self):
        # A real shape of #1949's limit 2 (#1935): a cooperative yield hands its live frame
        # to a swapcontext-style SWITCH, which loads the resumed coroutine's $sp and returns
        # into it. Before (base 9b69a1d27) the drain raised $sp back to H's record natively
        # (v1=0x09f00000), and an interpreted H restored its entry $sp after the
        # continuation. Native, H interpreted (a linked call's continuation) and SWITCH
        # interpreted (a TAIL step's return) agree.
        for omitted in (None, 0x1010, 0x1030):
            codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
            with self.subTest(omitted=omitted):
                _generated, results = self._probe(
                    _a_coroutine_switch_from_a_yield(), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5C, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP - 0x120, output)

        def raised(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP - 0x120

        # S10: an interpreted caller's continuation restores its entry $sp after a release.
        self._assert_mutant_fails(
            "S10-an-interpreted-continuation-ignores-a-release",
            _a_coroutine_switch_from_a_yield(), (0,),
            {"guest_interp.c": ("const int released = sr_tail_transfer.released != 0u &&",
                                "const int released = 0 &&")},
            raised, codegen_args=("--omit-aot=0x00001010",))
        # S11: dispatch clears a continuation's release before the interpreter reads it.
        self._assert_mutant_fails(
            "S11-dispatch-clears-a-continuations-release",
            _a_coroutine_switch_from_a_yield(), (0,),
            {"recomp.c": ("if (drain == SR_DRAIN_CHAIN && "
                          "!(call_boundary != NULL && call_boundary->continuation))",
                          "if (drain == SR_DRAIN_CHAIN)")},
            raised, codegen_args=("--omit-aot=0x00001010",))

    def test_stack_coroutines(self):
        for kind, above in (("single", False), ("single", True), ("nested", False),
                            ("nested-low", False), ("alternating", False), ("deep", False),
                            ("finish", False)):
            words = _stack_coroutines(kind, above=above)
            sites = (0x1010, _RESUME, _BODY, _YIELD, _SAVE, _LOAD, _SWAP)
            if kind == "deep":
                sites += (_DEEP, _DEEP + 32)
            for omitted in (None, *sites):
                with self.subTest(kind=kind, above=above, omitted=omitted):
                    args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
                    rounds = (16, 2048)
                    _, results = self._probe(words, rounds, codegen_args=args)
                    for n, (rc, output, fields) in zip(rounds, results, strict=True):
                        self.assertEqual(rc, 0, output)
                        self.assertEqual(fields["fatal"], 0, output)
                        self.assertEqual(fields["v1"], _PROBE_SP, output)
                        self.assertEqual(fields["r26"], 0, output)
                        self.assertEqual(fields["v0"], n // 2 if kind == "finish" else n, output)
                        self.assertEqual(fields["r9"], n // 2 if kind == "finish" else 0, output)
                        self.assertEqual(fields["saved"], int(kind != "finish"), output)
                        count = 2 * n if kind.startswith("nested") else n + 7 if kind == "alternating" else 0
                        self.assertEqual(fields["r8"], count, output)
                    self.assertEqual(results[0][2]["native_bytes"], results[1][2]["native_bytes"])

    def test_stack_coroutine_lifetime(self):
        words = _stack_coroutines("single")
        for mode, entry in (("stack-callback", _SAVE), ("stack-callback", 0x1380), ("stack-lane", 0x1380)):
            _, [(rc, output, fields)] = self._probe(words, (16,), mode=(mode, hex(entry)))
            self.assertIn("PARKED suspended-stack", output)
            if entry == _SAVE:
                self.assertIn("CALLBACK returned", output)
                self.assertEqual((rc, fields["fatal"], fields["v0"]), (0, 0, 16), output)
            else:
                self.assertIn("AOT_RETURN_TARGET_MISMATCH: linked call at 0x00001388", output)
                self.assertNotIn("CALLBACK returned", output)
        # pspautotests cpu_alu/branch_link_ra and cpu_branch2 cover link timing.
        # Reading the PC with jal, bal or bgezall must leave the restored stack parked.
        for pc_read in (0, _jal(_LOAD + 8), 0x04110001, 0x04130001):
            words = _stack_coroutines("stray", above=True, pc_read=pc_read)
            for args in ((), ("--omit-aot=0x00001500",)):
                with self.subTest(pc_read=hex(pc_read), args=args):
                    _, [(_, output, fields)] = self._probe(words, (16,), codegen_args=args)
                    self.assertEqual((fields["fatal"], fields["saved"], fields["r26"]), (1, 1, 0), output)
                    self.assertIn("AOT_RETURN_TARGET_MISMATCH: linked call at 0x00001128", output)
                    self.assertIn("target was 0x00001800", output)
        _, [(rc, output, fields)] = self._probe(_stack_coroutines("reuse"), (16,))
        self.assertEqual((rc, fields["fatal"], fields["v0"], fields["saved"]), (0, 0, 1, 0), output)

    def test_stack_coroutine_mutants(self):
        mismatch = "AOT_RETURN_TARGET_MISMATCH"
        for name, kind, old, new, stop in (
            ("higher-stack-wins", "nested", "call->call_sp < sr_aot_return_boundaries[best - 1u].call_sp",
             "0", mismatch),
            ("discard-the-yield", "single", "if (!suspend_stack(s, first, depth))", "if (0)", mismatch),
            ("forget-the-outer-calls", "deep", "i + 1u < saved->count", "i < 0u", mismatch),
            ("storage-full", "single", "size_t room = SR_RESUME_MAX_FRAMES;", "size_t room = 1;",
             "AOT_SUSPENDED_STACK_UNAVAILABLE"),
        ):
            with self.subTest(name=name):
                self._assert_mutant_fails(
                    name, _stack_coroutines(kind), (16,), {"recomp.c": (old, new)},
                    lambda r, stop=stop: stop in r[0][1])
        self._assert_mutant_fails(
            "same-pc-other-stack", _stack_coroutines("alternating"), (16,),
            {"recomp.c": ("p->calls[p->count - 1u].sp == sp", "(p->next || p->calls[p->count - 1u].sp == sp)")},
            lambda r: r[0][2].get("r26", 0) != 0)
        self._assert_mutant_fails(
            "reuse-keeps-the-old-stack", _stack_coroutines("reuse"), (16,),
            {"recomp.c": ("if (suspended) forget_reused_stacks(s);", "")},
            lambda r: r[0][2].get("saved") == 1)
        self._assert_mutant_fails(
            "wrong-pc-on-saved-stack", _stack_coroutines("stray", above=True), (16,),
            {"recomp.c": ("p->calls[p->count - 1u].pc == actual_target", "1")},
            lambda r: r[0][2].get("v0") == 16)
        self._assert_mutant_fails(
            "interpreter-loses-swap", _stack_coroutines("single"), (16,),
            {"recomp.c": ("depth > floor && switched_stack(", "0 && switched_stack(")},
            lambda r: mismatch in r[0][1], codegen_args=("--omit-aot=0x00001600",))
        self._assert_mutant_fails(
            "callback-crosses-floor", _stack_coroutines("single"), (16,),
            {"recomp.c": ("!sr_aot_return_boundary_scopes_live && !sr_guest_lane_hold.held", "1")},
            lambda r: "linked call at 0x00001388" not in r[0][1] and mismatch in r[0][1],
            mode=("stack-callback", "0x1380"))

    def test_stack_coroutine_shared_live_pc(self):
        # Three calls at the same site. The guest restores the outermost pair.
        words = _probe_program([
            _addiu(_SP, _SP, -16), _sw(_RA, 0, _SP),
            _i(4, _A0, 0, 7), _addiu(_A0, _A0, -1),
            _jal(0x1010), _NOP,                                # 0x1020
            _addiu(_V0, _V0, 1), _lw(_RA, 0, _SP), _jr(_RA), _addiu(_SP, _SP, 16),
            _jal(0x1048), _NOP, _NOP, _NOP,                    # 0x1038
            _addiu(_T8, _SP, 48), _sw(_T8, 4, _SP), _lw(_SP, 4, _SP),
            _ori(_RA, 0, 0x1028), _jr(_RA), _NOP,
        ])
        _, [(rc, output, fields)] = self._probe(words, (3,))
        self.assertEqual((rc, fields["v0"], fields["v1"]), (0, 1, _PROBE_SP), output)
        self._assert_mutant_fails(
            "innermost-pc", words, (3,), {"recomp.c": ("if (call->call_sp == s->r[29]) {", "if (1) {")},
            lambda r: r[0][2].get("v0") == 3)

    def test_a_scheduler_resuming_a_coroutine_returns_from_each_switch(self):
        # Each `jr a1` of SWAP back onto SCHED's resume PC is SCHED's `jal SWAP` returning.
        # Before, dispatch ran it as a TAIL step nested in CO's frames, and the interpreter's
        # linked call of SWAP from CO's continuation was a wall no unwind could cross: SCHED's
        # call ended at a return target it did not expect (AOT_RETURN_TARGET_MISMATCH). Every
        # tier now completes n resumes in constant native depth, SWAP interpreted included.
        iterations = (16, 2048)
        for omitted in (None, _CORO_SCHED, _CORO_SWAP, _CORO_BODY):
            codegen_args = () if omitted is None else (f"--omit-aot=0x{omitted:08x}",)
            with self.subTest(omitted=omitted):
                _generated, results = self._probe(
                    _a_scheduler_resuming_a_coroutine(), iterations, codegen_args=codegen_args)
                for (rc, output, fields), n in zip(results, iterations, strict=True):
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), n, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                growth = results[1][2]["native_bytes"] - results[0][2]["native_bytes"]
                self.assertLess(growth, self._TAIL_BOUND, f"each switch nests: {results}")
        # S12: a computed transfer onto a live call's resume PC runs as a nested TAIL step:
        # each switch back nests the scheduler's continuation one level deeper.
        self._assert_mutant_fails(
            "S12-a-tail-onto-a-live-resume-pc-is-not-a-return",
            _a_scheduler_resuming_a_coroutine(), iterations,
            {"recomp.c": ("if (sr_aot_return_boundary_capture_tail_return(s, target)) return;",
                          "(void)0;")},
            lambda r: (r[0][0] != 0 or r[1][0] != 0 or r[1][2]["native_bytes"]
                       - r[0][2]["native_bytes"] >= self._TAIL_BOUND))
        # S13: the interpreter's linked call is a wall: SWAP's switch back cannot unwind it.
        self._assert_mutant_fails(
            "S13-an-interpreted-linked-call-is-a-wall",
            _a_scheduler_resuming_a_coroutine(), iterations,
            {"guest_interp.c": ("boundary == NULL || boundary->site_boundary);", "0);")},
            lambda r: r[0][0] != 0 or r[1][0] != 0)

    def test_a_call_site_drains_before_the_caller_goes_on(self):
        _generated, results = self._probe(_call_into_a_live_frame_tail(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x157, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def _assert_mutant_fails(self, name, words, iterations, mutate, check, codegen_args=(),
                             vector=None, timeout=120, may_end=frozenset(), mode=()):
        """Build and run a mutant; it is killed only when ``check`` holds on runs that ended
        for a semantic reason: the probe finished (rc 0) or the runtime stopped by name
        (rc 1). A hang (rc -1, PROBE_NO_STOP), any other signal or abort, or a probe setup
        code is WRONG_REASON, never a kill, unless the mutant's semantic is itself that
        ending: ``may_end`` names it, "hang" (a run that never stops, the bug the fix ended)
        or "crash" (the host stack fault an overrun past a removed stack check produces,
        after the probe saw a frame pass the window low: a fault before that is WRONG_REASON)."""
        unknown = set(may_end) - {"hang", "crash"}
        if unknown:
            raise AssertionError(f"unsupported mutant ending(s): {sorted(unknown)}")
        if mutate.get("recomp.c") == _OBSERVE_DRAIN:
            with scratch_dir.TemporaryDirectory(prefix="drain_") as tmp:
                exe, output = _build_depth_probe(words, Path(tmp), mutate={"recomp.c": _OBSERVE_DRAIN},
                                                 codegen_args=codegen_args)
                self.assertIsNotNone(exe, output)
                for n in iterations:
                    rc, output, fields = _run_depth_probe(exe, n)
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields["drain"], fields["v1"], output)
        with scratch_dir.TemporaryDirectory(prefix="depth_mutant_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(words, work, mutate=mutate, codegen_args=codegen_args,
                                             vector=vector)
            self.assertIsNotNone(exe, f"{name}: MUTANT_BUILD_FAILED (not a semantic kill)\n{output}")
            results = [_run_depth_probe(exe, n, *mode, timeout=timeout) for n in iterations]
        self._judge_mutant(name, results, check, may_end)

    def _assert_mutants_fail_at_once(self, *mutants):
        """``_assert_mutant_fails`` for each mutant (a dict of its arguments), with every build
        and run of them under way at the same time, then each judged in order exactly as
        ``_assert_mutant_fails`` judges it. For mutants whose kill is a run that never stops,
        each waited out for its whole timeout (#3932)."""
        for mutant in mutants:
            unknown = set(mutant.get("may_end", ())) - {"hang", "crash"}
            if unknown:
                raise AssertionError(f"unsupported mutant ending(s): {sorted(unknown)}")

        def build_and_run(mutant):
            with scratch_dir.TemporaryDirectory(prefix="depth_mutant_") as tmp:
                exe, output = _build_depth_probe(
                    mutant["words"], Path(tmp), mutate=mutant["mutate"],
                    codegen_args=mutant.get("codegen_args", ()), vector=mutant.get("vector"))
                if exe is None:
                    return output, None
                return output, [_run_depth_probe(exe, n, timeout=mutant.get("timeout", 120))
                                for n in mutant["iterations"]]

        with ThreadPoolExecutor(max_workers=len(mutants)) as pool:
            outcomes = list(pool.map(build_and_run, mutants))
        for mutant, (output, results) in zip(mutants, outcomes, strict=True):
            name = mutant["name"]
            self.assertIsNotNone(results, f"{name}: MUTANT_BUILD_FAILED (not a semantic kill)\n{output}")
            self._judge_mutant(name, results, mutant["check"], mutant.get("may_end", frozenset()))

    def _judge_mutant(self, name, results, check, may_end):
        """The kill rule of ``_assert_mutant_fails``, over one mutant's finished runs."""
        for rc, run_output, _fields in results:
            hung = rc == -1 and run_output.startswith("PROBE_NO_STOP")
            if rc in (0, 1) or (hung and "hang" in may_end):
                continue
            if "crash" in may_end and _is_host_stack_fault(rc):
                if _PAST_WINDOW not in run_output:
                    self.fail(f"{name}: WRONG_REASON (the host stack faulted before any frame "
                              f"passed the window low: rc={rc})\n{run_output}")
                continue
            if not hung and "crash" in may_end:
                self.fail(f"{name}: WRONG_REASON (the run crashed for a reason other than the "
                          f"host stack fault an overrun produces: rc={rc})\n{run_output}")
            self.fail(f"{name}: WRONG_REASON (the run neither finished nor stopped by name: "
                      f"rc={rc})\n{run_output}")
        self.assertTrue(check(results), f"{name}: MUTANT_SURVIVED {results}")
        print(f"{name}: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    # --- longjmp: a guest return into the body of a live frame --------------------------

    def test_longjmp_returns_into_the_live_setjmp_frame(self):
        # F's setjmp returns a second time, with longjmp's value, in F's live frame, and F
        # returns to the harness with its frame released. Before: longjmp's generated return
        # restored its own entry $sp over the one it loaded, and no live linked call resumes
        # at the setjmp return, so the run stopped at AOT_RETURN_TARGET_MISMATCH.
        generated, results = self._probe(_longjmp_into_live_frame(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x107, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertGreater(fields.get("unwinds", 0), 0, output)
        body = generated[generated.index("void f_00001070(CpuState *s) {"):]
        body = body[:body.index("\n}")]
        # longjmp checks its $sp load (#1935) and tells the drain that it left its frame,
        # but no exit restores its entry $sp over the one it loaded.
        self.assertNotIn("s->r[29] = _sp_entry", body, "longjmp's exits restore its entry $sp")
        self.assertIn("sr_tail_note_exit(_sp_kept, _sp_named); return;", body)

    def test_switch_case_chaining_to_a_loaded_sp_leaves_the_callers_sp(self):
        # Each case is an entry entered at the alloca-lowered $sp. Before: CASE owed that
        # $sp as its entry SP, the chain drain applied it after EXIT had returned, and F's
        # caller came back with its $sp too low and read its saved $ra from the wrong slot.
        for reach in ("j", "fall", "computed"):
            with self.subTest(reach=reach):
                generated, results = self._probe(_alloca_switch_chain(reach=reach), (0, 1))
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x56, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                rc, output, fields = results[1]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                body = generated[generated.index("void f_00001010(CpuState *s) {"):]
                body = body[:body.index("\n}")]
                self.assertIn("_sp_entry, 1u", body, "F records its entry $sp at the switch")

    def test_an_interpreted_exit_leaves_the_callers_sp(self):
        # EXIT runs in the interpreter, where no analysis of the generated bodies can see its
        # load: F's own record is what gives F's caller its $sp back.
        _generated, results = self._probe(
            _alloca_switch_chain(reach="j"), (0, 1), codegen_args=("--omit-aot=0x00001054",))
        for rc, output, fields in results:
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_an_alloca_tail_end_leaves_the_callers_sp(self):
        # F's epilogue is an entry reached from F with the alloca freed. Before: F counted as
        # a longjmp and recorded nothing, TAIL's return wrote back the $sp it was entered at
        # over the one its own slot released, and F's caller came back $sp too low.
        generated, results = self._probe(_alloca_tail_end(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x57, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_an_alloca_tail_end_leaves_the_callers_sp_under_the_census(self):
        # The census wrapper of F restores after its own drain, so the chain ends at F's
        # caller's $sp here too.
        _generated, results = self._probe(_alloca_tail_end(), (0,),
                                          codegen_args=("--stack-census",))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x57, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_load_on_another_path_keeps_the_entry_sp_of_this_one(self):
        for computed in (False, True):
            with self.subTest(computed=computed):
                _generated, results = self._probe(
                    _balanced_with_a_load_on_one_path(computed=computed), (0, 1))
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x56, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                rc, output, fields = results[1]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x57, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_longjmp_mutants_fail_for_their_semantic(self):
        # J1: codegen restores longjmp's entry $sp again: the return no longer reaches F's
        # frame, so the run stops or F's code runs on G's frame.
        self._assert_mutant_fails(
            "J1-longjmp-restores-its-entry-sp", _longjmp_into_live_frame(), (0,),
            {"codegen.py": ("    return frozenset(guest)", "    return frozenset()")},
            lambda r: r[0][0] != 0 or r[0][2].get("v0") != 0x107
            or r[0][2].get("v1") != _PROBE_SP,
        )
        # J2: the runtime does not continue the live frame: the return stops by name.
        self._assert_mutant_fails(
            "J2-no-live-frame-continuation", _longjmp_into_live_frame(), (0,),
            {"recomp.c": ("    if (!index || index > depth) return 0;", "    return 0;")},
            lambda r: "AOT_RETURN_TARGET_MISMATCH" in r[0][1] and r[0][2].get("v0") != 0x107,
        )

    # --- eh_return: a C++ throw returns into a landing pad of a live frame (#3576) ----

    def test_an_eh_return_lands_in_the_catching_frame(self):
        # U's eh_return epilogue returns into F's landing pad L on F's live frame, and F
        # returns to the harness with its frame released. Before (#3576): discovery registers
        # L as a body of its own (the word after F's `j DONE` delay slot), the live-frame
        # continuation's interpreter handed off to it at once, and L's exit restored the $sp
        # it was entered at, F's frame, over the one F's epilogue had released: the harness
        # came back with $sp 0x40 too low.
        omit = lambda addr: (f"--omit-aot=0x{addr:08x}",)
        cases = []
        for seeded in (True, False):
            for computed in (False, True):
                u, words = _eh_return_into_a_landing_pad(computed_call=computed, seeded=seeded)
                cases.append((f"seeded={seeded} computed={computed}", words, ()))
        u, words = _eh_return_into_a_landing_pad()
        cases += [("U interpreted", words, omit(u)),
                  ("T interpreted", words, omit(_EH_T)),
                  ("F interpreted", words, omit(_EH_F))]
        u, words = _eh_return_into_a_landing_pad(seeded=False)
        cases += [("T interpreted, unseeded", words, omit(_EH_T)),
                  ("census, unseeded", words, ("--stack-census",))]
        for name, words, args in cases:
            with self.subTest(name):
                generated, results = self._probe(words, (0,), codegen_args=args, timeout=30)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x107, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertGreater(fields.get("unwinds", 0), 0, output)
                if not args:
                    self.assertIn(f"sr_register(0x{_EH_L:08x}u", generated,
                                  "the landing pad is no longer a body of its own")

    def test_eh_return_mutants_fail_for_their_semantic(self):
        u, words = _eh_return_into_a_landing_pad()
        pad = " " * 45
        owed = f"{pad}.entry_sp = boundary->call_sp,\n{pad}.owes_entry_sp = 1u,\n"
        # E1: the continuation owes nothing, as before #3576: L's exit leaves F's frame.
        self._assert_mutant_fails(
            "E1-continuation-owes-no-sp", words, (0,),
            {"recomp.c": (owed, "")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
        )
        # E2: the continuation owes the $sp the guest restored (F's frame), not the call's.
        self._assert_mutant_fails(
            "E2-continuation-owes-the-resume-sp", words, (0,),
            {"recomp.c": (".entry_sp = boundary->call_sp,", ".entry_sp = boundary->resume_sp,")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
        )

    def test_an_interrupt_word_access_stops_by_name(self):
        # mfic and mtic reach the CPU's interrupt-enable word, which is kernel code's (#5476).
        # In either tier the run stops before the instruction has any effect; the interpreter
        # names it and its PSP record.
        for name, word in (("mfic", 0x70020024), ("mtic", 0x70000026)):
            words = _probe_program([word, _jr(_RA), _NOP])
            for args, stop in (
                    ((), "sr_unimplemented: function 0x00001010: opcode 0x1c at 0x00001010"),
                    (("--omit-aot=0x00001010",),
                     f"INTERRUPT_WORD: {name} at 0x00001010 is kernel code's access to the "
                     "interrupt-enable word, measured (PSP-CPU-EDGES-001)")):
                with self.subTest(name, codegen_args=args):
                    _generated, results = self._probe(words, (0,), codegen_args=args)
                    self.assertEqual(results[0][0], 1, results[0][1])
                    self.assertIn(stop, results[0][1])

    # --- a rethrow: a cleanup pad calls _Unwind_Resume, which returns further out (#4301) ----

    def _run_throw(self, program, *omitted, mode=(), n=0):
        """Build and run one _throw_through_cleanups program with the named bodies interpreted."""
        labels, words = program
        with scratch_dir.TemporaryDirectory(prefix="depth_probe_") as tmp:
            exe, output = _build_depth_probe(
                words, Path(tmp),
                codegen_args=tuple(f"--omit-aot=0x{labels[name]:08x}" for name in omitted))
            self.assertIsNotNone(exe, output)
            return _run_depth_probe(exe, n, *(hex(labels[m]) if m in labels else m for m in mode),
                                    timeout=60)

    def _assert_caught(self, result, v0, *, by_host=False):
        rc, output, fields = result
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), v0, output)
        self.assertEqual(fields.get("sp"), _PROBE_SP, output)
        if not by_host:   # the $sp that F's caller got back, before the caller's own exit hides it
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertGreater(fields.get("unwinds", 0), 0, output)

    def test_a_rethrow_from_a_cleanup_pad_lands_in_the_outer_frame(self):
        # U returns into M's cleanup pad LC, which runs as the rest of M's call. LC calls R,
        # and R's return leaves M for F's landing pad. Before (#4301): M's call was off the
        # boundary stack while LC ran, a dispatch-owned one stood in its place, and the
        # second unwind stopped there: AOT_RETURN_TARGET_MISMATCH, 0x1058 to 0x1028.
        program = _throw_through_cleanups()
        self.assertEqual([program[0][name] for name in ("L", "M1", "LC1", "T", "U", "R1")],
                         [0x1028, 0x1038, 0x1054, 0x1068, 0x1084, 0x10B8])
        for omitted in ((), ("R1",), ("M1",), ("LC1",), ("U",)):
            with self.subTest(interpreted=omitted):
                self._assert_caught(self._run_throw(program, *omitted), 0x117)

    def test_nested_rethrows_reach_the_catching_frame(self):
        three = _throw_through_cleanups(3)
        # The pad's own throw replaces the first exception: a0 = 0x20, straight to L.
        throws = _throw_through_cleanups(pad_throws=True)
        # The same throw lands in M1's frame again, whose second pad then rethrows: M's call
        # is landed in twice, the second time out of its own continuation.
        catches = _throw_through_cleanups(pad_catches=True)
        for name, program, omitted, v0 in (
                ("three levels", three, (), 0x137),
                ("three levels, pads interpreted", three, ("LC1", "LC2", "LC3"), 0x137),
                ("three levels, frames interpreted", three, ("M1", "M2", "M3"), 0x137),
                ("three levels, a resume interpreted", three, ("R2",), 0x137),
                ("the pad throws", throws, (), 0x120),
                ("the pad throws, interpreted", throws, ("LC1",), 0x120),
                ("the pad catches", catches, (), 0x130),
                ("the pad catches, interpreted", catches, ("LC1",), 0x130)):
            with self.subTest(name):
                self._assert_caught(self._run_throw(program, *omitted), v0)

    def test_a_rethrow_lands_in_a_threads_own_entry_frame(self):
        # The host enters F as thread start does, so F's own call is the host's.
        for loops, n, v0 in ((False, 0, 0x117), (True, 50, 0x117)):
            for omitted in ((), ("LC1",)):
                with self.subTest(loops=loops, interpreted=omitted):
                    self._assert_caught(
                        self._run_throw(_throw_through_cleanups(loops=loops), *omitted,
                                        mode=("host-entry", "F"), n=n), v0, by_host=True)
        # An interpreted F that the host enters has no call record to land on: a named stop.
        rc, output, _fields = self._run_throw(_throw_through_cleanups(), "F",
                                              mode=("host-entry", "F"))
        self.assertEqual(rc, 1, output)
        self.assertIn("AOT_RETURN_TARGET_MISMATCH: linked call at 0x00001058", output)

    def test_a_rethrow_with_no_outer_frame_stops_by_name(self):
        # R releases a frame no live call encloses. The stop is the one it always was: it
        # names the call to R.
        program = _throw_through_cleanups(over_release=0x40)
        rc, output, _fields = self._run_throw(program)
        self.assertEqual(rc, 1, output)
        self.assertIn("SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: linked call at 0x00001058 "
                      "resumed at 0x00001060 but its guest jr $ra target was 0x00001028; "
                      "stopping before the AOT continuation", output)

    def test_interrupted_inline_call(self):
        # Project safety rules #6254 and SCHED_SPEC, sched_module_range_busy. F alone, or
        # F -> inline G -> native H. Only F's saved link points into the range under test.
        # The single words after `max` also give $sp a1's value, and each names $sp as an operand, or as its
        # destination in another field than most (#6201): no list of copies holds one.
        unusual = (0x7CBDF804,                                # ins  sp, a1, 0, 32
                   _i(0x30, _SP, _SP, 0),                     # ll   sp, 0(sp)
                   _i(0x26, _SP, _SP, 0),                     # lwr  sp, 0(sp)
                   _i(0, _A1, _SP, _SP << 11 | 0x0B),         # movn sp, a1, sp
                   (0x7C0528E0, 0x7C05E8E0))                  # wsbw a1, a1 and wsbw sp, a1
        for own, restore in ((0, _lw(_SP, 0, _SP)), (0, _addu(_SP, _A1, 0)), (0, _ori(_SP, _A1, 0)),
                             (0, _i(0, _A1, _A1, _SP << 11 | 0x2C)),   # max: no copy, but a new $sp
                             *((0, other) for other in unusual),
                             (-0x400, _NOP), (0x400, _NOP)):
            words = (
                _jal(0x1040), _NOP, _addu(_S0, _RA, 0), _addiu(_SP, _SP, -32),
                _beq(_V0, 0, 0x1010, 0x1010), _ori(_V0, 0, 1), _beq(_A0, 0, 0x1018, 0x1030), _NOP,
                _NOP, _NOP, _jal(0x1040), _NOP,
                _addu(_RA, _S0, 0), _addiu(_SP, _SP, 32), _jr(_RA), _ori(_V0, 0, 7),
                _addu(17, _RA, 0), _addiu(_SP, _SP, -32), _jal(0x1060), _NOP,
                _addu(_RA, 17, 0), _jr(_RA), _addiu(_SP, _SP, 32), _NOP,
                _jr(_RA), _NOP, _jal(0x1008), _NOP, _jal(0x1080), _NOP, _NOP, _NOP,
                _addu(18, _RA, 0), _addiu(_SP, _SP, -32), _jal(0x10A0), _sw(_A1, 0, _SP),
                _addu(_RA, 18, 0), _jr(_RA), _addiu(_SP, _SP, 32), _NOP,
                *([_addu(_T0, _SP, 0), _addiu(_T8, _A1, own), _sw(_T8, 0, _SP),
                   _lw(_SP, 0, _SP), _addu(_T9, _RA, 0), _ori(_RA, 0, 0x10C0), _jr(_RA), _NOP,
                   _addu(_SP, _T0, 0), _addu(_RA, _T9, 0), _jr(_RA), _ori(_V0, 0, 9)] if own else
                  [*(restore if isinstance(restore, tuple) else (restore,)),
                   _ori(_RA, 0, 0x1030), _jr(_RA), _NOP]),
            )
            omit = ("--omit-aot=0x1008", "--omit-aot=0x1040", "--omit-aot=0x10a0")
            with scratch_dir.TemporaryDirectory(prefix="handler_") as tmp:
                exe, output = _build_depth_probe(words, Path(tmp), codegen_args=omit)
                self.assertIsNotNone(exe, output)
                for interrupt in (1, 2, 3, 4, 5):   # 3 and 4: a handler that another one interrupts; 5: after it
                    for deep in (0, 1):
                        with self.subTest(own=own, restore=restore, interrupt=interrupt, deep=deep):
                            rc, output, fields = _run_depth_probe(exe, deep, "handler", str(interrupt))
                            if own:
                                self.assertEqual((rc, fields.get("handler"), fields.get("v0")),
                                                 (0, 9, 7), output)
                                self.assertEqual([fields[k] for k in ("busy", "parked", "other", "after")],
                                                 [deep, deep, 0, 0], output)
                            else:
                                self.assertEqual(rc, 1, output)
                                self.assertIn("AOT_RETURN_TARGET_MISMATCH", output)
                                self.assertIn("0x00001030", output)
                                self.assertNotIn("INTERP_REJECT", output)
            if restore in unusual:
                continue   # the faults below are not about the word that sets $sp
            if own:
                bound = "else if (sp >= scope->interrupted_sp && sp <= scope->interrupted_top) return 1;"
                keep = "sp <= scope->interrupted_top" if own < 0 else "sp >= scope->interrupted_sp"
                self._assert_mutant_fails(
                    f"handler-stack-{own}-counts-as-interrupted", words, (1,),
                    {"recomp.c": (bound, f"else if ({keep}) return 1;")},
                    lambda r: r[0][0] == 1 and "AOT_RETURN_TARGET_MISMATCH" in r[0][1],
                    codegen_args=omit, mode=("handler", "2"))
            else:
                self._assert_mutant_fails(
                    "an-inner-handler-hides-the-outer-one", words, (1,),
                    {"recomp.c": ("scope; scope = scope->previous)", "scope; scope = NULL)")},
                    lambda r: r[0][0] == 1 and "target-not-executable" in r[0][1],   # it ran F to its end
                    codegen_args=omit, mode=("handler", "3"))
                self._assert_mutant_fails(
                    "an-ended-handler-forgets-the-outer-one", words, (1,),
                    {"recomp.c": ("active_scope = scope->previous;", "active_scope = NULL;")},
                    lambda r: r[0][0] == 1 and "AOT_RETURN_TARGET_MISMATCH" not in r[0][1],
                    codegen_args=omit, mode=("handler", "5"))
            if own > 0:
                self._assert_mutant_fails(
                    "unload-forgets-inline-return", words, (1,),
                    {"recomp.c": ("i < calls->count; i++", "i < 0u; i++")},
                    lambda r: r[0][0] == 0 and r[0][2]["busy"] == r[0][2]["parked"] == 0,
                    codegen_args=omit, mode=("handler", "1"))

    def test_an_inline_call_ends_at_its_link_however_it_returns(self):
        # A linked call that the interpreter runs inline, 1 or 1,000 times in a loop. Its record
        # keeps the module that holds the link loaded, so it has to go when the call ends.
        returns = {"jr": (_jr(_RA), _NOP), "j": (_j(0x1030), _NOP), "branch": (_beq(0, 0, 0x10A0, 0x1030), _NOP),
                   "into the delay slot": (_j(0x102C), _NOP),
                   "another activation": (_jal(0x10B0), _NOP, _NOP, _NOP, _j(0x1030), _addiu(_SP, _SP, -16)),
                   "direct after stack change": (_j(0x1030), _addiu(_SP, _SP, -16)),
                   "branch after stack change": (_beq(0, 0, 0x10A0, 0x1030), _addiu(_SP, _SP, -16)),
                   # The call runs again 16 bytes lower, and one jump that frees them ends both.
                   "two calls at once": (_i(0x05, _T8, 0, 4), _NOP, _ori(_T8, 0, 1), _j(0x1028),
                                         _addiu(_SP, _SP, -16), _ori(_T8, 0, 0), _j(0x1030), _addiu(_SP, _SP, 16)),
                   "on another stack": (_jr(_RA), _addiu(_SP, _SP, -16)), "to read the PC": (),
                   "past a call into the slot": (_jal(0x10B0), _NOP, _NOP, _NOP, _j(0x102C), _NOP),
                   "past another call": (_jal(0x10B0), _NOP, _NOP, _NOP, _j(0x1030), _NOP)}
        mutants = {"into the delay slot": ("end_inline_call(pc, s->r[29], heads, 0, NULL);", "(void)0;"),
                   "past another call": ("} else if (transfer.taken) {", "} else if (transfer.taken && transfer.computed) {"),
                   "on another stack": ("if (!ends && (computed || ", "if (0 && (computed || "),
                   "branch after stack change": ("s->r[29], heads, transfer.computed, &delay_sp)", "s->r[29], heads, transfer.computed, NULL)")}
        for name, back in returns.items():
            words = (
                _jal(0x1080), _NOP, _addu(_S0, _RA, 0), _addiu(_SP, _SP, -32), _addu(17, _A0, 0),
                _addu(_FP, _SP, 0), _NOP, _NOP, _NOP, _NOP,
                _jal(0x10A0 if back else 0x1030), _NOP, _addiu(17, 17, -1), _beq(17, 0, 0x1034, 0x1028) | (1 << 26),
                _addu(_SP, _FP, 0), _jal(0x1060), _NOP, _addu(_RA, _S0, 0), _addiu(_SP, _SP, 32),
                _jr(_RA), _ori(_V0, 0, 7), _NOP, _NOP, _NOP,
                _jr(_RA), _NOP, _jal(0x1008), _NOP, _jal(0x10A0), _NOP, _NOP, _NOP,
                _jr(_RA), _ori(_V0, 0, 9), _NOP, _NOP, _NOP, _NOP, _NOP, _NOP, *(back or (_jr(_RA), _NOP)))
            omit = ("--omit-aot=0x1008", "--omit-aot=0x10a0", *(("--omit-aot=0x10b0",) if _jal(0x10B0) in back else ()))
            with scratch_dir.TemporaryDirectory(prefix="inline_") as tmp:
                exe, output = _build_depth_probe(
                    words, Path(tmp), codegen_args=omit)
                self.assertIsNotNone(exe, output)
                for calls in (1, 1000):
                    with self.subTest(returns=name, calls=calls):
                        rc, output, fields = _run_depth_probe(exe, calls, "handler", "1")
                        self.assertEqual((rc, fields.get("handler"), fields.get("v0")), (0, 9, 7), output)
                        # A jump out of a nested call to an older link on another
                        # stack proves neither activation has ended (#6254).
                        expected = (2 * calls, 1, 1) if name == "another activation" else (0, 0, 0)
                        self.assertEqual((fields["links"], fields["busy"], fields["parked"]), expected, output)
            if name in mutants:
                self._assert_mutant_fails(f"inline-call-stays-{name.replace(' ', '-')}", words, (1000,),
                                          {"guest_interp.c": mutants[name]},
                                          lambda r: r[0][0] == 0 and r[0][2]["links"] >= 1000,
                                          codegen_args=omit, mode=("handler", "1"))

    def test_a_rethrow_never_leaves_a_callback(self):
        # The kernel runs M as a callback over a thread whose frame is F's size. The pad's
        # rethrow aims at that interrupted frame, below the callback's floor. An interpreted R
        # ran the thread's landing pad inside the callback, and the thread ran it again.
        program = _throw_through_cleanups()
        site, host = "linked call at 0x00001058", "a host-entered guest body returned to 0x00001028"
        for omitted, stop in (((), site), (("R1",), site), (("LC1", "R1"), host),
                              (("M1", "LC1", "T", "U", "R1", "L"), host)):
            with self.subTest(interpreted=omitted):
                rc, output, _fields = self._run_throw(program, *omitted, mode=("callback", "M1"))
                self.assertEqual(rc, 1, output)
                self.assertIn(f"AOT_RETURN_TARGET_MISMATCH: {stop}", output)
                self.assertIn("0x00001028", output)
        # A callback that catches what it throws goes on, whichever tier runs it.
        for omitted in ((), ("R1",), ("LC1", "R1"), ("F", "M1", "LC1", "T", "U", "R1", "L")):
            with self.subTest("caught in the callback", interpreted=omitted):
                rc, output, fields = self._run_throw(program, *omitted, mode=("callback", "F"))
                self.assertEqual((rc, fields.get("v0")), (0, 0x117), output)

    def test_throwing_in_a_loop_needs_no_more_host_stack(self):
        # Every landing ends the one before it, so 100,000 throws need the stack of three. An
        # interpreted R is the exception: F's rest then runs inside M's call, about 2.5 KB a throw.
        labels, words = _throw_through_cleanups(loops=True)
        for omitted in ((), ("LC1",), ("M1",)):
            args = tuple(f"--omit-aot=0x{labels[name]:08x}" for name in omitted)
            with self.subTest(interpreted=omitted):
                _generated, (few, many) = self._probe(words, (3, 100000), codegen_args=args)
                self._assert_caught(few, 0x117)
                self._assert_caught(many, 0x117)
                self.assertEqual(many[2]["unwinds"], 200000, many[1])
                self.assertEqual(many[2]["native_bytes"], few[2]["native_bytes"], many[1])

    def test_a_pad_may_move_the_boundary_records(self):
        # The pad's destructor nests 4,000 calls, so the records grow into another place while
        # M's call has its continuation. The call's end check must look the record up again.
        program = _throw_through_cleanups(pad_recurses=4000)
        for omitted in ((), ("LC1",), ("M1",)):
            with self.subTest(interpreted=omitted):
                self._assert_caught(self._run_throw(program, *omitted), 0x117)

    def test_rethrow_mutants_fail_for_their_semantic(self):
        # R1: the call is a wall while its frame's pad runs, as before the fix.
        self._assert_mutant_fails(
            "R1-a-continued-call-walls-the-rethrow", _throw_through_cleanups()[1], (0,),
            {"recomp.c": ("    boundary->unwinding = 0u;\n    boundary->flags = 0u;",
                          "    boundary->unwinding = 0u;\n    boundary->dispatch_owned = 1u;")},
            lambda r: r[0][0] == 1 and "linked call at 0x00001058 resumed at 0x00001060 but its "
            "guest jr $ra target was 0x00001028" in r[0][1],
        )
        # R2: a frame is landed in only once: the pad's second landing never runs.
        self._assert_mutant_fails(
            "R2-a-frame-is-landed-in-once", _throw_through_cleanups(pad_catches=True)[1], (0,),
            {"recomp.c": ("    while (boundary->unwinding == 3u &&", "    if (boundary->unwinding == 3u &&")},
            lambda r: r[0][0] != 0 or r[0][2].get("v0") != 0x130,
        )
        # R3: the end check reads the record as it was before the frame ran, as through a pointer
        # to where the records were (whether growing moves them is up to the C library): the
        # second unwind is not seen, and M's call returns as if nothing was thrown.
        call = "    const int result = dispatch_run_interp(s, target, &call, SR_DRAIN_CHAIN);\n"
        self._assert_mutant_fails(
            "R3-the-record-is-not-looked-up-again", _throw_through_cleanups(pad_recurses=4000)[1],
            (0,),
            {"recomp.c": (call, "    const SrAotReturnBoundary before = *boundary;\n" + call +
                          "    *sr_aot_return_boundary_top = before;\n")},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") == 0x0DE0,
        )
        # R4: the continued call does not owe its $sp, so F's caller gets back another one.
        owed = " " * 45 + ".owes_entry_sp = 1u,\n"
        self._assert_mutant_fails(
            "R4-the-continued-call-owes-no-sp", _throw_through_cleanups()[1], (0,),
            {"recomp.c": (owed, owed.replace("1u", "0u"))},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") == 0x117 and r[0][2].get("v1") != _PROBE_SP,
        )
        # R5: the interpreter lets a throw out of a callback, which then runs the interrupted pad.
        labels, words = _throw_through_cleanups()
        self._assert_mutant_fails(
            "R5-an-interpreted-throw-leaves-the-callback", words, (0,),
            {"guest_interp.c": ("((left_frame || set_sp) && sr_aot_return_boundary_in_interrupted_code(",
                                "(0 && sr_aot_return_boundary_in_interrupted_code(")},
            lambda r: "guest jr $ra target was 0x00001028" not in r[0][1],
            codegen_args=(f"--omit-aot=0x{labels['R1']:08x}",), mode=("callback", hex(labels["M1"])),
        )

    def test_an_interpreted_longjmp_reaches_the_setjmp_frame(self):
        # longjmp runs in the interpreter, called by G or tail-called by H. Its `jr $ra` into
        # F's body is guest control flow the interpreter follows; F's own return then goes
        # past the call the interpreter runs for, to the entry's resume, where the frames in
        # between unwind as they do natively. Before (#2016): the interpreter ran on into the
        # entry's continuation, whose `jr $ra` jumped to itself, and the run never stopped.
        interpreted_longjmp = ("--omit-aot=0x00001070",)
        for name, words in (
                ("called", _longjmp_into_live_frame()),
                ("tail-called", _longjmp_into_live_frame(tail_called_plainly=True)),
                ("tail-called-from-alloca", _longjmp_into_live_frame(tail_called_from_alloca=True))):
            with self.subTest(name):
                _generated, results = self._probe(words, (0,), codegen_args=interpreted_longjmp,
                                                  timeout=30)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x107, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertGreater(fields.get("unwinds", 0), 0, output)
        # Both mutants' kill is a run that never stops, each waited out for its 30 s, so they
        # build and run at the same time.
        self._assert_mutants_fail_at_once(
            # L1: the interpreter runs on past its call, as before: the run never stops.
            dict(name="L1-interpreted-return-past-its-call-runs-on",
                 words=_longjmp_into_live_frame(), iterations=(0,),
                 mutate={"guest_interp.c": (
                     "    return sr_aot_return_boundary_encloses_resume(s, target, sp) ||",
                     "    return 0 ||")},
                 check=lambda r: r[0][0] == -1 and r[0][1].startswith("PROBE_NO_STOP"),
                 codegen_args=interpreted_longjmp, timeout=30, may_end={"hang"}),
            # L2: only the innermost live call counts. The entry's call to F lies below the site
            # boundary G's call begins, so F's return is not seen and the interpreter runs on
            # as in L1: the run never stops.
            dict(name="L2-only-the-innermost-call-is-searched",
                 words=_longjmp_into_live_frame(), iterations=(0,),
                 mutate={"recomp.c": (
                     "        if (enclosing->has_resume_pc && enclosing->resume_pc == target &&",
                     "        if (index == sr_aot_return_boundary_depth && enclosing->has_resume_pc &&"
                     " enclosing->resume_pc == target &&")},
                 check=lambda r: r[0][0] == -1 and r[0][1].startswith("PROBE_NO_STOP"),
                 codegen_args=interpreted_longjmp, timeout=30, may_end={"hang"}),
        )

    def test_a_frameless_interpreted_body_returns_from_its_own_inline_call(self):
        # Control: H and K both run in the interpreter, H with no frame. K's return lands at
        # H's entry $sp, where a return out of H would leave it, but at no live call's resume
        # PC: it is K's return to H, which the interpreter follows. A rule keyed on $sp alone
        # would take it for a return past H's call.
        frameless = ("--omit-aot=0x0000102c,0x00001040",)
        _generated, results = self._probe(_frameless_inline_call(), (0,), codegen_args=frameless,
                                          timeout=30)
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x111, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertEqual(fields.get("unwinds", 0), 0, output)

    def test_own_slot_mutant_fails_for_its_semantic(self):
        # S1: reloading the frame's own slot counts as a longjmp again: F records no restore.
        loads_are_foreign = {"codegen.py": (
            "if rt(w) == 29 and (rs(w) != 30 or offset not in slots):", "if rt(w) == 29:")}
        # CASE in the switch chain hands on at the $sp it was entered at and records
        # nothing (sr_tail_record), so the pieces that return for F are the ones that tell.
        # The tail end's only exit is a TAIL, where the run-time check of a load the walk
        # gives the guest owes the same restore (#1935); the stack census keeps the walk's
        # verdict there (it wraps F only when the walk owns its exits), so it is that tier.
        # The scoped arrays function is right with this mutant in every tier since #5991: it
        # holds the epilogue it jumps to, and such a `j` now carries the run-time verdict.
        _generated, results = self._probe(_alloca_tail_end(), (0,), codegen_args=_CENSUS)
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self._assert_mutant_fails(
            "S1-own-slot-is-foreign-tail-end", _alloca_tail_end(), (0,), loads_are_foreign,
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP, codegen_args=_CENSUS)

    def test_scoped_arrays_keep_the_callers_sp_on_both_ways_out(self):
        # The shape of real code: one load frees three arrays, on the way to a shared epilogue
        # that is an entry of its own. Leaving early and leaving through the scope both end
        # at F's caller's $sp.
        _generated, results = self._probe(_scoped_arrays_function(), (0, 2))
        for (rc, output, fields), v0 in zip(results, (0x59, 0x58), strict=True):
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), v0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        # F1: a VFPU word is taken to clobber the registers: the walk loses $fp, F records no
        # restore and the epilogue's own entry $sp reaches the caller.
        # F6: a store below the saved slot is taken to reach it, as a vector store would.
        # Each word stands after the save in the tail end, under the census (see S1).
        for name, word, mutation in (
                ("F6-a-word-store-reaches-the-next-slot", _sw(0, 0x04, _FP),
                 ("width = 16 if op in (0x3D, 0x3E) else 4", "width = 16")),
                ("F1-vfpu-word-clobbers-the-frame", 0xDC00E4E4,       # vpfxs, the identity
                 ("frozenset() if op in _VFPU_OPCODES else frozenset(range(32))",
                  "frozenset(range(32))"))):
            words = _alloca_tail_end(then=word)
            _generated, results = self._probe(words, (0,), codegen_args=_CENSUS)
            rc, output, fields = results[0]
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)
            self._assert_mutant_fails(
                name, words, (0,), {"codegen.py": mutation},
                lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP, codegen_args=_CENSUS)

    def test_a_save_through_a_register_copy_is_the_frames_own(self):
        # `move t8, sp; sw t8, n(fp)` saves the same value as `sw sp, n(fp)`. F2 shows under
        # the stack census, which keeps the walk's verdict at a TAIL (see S1).
        for codegen_args in ((), _CENSUS):
            with self.subTest(census=bool(codegen_args)):
                _generated, results = self._probe(
                    _alloca_tail_end(saved_through_a_copy=True), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x57, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self._assert_mutant_fails(
            "F2-copy-is-not-followed", _alloca_tail_end(saved_through_a_copy=True), (0,),
            {"codegen.py": ("if op == 0x2B and rt(w) in regs:",
                            "if op == 0x2B and rt(w) == 29 and rt(w) in regs:")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
            codegen_args=_CENSUS,
        )

    def test_a_switch_that_rebinds_fp_stays_with_the_guest(self):
        # The saved slot and the load match by base and offset, but $fp names the jmp_buf at
        # the load. The return must leave the $sp longjmp loaded.
        words = _longjmp_into_live_frame(rebinds_fp=True)
        _generated, results = self._probe(words, (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x107, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self._assert_mutant_fails(
            "F3-a-rebound-fp-stays-known", words, (0,),
            {"codegen.py": ("    for reg in written:", "    for reg in written - {30}:")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
        )

    def test_a_piece_on_another_bodys_frame_stays_with_the_guest(self):
        # P releases F's frame. Its own entry $sp is F's lowered one, so a restore of it is
        # wrong whenever nothing before P recorded a restore: both tiers must agree.
        for name, words, codegen_args in (
                ("interpreted head", _piece_on_a_frame_it_did_not_bind(head="direct"),
                 ("--omit-aot=0x00001010",)),
                ("foreign head", _piece_on_a_frame_it_did_not_bind(head="foreign"), ()),
                ("callable head", _piece_on_a_frame_it_did_not_bind(head="computed"), ())):
            with self.subTest(name):
                _generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x56, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_tail_call_into_longjmp_from_a_released_frame_keeps_the_longjmp(self):
        # H releases its frame and tail-calls longjmp, after freeing an alloca or with a
        # plain frame. The plain H records its entry $sp, and longjmp ends the chain above
        # it. Before (#1935): the drain lowered $sp to that record, and the run stopped.
        # Since #1949's limit 2, longjmp's checked load also releases H's record. A piece of
        # H that calls longjmp ("piece") leaves H's chain by unwinding to F's live frame.
        for name, words in (
                ("alloca", _longjmp_into_live_frame(tail_called_from_alloca=True)),
                ("plain", _longjmp_into_live_frame(tail_called_plainly=True)),
                ("piece", _longjmp_into_live_frame(called_from_a_piece=True))):
            with self.subTest(name):
                _generated, results = self._probe(words, (0,))
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x107, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        # R1 (the drain lowers $sp to its restore too) no longer changes these chains: the
        # release voids H's record in "plain" and "alloca", and in "piece" the unwind leaves
        # past the drain's end. A frame freed after a switch still ends a chain above its
        # restore with no load: the next test kills R1 there.

    def test_a_frame_freed_after_a_switch_keeps_the_switched_stack(self):
        # F switches to S and hands P a frame on S; P records its entry $sp and frees the
        # frame, and N writes back S. The chain ends above P's restore, and $sp stays at S.
        p, n = "--omit-aot=0x00001030", "--omit-aot=0x0000103c"
        for codegen_args in ((), (p,), (n,)):
            with self.subTest(omitted=codegen_args):
                _generated, results = self._probe(
                    _a_switch_then_a_live_frame_piece_frees_it(), (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x5D, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP - 0x60, output)
        # R1: the drain lowers $sp to its restore too: F's caller comes back on S - 0x20.
        self._assert_mutant_fails(
            "R1-the-drain-lowers-sp", _a_switch_then_a_live_frame_piece_frees_it(), (0,),
            {"recomp.c": _OBSERVE_DRAIN, "guest_interp.c": (
                "    if (chain.restores && s->r[29] < chain.restore_sp) s->r[29] = chain.restore_sp;",
                "    if (chain.restores) s->r[29] = chain.restore_sp;")},
            lambda r: r[0][0] == 0 and r[0][2]["drain"] == _PROBE_SP - 0x80,
        )

    def test_a_piece_that_frees_an_alloca_keeps_the_heads_restore(self):
        # F owes its entry $sp; P's checked load frees its alloca back to P's entry $sp,
        # above P's frame but inside F's, and TAIL returns to F's caller. Before (review B1 of
        # #2238, at b0b54722d): every tier released F's restore and F's caller came back
        # 0x20 too low, v1 = _PROBE_SP - 0x20; base 9b69a1d27 was right.
        words = _a_piece_frees_an_alloca_then_hands_the_frame_on()
        f, p = "--omit-aot=0x00001010", "--omit-aot=0x00001028"
        for codegen_args in ((), (p,), (f,)):
            with self.subTest(omitted=codegen_args):
                generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x56, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                if not codegen_args:
                    body = generated[generated.index("void f_00001028(CpuState *s) {"):]
                    body = body[:body.index("\n}")]
                    self.assertIn("_sp_named = sr_tail_release_bound(_sp_named, _sp_load, s->r[29]);",
                                  body, "P checks its load")

        def lowered(r):
            return r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP

        for name, codegen_args, mutation in (
            # B1: the drain voids an earlier restore whatever the release's bound.
            ("B1-the-drain-ignores-the-release-bound", (), {"guest_interp.c": (
                "if (chain->restores && bound < chain->restore_sp) return;", "(void)bound;")}),
            # B2: generated code's release leaves every frame.
            ("B2-a-checked-load-releases-every-frame", (), {"codegen.py": (
                "_sp_named = sr_tail_release_bound(_sp_named, _sp_load, s->r[29]);",
                "_sp_named = SR_TAIL_RELEASES_ALL;")}),
            # B3: the interpreter's release leaves every frame.
            ("B3-an-interpreted-load-releases-every-frame", (p,), {"guest_interp.c": (
                "const uint32_t bound = frame_sp == NULL || after < *frame_sp ? SR_TAIL_RELEASES_ALL : after;",
                "const uint32_t bound = SR_TAIL_RELEASES_ALL;")}),
            # B4: an interpreted caller's continuation ignores the release's bound.
            ("B4-the-continuation-ignores-the-release-bound", (f,), {"guest_interp.c": (
                "sr_tail_transfer.released != 0u &&\n"
                "                                  sr_tail_transfer.release_sp >= entry_sp;",
                "sr_tail_transfer.released != 0u;")}),
        ):
            self._assert_mutant_fails(name, words, (0,), mutation, lowered,
                                      codegen_args=codegen_args)

        # F reaches P by a computed `jr`, so P's release travels out of a computed step's
        # segment: at the segment's end ("j"), or with the computed transfer it hands on
        # ("jr"). Native and with P interpreted.
        by_j = _a_piece_frees_an_alloca_reached_by_jr(hands_on_by_jr=False)
        by_jr = _a_piece_frees_an_alloca_reached_by_jr(hands_on_by_jr=True)
        for shape, computed in (("j", by_j), ("jr", by_jr)):
            for codegen_args in ((), ("--omit-aot=0x00001030",)):
                with self.subTest(reached_by="jr", hands_on_by=shape, omitted=codegen_args):
                    _generated, results = self._probe(computed, (0,), codegen_args=codegen_args)
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), 0x56, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        for name, computed, mutation in (
            # B5: a segment that ends after a release passes on no bound.
            ("B5-a-segment-end-passes-on-no-bound", by_j, {"guest_interp.c": (
                "        sr_tail_transfer.release_sp = chain.release_sp;",
                "        sr_tail_transfer.release_sp = SR_TAIL_RELEASES_ALL;")}),
            # B6: a segment hands on a computed transfer with no bound for its release.
            ("B6-a-segment-hands-on-no-bound", by_jr, {"guest_interp.c": (
                "sr_tail_transfer.release_sp = chain.released ? chain.release_sp : 0u;",
                "sr_tail_transfer.release_sp = chain.released ? SR_TAIL_RELEASES_ALL : 0u;")}),
        ):
            self._assert_mutant_fails(name, computed, (0,), mutation, lowered)

    def test_a_longjmp_through_an_interpreted_callees_piece_reaches_the_setjmp_frame(self):
        # G calls H, which lowers $sp and hands its live frame to the native piece P, and P
        # tail-calls longjmp. Natively that return lands in G's linked call to H and unwinds
        # to F's live frame. Before (#1935): with H interpreted, G called it through a plain
        # dispatch_call, nothing checked the piece's return, and the interpreter wrote H's
        # entry $sp back and handed back as if H had returned: G returned, v0 = 0xee0.
        words = _longjmp_into_live_frame(through_a_piece=True)
        calls = _longjmp_into_live_frame(called_from_a_piece=True)
        omit_h = ("--omit-aot=0x00001080",)
        for shape, codegen_args in (("tail", ()), ("tail", omit_h), ("call", omit_h)):
            with self.subTest(shape=shape, interpreted=bool(codegen_args)):
                generated, results = self._probe(words if shape == "tail" else calls, (0,),
                                                 codegen_args=codegen_args)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 0x107, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertGreater(fields.get("unwinds", 0), 0, output)
        self.assertIn("if (dispatch_call_checked(s, 0x00001080u, 0x00001054u)) return;", generated)
        # N1: a dispatch call site runs its continuation whatever the call did, as before.
        self._assert_mutant_fails(
            "N1-a-dispatch-call-site-ignores-its-end-check", words, (0,),
            {"codegen.py": (
                'return f"if (dispatch_call_checked(s, {target_expr}, {resume_expr})) return;"',
                'return f"(void)dispatch_call_checked(s, {target_expr}, {resume_expr});"')},
            lambda r: r[0][0] != 0 or r[0][2].get("v0") != 0x107,
            codegen_args=omit_h,
        )
        # N2 (the handoff writes H's entry $sp back after a return elsewhere) no longer
        # changes these chains: since #1949's limit 2, P's tail call into longjmp releases
        # H's restore ("tail"), and when P calls longjmp ("call") F's setjmp frame resumes at
        # the $sp longjmp loaded either way. Measured at 712f0b630: both
        # shapes, interpreted H, mutant and source alike end v0 = 0x107, v1 = _PROBE_SP. The
        # guard is for exits that note no release, the stack census's. The census does tell
        # them apart on the "tail" shape (source v0 = 0x7, mutant 0x107), but there the source
        # itself stops fatal=1 before F's continuation, on base 9b69a1d27 as on this branch,
        # so that tier is no evidence either way.

    def test_an_eret_into_the_rest_of_an_interpreted_callee_keeps_its_call(self):
        # H lowers $sp and executes `break`. The handler, native or interpreted, steps EPC
        # past it and erets into M, the rest of H, which the interpreter runs under H's
        # call: M releases H's frame and returns (G returns, v0 = 0xee0), or tail-calls
        # longjmp, whose return reaches F's setjmp frame (v0 = 0x107). H runs interpreted:
        # the native tier raises an exception to the dispatch that entered the body, past
        # every native frame in between (LLE Phase 1).
        for kind, v0 in (("returns", 0xEE0), ("longjmp", 0x107)):
            words = _longjmp_into_live_frame(eret_into=kind)
            vector = _eret_vector(words)
            for omitted in ((0x1080,), (0x1080, vector)):
                codegen_args = ("--lle-cpu", *(f"--omit-aot=0x{a:08x}" for a in omitted))
                with self.subTest(kind, handler_interpreted=len(omitted) > 1):
                    generated, results = self._probe(
                        words, (0,), codegen_args=codegen_args, vector=vector)
                    self.assertEqual(f"void f_{vector:08x}(CpuState *s) {{" in generated,
                                     vector not in omitted, "the handler must use the requested tier")
                    rc, output, fields = results[0]
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), v0, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_longjmp_reuses_an_abandoned_call_frame(self):
        # #1935 and docs/ARCHITECTURE.md (PR #127). F allocates 16 before
        # calling G, then saves a fresh context at G's old longjmp call site.
        for indirect in (False, True):
            words = list(_longjmp_through_a_computed_call())
            words[8] = _i(5, _V0, 0, (0x1090 - 0x1024) // 4)
            words[10:14] = [_addiu(_SP, _SP, -16), _ori(_T9, 0, 0x104C),
                            _jalr(_T9) if indirect else _jal(0x104C), _addiu(_A0, _SP, 32)]
            words.extend([
                _addiu(_SP, _SP, -48), _NOP,
                _jal(0x1068), _addiu(_A0, _SP, 0x10),
                _i(5, _V0, 0, 3), _NOP,
                _jal(0x1078), _addiu(_A1, 0, 9),
                _j(0x103C), _addiu(_SP, _SP, 48),
            ])
            cases = [((), words), ((0x1068,), words), ((0x1078,), words), ((0x1068, 0x1078), words)]
            if indirect:
                # Also reuse the frame in the delay slot of jalr and bal (#5706).
                for call in (_jalr(_T9), _i(1, 0, 17, (0x1068 - 0x109C) // 4)):
                    variant = words.copy()
                    variant[-10:-6] = [_ori(_T9, 0, 0x1068), _addiu(_A0, _SP, -32),
                                       call, _addiu(_SP, _SP, -48)]
                    cases.append(((0x1068, 0x1078), variant))
            for omitted, program in cases:
                args = tuple(f"--omit-aot=0x{pc:08x}" for pc in omitted)
                with self.subTest(indirect=indirect, args=args, call=hex(program[-8])):
                    _, [(rc, output, fields)] = self._probe(tuple(program), (0,), codegen_args=args)
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("fatal"), 0, output)
                    self.assertEqual(fields.get("v0"), 0x109, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_longjmp_from_a_native_callee_of_a_computed_call_reaches_the_setjmp_frame(self):
        # F calls native G through `jalr $t9`, a generated dispatch site, and G's longjmp
        # returns into F's setjmp call. Natively the unwind passes the site and F's setjmp
        # returns again. Before (#1935): dispatch_call gave G a dispatch-owned boundary, a
        # wall to the unwind, and the run stopped at AOT_RETURN_TARGET_MISMATCH.
        words = _longjmp_through_a_computed_call()
        generated, results = self._probe(words, (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertNotIn("AOT_RETURN_TARGET_MISMATCH", output)
        self.assertEqual(fields.get("v0"), 0x107, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertGreater(fields.get("unwinds", 0), 0, output)
        body = generated[generated.index("void f_00001010(CpuState *s) {"):]
        body = body[:body.index("\n}")]
        self.assertIn("if (dispatch_call_checked(s, ", body, "F's jalr is a dispatch site")
        self.assertIn("void f_0000104c(CpuState *s) {", generated, "G is native")
        # N3: a native callee of a dispatch site owns a dispatch-owned boundary again.
        self._assert_mutant_fails(
            "N3-a-dispatch-sites-native-callee-walls-the-unwind", words, (0,),
            {"recomp.c": ("        ? !call_boundary->site_boundary", "        ? 1")},
            lambda r: "AOT_RETURN_TARGET_MISMATCH" in r[0][1] and r[0][2].get("v0") != 0x107,
        )

    def test_a_return_into_an_interpreted_callers_inline_call_stops_by_name(self):
        # Interpreted H runs `jal K` inline, K hands H's frame to the native piece P with
        # `j P`, and P returns to H's resume after `jal K`. No call boundary resumes there and
        # the interpreter's frame for H is gone, so the run must end in the named stop, under
        # a checked dispatch site (G calls H) and under a host entry (H is the entry).
        # Before (#1935): no stop; the rest of H was dropped and the run went on (at the
        # site G returned with v0 = 0x101; at the host the entry returned with v0 = 1).
        omit = tuple(f"--omit-aot=0x{a:08x}" for a in (_INLINE_H, _INLINE_K))
        with scratch_dir.TemporaryDirectory(prefix="depth_probe_") as tmp:
            exe, output = _build_depth_probe(_inline_call_into_a_piece(), Path(tmp),
                                             codegen_args=omit)
            self.assertIsNotNone(exe, output)
            generated = (Path(tmp) / "probe_0.c").read_text(encoding="utf-8")
            site = _run_depth_probe(exe, 0)
            host = _run_depth_probe(exe, 0, "host-entry", f"0x{_INLINE_H:08x}")
        self.assertNotIn(f"void f_{_INLINE_H:08x}(CpuState *s) {{", generated, "H is native")
        self.assertNotIn(f"void f_{_INLINE_K:08x}(CpuState *s) {{", generated, "K is native")
        self.assertIn(f"void f_{_INLINE_P:08x}(CpuState *s) {{", generated, "P is interpreted")
        rest_of_h = _INLINE_H + 16
        expected = {
            "site": f"linked call at 0x00001018 resumed at 0x00001020 but its guest jr $ra "
                    f"target was 0x{rest_of_h:08x}",
            "host": f"a host-entered guest body returned to 0x{rest_of_h:08x} "
                    f"instead of the host",
        }
        for name, (rc, output, fields) in (("site", site), ("host", host)):
            with self.subTest(name):
                self.assertIn(f"SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: {expected[name]}",
                              output)
                self.assertGreater(fields.get("interp", 0), 0, output)
                if name == "host":   # dispatch_from_host ends the run at the stop
                    self.assertEqual(rc, 1, output)
                    self.assertNotIn("DEPTH_PROBE", output, "the run went on past the stop")
                    continue
                # Under the site the stop is the state's fatal flow, which the probe hands
                # back to its host, and no guest code ran after P: not the rest of H, not
                # G's continuation (+0x100), not the entry's slot that copies $sp to $v1.
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("fatal"), 1, output)
                self.assertEqual(fields.get("v0"), 1, output)
                self.assertEqual(fields.get("v1"), 0, output)
        self.assertIn(f"if (dispatch_call_checked(s, 0x{_INLINE_H:08x}u, 0x00001020u)) return;",
                      generated)

    def test_another_way_out_of_the_switch_head_keeps_its_restore(self):
        # F's other path never runs. Before (#1935): a sibcall on it, or a $sp load on it,
        # took the restore from every exit of F, and CASE's lowered entry $sp reached F's
        # caller.
        for other in ("sibcall", "foreign"):
            with self.subTest(other):
                generated, results = self._probe(
                    _switch_chain_with_another_way_out(other=other), (0, 1))
                for rc, output, fields in results:
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertEqual(results[0][2].get("v0"), 0x56, results[0][1])
                body = generated[generated.index("void f_00001010(CpuState *s) {"):]
                body = body[:body.index("\n}")]
                self.assertIn("_sp_entry, 1u", body, "F records its entry $sp at the switch")
        # P1 (a $sp load on one path takes the restore from every exit of the body) no
        # longer changes this chain: since #1949's limit 2 every body with guest-owned exits
        # checks its loads when they run, so the switch's record owes F's entry $sp whatever
        # the static walk claims, as long as the load on the other path never ran. That
        # covers TAIL exits only: the mutant also drops the write-back of each return and
        # fall-off end that follows no load, which no fixture here pins (each such return
        # path is balanced, or an earlier record raises $sp after it).

    def test_scoped_arrays_with_a_sibcall_keep_the_callers_sp(self):
        # The shape of real code again, with an error path that releases the frame and
        # tail-calls the helper. Before (#1935): that path took F's record from the scope's
        # way out as well, and the epilogue's own entry $sp reached F's caller.
        words = _scoped_arrays_function(sibcall_on_error=True)
        _generated, results = self._probe(words, (0, 2))
        for (rc, output, fields), v0 in zip(results, (0x59, 0x58), strict=True):
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), v0, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_an_interpreted_head_agrees_with_the_native_one(self):
        # F runs in the interpreter and hands its live frame to a native piece entered at
        # the lowered $sp. Before (#1935): the piece's entry $sp reached F's caller, while
        # the native F's record gave the caller its own. The tail end frees its alloca in
        # the interpreter, which keeps the frame.
        interpreted_f = ("--omit-aot=0x00001010",)
        for name, words, iterations in (
                ("switch j", _alloca_switch_chain(reach="j"), (0, 1)),
                ("switch computed", _alloca_switch_chain(reach="computed"), (0, 1)),
                ("alloca tail end", _alloca_tail_end(), (0,)),
                # The scope's VFPU word stops the interpreter (#308): the early way out only.
                ("scoped arrays", _scoped_arrays_function(), (0,))):
            with self.subTest(name):
                _generated, results = self._probe(words, iterations, codegen_args=interpreted_f)
                for rc, output, fields in results:
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        # I1: the interpreter's handoff owes nothing.
        self._assert_mutant_fails(
            "I1-interpreted-handoff-owes-nothing", _alloca_tail_end(), (0,),
            {"guest_interp.c": ("            if (owes && !returned_elsewhere && !released) s->r[29] = entry_sp;",
                                "            (void)entry_sp; (void)returned_elsewhere; (void)released;")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
            codegen_args=interpreted_f,
        )
        # I2: every interpreted load of $sp counts as leaving the frame, an alloca free too.
        self._assert_mutant_fails(
            "I2-an-alloca-free-leaves-the-frame", _alloca_tail_end(), (0,),
            {"guest_interp.c": (
                "    return frame_sp == NULL || after < before || after >= *frame_sp;",
                "    return 1;")},
            lambda r: r[0][0] != 0 or r[0][2].get("v1") != _PROBE_SP,
            codegen_args=interpreted_f,
        )

    def test_a_slot_through_another_base_is_not_the_frames(self):
        # longjmp stores $sp through a0 at the offset it loads from, with a0 elsewhere. The
        # match alone would call that a frame's own slot and restore longjmp's entry $sp.
        _generated, results = self._probe(_longjmp_into_live_frame(saves_through_its_base=True), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 0x107, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_tail_protocol_mutants_fail_for_their_semantic(self):
        # The last recorded restore wins instead of the first: the caller sees C2's SP.
        self._assert_mutant_fails(
            "T1-last-restore-wins", _three_body_chain(), (0,),
            {"guest_interp.c": ("if ((next.has_restore & SR_TAIL_OWES) && !chain.restores) {",
                                "if (next.has_restore & SR_TAIL_OWES) {")},
            lambda r: r[0][0] == 0 and r[0][2].get("v1") != _PROBE_SP,
        )
        # The owner's SP is restored at the TAIL site, before the target runs in its frame.
        self._assert_mutant_fails(
            "T2-restore-before-target", _frame_sharing_tail(), (0,),
            {"codegen.py": (
                'return f"sr_tail_record(s, {target_expr}, {fn}, _sp_entry, 1u); return;{suffix}"',
                'return f"s->r[29] = _sp_entry; sr_tail_record(s, {target_expr}, {fn}, 0u, 0u); return;{suffix}"',
            )},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") != _CHAIN_MARK,
        )
        # A direct CALL site stops draining: the callee's transfer is left recorded.
        self._assert_mutant_fails(
            "T3-call-site-does-not-drain", _call_into_a_live_frame_tail(), (0,),
            {"codegen.py": ('return f"{symbol}(s); {BODY_CALL_DRAIN}"',
                            'return f"{symbol}(s);"')},
            lambda r: r[0][0] != 0 or r[0][2].get("v0") != 0x157
            or r[0][2].get("v1") != _PROBE_SP,
        )
        # A computed step drains the whole chain: one native drain per computed transfer.
        self._assert_mutant_fails(
            "T4-drain-step-drains", _computed_tail_cycle(), (16, 2048),
            {"recomp.c": ("dispatch_try_with_boundary(s, target, NULL, SR_DRAIN_SEGMENT) < 0) {",
                          "dispatch_try_with_boundary(s, target, NULL, SR_DRAIN_CHAIN) < 0) {")},
            lambda r: all(x[0] == 0 for x in r)
            and r[1][2]["native_bytes"] - r[0][2]["native_bytes"] >= self._TAIL_BOUND,
        )

    def test_runtime_direct_call_completes_the_entry_tail_chain(self):
        # sr_call_body is how the driver, funcdiff and thread start invoke a body; an entry
        # that ends in a TAIL completes only if that call drains.
        _generated, results = self._probe(_entry_tail_program(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 7, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_computed_step_keeps_the_live_sp_for_the_next_computed_target(self):
        _generated, results = self._probe(_segment_chain(), (0,))
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), _PROBE_SP - 32, f"F did not run two frames down\n{output}")
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_segment_and_runtime_call_mutants_fail_for_their_semantic(self):
        # A runtime direct call stops draining: the entry's transfer is never run.
        self._assert_mutant_fails(
            "T5-call-body-does-not-drain", _entry_tail_program(), (0,),
            {"recomp.h": ("    fn(s);\n    if (sr_tail_transfer.pending) sr_tail_drain(s);\n",
                          "    fn(s);\n")},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") == 0 and r[0][2].get("v1") == _PROBE_SP,
        )
        # A computed step applies its restore while the next computed transfer is pending:
        # F runs in H's frame instead of the live one.
        self._assert_mutant_fails(
            "T6-segment-restores-early", _segment_chain(), (0,),
            {"guest_interp.c": ("(chain.released ? SR_TAIL_RELEASES : 0u));\n            return;",
                                "(chain.released ? SR_TAIL_RELEASES : 0u));\n"
                                "            if (chain.restores) s->r[29] = chain.restore_sp;\n"
                                "            return;")},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") != _PROBE_SP - 32,
        )

    def test_tail_protocol_faults_stop_with_their_names(self):
        with scratch_dir.TemporaryDirectory(prefix="tail_faults_") as tmp:
            exe, output = _build_depth_probe(_entry_tail_program(), Path(tmp))
            self.assertIsNotNone(exe, output)
            for mode in ("recorded-twice", "live-at-dispatch", "foreign-state"):
                with self.subTest(fault=mode):
                    run = subprocess.run([str(exe), "0", mode], cwd=ROOT, capture_output=True,
                                         text=True, timeout=120)
                    self.assertEqual(run.returncode, 1, run.stdout + run.stderr)
                    expected = {"recorded-twice": "tail-transfer-recorded-twice",
                                "live-at-dispatch": "tail-transfer-live-at-dispatch",
                                "foreign-state": "tail-transfer-foreign-state"}[mode]
                    self.assertIn(f"TAIL_TRANSFER_FAULT: {expected}", run.stderr)

    def test_interpreted_caller_resumes_after_compiled_callee(self):
        # The caller is omitted from AOT, so the production interpreter runs it; its
        # `jal` lands on a registered native leaf. The guest expects the caller to
        # continue at the link address (v0 += 5) and unwind its own frame.
        generated, results = self._probe(
            _interpreted_caller_of_compiled_callee(), (0,),
            codegen_args=("--omit-aot=0x00001010",),
        )
        self.assertNotIn("void f_00001010(CpuState *s) {", generated,
                         "the caller must be interpreted for this cell to mean anything")
        self.assertIn("void f_00001034(CpuState *s) {", generated)
        rc, output, fields = results[0]
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 6, f"interpreted caller lost its continuation\n{output}")
        # The caller unwound its own frame before returning (base: 8 bytes low).
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_a_jump_past_the_padding_after_a_return_runs_translated_code(self):
        """#5708: a hash loop calls the leaf at F and later jumps to F + 16. F is three words and
        a padding `nop`, so the jump lands on the first instruction after the padding."""
        words = _probe_program([
            0x03E04821,                    # 0x1010: move t1, ra
            _jal(0x1030), _NOP,            # 0x1014: jal F
            _lui(_T8, 0), _ori(_T8, _T8, 0x1030),   # 0x101C: t8 = F
            _addiu(_T8, _T8, 16),          # 0x1024
            _jr(_T8), _NOP,                # 0x1028: jr F + 16
            _addiu(_V0, _V0, 1),           # 0x1030: F
            _jr(_RA), _addiu(_V0, _V0, 2),
            _NOP,                          # 0x103C: padding
            0x0120F821,                    # 0x1040: F + 16: move ra, t1
            _jr(_RA), _addiu(_V0, _V0, 4),
        ])
        generated, results = self._probe(words, (0,))
        rc, output, fields = results[0]
        self.assertEqual((rc, fields.get("v0"), fields.get("fatal")), (0, 7, 0), output)
        self.assertEqual(fields.get("interp"), 0, f"F + 16 ran in the interpreter\n{output}")
        self.assertNotIn("DISPATCH_MISS_NEW", output)
        self.assertIn("void f_00001040(CpuState *s) {", generated)

    # --- #855 residual: direct CALL depth stops at the dispatcher's named boundary -----
    #
    # A `jal` to a known body is a native call that never enters the dispatcher, so before
    # the entry check a deep direct recursion ran off the 64 MiB fiber: Windows stopped with
    # STATUS_STACK_OVERFLOW (0xC00000FD), Linux with SIGSEGV, or, with another guest stack
    # mapped directly below (the scheduler's shape), wrote into it and finished "normally".

    _DEEP_LINKED = 3_000_000      # overruns the fiber at > 22 B per level (gcc -O0: 48-64 B)
    _SHALLOW_LINKED = 500_000     # 24-32 MB at gcc -O0: well inside the fiber
    # sr_coro.h: SR_GUEST_CORO_STACK_SIZE and SR_CORO_STACK_GUARD_BYTES.
    _FIBER_BYTES = 64 << 20
    _GUARD_BYTES = 64 << 10
    _NEIGHBOUR_LAYOUT = re.compile(
        r"NEIGHBOUR_LAYOUT probe_low=0x([0-9a-f]+) neighbour_top=0x([0-9a-f]+)")
    _NAMED_STOP_EVENT = ("BOOT_EVENT phase=stop reason=semantic-boundary "
                         "boundary=host-fiber-stack-exhausted")
    _NO_ENTRY_CHECK = ('return f"    SR_HOST_STACK_CHECK({entry_expr});"', 'return ""')

    @staticmethod
    def _run_probe_mode(exe, work, n, mode=None, *extra):
        """Run the probe with a boot-event file; returns (rc, stdout, stderr, events)."""
        events = work / f"events_{n}_{'_'.join((mode or 'plain', *extra))}.txt"
        env = dict(os.environ)
        env["SR_BOOT_EVENT_FILE"] = str(events)
        run = subprocess.run([str(exe), str(n), *([mode] if mode else []), *extra], cwd=ROOT,
                             capture_output=True, text=True, timeout=120, env=env)
        text = events.read_text(encoding="utf-8") if events.exists() else ""
        return run.returncode, run.stdout, run.stderr, text

    def _assert_named_stop(self, result):
        rc, stdout, stderr, events = result
        detail = f"rc={rc}\n{stdout}\n{stderr}"
        self.assertEqual(rc, 1, detail)
        self.assertNotIn("DEPTH_PROBE", stdout, detail)
        self.assertIn("SEMANTIC_BOUNDARY: host-fiber-stack-exhausted;", stderr, detail)
        self.assertEqual(events.splitlines(), [self._NAMED_STOP_EVENT], detail)

    def test_deep_direct_recursion_stops_at_the_named_boundary(self):
        with scratch_dir.TemporaryDirectory(prefix="direct_depth_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(_linked_recursion(), work)
            self.assertIsNotNone(exe, output)
            # The bound is the dispatcher's: a recursion that fits still runs to the end.
            rc, run_output, fields = _run_depth_probe(exe, self._SHALLOW_LINKED)
            self.assertEqual(rc, 0, run_output)
            self.assertEqual(fields.get("v0"), self._SHALLOW_LINKED, run_output)
            self.assertEqual(fields.get("sp"), _PROBE_SP, run_output)
            for mode in (None, "neighbour"):
                with self.subTest(mode=mode or "alone"):
                    self._assert_named_stop(
                        self._run_probe_mode(exe, work, self._DEEP_LINKED, mode))

    def test_unknown_stack_bounds_stop_a_direct_call_as_they_stop_a_dispatch(self):
        # Fail closed: with the scheduler on and no way to measure the stack, the first
        # checked entry stops at the dispatcher's other named host-stack boundary instead of
        # running unbounded (before the check this run finished with rc 0).
        with scratch_dir.TemporaryDirectory(prefix="direct_bounds_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(_linked_recursion(), work)
            self.assertIsNotNone(exe, output)
            rc, stdout, stderr, events = self._run_probe_mode(exe, work, 16, "no-bounds")
        detail = f"rc={rc}\n{stdout}\n{stderr}"
        self.assertEqual(rc, 1, detail)
        self.assertNotIn("DEPTH_PROBE", stdout, detail)
        self.assertIn("SEMANTIC_BOUNDARY: host-fiber-stack-bounds-unavailable;", stderr, detail)
        self.assertEqual(events.splitlines(), [
            "BOOT_EVENT phase=stop reason=semantic-boundary "
            "boundary=host-fiber-stack-bounds-unavailable"], detail)

    def test_only_bodies_that_make_a_direct_call_check_their_stack(self):
        # Every native recursion passes through a direct CALL or the dispatcher, which
        # preflights; leaves, tail-only bodies and dispatched callers stay unchecked.
        cells = (
            ("linked", _linked_recursion(), (), {0x1000: True, 0x1010: True}),
            ("direct tails", _direct_tail_cycle(), (),
             {0x1000: True, 0x1010: False, 0x102C: False}),
            ("computed tails", _computed_tail_cycle(), (),
             {0x1000: True, 0x1010: False, 0x1034: False}),
            ("dispatched caller", _interpreted_caller_of_compiled_callee(),
             ("--omit-aot=0x00001010",), {0x1000: False, 0x1034: False}),
        )
        for name, words, codegen_args, expected in cells:
            with self.subTest(cell=name):
                generated, results = self._probe(words, (0,), codegen_args=codegen_args)
                self.assertEqual(results[0][0], 0, results[0][1])
                for entry, checked in expected.items():
                    head = f"void f_{entry:08x}(CpuState *s) {{\n"
                    self.assertEqual(generated.count(head), 1, f"{name}: no body 0x{entry:08x}")
                    opens_with_check = (
                        head + f"    SR_HOST_STACK_CHECK(0x{entry:08x}u);\n"
                        + f"    SR_YIELD(s, 0x{entry:08x}u);\n") in generated
                    self.assertEqual(opens_with_check, checked, f"{name}: body 0x{entry:08x}")
                self.assertEqual(generated.count("SR_HOST_STACK_CHECK("),
                                 sum(expected.values()), name)
                # The general rule, over every body, whatever emitted the call.
                for body in re.split(r"(?m)^(?=void [A-Za-z_]\w*\(CpuState \*s\) \{$)", generated):
                    head = re.match(r"void ([A-Za-z_]\w*)\(CpuState \*s\) \{\n", body)
                    if not head:
                        continue
                    calls = re.search(r"\b[A-Za-z_]\w*\(s\); SR_TAIL_DRAIN\(s\);", body)
                    opens = body[head.end():].startswith("    SR_HOST_STACK_CHECK(")
                    self.assertEqual(bool(calls), opens, f"{name}: {head.group(1)}")

    def test_direct_call_stack_check_mutants_fail_for_their_semantic(self):
        # Each mutant must overrun the fiber with no named stop, the shape before the check.
        def overran(results):
            rc, output, _fields = results[0]
            return _overran_the_window(rc, output)

        mutants = (
            ("D1-codegen-emits-no-entry-check", {"codegen.py": self._NO_ENTRY_CHECK}),
            ("D2-slow-path-ignores-the-measurement", {"recomp.c": (
                "int result = dispatch_host_stack_measure(&remaining);\n    if (result < 0) {",
                "int result = dispatch_host_stack_measure(&remaining);\n    if (result < -1000) {",
            )}),
            ("D3-refilled-window-keeps-no-reserve", {"recomp.c": (
                "uintptr_t low = here - remaining + SR_DISPATCH_STACK_SAFETY_MARGIN;",
                "uintptr_t low = here - remaining;",
            )}),
            ("D4-window-test-inverted", {"recomp.h": (
                "if (__builtin_expect(_sr_frame - sr_host_stack_window.low > "
                "sr_host_stack_window.span, 0))",
                "if (__builtin_expect(_sr_frame - sr_host_stack_window.low < "
                "sr_host_stack_window.span, 0))",
            )}),
        )
        for name, mutate in mutants:
            with self.subTest(mutant=name):
                self._assert_mutant_fails(name, _linked_recursion(), (self._DEEP_LINKED,),
                                          mutate, overran, may_end={"crash"})

    def test_a_crash_for_an_unrelated_reason_is_not_a_semantic_kill(self):
        # The kill predicate used to accept any return code but 0 or 1 without the named
        # stop, so a mutant that crashed before the recursion counted as the overrun D1-D5
        # show. A check that traps at every body entry dies of an illegal instruction, not a
        # host stack fault, and must be WRONG_REASON.
        trap = (
            "#define SR_HOST_STACK_CHECK(entry) \\\n"
            "    SR_HOST_STACK_CHECK_FRAME((entry), (uintptr_t)__builtin_frame_address(0))",
            "#define SR_HOST_STACK_CHECK(entry) __builtin_trap()",
        )
        with self.assertRaisesRegex(AssertionError, "WRONG_REASON"):
            self._assert_mutant_fails(
                "X1-entry-check-traps", _linked_recursion(), (16,),
                {"recomp.h": trap}, lambda results: True, may_end={"crash"},
            )

    def test_a_stack_fault_before_the_window_is_not_a_semantic_kill(self):
        # The stack-fault code alone is not the overrun (F-1af7cff6): a check that writes
        # through a null pointer at the first body entry dies with SIGSEGV or 0xC0000005, a
        # code in the stack-fault set, before any frame nears the window low. Failing-before:
        # the predicate took that code as the overrun D1-D5 show and counted this a kill.
        null_write = (
            "#define SR_HOST_STACK_CHECK(entry) \\\n"
            "    SR_HOST_STACK_CHECK_FRAME((entry), (uintptr_t)__builtin_frame_address(0))",
            "#define SR_HOST_STACK_CHECK(entry) \\\n"
            "    do { volatile uintptr_t sr_at = 0; *(volatile int *)sr_at = (int)(entry); } while (0)",
        )
        with self.assertRaisesRegex(AssertionError, "WRONG_REASON.*before any frame passed"):
            self._assert_mutant_fails(
                "X2-entry-check-faults-at-once", _linked_recursion(), (self._DEEP_LINKED,),
                {"recomp.h": null_write}, lambda results: True, may_end={"crash"},
            )

    @staticmethod
    def _probe_fields(stdout):
        for line in stdout.splitlines():
            if line.startswith("DEPTH_PROBE "):
                return {k: int(v, 0) for k, _, v in
                        (item.partition("=") for item in line.split()[1:])}
        return {}

    def test_a_window_measured_on_another_fiber_never_passes_its_frames(self):
        # The window caches one stack's safe range and is not cleared at a fiber switch:
        # another live stack lies wholly outside it, so its first checked entry refills it.
        with scratch_dir.TemporaryDirectory(prefix="pair_depth_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(_linked_recursion(), work)
            self.assertIsNotNone(exe, output)
            for mode in ("pair-low-first", "pair-high-first"):
                with self.subTest(order=mode):
                    rc, stdout, stderr, _events = self._run_probe_mode(
                        exe, work, self._SHALLOW_LINKED, mode)
                    self.assertEqual(rc, 0, f"{stdout}\n{stderr}")
                    self.assertEqual(self._probe_fields(stdout).get("v0"),
                                     self._SHALLOW_LINKED, stdout)
                    self._assert_named_stop(
                        self._run_probe_mode(exe, work, self._DEEP_LINKED, mode))

    def test_window_without_a_top_mutant_fails_for_its_semantic(self):
        # Bounding only the low end lets the window measured on the lower fiber pass every
        # frame of the higher one, which then overruns its own stack unchecked. Low first is
        # that order whichever of the two fibers the host put lower, so it must overrun in both
        # placements (#4191: two runs in creation order could each land the other way round).
        no_top = ("    sr_host_stack_window.span = top - low;",
                  "    sr_host_stack_window.span = UINTPTR_MAX - low;")
        with scratch_dir.TemporaryDirectory(prefix="depth_mutant_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(_linked_recursion(), work,
                                             mutate={"recomp.c": no_top})
            self.assertIsNotNone(exe, f"D5-window-without-a-top: MUTANT_BUILD_FAILED (not a "
                                      f"semantic kill)\n{output}")
            results = {"-".join(placement) or "created": self._run_probe_mode(
                           exe, work, self._DEEP_LINKED, "pair-low-first", *placement)
                       for placement in ((), ("swapped",))}
        for placement, (rc, out, err, _ev) in results.items():
            if rc not in (0, 1) and not _overran_the_window(rc, out + err):
                self.fail(f"D5-window-without-a-top: WRONG_REASON ({placement}: rc={rc} is not a "
                          f"host stack fault after a frame passed the window low)\n{out}\n{err}")
            self.assertTrue(_overran_the_window(rc, out + err),
                            f"D5-window-without-a-top: MUTANT_SURVIVED ({placement}: rc={rc})\n"
                            f"{out}\n{err}")
        print("D5-window-without-a-top: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def _overrun_with_neighbour(self, mutate):
        """Overrun the fiber with the entry check removed and a guest stack created after it.

        The depth is measured, not assumed: a shallow run on the same build gives this host's
        native bytes per level, and the overrun is sized to end halfway into a neighbour
        that lies directly below the probe's stack. Returns a dict with ``rc``, ``stdout``,
        ``n``, ``faulted`` (the run died without a named stop and without finishing, as a hit
        guard does), ``adjacent`` (the probe measured the neighbour's top directly below its
        own usable range: True, False, or None when the host gave no layout) and ``detail``.
        """
        with scratch_dir.TemporaryDirectory(prefix="guard_band_") as tmp:
            work = Path(tmp)
            exe, output = _build_depth_probe(_linked_recursion(), work, mutate=mutate)
            self.assertIsNotNone(exe, f"MUTANT_BUILD_FAILED (not a semantic result)\n{output}")
            rc, stdout, stderr, _events = self._run_probe_mode(exe, work, self._SHALLOW_LINKED)
            used = self._probe_fields(stdout).get("native_bytes", 0)
            self.assertEqual(rc, 0, f"the measuring run did not finish\n{stdout}\n{stderr}")
            self.assertGreater(used, 0, f"the measuring run sampled no stack\n{stdout}")
            per_level = used / self._SHALLOW_LINKED
            n = int((self._FIBER_BYTES + self._GUARD_BYTES + self._FIBER_BYTES // 2) / per_level)
            rc, stdout, stderr, _events = self._run_probe_mode(exe, work, n, "neighbour")
        layout = self._NEIGHBOUR_LAYOUT.search(stderr)
        adjacent = None
        if layout:
            probe_low, neighbour_top = (int(value, 16) for value in layout.groups())
            adjacent = 0 <= probe_low - neighbour_top <= 2 * self._GUARD_BYTES
        return {
            "rc": rc, "stdout": stdout, "n": n, "adjacent": adjacent,
            "faulted": rc not in (0, 1) and "DEPTH_PROBE" not in stdout,
            "detail": f"n={n} ({per_level:.1f} B per level) rc={rc}\n{stdout}\n{stderr}",
        }

    _NO_GUARD_BAND = ("    if (mprotect(c->map, guard, PROT_NONE) != 0) {",
                      "    if (0 && mprotect(c->map, guard, PROT_NONE) != 0) {")

    def test_overrun_past_a_missing_check_faults_instead_of_entering_the_next_stack(self):
        # Defence in depth behind the entry check: an overrun must hit the guard below the
        # probe's stack (POSIX: the PROT_NONE band; Windows: the fiber's own guard page)
        # instead of writing into the neighbouring guest stack. Before the band, POSIX
        # finished this run with rc 0 and the right v0.
        run = self._overrun_with_neighbour({"codegen.py": self._NO_ENTRY_CHECK})
        self.assertTrue(run["faulted"], run["detail"])

    @unittest.skipIf(sys.platform == "win32",
                     "the band is the POSIX backend's; Windows fibers end in a kernel guard page")
    def test_guard_band_mutant_overruns_silently_into_the_neighbouring_stack(self):
        run = self._overrun_with_neighbour(
            {"codegen.py": self._NO_ENTRY_CHECK, "sr_coro.c": self._NO_GUARD_BAND})
        if not run["adjacent"]:
            # The mutant can only show the silent overrun when the neighbour's mapping lies
            # directly below the probe's, as top-down mmap usually places it on Linux. The
            # skip rests on the probe's measured layout, never on how the mutant ended.
            self.skipTest("the neighbouring stack is not directly below the probe's on this "
                          "host: " + run["detail"])
        # With the band gone the overrun writes into the neighbour and the run finishes as if
        # nothing happened: rc 0 and the recursion's own result. Any other ending (a fault,
        # a named stop, a wrong v0) is not the silent overrun the band exists to prevent.
        detail = "G1-no-guard-band: MUTANT_SURVIVED or WRONG_REASON\n" + run["detail"]
        self.assertEqual(run["rc"], 0, detail)
        self.assertIn("DEPTH_PROBE", run["stdout"], detail)
        self.assertEqual(self._probe_fields(run["stdout"]).get("v0"), run["n"], detail)
        print("G1-no-guard-band: MUTANT_EXECUTED_AND_SEMANTIC_TEST_FAILED")

    def _probe_with_module(self, words, module_words, *, codegen_args=()):
        """One run with `module_words` translated as a second module at _MODULE_BASE."""
        with scratch_dir.TemporaryDirectory(prefix="linked_branch_module_") as tmp:
            module = Path(tmp) / "module.elf"
            _write_minimal_elf(module, module_words, base=_MODULE_BASE)
            generated, results = self._probe(
                words, (0,),
                codegen_args=(f"--extra-elf={module}@0x{_MODULE_BASE:08x}", *codegen_args),
            )
        return generated, results[0]

    def test_linked_branch_out_of_the_body_resumes_the_caller(self):
        # #968: the taken `bal` is a CALL, so the leaf's `jr $ra` returns to the link and
        # the caller adds 10 there before unwinding its own frame. As a TAIL the leaf's
        # return left the caller's body and the continuation never ran (v0 = 101).
        generated, (rc, output, fields) = self._probe_with_module(
            *_linked_branch_into_module(_BAL))
        self.assertIn("void f_00002000(CpuState *s) {", generated)
        self.assertNotIn("L_00002000", generated, "the leaf must be outside the caller's body")
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 111, f"linked branch lost its continuation\n{output}")
        self.assertEqual(fields.get("a0"), 0x1020, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_not_taken_linked_branch_out_of_the_body_falls_through(self):
        # `bltzal $zero` is never taken: it still links, its slot still runs once, and the
        # caller falls through to the same continuation without calling the leaf.
        _generated, (rc, output, fields) = self._probe_with_module(
            *_linked_branch_into_module(_BLTZAL))
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 110, output)
        self.assertEqual(fields.get("a0"), 0x1020, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_linked_branch_through_dispatch_resumes_the_native_caller(self):
        # The target is neither a label of the module's body nor a registered body: the
        # `bal` reaches the omitted primary leaf through dispatch_call, the interpreter
        # stops at the link (the resume boundary), and the native caller continues there.
        primary, module = _linked_branch_into_interpreted_body()
        generated, (rc, output, fields) = self._probe_with_module(
            primary, module, codegen_args=("--omit-aot=0x00001010",))
        self.assertNotIn("void f_00001010(CpuState *s) {", generated,
                         "the leaf must be interpreted for this cell to mean anything")
        self.assertIn("void f_00002000(CpuState *s) {", generated)
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 111, f"linked branch lost its continuation\n{output}")
        self.assertEqual(fields.get("a0"), 0x2010, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    # --- #968 in the body: the analyzer and codegen make the target a called entry ---

    def _run_one(self, words, n=0):
        generated, results = self._probe(words, (n,))
        return generated, results[0]

    def test_issue_968_fixture_resumes_the_caller(self):
        # The issue's own program. Before: `goto L_00001030`, the callee's `jr $ra`
        # returned for the caller and the continuation never ran (v0 = 1).
        generated, (rc, output, fields) = self._run_one(_issue_968_fixture())
        self.assertIn("void f_00001030(CpuState *s) {", generated)
        self.assertRegex(
            generated,
            r"if \(_c\) \{ if \(sr_aot_return_boundary_begin\(s, 0x[0-9a-f]+u, "
            r"0x[0-9a-f]+u, 1u\)\) return; f_00001030\(s\); SR_TAIL_DRAIN\(s\); "
            r"if \(sr_aot_return_boundary_end\(s\)\) return; \} \}",
        )
        self.assertNotIn("L_00001030", generated, "the callee must not be a label of the caller")
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 11, f"linked branch lost its continuation\n{output}")
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_linked_branch_in_the_body_calls_the_target(self):
        # Taken (`bal`): slot +100, the called leaf +1, the link +10. Not taken
        # (`bltzal $zero`): the slot and the link only. The leaf here is the REGIMM one;
        # it runs as its AOT entry, so the interpreter floor runs nothing.
        for selector, expected in ((_BAL, 111), (_BLTZAL, 110)):
            with self.subTest(selector=hex(selector)):
                generated, (rc, output, fields) = self._run_one(
                    _linked_branch_in_body(selector, _LEAF_REGIMM))
                self.assertIn(f"void f_{_INBODY_LEAF:08x}(CpuState *s) {{", generated)
                self.assertNotIn(f"goto L_{_INBODY_LEAF:08x};", generated)
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), expected, output)
                self.assertEqual(fields.get("a0"), 0x1020, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertEqual(fields.get("interp"), 0, output)

    def test_linked_callee_that_is_also_the_callers_tail(self):
        # The callee is now an entry, so the caller's fall-through into it is the
        # ordinary continuation boundary: the call returns to the link, the caller
        # unwinds and tail-enters the same code. Before: v0 = 101.
        generated, (rc, output, fields) = self._run_one(_linked_callee_also_fallen_into())
        self.assertRegex(
            generated,
            r"if \(_c\) \{ if \(sr_aot_return_boundary_begin\(s, 0x[0-9a-f]+u, "
            r"0x[0-9a-f]+u, 1u\)\) return; f_0000102c\(s\); SR_TAIL_DRAIN\(s\); "
            r"if \(sr_aot_return_boundary_end\(s\)\) return; \} \}",
        )
        self.assertIn("_sr_cont_0000102c", generated)
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 112, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_linked_call_does_not_reuse_another_branchs_label(self):
        # `bne` keeps the leaf a label of the caller; the `bal` to the same leaf still
        # calls it. Before: the `bal` reused the label (v0 = 101 for a0 = 0).
        generated, results = self._probe(_linked_callee_also_branched_to(), (0, 1))
        self.assertRegex(
            generated,
            r"if \(_c\) \{ if \(sr_aot_return_boundary_begin\(s, 0x[0-9a-f]+u, "
            r"0x[0-9a-f]+u, 1u\)\) return; f_00001038\(s\); SR_TAIL_DRAIN\(s\); "
            r"if \(sr_aot_return_boundary_end\(s\)\) return; \} \}",
        )
        self.assertIn("goto L_00001038;", generated, "the ordinary branch keeps its label")
        for (rc, output, fields), expected in zip(results, (111, 1), strict=True):
            self.assertEqual(rc, 0, output)
            self.assertEqual(fields.get("v0"), expected, output)
            self.assertEqual(fields.get("v1"), _PROBE_SP, output)

    def test_jump_with_link_into_the_callers_own_tail_is_unchanged(self):
        # The target is a frame-releasing continuation: a call could not be exact, so
        # the branch stays a jump that writes $ra, exactly as before #968.
        generated, (rc, output, fields) = self._run_one(_linked_branch_into_own_tail())
        self.assertIn("goto L_00001024;", generated)
        self.assertNotIn("void f_00001024(CpuState *s) {", generated)
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 100, f"the inline data word ran\n{output}")
        self.assertEqual(fields.get("a0"), 0x1020, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        # The jump needs no runtime unwind of a guest return past its caller (#1034).
        self.assertEqual(fields.get("unwinds"), 0, output)

    def test_read_the_pc_is_unchanged(self):
        generated, (rc, output, fields) = self._run_one(_read_the_pc())
        self.assertIn("goto L_0000101c;", generated)
        self.assertNotIn("void f_0000101c(CpuState *s) {", generated)
        self.assertEqual(rc, 0, output)
        self.assertEqual(fields.get("v0"), 110, output)
        self.assertEqual(fields.get("a0"), 0x101C, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertEqual(fields.get("unwinds"), 0, output)

    def test_jal_pc_read_keeps_the_caller(self):
        for omitted in ((), ("--omit-aot=0x1010",)):
            with self.subTest(omitted=omitted):
                generated, results = self._probe(_jal_read_the_pc(), (0,), codegen_args=omitted)
                rc, output, fields = results[0]
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 110, output)
                self.assertEqual(fields.get("a0"), 0x101C, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertEqual(fields.get("unwinds"), 0, output)
                self.assertNotIn("void f_0000101c(CpuState *s) {", generated)
                if omitted:
                    self.assertGreater(fields.get("interp", 0), 0, output)
                else:
                    self.assertEqual(fields.get("interp"), 0, output)

    def test_jal_runtime_placement_compares_the_actual_target_and_link(self):
        from tools.test_codegen_runtime_modules import ladder

        base = 0x09000000
        offset = ladder.OVERLAY_MIX_OFF
        target = base + offset + 12
        # The mix body has no relocation sites. Its file-space jump target is
        # external, so the loaded address determines whether it equals its link.
        words = (
            _addu(_T0, _RA, 0), _jal(target), _addu(_A0, _RA, 0),
            _addiu(_V0, _V0, 100), _addu(_RA, _T0, 0),
            _jr(_RA), _addiu(_V0, _V0, 10),
        )
        image = bytearray(ladder.build_overlay_prx(ladder.OVERLAYS[0]))
        struct.pack_into("<7I", image, ladder.OVERLAY_TEXT_FILE_OFFSET + offset, *words)
        with scratch_dir.TemporaryDirectory(prefix="jal_runtime_placement_") as tmp:
            work = Path(tmp)
            module = work / "placement.prx"
            module.write_bytes(image)
            exe, build_output = _build_depth_probe(
                (_jr(_RA), _NOP), work,
                codegen_args=(f"--extra-elf={module}@runtime",),
                runtime_module=(offset, target, words),
            )
            self.assertIsNotNone(exe, build_output)
            for placement, result, interpreted in ((base, 110, 0), (base + 0x10000, 111, 2)):
                with self.subTest(placement=hex(placement)):
                    entry = placement + offset
                    rc, output, fields = _run_depth_probe(exe, 0, "host-entry", hex(entry))
                    self.assertEqual(rc, 0, output)
                    self.assertEqual(fields.get("v0"), result, output)
                    self.assertEqual(fields.get("a0"), entry + 12, output)
                    self.assertEqual(fields.get("sp"), _PROBE_SP, output)
                    self.assertEqual(fields.get("interp"), interpreted, output)
                    self.assertEqual(fields.get("unwinds"), 0, output)

    def test_jal_pc_read_hands_off_to_an_independently_registered_entry(self):
        with mock.patch.dict(os.environ, {"SR_DISPLOG": "1"}):
            generated, results = self._probe(
                _jal_read_the_pc(independent_entry=True), (0,),
                codegen_args=("--omit-aot=0x1018",),
            )
        rc, output, fields = results[0]
        self.assertIn("void f_00001024(CpuState *s) {", generated)
        self.assertEqual(rc, 0, output)
        self.assertGreater(fields.get("interp", 0), 0, output)
        self.assertEqual(fields.get("v0"), 110, output)
        self.assertEqual(fields.get("a0"), 0x1024, output)
        self.assertEqual(fields.get("v1"), _PROBE_SP, output)
        self.assertIn("GUEST_INTERP_AOT_HANDOFF pc=0x00001024", output)
        self.assertNotIn("GUEST_INTERP_AOT_CALL target=0x00001024", output)
        self.assertEqual(fields.get("unwinds"), 0, output)

    def test_a_real_call_to_its_own_link_stops_by_name(self):
        # The first jr returns to the link, so the body would run twice (v0 = 11). Generated
        # code and the interpreter both read the PC there. A native boundary that
        # sees this return stops even without a resume PC (#6332, ARCHITECTURE.md).
        for name, link in (("bal", _regimm(_BAL, 0, 0x101C, 0x1024)),
                           ("bgezall", _regimm(0x13, 0, 0x101C, 0x1024)),
                           ("jal", _jal(0x1024))):
            words = (
                _i(0x05, _A0, 0, 15), _NOP,  # The other path calls 0x1024 directly.
                _jal(0x1018), _NOP,
                _jr(_RA), _NOP,
                _addu(_T0, _RA, 0),          # 0x1018
                link, _ori(_V0, 0, 0),
                _i(0x05, _V0, 0, 3), _NOP,   # 0x1024 bne v0, zero, 0x1034
                _jr(_RA), _addiu(_V0, _V0, 1),
                _addu(_RA, _T0, 0),          # 0x1034
                _jr(_RA), _addiu(_V0, _V0, 10),
                _jal(0x1024), _NOP,          # 0x1040
                _jr(_RA), _NOP,
            )
            for omit in ((), ("--omit-aot=0x1018",)):
                with self.subTest(name=name, interpreted=bool(omit)):
                    _, [(_, output, fields)] = self._probe(words, (0,), codegen_args=omit)
                    self.assertEqual(fields["interp"] > 0, bool(omit), output)
                    self.assertEqual(fields["fatal"], 1, output)
                    self.assertIn("AOT_RETURN_TARGET_MISMATCH", output)

                    jump = (*words[:2], _j(0x1018), *words[3:], _jal(0x1018), _NOP)
                    _, [(_, output, fields)] = self._probe(jump, (0,), codegen_args=omit)
                    self.assertEqual(fields["interp"] > 0, bool(omit), output)
                    self.assertEqual(fields["fatal"], 1, output)
                    self.assertIn("AOT_RETURN_TARGET_MISMATCH", output)

                    read = (*jump[:10], _addu(_RA, _T0, 0), *jump[11:])
                    _, [(rc, output, fields)] = self._probe(read, (0,), codegen_args=omit)
                    self.assertEqual((rc, fields.get("fatal"), fields.get("v0")), (0, 0, 1), output)
            # With both entries interpreted the checked call runs twice. The
            # jump misses the native check and stops on the host sentinel (#6332).
            both = ("--omit-aot=0x1018", "--omit-aot=0x1024")
            _, [(rc, output, fields)] = self._probe(words, (0,), codegen_args=both)
            self.assertEqual((rc, fields.get("v0")), (0, 11), output)
            _, [(rc, output, _)] = self._probe(jump, (0,), codegen_args=both)
            self.assertEqual(rc, 1, output)
            self.assertIn("target-not-executable", output)
        self._assert_mutant_fails(
            "unchecked-link-forgotten", jump, (0,),
            {"recomp.c": ("if (!returned_to_read) return 0;", "return 0;")},
            lambda r: r[0][0] == 0 and r[0][2]["v0"] == 1)
        self._assert_mutant_fails(
            "ordinary-pc-read-stops", read, (0,),
            {"recomp.c": ("if (!returned_to_read) return 0;", "")},
            lambda r: r[0][2]["fatal"] == 1 and "AOT_RETURN_TARGET_MISMATCH" in r[0][1])

    def test_a_return_to_an_overwritten_pc_read_stops_by_name(self):
        # #6332: the jr delay slot can overwrite the instruction that made the link.
        base = 0x08801000
        for link in (_jal(base + 24), _regimm(_BAL, 0, base + 16, base + 24)):
            words = (_i(0x05, _A0, 0, 7), _NOP, _j(base + 16), _NOP, link, _NOP,
                     _jr(_RA), _sw(0, -8, _RA), _jal(base + 16), _NOP, _jal(base + 24), _NOP)
            for omit in ((), ("--omit-aot=0x08801010",)):
                with self.subTest(link=link, omit=omit), scratch_dir.TemporaryDirectory(prefix="link_") as tmp:
                    exe, output = _build_depth_probe(words, Path(tmp), base=base, codegen_args=omit)
                    self.assertIsNotNone(exe, output)
                    rc, output, fields = _run_depth_probe(exe, 0)
                    self.assertEqual((rc, fields.get("fatal")), (0, 1), output)
                    self.assertEqual(fields["interp"] > 0, bool(omit), output)
                    self.assertIn("returned to PC read link 0x08801018", output)

    def test_an_unexecuted_pc_read_is_no_link(self):
        # #6332: the bytes before the return target are not execution history.
        base = 0x08801000
        words = (_lui(_RA, base >> 16), _ori(_RA, _RA, 0x1018), _jr(_RA), _NOP,
                 _jal(base + 24), _NOP, _jr(_RA), _NOP)
        with scratch_dir.TemporaryDirectory(prefix="unread_") as tmp:
            exe, output = _build_depth_probe(words, Path(tmp), base=base)
            self.assertIsNotNone(exe, output)
            rc, output, fields = _run_depth_probe(exe, 0)
            self.assertEqual((rc, fields.get("fatal")), (0, 0), output)

    def test_a_return_to_the_first_of_two_pc_reads_stops_by_name(self):
        # Failing before: only the last read was remembered, so the return to the first one ended the
        # body as if it had gone back to the caller (v0 = 7).
        for name, link in (("bal", lambda at: _regimm(_BAL, 0, at, at + 8)), ("jal", lambda at: _jal(at + 8))):
            words = (
                _i(0x05, _A0, 0, 24), _NOP,             # The other path calls 0x1010, so it is an entry.
                _j(0x1010), _NOP,
                _addu(_T0, _RA, 0),                     # 0x1010
                link(0x1014), _NOP,
                _i(0x05, _V0, 0, 8), _NOP,              # 0x101C: the first link; bne v0, zero, 0x1040
                _addu(_A0, _RA, 0),
                link(0x1028), _addiu(_V0, 0, 7),
                _addu(_RA, _A0, 0),                     # 0x1030: the second link
                _jr(_RA), _NOP, _NOP,                   # back to the first
                _addu(_RA, _T0, 0), _jr(_RA), _NOP,     # 0x1040
                *([_NOP] * 6),
                _jal(0x1010), _NOP, _jr(_RA), _NOP,     # 0x1064
            )
            for omit in ((), ("--omit-aot=0x1010",)):
                with self.subTest(name=name, interpreted=bool(omit)):
                    _, [(rc, output, fields)] = self._probe(words, (0,), codegen_args=omit)
                    if omit:  # The interpreter goes on at the link and stops at the host's return address.
                        self.assertNotEqual(rc, 0, output)
                        self.assertIn("SEMANTIC_BOUNDARY: target-not-executable", output)
                    else:
                        self.assertEqual(fields["fatal"], 1, output)
                        self.assertIn("returned to PC read link 0x0000101c", output)

    def test_linked_branch_mutants_fail_for_their_semantic(self):
        # L1: codegen keeps the target a label (the bug): the leaf's return ends the
        # caller before the link runs (v0 = 101, the issue's symptom).
        self._assert_mutant_fails(
            "L1-codegen-labels-the-callee", _linked_branch_in_body(_BAL), (0,),
            {"codegen.py": (
                "return (w >> 26) == 1 and entry_frame_balance.linked_branch_is_call(elf, addr, w, ranges)",
                "return False",
            )},
            lambda r: r[0][0] == 0 and r[0][2].get("v0") == 101,
        )
        # L2: the analyzer absorbs the callee again, so codegen has no body to call and
        # the call falls to the interpreter floor. (Before the floor decoded REGIMM
        # branches, it refused the leaf there.)
        self._assert_mutant_fails(
            "L2-analyzer-absorbs-the-callee", _linked_branch_in_body(_BAL, _LEAF_REGIMM), (0,),
            {"analyze.py": (
                "if (op == 1 and ((word >> 16) & 0x1F) in REGIMM_LINK_RT",
                "if (False and op == 1 and ((word >> 16) & 0x1F) in REGIMM_LINK_RT",
            )},
            lambda r: (r[0][0] == 0 and r[0][2].get("interp", 0) > 0)
            or (r[0][0] != 0
                and f"INTERP_REJECT: target=0x{_INBODY_LEAF:08x}" in r[0][1]),
        )
        # L3: a frame-releasing continuation is called. Its return goes past the caller
        # to the caller's own caller, so the call is not exact: the runtime has to unwind
        # that return (#1034) where the jump needs none. (Before that unwind existed, the
        # caller ran the inline data word at the link, or the return check stopped it.)
        self._assert_mutant_fails(
            "L3-continuation-is-called", _linked_branch_into_own_tail(), (0,),
            {"entry_frame_balance.py": (
                "return linked_target_role(elf, target, ranges, limit) != CONTINUATION",
                "return True",
            )},
            lambda r: (
                (r[0][0] == 0 and r[0][2].get("unwinds", 0) > 0)
                or (r[0][0] == 0 and r[0][2].get("v0") == 100 + 0x4000)
                or "AOT_RETURN_TARGET_MISMATCH" in r[0][1]
            ),
        )
        # L4: `bal .+8` is called: the "callee" is the caller's own continuation, so its
        # return goes past the caller and the runtime has to unwind it (#1034). (Before
        # that unwind existed, the PC read ran once as a call and again at the link, the
        # second time with the restored return address: v0 = 120, a0 = 0x1008.)
        self._assert_mutant_fails(
            "L4-read-the-pc-is-called", _read_the_pc(), (0,),
            {"analyze.py": ("if target == (source + 8) & 0xFFFFFFFF:", "if False:")},
            lambda r: (
                (r[0][0] == 0 and r[0][2].get("unwinds", 0) > 0)
                or (r[0][0] == 0 and r[0][2].get("v0") == 120 and r[0][2].get("a0") == 0x1008)
                or "AOT_RETURN_TARGET_MISMATCH" in r[0][1]
            ),
        )


def _make_escaped(name: str) -> str:
    """A file name as gcc writes it into a make rule: ``$`` doubled, ``#`` and spaces escaped."""
    return name.replace("$", "$$").replace("#", "\\#").replace(" ", "\\ ")


def _make_rule(target: Path, *names: Path | str) -> str:
    """The text of a dependency file: ``target: name ...`` on one line, as gcc writes it."""
    escaped = (_make_escaped(name.as_posix() if isinstance(name, Path) else name) for name in names)
    return f"{_make_escaped(target.as_posix())}: {' '.join(escaped)}\n"


def _fake_compile(command: list[str], extra: tuple[Path, ...] = ()) -> subprocess.CompletedProcess[str]:
    """A stand-in compiler run: the object, and the dependency file a successful ``gcc -MD -MF`` writes
    (the object as its target, then the translation unit and any *extra* file it read)."""
    obj = Path(command[command.index("-o") + 1])
    obj.write_bytes(b"object")
    unit = Path(command[command.index("-c") + 1])
    Path(command[command.index("-MF") + 1]).write_text(_make_rule(obj, unit, *extra), encoding="utf-8")
    return subprocess.CompletedProcess(command, 0, "", "")


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: gcc is required for the shared runtime objects")
class SharedRuntimeObjectTests(unittest.TestCase):
    """#3932: the unmutated runtime units and harnesses are compiled once per run and linked as
    objects, and the generic title header is generated once. A build must still compile every
    unit it mutates from its mutated copy (and a harness that reads one), and each shared object
    must be the one the build's own one-call compile would have produced."""

    _MARK = '#include "guest_interp.h"'
    _HARNESS = "depth_probe_harness.c"

    def setUp(self) -> None:
        # A fresh set of shared objects and a fresh command record for each test.
        self.objects = _SharedObjects()
        self.addCleanup(self.objects.cleanup)
        patcher = mock.patch(f"{__name__}._SHARED_OBJECTS", self.objects)
        patcher.start()
        self.addCleanup(patcher.stop)
        _GCC_COMMANDS.clear()

    def build(self, work: Path, **kwargs: object) -> tuple[list[str], list[list[str]]]:
        """The build's link command and the shared-object compiles it caused."""
        start = len(_GCC_COMMANDS)
        exe, output = _build_depth_probe(_linked_recursion(), work, **kwargs)  # type: ignore[arg-type]
        self.assertIsNotNone(exe, output)
        commands = _GCC_COMMANDS[start:]
        return commands[-1], [command for command in commands[:-1] if "-c" in command]

    def test_a_mutated_unit_is_compiled_from_its_mutated_copy(self) -> None:
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            work = Path(tmp)
            self.build(work)    # caches every unmutated unit, guest_interp.c included
            mutated_dir = work / "mutated"
            mutated_dir.mkdir()
            link, objects = self.build(mutated_dir, mutate={
                "guest_interp.c": (self._MARK, self._MARK + "\n/* #3932 mutated copy */"),
            })
            copy = str(mutated_dir / "guest_interp.c")
            self.assertIn(copy, link, "the mutated copy was not compiled by the build that mutated it")
            self.assertFalse([arg for arg in link if arg.endswith("guest_interp.o")],
                             "a shared object stood in for the mutated guest_interp.c")
            self.assertEqual(objects, [], "the second build compiled shared objects again")
            for unit in _RUNTIME_UNITS - {GUEST_INTERP}:
                self.assertNotIn(str(unit), link)
                self.assertEqual(len([arg for arg in link if arg.endswith(f"{unit.stem}.o")]), 1, unit.name)
            # The harness reads no mutated copy here, so the first build's object stands in for it.
            self.assertEqual(len([arg for arg in link if arg.endswith("depth_probe_harness.o")]), 1)
            # A mutated recomp.c (or recomp.h) is read through the harness: that build compiles
            # its own harness, from its own folder, so it reads the mutated copy.
            for name in ("recomp.c", "recomp.h"):
                with self.subTest(mutated=name):
                    harness_dir = work / f"mutated_{name.replace('.', '_')}"
                    harness_dir.mkdir()
                    mark = self._MARK if name == "recomp.c" else "#define PSP_RECOMP_RT_H"
                    link, objects = self.build(harness_dir, mutate={
                        name: (mark, mark + "\n/* #3932 mutated copy */"),
                    })
                    self.assertNotEqual((harness_dir / name).read_bytes(), _HARNESS_SOURCES[name].read_bytes())
                    self.assertIn(str(harness_dir / self._HARNESS), link,
                                  "the harness that reads the mutated copy was not compiled by its build")
                    self.assertFalse([arg for arg in link if arg.endswith("depth_probe_harness.o")],
                                     "a shared harness object stood in for one that reads a mutated copy")
                    self.assertEqual(objects, [], "the build compiled shared objects again")

    def test_each_shared_object_is_compiled_with_the_builds_own_flags(self) -> None:
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            work = Path(tmp)
            link, objects = self.build(work, codegen_args=("--stack-census",))
            # Every runtime unit, and the harness.
            self.assertEqual(len(objects), len(_RUNTIME_UNITS) + 1)
            compiled = set()
            harnesses = []
            for command in objects:
                self.assertEqual(command[-4:-2][0], "-c")
                unit, obj = Path(command[-3]), Path(command[-1])
                if unit in _RUNTIME_UNITS:
                    compiled.add(unit)
                else:
                    # The harness is compiled from the same text, beside the same header.
                    harnesses.append(unit)
                    self.assertEqual(unit, obj.parent / self._HARNESS)
                    self.assertEqual(unit.read_bytes(), (work / self._HARNESS).read_bytes())
                # The compile also lists the files it read (-MD -MF), which decide the object's reuse.
                self.assertEqual(command[-7:-5], ["-MD", "-MF"])
                shared_flags = command[1:-7]
                self.assertEqual(command[0], link[0])
                build_flags = link[1:1 + len(shared_flags)]
                self.assertEqual(len(shared_flags), len(build_flags))
                for ours, theirs in zip(shared_flags, build_flags, strict=True):
                    if theirs == str(work):
                        # Only the scratch folder differs, and it holds the same generated header.
                        self.assertEqual(Path(ours), obj.parent)
                        self.assertEqual((obj.parent / _WORK_HEADER).read_bytes(),
                                         (work / _WORK_HEADER).read_bytes())
                    else:
                        self.assertEqual(ours, theirs)
                self.assertIn("-DSR_STACK_CENSUS_ENABLED", shared_flags)
                self.assertIn(str(obj), link)
            self.assertEqual(compiled, set(_RUNTIME_UNITS))
            self.assertEqual(len(harnesses), 1)
            # The link keeps today's input order, each unit in its own place.
            order = [Path(arg).stem for arg in link if arg.endswith((".c", ".o"))]
            self.assertEqual(order[-8:], ["guest_interp", "perf", "sr_coro", "cpu_lle", "domain_mode",
                                          "stale_code", "title_config", "vfpu_tables"])
            # The harness leads, and the fixture's words follow it, compiled by this build.
            self.assertEqual(order[:2], ["depth_probe_harness", "probe_image"])
            self.assertIn(str(work / "probe_image.c"), link)
            image = (work / "probe_image.c").read_text(encoding="utf-8")
            self.assertIn(", ".join(f"0x{w & 0xFFFFFFFF:08x}u" for w in _linked_recursion()), image)

    def test_the_units_read_only_the_generated_header_from_the_build_folder(self) -> None:
        """A shared object is keyed on sr_title_config.h alone; any other per-build input it
        read (a generated or mutated file) would make it stale for the next build."""
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            work = Path(tmp)
            link, _objects = self.build(work)
            flags = [arg for arg in link[1:] if not arg.endswith((".c", ".o"))][:-3]
            self.assertIn(str(work), flags)
            seen: set[str] = set()
            for unit in sorted(_RUNTIME_UNITS):
                deps = subprocess.run([link[0], *flags, "-MM", str(unit)], cwd=ROOT,
                                      capture_output=True, text=True)
                self.assertEqual(deps.returncode, 0, deps.stderr)
                inside = {Path(word).name for word in deps.stdout.replace("\\\n", " ").split()
                          if word.startswith(str(work)) or word.startswith(work.as_posix())}
                self.assertLessEqual(inside, {_WORK_HEADER}, f"{unit.name} reads {inside}")
                seen |= inside
            # The scan does see the build folder: title_config.c reads its generated header there.
            self.assertEqual(seen, {_WORK_HEADER})

    def test_each_harness_reads_only_its_header_and_source_copies_from_the_build_folder(self) -> None:
        """A shared harness object is keyed on its text, sr_title_config.h and the source copies
        the build's folder holds; any other per-build input it read (the generated code, the
        fixture's words) would make it stale for the next build. Scanned in each builder's own
        folder, as the build compiles it."""
        scans: dict[str, set[str]] = {}
        real = self.objects.object_for

        def scan(unit: Path, flags: list[str], work: Path) -> Path | None:
            if unit.name in _HARNESSES and unit.parent == work:
                deps = subprocess.run([CC or "gcc", *flags, "-MM", str(unit)], cwd=ROOT,
                                      capture_output=True, text=True)
                self.assertEqual(deps.returncode, 0, deps.stderr)
                scans[unit.name] = {Path(word).name for word in deps.stdout.replace("\\\n", " ").split()
                                    if word.startswith(str(work)) or word.startswith(work.as_posix())}
            return real(unit, flags, work)

        with mock.patch.object(self.objects, "object_for", side_effect=scan):
            with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
                self.build(Path(tmp))
            compile_rc, output, _run_rc, _run_output = _build_and_run()
            self.assertEqual(compile_rc, 0, output)
            compile_rc, output, _run_rc, _run_output = _build_and_run_stack_census(
                (0x03E00008, 0x00000000), "SR_STACK_CENSUS_COMPLETE")
            self.assertEqual(compile_rc, 0, output)
        self.assertEqual(set(scans), set(_HARNESSES))
        for name, inside in scans.items():
            self.assertLessEqual(inside, {name, _WORK_HEADER, *_HARNESS_SOURCES}, f"{name} reads {inside}")
            # The scan does see the build folder: the harness itself is there.
            self.assertIn(name, inside, f"the scan of {name} did not see the build folder")
        # _build_and_run's harness reads its folder's recomp.c copy, which the key names.
        self.assertIn(RECOMP.name, scans[SELFTEST.name])

    def test_a_harness_object_is_reused_only_for_the_same_text_copies_flags_and_header(self) -> None:
        fake_gcc = _fake_compile

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=fake_gcc) as gcc:
            work, other = Path(tmp) / "a", Path(tmp) / "b"
            for folder in (work, other):
                folder.mkdir()
                (folder / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
                (folder / self._HARNESS).write_text("int harness;\n", encoding="utf-8")

            def flags(folder: Path) -> list[str]:
                return ["-O0", "-I", str(folder)]

            first = self.objects.object_for(work / self._HARNESS, flags(work), work)
            self.assertIsNotNone(first)
            assert first is not None
            self.assertEqual((first.parent / self._HARNESS).read_text(encoding="utf-8"), "int harness;\n")
            # Another build (another fixture: its words are not in the harness) shares the object.
            self.assertEqual(self.objects.object_for(other / self._HARNESS, flags(other), other), first)
            self.assertEqual(gcc.call_count, 1)
            self.assertNotEqual(self.objects.object_for(other / self._HARNESS, ["-DX", *flags(other)], other),
                                first)
            (other / _WORK_HEADER).write_text("#define A 2\n", encoding="utf-8")
            self.assertNotEqual(self.objects.object_for(other / self._HARNESS, flags(other), other), first)
            # Another text (a runtime module's defines) is another object.
            (work / self._HARNESS).write_text("#define PROBE_RUNTIME_MODULE\nint harness;\n", encoding="utf-8")
            self.assertNotEqual(self.objects.object_for(work / self._HARNESS, flags(work), work), first)
            self.assertEqual(gcc.call_count, 4)
            # An unmutated copy of a harness source is another object, compiled beside that copy.
            (work / self._HARNESS).write_text("int harness;\n", encoding="utf-8")
            (work / RECOMP.name).write_bytes(RECOMP.read_bytes())
            with_copy = self.objects.object_for(work / self._HARNESS, flags(work), work)
            self.assertIsNotNone(with_copy)
            assert with_copy is not None
            self.assertNotEqual(with_copy, first)
            self.assertEqual((with_copy.parent / RECOMP.name).read_bytes(), RECOMP.read_bytes())
            self.assertEqual(gcc.call_count, 5)
            # A mutated copy: the build compiles its harness itself.
            (work / RECOMP.name).write_bytes(RECOMP.read_bytes() + b"\n/* #3932 mutated copy */\n")
            self.assertIsNone(self.objects.object_for(work / self._HARNESS, flags(work), work))
            # Generated code, and a harness outside the build's own folder, are never shared.
            self.assertIsNone(self.objects.object_for(work / "probe.c", flags(work), work))
            self.assertIsNone(self.objects.object_for(other / self._HARNESS, flags(work), work))
            self.assertEqual(gcc.call_count, 5)

    def test_the_title_header_is_generated_once_and_copied_into_each_build(self) -> None:
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            first, second, fresh = (Path(tmp) / name for name in ("first", "second", "fresh"))
            for folder in (first, second, fresh):
                folder.mkdir()
            with mock.patch(f"{__name__}.subprocess.run", wraps=subprocess.run) as run:
                for folder in (first, second):
                    result = self.objects.title_config(folder)
                    self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(len([call for call in run.call_args_list
                                  if str(TITLE_CONFIG_TOOL) in call.args[0]]), 1)
            # Each build holds the bytes the generator writes for it, as it did when each ran it.
            direct = subprocess.run(
                [sys.executable, str(TITLE_CONFIG_TOOL), "--output", str(fresh / _WORK_HEADER)],
                cwd=ROOT, capture_output=True, text=True,
            )
            self.assertEqual(direct.returncode, 0, direct.stderr)
            for folder in (first, second):
                self.assertEqual((folder / _WORK_HEADER).read_bytes(), (fresh / _WORK_HEADER).read_bytes())

    def test_a_failed_title_header_run_is_reported_to_every_build(self) -> None:
        failed = subprocess.CompletedProcess([], 2, "", "ERROR: #3932 generator failure\n")
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}.subprocess.run", return_value=failed) as run:
            work = Path(tmp)
            for _build in range(2):
                result = self.objects.title_config(work)
                self.assertEqual(result.returncode, 2)
                self.assertIn("#3932 generator failure", result.stderr)
            self.assertEqual(run.call_count, 2, "a failed run must not stand in for the next build's")
            self.assertFalse((work / _WORK_HEADER).exists())

    def test_a_harness_object_is_rebuilt_when_a_header_it_reads_changes(self) -> None:
        """A header the harness includes through its own includes is not in the object's key, so the
        compile's own dependency list decides: another content, even at the same size and time,
        compiles again, and an unchanged header does not."""
        def fake_gcc(command: list[str]) -> subprocess.CompletedProcess[str]:
            return _fake_compile(command, extra=(transitive,))

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=fake_gcc) as gcc:
            root = Path(tmp)
            work = root / "work"
            work.mkdir()
            transitive = root / "include" / "sr_coro.h"
            transitive.parent.mkdir()
            transitive.write_text("#define STARTUP_MARK 'A'\n", encoding="utf-8")
            stat = transitive.stat()
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text('#include "sr_coro.h"\nint harness;\n', encoding="utf-8")
            flags = ["-O0", "-I", str(work), "-I", str(transitive.parent)]
            first = self.objects.object_for(work / self._HARNESS, flags, work)
            self.assertIsNotNone(first)
            self.assertEqual(self.objects.object_for(work / self._HARNESS, flags, work), first)
            self.assertEqual(gcc.call_count, 1, "an unchanged header must not compile again")
            transitive.write_text("#define STARTUP_MARK 'B'\n", encoding="utf-8")
            os.utime(transitive, ns=(stat.st_atime_ns, stat.st_mtime_ns))   # the same size and time
            second = self.objects.object_for(work / self._HARNESS, flags, work)
            self.assertIsNotNone(second)
            self.assertNotEqual(second, first, "the object built from the old header was reused")
            self.assertEqual(gcc.call_count, 2)
            self.assertEqual(self.objects.object_for(work / self._HARNESS, flags, work), second)
            self.assertEqual(gcc.call_count, 2)

    def test_the_dependency_list_reader_undoes_every_make_escape(self) -> None:
        def parsed(text: str) -> tuple[str, ...] | None:
            depfile = Path(tmp) / "unit.d"
            depfile.write_bytes(text.encode("utf-8"))
            return _dependency_files(depfile, check_exist=False)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            self.assertEqual(parsed("t.o: a.h b.h\n"), ("a.h", "b.h"))
            self.assertEqual(parsed("t.o: dir\\#x/a.h\n"), ("dir#x/a.h",))
            self.assertEqual(parsed("t.o: sp\\ ace/a.h\n"), ("sp ace/a.h",))
            self.assertEqual(parsed("t.o: d$$/a.h\n"), ("d$/a.h",))
            backslash = chr(92)   # the continuation lines are built, not spelled, so no escape reads as a path
            self.assertEqual(parsed(f"t.o: a.h {backslash}\n b.h {backslash}\r\n c.h\n"), ("a.h", "b.h", "c.h"))
            self.assertEqual(parsed("C:/x/t.o: C:/x/a.h C:/y/b.h\n"), ("C:/x/a.h", "C:/y/b.h"))
            windows_name = f"C:{backslash}dir{backslash}a.h"
            self.assertEqual(parsed(f"t.o: {windows_name}\n"), (windows_name,))
            # A backslash before a space is doubled and the space escaped (three in all); before a
            # `#` the `#` is escaped (two in all); before `$$` it stays as it is.
            self.assertEqual(parsed("t.o: a\\\\\\ b.h\n"), ("a\\ b.h",))
            self.assertEqual(parsed("t.o: dir\\\\#x.h\n"), ("dir\\#x.h",))
            self.assertEqual(parsed("t.o: a\\$$b.h\n"), ("a\\$b.h",))
            self.assertIsNone(parsed("t.o: a\\$b.h\n"), "a backslash before `$` is not an escape make writes")
            # What it cannot read with certainty is not a list at all.
            for text in ("", "no colon here\n", "t.o: a$b.h\n", "t.o: a#b.h\n", "t.o: a$\n"):
                self.assertIsNone(parsed(text), text)

    def test_a_harness_object_rebuilds_for_a_changed_header_under_any_directory_name(self) -> None:
        """Real compiler: the dependency list names the header under a path with characters make
        escapes or the reader could misread, and a replacement of the same size and time rebuilds
        the object (it does not fall back on a header it believes absent)."""
        names = ["plain", "hash#dir", "sp ace", "dollar$dir", "pct%dir", "eq=dir", "caf\u00e9", "a #$%= \u00e9 z"]
        for name in names:
            with self.subTest(directory=name), scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
                root = Path(tmp)
                work = root / "work"
                work.mkdir()
                include = root / name / "inc"
                include.mkdir(parents=True)
                header = include / "sr_coro.h"
                header.write_text("#define STARTUP_MARK 1\n", encoding="utf-8")
                stat = header.stat()
                (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
                (work / self._HARNESS).write_text('#include "sr_coro.h"\nint harness_mark = STARTUP_MARK;\n',
                                                  encoding="utf-8")
                flags = ["-O0", "-I", str(work), "-I", str(include)]
                first = self.objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(first)
                header.write_text("#define STARTUP_MARK 2\n", encoding="utf-8")   # the same size
                os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))        # and the same time
                second = self.objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(second)
                self.assertNotEqual(second, first, f"the object built from the old header under {name!r} was reused")

    _MARKER_MAIN = '#include <stdio.h>\nint harness_mark(void);\nint main(void) { printf("%d\\n", harness_mark()); return 0; }\n'

    def _marker_run(self, obj: Path, work: Path) -> str:
        """Link *obj* with a main that prints the harness's marker and run it, as the builds do: the
        program's output, or what went wrong."""
        main = work / "main.c"
        main.write_text(self._MARKER_MAIN, encoding="utf-8")
        exe = work / "marker.exe"
        link = subprocess.run([CC or "gcc", str(obj), str(main), "-o", str(exe)], capture_output=True, text=True)
        if link.returncode != 0:
            return "LINK FAILED"
        return subprocess.run([str(exe)], capture_output=True, text=True).stdout.strip()

    def _real_case(
        self,
        depfile_edit: Callable[[Path, Path, Path, Path], None] | None = None,
        record_edit: Callable[[_SharedObjects, tuple[object, ...], Path], None] | None = None,
        header_changes: bool = True,
    ) -> tuple[list[str], list[int]]:
        """One real compile, link and run of a harness whose header is then replaced by other bytes of the
        same size and modification time: (the programs' outputs, the compiles each object_for made).

        ``depfile_edit(depfile, unit, obj, header)`` rewrites the dependency file after the first compile
        (what a damaged record looks like); ``record_edit(objects, key, obj)`` damages the kept record."""
        real_gcc = _gcc
        compiles: list[int] = []

        def gcc(command: list[str]) -> subprocess.CompletedProcess[str]:
            compiles.append(1)
            result = real_gcc(command)
            if depfile_edit is not None and len(compiles) == 1 and result.returncode == 0:
                depfile_edit(Path(command[command.index("-MF") + 1]), Path(command[command.index("-c") + 1]),
                             Path(command[-1]), header)
            return result

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            root = Path(tmp)
            work, include = root / "work", root / "include"
            work.mkdir()
            include.mkdir()
            header = include / "sr_coro.h"
            header.write_text("#define STARTUP_MARK 1\n", encoding="utf-8")
            stat = header.stat()
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text('#include "sr_coro.h"\nint harness_mark(void) { return STARTUP_MARK; }\n',
                                              encoding="utf-8")
            flags = ["-O0", "-I", str(work), "-I", str(include)]
            objects = _SharedObjects()
            self.addCleanup(objects.cleanup)
            outputs: list[str] = []
            counts: list[int] = []
            with mock.patch(f"{__name__}._gcc", side_effect=gcc):
                first = objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(first)
                assert first is not None
                outputs.append(self._marker_run(first, work))
                counts.append(len(compiles))
                if record_edit is not None:
                    record_edit(objects, next(iter(objects._objects)), first)
                if header_changes:
                    header.write_text("#define STARTUP_MARK 2\n", encoding="utf-8")   # the same size
                    os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))        # and the same time
                second = objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(second)
                assert second is not None
                outputs.append(self._marker_run(second, work))
                counts.append(len(compiles))
        return outputs, counts

    _SWITCH_HARNESS = (
        "int harness_mark(void) {\n#ifdef __clang__\n    return 20;\n#elif defined(NK_CC_MARK)\n"
        "    return NK_CC_MARK;\n#else\n    return 10;\n#endif\n}\n"
    )

    @staticmethod
    def _write_driver(path: Path, real: str, *flags: str, pad: int = 0) -> None:
        """A one-line driver at *path* that runs the compiler *real* with *flags* first, then *pad* bytes
        of comment lines it never reaches (a driver far larger than a wrapper script)."""
        line = " ".join(flags)
        filler = "".join(f"{'rem' if os.name == 'nt' else '#'} {'x' * 90}\n" for _ in range(pad // 95))
        if os.name == "nt":
            text = f'@"{real}" {line} %*\r\n' + ("@exit /b %ERRORLEVEL%\r\n" if pad else "")
            path.write_text(text + filler.replace("\n", "\r\n"), encoding="utf-8", newline="")
        else:
            path.write_text(f"#!/bin/sh\nexec '{real}' {line} \"$@\"\n" + filler, encoding="utf-8", newline="")
            path.chmod(0o755)

    def _switched_driver(self, second: tuple[str, ...], same_stamp: bool, pad: int = 0
                         ) -> tuple[list[str], list[int]]:
        """One process, one ``_SharedObjects``, one driver path: compile and run a harness whose result is a
        compiler's predefined macro, replace the driver's file by another compiler (or other flags), compile
        and run it again: (the programs' outputs, the compiles made after each step: first, second, third)."""
        real_gcc = _gcc
        compiles: list[int] = []

        def counting(command: list[str]) -> subprocess.CompletedProcess[str]:
            compiles.append(1)
            return real_gcc(command)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            root = Path(tmp)
            work = root / "work"
            work.mkdir()
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text(self._SWITCH_HARNESS, encoding="utf-8")
            driver = root / ("cc.cmd" if os.name == "nt" else "cc")
            gcc = shutil.which("gcc")
            assert gcc is not None
            self._write_driver(driver, gcc, "-DNK_CC_MARK=1", pad=pad)
            objects = _SharedObjects()
            self.addCleanup(objects.cleanup)
            flags = ["-O0", "-I", str(work)]
            outputs: list[str] = []
            counts: list[int] = []
            with mock.patch(f"{__name__}.CC", str(driver)), mock.patch(f"{__name__}._gcc", side_effect=counting):
                first = objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(first)
                assert first is not None
                outputs.append(self._marker_run(first, work))
                counts.append(len(compiles))
                stat = driver.stat()
                real = second[0] if second[0] != "gcc" else gcc
                self._write_driver(driver, real, *second[1:], pad=pad)
                if same_stamp:
                    os.utime(driver, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                    self.assertEqual(driver.stat().st_size, stat.st_size, "the case needs a same-size driver")
                else:
                    os.utime(driver, ns=(stat.st_atime_ns, stat.st_mtime_ns + 2_000_000_000))
                after = objects.object_for(work / self._HARNESS, flags, work)
                self.assertIsNotNone(after)
                assert after is not None
                outputs.append(self._marker_run(after, work))
                counts.append(len(compiles))
                objects.object_for(work / self._HARNESS, flags, work)
                counts.append(len(compiles))
        return outputs, counts

    def test_a_driver_larger_than_a_wrapper_script_is_still_validated_by_its_content(self) -> None:
        """No size threshold: a 70 KB driver edited to other flags at the same size and time compiles again."""
        outputs, counts = self._switched_driver(("gcc", "-DNK_CC_MARK=2"), same_stamp=True, pad=70_000)
        self.assertGreater(len(self._SWITCH_HARNESS), 0)
        self.assertEqual(outputs, ["1", "2"])
        self.assertEqual(counts, [1, 2, 2])

    def _include_order_case(self) -> tuple[list[str], list[int]]:
        """Two include directories, the selected header first present only in the second; then in the first too."""
        real_gcc = _gcc
        compiles: list[int] = []

        def counting(command: list[str]) -> subprocess.CompletedProcess[str]:
            compiles.append(1)
            return real_gcc(command)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=counting):
            root = Path(tmp)
            work = root / "work"
            work.mkdir()
            first, second = root / "first", root / "second"
            first.mkdir()
            second.mkdir()
            (second / "selected.h").write_text("#define SELECTED 1\n", encoding="utf-8")
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text(
                "#include <selected.h>\nint harness_mark(void) { return SELECTED; }\n", encoding="utf-8")
            flags = ["-O0", "-I", str(work), "-I", str(first), "-I", str(second)]
            outputs: list[str] = []
            counts: list[int] = []

            def run() -> str:
                obj = self.objects.object_for(work / self._HARNESS, flags, work)
                assert obj is not None
                return self._marker_run(obj, work)

            outputs.append(run())
            counts.append(len(compiles))
            (first / "selected.h").write_text("#define SELECTED 2\n", encoding="utf-8")
            outputs.append(run())
            counts.append(len(compiles))
            outputs.append(run())
            counts.append(len(compiles))
        return outputs, counts

    def test_a_header_added_to_an_earlier_include_directory_compiles_again(self) -> None:
        """Object level: the compile's own dependency list names the header from the second directory, and
        nothing it names changed, but another file is now the one the compiler selects."""
        outputs, counts = self._include_order_case()
        self.assertEqual(outputs, ["1", "2", "2"])
        self.assertEqual(counts, [1, 2, 2])

    _DIRECT_MAIN = ('#include <stdio.h>\n#include <selected.h>\n'
                    'int main(void) { printf("%d\\n", SELECTED); return 0; }\n')

    def _direct_unit_case(self, edit: Callable[[Path, Path], None]) -> tuple[list[str], list[int]]:
        """A unit compiled and linked in one command (no separate object, so no record of its own), built three
        times with real gcc, *edit(first, second)* made to its include directories before the second:
        (the programs' outputs, the compiler calls made so far after each build)."""
        real_gcc = _gcc
        compiles: list[int] = []

        def counting(command: list[str]) -> subprocess.CompletedProcess[str]:
            compiles.append(1)
            return real_gcc(command)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=counting):
            root = Path(tmp)
            work = root / "work"
            work.mkdir()
            first, second = root / "first", root / "second"
            first.mkdir()
            second.mkdir()
            (second / "selected.h").write_text("#define SELECTED 1\n", encoding="utf-8")
            (work / "main.c").write_text(self._DIRECT_MAIN, encoding="utf-8")
            flags = ["-O0", "-I", str(work), "-I", str(first), "-I", str(second)]
            outputs: list[str] = []
            counts: list[int] = []
            for step in range(3):
                if step == 1:
                    edit(first, second)
                exe = work / "direct.exe"
                result = _compile_and_link(flags, [work / "main.c"], exe, work)
                self.assertEqual(result.returncode, 0, result.stderr)
                outputs.append(subprocess.run([str(exe)], capture_output=True, text=True).stdout.strip())
                counts.append(len(compiles))
        return outputs, counts

    def test_a_header_added_to_an_earlier_include_directory_is_seen_by_a_directly_compiled_unit(self) -> None:
        def edit(first: Path, second: Path) -> None:
            (first / "selected.h").write_text("#define SELECTED 2\n", encoding="utf-8")

        outputs, counts = self._direct_unit_case(edit)
        self.assertEqual(outputs, ["1", "2", "2"])
        self.assertEqual(counts, [1, 2, 3], "nothing above the compiler answers for a unit it compiles itself")

    def test_a_header_edited_in_place_is_seen_by_a_directly_compiled_unit(self) -> None:
        """The reviewed case (round 6): the already selected header edited in place, at the same size and time."""
        def edit(first: Path, second: Path) -> None:
            header = second / "selected.h"
            stat = header.stat()
            header.write_text("#define SELECTED 2\n", encoding="utf-8")
            os.utime(header, ns=(stat.st_atime_ns, stat.st_mtime_ns))

        outputs, counts = self._direct_unit_case(edit)
        self.assertEqual(outputs, ["1", "2", "2"])
        self.assertEqual(counts, [1, 2, 3])

    @staticmethod
    def _link_commands(commands: list[list[str]]) -> list[list[str]]:
        """The compiler commands that link an executable (an ``-o`` and no ``-c``): what really ran."""
        return [command for command in commands if "-o" in command and "-c" not in command]

    def test_every_entry_point_that_builds_links_a_real_executable_each_time_it_is_called(self) -> None:
        """Every function of this module that builds something (``_build_depth_probe``, ``_build_and_run_stack_census``,
        ``_build_and_run``) runs the compiler's link command on every call: two identical calls make two real
        gcc link invocations (counted at ``_gcc``, below ``_compile_and_link``, so a helper that returns an
        earlier executable before calling gcc is seen), and each call's build succeeded."""
        entries: dict[str, Callable[[Path], bool]] = {
            "_build_depth_probe": lambda work: _build_depth_probe(_linked_recursion(), work)[0] is not None,
            "_build_and_run_stack_census": lambda work: _build_and_run_stack_census(
                (0x03E00008, 0x00000000), "SR_STACK_CENSUS_COMPLETE")[0] == 0,
            "_build_and_run": lambda work: _build_and_run()[0] == 0,
        }
        real_gcc = _gcc
        for name, call in entries.items():
            commands: list[list[str]] = []

            def recording(command: list[str], log: list[list[str]] = commands) -> subprocess.CompletedProcess[str]:
                log.append(list(command))
                return real_gcc(command)

            with self.subTest(entry=name), mock.patch(f"{__name__}._gcc", side_effect=recording):
                for _ in range(2):
                    with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
                        self.assertTrue(call(Path(tmp)), f"{name}: the build did not succeed")
                links = self._link_commands(commands)
                self.assertEqual(len(links), 2, f"{name}: gcc linked {len(links)} times for two builds")

    def test_a_changed_shared_object_is_relinked_into_the_executable(self) -> None:
        """The link helper's own decision, with a shared object among its inputs: after the object is compiled
        again (the compiler behind the command changed), the executable is linked again and prints the new
        marker; an unchanged object is still linked again (nothing is served from an earlier link)."""
        gcc = shutil.which("gcc")
        assert gcc is not None
        real_gcc = _gcc
        commands: list[list[str]] = []

        def recording(command: list[str]) -> subprocess.CompletedProcess[str]:
            commands.append(list(command))
            return real_gcc(command)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=recording):
            root = Path(tmp)
            work = root / "work"
            work.mkdir()
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text(self._SWITCH_HARNESS, encoding="utf-8")
            (work / "main.c").write_text(self._MARKER_MAIN, encoding="utf-8")
            driver = root / ("cc.cmd" if os.name == "nt" else "cc")
            self._write_driver(driver, gcc, "-DNK_CC_MARK=1")
            flags = ["-O0", "-I", str(work)]
            exe = work / "linked.exe"
            outputs: list[str] = []
            with mock.patch(f"{__name__}.CC", str(driver)):
                for step in range(3):
                    if step == 1:
                        stat = driver.stat()
                        self._write_driver(driver, gcc, "-DNK_CC_MARK=2")
                        os.utime(driver, ns=(stat.st_atime_ns, stat.st_mtime_ns))
                    result = _compile_and_link(flags, [work / self._HARNESS, work / "main.c"], exe, work)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    outputs.append(subprocess.run([str(exe)], capture_output=True, text=True).stdout.strip())
            self.assertEqual(outputs, ["1", "2", "2"])
            self.assertEqual(len(self._link_commands(commands)), 3, "each build must run gcc's link command")

    def test_a_driver_replaced_at_the_same_path_compiles_again_in_one_process(self) -> None:
        """The compiler behind one command changes inside a run: its record no longer vouches for the object."""
        outputs, counts = self._switched_driver(("gcc", "-DNK_CC_MARK=2"), same_stamp=False)
        self.assertEqual(outputs, ["1", "2"])
        self.assertEqual(counts, [1, 2, 2], "the changed driver compiled again once; an unchanged one reuses")

    def test_a_driver_replaced_by_a_same_size_edit_at_the_same_time_compiles_again(self) -> None:
        outputs, counts = self._switched_driver(("gcc", "-DNK_CC_MARK=2"), same_stamp=True)
        self.assertEqual(outputs, ["1", "2"])
        self.assertEqual(counts, [1, 2, 2])

    def test_gcc_replaced_by_clang_at_the_same_path_compiles_again(self) -> None:
        clang = shutil.which("clang")
        if clang is None:
            raise unittest.SkipTest("no clang on this host: the wrapper cases above cover the switch")
        outputs, counts = self._switched_driver((clang, "-DNK_CC_MARK=1"), same_stamp=False)
        self.assertEqual(outputs, ["1", "20"], "clang's own predefined macro must reach the object")
        self.assertEqual(counts, [1, 2, 2])

    def test_a_changed_driver_environment_compiles_again(self) -> None:
        """CPATH and its kin change what the compiler reads without touching its command line."""
        real_gcc = _gcc
        compiles: list[int] = []

        def counting(command: list[str]) -> subprocess.CompletedProcess[str]:
            compiles.append(1)
            return real_gcc(command)

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            work = Path(tmp) / "work"
            work.mkdir()
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            (work / self._HARNESS).write_text(self._SWITCH_HARNESS, encoding="utf-8")
            objects = _SharedObjects()
            self.addCleanup(objects.cleanup)
            flags = ["-O0", "-I", str(work)]
            with mock.patch(f"{__name__}._gcc", side_effect=counting):
                with mock.patch.dict(os.environ, {"CPATH": ""}):
                    self.assertIsNotNone(objects.object_for(work / self._HARNESS, flags, work))
                    self.assertIsNotNone(objects.object_for(work / self._HARNESS, flags, work))
                    self.assertEqual(len(compiles), 1, "an unchanged environment reuses the object")
                with mock.patch.dict(os.environ, {"CPATH": str(work)}):
                    self.assertIsNotNone(objects.object_for(work / self._HARNESS, flags, work))
                    self.assertEqual(len(compiles), 2, "another CPATH must compile again")

    def test_an_untouched_tree_reuses_its_object_in_a_real_compile_link_and_run(self) -> None:
        outputs, counts = self._real_case(header_changes=False)
        self.assertEqual(outputs, ["1", "1"])
        self.assertEqual(counts, [1, 1], "an untouched tree compiled its harness object again")

    def test_every_way_a_dependency_record_can_be_wrong_compiles_again_in_a_real_run(self) -> None:
        """Each case damages the record of the real compile in one way (the dependency file it wrote, or
        the kept record), and the next build, after the header is replaced by the same size and time, must
        compile again and run the new header: a damaged record never stands in for a good one."""
        def write(text: str) -> Callable[[Path, Path, Path, Path], None]:
            def edit(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
                depfile.write_text(text, encoding="utf-8", newline="")
            return edit

        def rule(*names: str) -> Callable[[Path, Path, Path, Path], None]:
            """A rule for the real target, naming 'unit', 'header', 'work header' or a literal word, in order."""
            def edit(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
                known = {"unit": unit, "header": header, "work header": unit.with_name(_WORK_HEADER)}
                words = [known.get(name, name) for name in names]
                depfile.write_text(_make_rule(obj, *words), encoding="utf-8", newline="")
            return edit

        def other_target(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
            depfile.write_text(_make_rule(obj.with_name("other.o"), unit), encoding="utf-8", newline="")

        def truncated(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
            backslash = chr(92)
            depfile.write_text(f"{_make_escaped(obj.as_posix())}: {_make_escaped(unit.as_posix())} {backslash}\n",
                               encoding="utf-8", newline="")

        def cut_off(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
            depfile.write_text(_make_rule(obj, unit).rstrip("\n"), encoding="utf-8", newline="")

        def unknown_syntax(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
            depfile.write_text(_make_rule(obj, unit).rstrip("\n") + " # the header is not listed\n",
                               encoding="utf-8", newline="")

        def missing_file(depfile: Path, unit: Path, obj: Path, header: Path) -> None:
            depfile.write_text(_make_rule(obj, unit, header.with_name("gone.h")), encoding="utf-8", newline="")

        def other_command(objects: _SharedObjects, key: tuple[object, ...], obj: Path) -> None:
            kept, record = objects._objects[key]
            assert record is not None
            objects._objects[key] = (kept, dataclasses.replace(record, command=(*record.command, "-DNK_OTHER")))

        def other_compiler(objects: _SharedObjects, key: tuple[object, ...], obj: Path) -> None:
            kept, record = objects._objects[key]
            assert record is not None
            objects._objects[key] = (kept, dataclasses.replace(record, compiler="another compiler"))

        def replaced_object(objects: _SharedObjects, key: tuple[object, ...], obj: Path) -> None:
            obj.write_bytes(b"not the object the compile wrote")

        depfile_cases = {
            "empty": write(""),
            "target only": rule(),
            "wrong target": other_target,
            "source missing from the list": rule("work header"),
            "extra unknown syntax": unknown_syntax,
            "truncated mid-line": truncated,
            "cut off before the newline": cut_off,
            "a listed file missing": missing_file,
        }
        for label, edit in depfile_cases.items():
            with self.subTest(record=label):
                outputs, counts = self._real_case(depfile_edit=edit)
                self.assertEqual(outputs, ["1", "2"], f"{label}: the stale harness ran")
                self.assertEqual(counts, [1, 2], f"{label}: the object was reused")
        # A good record, a header that changed: its digest no longer matches.
        outputs, counts = self._real_case()
        self.assertEqual((outputs, counts), (["1", "2"], [1, 2]), "digest mismatch")
        # A good record that no longer describes what is on disk or how it was made.
        for label, record_edit in {"another command line": other_command, "another compiler": other_compiler,
                                   "object replaced after the record": replaced_object}.items():
            with self.subTest(record=label):
                outputs, counts = self._real_case(record_edit=record_edit, header_changes=False)
                self.assertEqual(outputs, ["1", "1"], f"{label}: the wrong object ran")
                self.assertEqual(counts, [1, 2], f"{label}: the object was reused")

    def test_an_object_is_reused_only_for_the_same_unit_flags_and_header(self) -> None:
        fake_gcc = _fake_compile

        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp, \
                mock.patch(f"{__name__}._gcc", side_effect=fake_gcc) as gcc:
            work = Path(tmp)
            (work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            flags = ["-O0", "-I", str(work)]
            first = self.objects.object_for(PERF, flags, work)
            self.assertIsNotNone(first)
            self.assertEqual(self.objects.object_for(PERF, list(flags), work), first)
            other_work = work / "other"
            other_work.mkdir()
            (other_work / _WORK_HEADER).write_text("#define A 1\n", encoding="utf-8")
            self.assertEqual(self.objects.object_for(PERF, ["-O0", "-I", str(other_work)], other_work), first,
                             "the scratch folder's own path must not split the cache")
            self.assertEqual(gcc.call_count, 1)
            self.assertNotEqual(self.objects.object_for(PERF, ["-O0", "-DX", "-I", str(work)], work), first)
            (work / _WORK_HEADER).write_text("#define A 2\n", encoding="utf-8")
            self.assertNotEqual(self.objects.object_for(PERF, flags, work), first)
            copy = work / PERF.name
            copy.write_bytes(PERF.read_bytes())
            self.assertIsNone(self.objects.object_for(copy, flags, work),
                              "a scratch copy is never served from the shared objects")
            self.assertEqual(gcc.call_count, 3)

    def test_the_objects_live_outside_the_checkout_and_are_removed(self) -> None:
        with scratch_dir.TemporaryDirectory(prefix="shared_objects_") as tmp:
            work = Path(tmp)
            link, _objects = self.build(work)
            shared = [Path(arg) for arg in link if arg.endswith(".o")]
            self.assertTrue(shared)
            for obj in shared:
                self.assertFalse(obj.resolve().is_relative_to(ROOT.resolve()), obj)
                self.assertFalse(obj.resolve().is_relative_to(work.resolve()), obj)
            self.objects.cleanup()
            self.assertFalse(any(obj.exists() for obj in shared))


if __name__ == "__main__":
    unittest.main()
