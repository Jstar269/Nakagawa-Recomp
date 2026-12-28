# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Dispatch-miss seeds (#1848): a run's miss targets fed back into analysis.

The fixture is a synthetic ELF32/MIPS executable written here. Its entry function saves ``$ra``,
loads a code pointer from memory (``lw $t0, 0($a0)``), calls it (``jalr``) and returns. The
pointer's target is an ``addu`` function that no direct edge, address materialization or return
epilogue names: it sits after two ``break`` words, which the analyzer's trace falls through, so
the first build owns its words only as the interior of the function before it and the dispatcher
has no body to run at that address. The end-to-end test builds the generated C with the real
runtime, runs it, feeds the file the run wrote back to a second build, and checks the second run
no longer misses (the run also exits with the same result both times).
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import analyze  # noqa: E402
import codegen  # noqa: E402
import miss_seeds  # noqa: E402
from test_codegen_entry_semantics import _synthetic_elf  # noqa: E402
import test_codegen_pairs  # noqa: E402
from test_codegen_pairs import pspsdk_build  # noqa: E402

ENTRY = 0x00010000
TARGET = 0x00010028
BREAK = 0x0000000D
WORDS = {
    ENTRY: 0x27BDFFF0,           # addiu sp, sp, -16
    ENTRY + 4: 0xAFBF0000,       # sw ra, 0(sp)
    ENTRY + 8: 0x8C880000,       # lw t0, 0(a0): the computed target, unknown to the analyzer
    ENTRY + 12: 0x0100F809,      # jalr ra, t0
    ENTRY + 16: 0x00000000,      # nop (delay slot)
    ENTRY + 20: 0x8FBF0000,      # lw ra, 0(sp)
    ENTRY + 24: 0x03E00008,      # jr ra
    ENTRY + 28: 0x27BD0010,      # addiu sp, sp, 16 (delay slot)
    ENTRY + 32: BREAK,           # padding the trace falls through, so TARGET is interior
    ENTRY + 36: BREAK,
    TARGET: 0x00A61021,          # addu v0, a1, a2
    TARGET + 4: 0x03E00008,      # jr ra
    TARGET + 8: 0x00000000,      # nop (delay slot)
}
RESERVED = 0x74786574            # ASCII "text": opcode 0x1d, which no instruction decodes
# A wild pointer into data: the word at TARGET is not code at all.
RESERVED_WORDS = {**WORDS, TARGET: RESERVED}
# A valid first word whose run path returns normally, with a reserved word on the side the
# walk covers but a run never executes: the entry cannot be translated, yet the interpreter
# floor runs it correctly.
UNEXECUTED_RESERVED_WORDS = {
    **{a: w for a, w in WORDS.items() if a < TARGET},
    TARGET: 0x00A61021,          # addu v0, a1, a2
    TARGET + 4: 0x14A00003,      # bne a1, zero, TARGET+20 (taken: a1 = 40)
    TARGET + 8: 0x00000000,      # nop (delay slot)
    TARGET + 12: RESERVED,       # never executed
    TARGET + 16: 0x00000000,     # nop
    TARGET + 20: 0x03E00008,     # jr ra
    TARGET + 24: 0x00000000,     # nop (delay slot)
}
PADDING_FUNCTION = ENTRY + 32    # the analyzer starts a function at the padding after the return
# The same shape with a decodable word there, which the image lists as a variable-import site:
# the walk covers a word the emitter refuses only under the image's address space.
IMPORT_SITE = TARGET + 12
IMPORT_SITE_WORDS = {**UNEXECUTED_RESERVED_WORDS, IMPORT_SITE: 0x00000000}
# A seed that translates and yet brings a stub. The data word before the seed decodes as a branch,
# so the unseeded trace steps over the `jal` as that branch's delay slot and never sees its target;
# the seeded trace does, and the new entry walks a reserved word the run never executes.
CALLEE = TARGET + 24
CALLEE_STUB_WORDS = {
    **{a: w for a, w in WORDS.items() if a < TARGET},
    ENTRY + 16: 0x03E0C821,      # addu t9, ra, zero (delay slot): keeps the return address
    ENTRY + 36: 0x14A00002,      # data that decodes as bne a1, zero, TARGET+8
    TARGET: 0x0C004010,          # jal CALLEE
    TARGET + 4: 0x00000000,      # nop (delay slot)
    TARGET + 8: 0x0320F821,      # addu ra, t9, zero
    TARGET + 12: 0x03E00008,     # jr ra
    TARGET + 16: 0x00000000,     # nop (delay slot)
    TARGET + 20: BREAK,
    CALLEE: 0x00A61021,          # addu v0, a1, a2
    CALLEE + 4: 0x14A00003,      # bne a1, zero, CALLEE+20 (taken: a1 = 40)
    CALLEE + 8: 0x00000000,      # nop (delay slot)
    CALLEE + 12: RESERVED,       # never executed
    CALLEE + 16: 0x00000000,     # nop
    CALLEE + 20: 0x03E00008,     # jr ra
    CALLEE + 24: 0x00000000,     # nop (delay slot)
}
# A miss whose body reaches a word inside its own frame. The seed list names that word, not the
# miss: it has a valid first instruction and a translatable body, but it releases a frame it never
# allocated.
MID_FRAME = TARGET + 24
MID_FRAME_WORDS = {
    **{a: w for a, w in WORDS.items() if a < TARGET},
    TARGET: 0x27BDFFF0,          # addiu sp, sp, -16
    TARGET + 4: 0xAFBF0000,      # sw ra, 0(sp)
    TARGET + 8: 0x14A00003,      # bne a1, zero, MID_FRAME (taken: a1 = 40)
    TARGET + 12: 0x00000000,     # nop (delay slot)
    TARGET + 16: RESERVED,       # never executed
    TARGET + 20: 0x00000000,     # nop
    MID_FRAME: 0x00A61021,       # addu v0, a1, a2
    MID_FRAME + 4: 0x8FBF0000,   # lw ra, 0(sp)
    MID_FRAME + 8: 0x03E00008,   # jr ra
    MID_FRAME + 12: 0x27BD0010,  # addiu sp, sp, 16 (delay slot)
}
# Interior words the frame walk cannot prove: one that leaves only through a computed jump, with
# no return to read a frame from; one that returns on one path and releases a frame just before
# such a jump on the other; and one that reloads $sp from memory, as longjmp does. The word before
# each is the analyzer's gap entry.
ADDU = 0x00A61021                # addu v0, a1, a2
UNPROVEN_TAIL = TARGET + 16
RELEASED_TAIL = TARGET + 32
RELOADED_SP = TARGET + 60
UNPROVEN_WORDS = {
    **WORDS,
    TARGET + 12: ADDU,
    UNPROVEN_TAIL: ADDU,
    UNPROVEN_TAIL + 4: 0x01000008,    # jr t0
    UNPROVEN_TAIL + 8: 0x00000000,    # nop (delay slot)
    RELEASED_TAIL - 4: ADDU,
    RELEASED_TAIL: 0x10A00003,        # beq a1, zero, RELEASED_TAIL+16
    RELEASED_TAIL + 4: 0x00000000,    # nop (delay slot)
    RELEASED_TAIL + 8: 0x01000008,    # jr t0
    RELEASED_TAIL + 12: 0x27BD0010,   # addiu sp, sp, 16 (delay slot)
    RELEASED_TAIL + 16: 0x03E00008,   # jr ra
    RELEASED_TAIL + 20: 0x00000000,   # nop (delay slot)
    RELOADED_SP - 4: ADDU,
    RELOADED_SP: ADDU,
    RELOADED_SP + 4: 0x8C9D0004,      # lw sp, 4(a0)
    RELOADED_SP + 8: 0x03E00008,      # jr ra
    RELOADED_SP + 12: 0x00000000,     # nop (delay slot)
}
# A body whose frame the walk cannot see. TARGET owns the frame and branches to the seed, which is
# a jump-table switch: the release is in the arm only the computed jump reaches, and the `default:`
# is a noreturn call at the end of the function, so the walk falls out of the call into the next
# function's `jr ra`. Both exits read net 0 from the seed.
SWITCH = TARGET + 24
SWITCH_ARM = SWITCH + 32
SWITCH_DEFAULT = SWITCH_ARM + 16
NORETURN = SWITCH_DEFAULT + 16
SWITCH_WORDS = {
    **{a: w for a, w in WORDS.items() if a < TARGET},
    TARGET: 0x27BDFFF0,          # addiu sp, sp, -16
    TARGET + 4: 0xAFBF0000,      # sw ra, 0(sp)
    TARGET + 8: 0x14A00003,      # bne a1, zero, SWITCH (taken: a1 = 40)
    TARGET + 12: 0x00000000,     # nop (delay slot)
    TARGET + 16: RESERVED,       # never executed
    TARGET + 20: 0x00000000,     # nop
    SWITCH: 0x2CA80064,          # sltiu t0, a1, 100
    SWITCH + 4: 0x1100000A,      # beq t0, zero, SWITCH_DEFAULT
    SWITCH + 8: 0x00000000,      # nop (delay slot)
    SWITCH + 12: 0x8C890000,     # lw t1, 0(a0): TARGET, from the pointer cell
    SWITCH + 16: 0x25290000 | (SWITCH_ARM - TARGET),  # addiu t1, t1, ...: an arm analysis cannot see
    SWITCH + 20: 0x01200008,     # jr t1
    SWITCH + 24: 0x00000000,     # nop (delay slot)
    SWITCH + 28: BREAK,
    SWITCH_ARM: ADDU,
    SWITCH_ARM + 4: 0x8FBF0000,  # lw ra, 0(sp)
    SWITCH_ARM + 8: 0x03E00008,  # jr ra
    SWITCH_ARM + 12: 0x27BD0010,  # addiu sp, sp, 16 (delay slot)
    SWITCH_DEFAULT: 0x0C000000 | NORETURN >> 2,   # jal NORETURN
    SWITCH_DEFAULT + 4: 0x00000000,    # nop (delay slot)
    SWITCH_DEFAULT + 8: 0x03E00008,    # jr ra: the next function
    SWITCH_DEFAULT + 12: 0x00000000,   # nop (delay slot)
    NORETURN: 0x03E00008,        # jr ra
    NORETURN + 4: 0x00000000,    # nop (delay slot)
}
# A real entry the walk cannot prove: a thunk that leaves through `jr t9`, to the leaf before it.
THUNK_WORDS = {
    **{a: w for a, w in WORDS.items() if a < ENTRY + 32},
    ENTRY + 32: 0x03E00008,      # jr ra
    ENTRY + 36: ADDU,            # delay slot
    TARGET: 0x3C190001,          # lui t9, 1
    TARGET + 4: 0x37390000 | (ENTRY + 32) & 0xFFFF,   # ori t9, t9, ...
    TARGET + 8: 0x03200008,      # jr t9
    TARGET + 12: 0x00000000,     # nop (delay slot)
}
# A synthetic setjmp/longjmp. E calls F; F builds a frame and calls setjmp; the second return from
# setjmp, by way of longjmp, lands on CONTINUATION, the word after the setjmp call, in F's frame.
F = ENTRY + 0x1C
CONTINUATION = F + 0x10
DONE = CONTINUATION + 0x10
SETJMP = DONE + 0x10
LONGJMP = SETJMP + 0x10
LONGJMP_WORDS = {
    ENTRY: 0x27BDFFF0,           # addiu sp, sp, -16
    ENTRY + 4: 0xAFBF0000,       # sw ra, 0(sp)
    ENTRY + 8: 0x0C000000 | F >> 2,    # jal F
    ENTRY + 12: 0x00000000,      # nop (delay slot)
    ENTRY + 16: 0x8FBF0000,      # lw ra, 0(sp)
    ENTRY + 20: 0x03E00008,      # jr ra
    ENTRY + 24: 0x27BD0010,      # addiu sp, sp, 16 (delay slot)
    F: 0x27BDFFF0,               # addiu sp, sp, -16
    F + 4: 0xAFBF0000,           # sw ra, 0(sp)
    F + 8: 0x0C000000 | SETJMP >> 2,   # jal SETJMP
    F + 12: 0x00000000,          # nop (delay slot)
    CONTINUATION: 0x14400003,    # bne v0, zero, DONE (taken on the return from longjmp)
    CONTINUATION + 4: 0x00000000,      # nop (delay slot)
    CONTINUATION + 8: 0x0C000000 | LONGJMP >> 2,  # jal LONGJMP
    CONTINUATION + 12: 0x00000000,     # nop (delay slot)
    DONE: 0x00A61021,            # addu v0, a1, a2
    DONE + 4: 0x8FBF0000,        # lw ra, 0(sp)
    DONE + 8: 0x03E00008,        # jr ra
    DONE + 12: 0x27BD0010,       # addiu sp, sp, 16 (delay slot)
    SETJMP: 0xAC9F0000,          # sw ra, 0(a0)
    SETJMP + 4: 0xAC9D0004,      # sw sp, 4(a0)
    SETJMP + 8: 0x03E00008,      # jr ra
    SETJMP + 12: 0x00001021,     # addu v0, zero, zero (delay slot)
    LONGJMP: 0x8C9F0000,         # lw ra, 0(a0)
    LONGJMP + 4: 0x8C9D0004,     # lw sp, 4(a0)
    LONGJMP + 8: 0x03E00008,     # jr ra
    LONGJMP + 12: 0x24020001,    # addiu v0, zero, 1 (delay slot)
}
# The second round of the loop, in words outside `.text`: the seed F has a body, and C, the word
# after its setjmp call, is owned by F's trace, so the floor runs C. The list then names both.
# `move sp, fp` in the epilogue leaves both unproven, and neither is on the floor without seeds.
ROUND_F = TARGET
ROUND_C = ROUND_F + 24
ROUND_DONE = ROUND_C + 16
_ROUND_HEAD = {
    **{a: w for a, w in WORDS.items() if a < ENTRY + 32},
    ROUND_F: 0x27BDFFF0,         # addiu sp, sp, -16
    ROUND_F + 4: 0xAFBF0000,     # sw ra, 0(sp)
    ROUND_F + 8: 0xAFBE0004,     # sw fp, 4(sp)
    ROUND_F + 12: 0x03A0F021,    # addu fp, sp, zero
    ROUND_C: 0x14400003,         # bne v0, zero, ROUND_DONE (taken on the return from longjmp)
    ROUND_C + 4: 0x00000000,     # nop (delay slot)
    ROUND_C + 12: 0x00000000,    # nop (delay slot)
    ROUND_F + 20: 0x00000000,    # nop (delay slot)
    ROUND_DONE: ADDU,
}


def _round_words(tail):
    """The second-round image with `tail` after ROUND_DONE, then setjmp and longjmp."""
    setjmp = ROUND_DONE + 4 + 4 * len(tail)
    longjmp = setjmp + 16
    words = {
        **_ROUND_HEAD,
        ROUND_F + 16: 0x0C000000 | setjmp >> 2,    # jal setjmp
        ROUND_C + 8: 0x0C000000 | longjmp >> 2,    # jal longjmp
        setjmp: 0xAC9F0000,          # sw ra, 0(a0)
        setjmp + 4: 0xAC9D0004,      # sw sp, 4(a0)
        setjmp + 8: 0x03E00008,      # jr ra
        setjmp + 12: 0x00001021,     # addu v0, zero, zero (delay slot)
        longjmp: 0x8C9F0000,         # lw ra, 0(a0)
        longjmp + 4: 0x8C9D0004,     # lw sp, 4(a0)
        longjmp + 8: 0x03E00008,     # jr ra
        longjmp + 12: 0x24020001,    # addiu v0, zero, 1 (delay slot)
    }
    for index, word in enumerate(tail):
        words[ROUND_DONE + 4 + 4 * index] = word
    return words


ROUND_WORDS = _round_words((
    0x03C0E821,                  # addu sp, fp, zero
    0x8FBF0000,                  # lw ra, 0(sp)
    0x8FBE0004,                  # lw fp, 4(sp)
    0x03E00008,                  # jr ra
    0x27BD0010,                  # addiu sp, sp, 16 (delay slot)
))
# The same frame left by a tail call to a leaf: the only exit from C releases F's frame at a
# computed jump, and no `jr ra` is on the walk.
ROUND_LEAF = ENTRY + 32
ROUND_TAIL_WORDS = {
    **_round_words((
        0x8FBF0000,              # lw ra, 0(sp)
        0x8FBE0004,              # lw fp, 4(sp)
        0x3C190001,              # lui t9, 1
        0x37390000 | ROUND_LEAF & 0xFFFF,   # ori t9, t9, ...
        0x03200008,              # jr t9
        0x27BD0010,              # addiu sp, sp, 16 (delay slot)
    )),
    ROUND_LEAF: 0x03E00008,      # jr ra
    ROUND_LEAF + 4: 0x00000000,  # nop (delay slot)
}
# Shapes the walk reads outside the owned spans, each at TARGET.
_HEAD = {a: w for a, w in WORDS.items() if a < TARGET}
TAIL_RELEASE_WORDS = {
    **_HEAD,
    TARGET: ADDU,
    TARGET + 4: 0x03200008,      # jr t9
    TARGET + 8: 0x27BD0010,      # addiu sp, sp, 16 (delay slot)
}
MIXED_RETURN_WORDS = {
    **_HEAD,
    TARGET: 0x10A00003,          # beq a1, zero, TARGET+16
    TARGET + 4: 0x00000000,      # nop (delay slot)
    TARGET + 8: 0x03E00008,      # jr ra
    TARGET + 12: 0x27BD0010,     # addiu sp, sp, 16 (delay slot)
    TARGET + 16: 0x03E00008,     # jr ra
    TARGET + 20: 0x00000000,     # nop (delay slot)
}
# The release path as in MIXED_RETURN_WORDS; the other path moves $sp from fp before it returns.
MIXED_UNKNOWN_WORDS = {
    **MIXED_RETURN_WORDS,
    TARGET + 16: 0x03C0E821,     # addu sp, fp, zero
    TARGET + 20: 0x03E00008,     # jr ra
    TARGET + 24: 0x00000000,     # nop (delay slot)
}
# A branch-likely whose slot moves $sp from fp: the slot runs only on the taken path, so the
# not-taken path, which releases a frame, is still exact. Once as `beql`, once as a linked call.
LIKELY_LEAF = ENTRY + 32
LIKELY_UNKNOWN_WORDS = {
    **_HEAD,
    TARGET: 0x50A00003,          # beql a1, zero, TARGET+16
    TARGET + 4: 0x03C0E821,      # addu sp, fp, zero (delay slot, taken path only)
    TARGET + 8: 0x03E00008,      # jr ra
    TARGET + 12: 0x27BD0010,     # addiu sp, sp, 16 (delay slot)
    TARGET + 16: 0x03E00008,     # jr ra
    TARGET + 20: 0x00000000,     # nop (delay slot)
}
LINKED_LIKELY_UNKNOWN_WORDS = {
    **_HEAD,
    LIKELY_LEAF: 0x03E00008,     # jr ra
    LIKELY_LEAF + 4: 0x00000000,  # nop (delay slot)
    TARGET: 0x04B30000 | (LIKELY_LEAF - TARGET - 4) >> 2 & 0xFFFF,   # bgezall a1, LIKELY_LEAF
    TARGET + 4: 0x03C0E821,      # addu sp, fp, zero (delay slot, taken path only)
    TARGET + 8: 0x03E00008,      # jr ra
    TARGET + 12: 0x27BD0010,     # addiu sp, sp, 16 (delay slot)
}
UNKNOWN_SP_WORDS = {
    **_HEAD,
    TARGET: 0x03C0E821,          # addu sp, fp, zero: the walk cannot follow $sp from here
    TARGET + 4: 0x03E00008,      # jr ra
    TARGET + 8: 0x27BD0010,      # addiu sp, sp, 16 (delay slot)
}
# Two seeds, neither proven, each reached by the other's trace: a body for either puts the other
# on the floor.
LOOP_HEAD = TARGET
LOOP_BRANCH = LOOP_HEAD + 8
LOOP_WORDS = {
    **_HEAD,
    LOOP_HEAD: ADDU,
    LOOP_HEAD + 4: ADDU,
    LOOP_BRANCH: 0x10A0FFFD,     # beq a1, zero, LOOP_HEAD
    LOOP_BRANCH + 4: 0x00000000,  # nop (delay slot)
    LOOP_BRANCH + 8: 0x01000008,  # jr t0
    LOOP_BRANCH + 12: 0x00000000,  # nop (delay slot)
}
# Runs main with the image's variable-import sites replaced: no fixture builds an import table.
WITH_IMPORT_SITE = """
import sys
sys.path.insert(0, sys.argv[1])
import codegen, {module} as tool
codegen.variable_import_sites = lambda elf: ((), {{{site}: "word32"}})
sys.exit(tool.main(sys.argv[1:]))
"""

# The harness mirrors the cosimulation gate's (tests/fixtures/cosim/cosim_selftest.c): it includes the
# production dispatch core, supplies the few host symbols a build without the scheduler and GE
# lacks, and enters the module through dispatch_from_host. Every other runtime file is real.
HARNESS = r'''
#include "recomp.c"
#include "perf.h"

#include <stdlib.h>
#include <string.h>

void sr_register_all(void);

volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_prepare(uint32_t addr, uint32_t width) { (void)addr; (void)width; }
void sr_ge_vram_write_commit(uint32_t addr, uint32_t width) { (void)addr; (void)width; }

uint32_t g_sr_debug = 0;
SrMemWatch g_sr_mem_watches[SR_MAX_MEM_WATCHES];
int g_sr_mem_watch_count_storage = 0;
atomic_uint_least32_t g_sr_store_armed;
int g_sr_metadata_watch = 0;
uint32_t g_sr_mem_watch_context_pc = 0;
unsigned g_sr_mem_watch_context_limit = 0;
unsigned g_sr_mem_watch_context_count = 0;
int g_sr_mem_watch_context_fpr = -1;
uint32_t g_sr_mem_watch_context_fpr_value = 0;
uint32_t g_sr_store_context_pc_storage = 0;
unsigned g_sr_store_context_count = 0;
unsigned g_sr_store_context_limit = 0;
int g_sr_store_context_mem_gpr = -1;
uint32_t g_sr_store_context_mem_offset = 0;
unsigned g_sr_store_context_mem_words = 0;
int g_sr_last_writer_enabled_storage = 0;
CpuState *s_cpu = NULL;
int sr_sched_on = 0;
atomic_int_least32_t sr_timeslice;
atomic_int_least32_t sr_preempt_due;

uint32_t sched_current_uid(void) { return 0u; }
void sched_exit_current(int32_t status) { (void)status; }
void sched_exit_current_delete(int32_t status) { (void)status; }
uint32_t sched_start_thread(uint32_t uid, uint32_t arglen, uint32_t argp) { (void)uid; (void)arglen; (void)argp; return 0; }
uint32_t sched_terminate_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_delete_thread(uint32_t uid) { (void)uid; return 0; }
uint32_t sched_thread_wakeup(uint32_t uid) { (void)uid; return 0; }
void sched_set_current_join_target(uint32_t uid) { (void)uid; }
void sched_clear_current_join_target(void) {}
int sched_take_current_join_result(uint32_t uid, uint32_t *result_out) { (void)uid; (void)result_out; return 0; }
uint32_t sr_get_ge_status(void) { return 0u; }
uint32_t sr_hle_resolve_late_import(uint32_t nid) { (void)nid; return 0u; }
void sr_main_module_register(const SrMainModuleRecord *record) { (void)record; }
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; return 0u; }
void sr_yield(CpuState *s) { (void)s; }
int sr_vfpu_interp(CpuState *s, uint32_t op) { (void)s; (void)op; return 0; }
uint64_t SDL_GetTicksNS(void) { return 0u; }
void sr_note_mem_write(uint32_t addr, uint32_t width, uint32_t val, uint32_t pc) {
    (void)addr; (void)width; (void)val; (void)pc;
}

int main(int argc, char **argv) {
    if (argc != 5) {
        fprintf(stderr, "usage: harness IMAGE BASE ENTRY TARGET\n");
        return 2;
    }
    uint32_t base = (uint32_t)strtoul(argv[2], NULL, 16);
    uint32_t entry = (uint32_t)strtoul(argv[3], NULL, 16);
    uint32_t target = (uint32_t)strtoul(argv[4], NULL, 16);
    FILE *fp = fopen(argv[1], "rb");
    if (!fp) return 2;
    static unsigned char bytes[4096];
    size_t size = fread(bytes, 1, sizeof bytes, fp);
    fclose(fp);
    sr_mem_init();
    sr_load_segment(base, bytes, (uint32_t)size);
    sr_register_all();

    enum { POINTER_CELL = 0x08900000u };
    MEM_W32(POINTER_CELL, target);
    CpuState s;
    memset(&s, 0, sizeof s);
    s.r[4] = POINTER_CELL;   /* $a0: the cell holding the computed call target */
    s.r[5] = 40u;            /* $a1, $a2: operands of the function the call reaches */
    s.r[6] = 2u;
    s.r[29] = 0x08A00000u;
    s.r[31] = SR_HOST_RETURN_PC;
    s_cpu = &s;
    sr_exec_share_arm();
    (void)atexit(sr_exec_share_report);   /* as driver.c does, so a stopped run reports too */
    dispatch_from_host(&s, entry);
    printf("RESULT v0=%u\n", (unsigned)s.r[2]);
    return s.r[2] == 42u ? 0 : 1;
}
'''

RUNTIME_SOURCES = (
    "guest_interp.c", "sr_coro.c", "flight_recorder.c", "cpu_lle.c", "domain_mode.c",
    "stale_code.c", "title_config.c", "vfpu_tables.c", "perf.c",
)


def _image_bytes(words):
    return b"".join(struct.pack("<I", words.get(a, 0))
                    for a in range(ENTRY, max(words) + 4, 4))


def _text_ends_at(blob, end):
    """The image with `.text` cut at `end`: the words after it stay in the executable segment, in
    no named section, like module-start or `.init` code. The floor owns none of them untraced."""
    image = bytearray(blob)
    section_table = struct.unpack_from("<I", image, 32)[0]
    struct.pack_into("<I", image, section_table + 40 + 20, end - ENTRY)
    return bytes(image)


def _codegen(elf_path, out_c, *extra):
    return subprocess.run(
        [sys.executable, str(ROOT / "tools" / "codegen.py"), str(elf_path), str(out_c),
         "--funcs-per-chunk=1", *extra],
        cwd=ROOT, capture_output=True, text=True,
    )


def _functions(elf_path, **kwargs):
    starts, _ranges = analyze.analyze(analyze.Elf(str(elf_path)), **kwargs)
    return starts


def _emission(stubs):
    """A ``seed_check``: ``stubs(entries)`` names the entries the emitter stubs, with why."""
    def check(entries, ranges, only=None):
        stubbed = stubs(set(entries))
        return {a: stubbed.get(a) for a in entries if only in (None, a)}
    return check


def _with_import_site(module, *argv):
    return subprocess.run(
        [sys.executable, "-c", WITH_IMPORT_SITE.format(module=module, site=IMPORT_SITE),
         str(ROOT / "tools"), *argv],
        cwd=ROOT, capture_output=True, text=True,
    )


class _Fixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls._tmp = tempfile.TemporaryDirectory(prefix="miss_seeds_")
        cls.work = Path(cls._tmp.name)
        cls.elf_path = cls.work / "miss.elf"
        cls.elf_path.write_bytes(_synthetic_elf(WORDS, ENTRY))

    @classmethod
    def tearDownClass(cls):
        cls._tmp.cleanup()

    def write_seeds(self, name, text):
        path = self.work / name
        path.write_text(text, encoding="ascii", newline="\n")
        return path


class SeedFileTests(unittest.TestCase):
    def test_a_record_may_carry_a_run_label_and_the_runtime_writes_none(self):
        parsed = miss_seeds.parse_seed_text(
            "# nakagawa-miss-seeds-v1\n# miss_targets=2 entry_points_overflow=0\n"
            "0x00010028\n0x08804068 run=smoke-1\n\n")
        self.assertEqual(parsed.seeds, {0x00010028: "unknown", 0x08804068: "smoke-1"})
        self.assertEqual(parsed.overflow, 0)

    def test_overflow_is_read_from_the_runtime_comment(self):
        parsed = miss_seeds.parse_seed_text("# miss_targets=0 entry_points_overflow=7\n")
        self.assertEqual(parsed.overflow, 7)

    def test_a_malformed_record_is_refused_with_its_line(self):
        with self.assertRaisesRegex(miss_seeds.SeedFileError, r"seeds.txt:2: not a seed record"):
            miss_seeds.parse_seed_text("0x00010028\nbanana\n", "seeds.txt")

    def test_format_is_sorted_and_round_trips(self):
        text = miss_seeds.format_seed_file({0x20: "b", 0x10: "a"})
        self.assertEqual(text, "# nakagawa-miss-seeds-v1\n0x00000010 run=a\n0x00000020 run=b\n")
        self.assertEqual(miss_seeds.parse_seed_text(text).seeds, {0x10: "a", 0x20: "b"})

    def test_merge_keeps_the_first_run_and_drops_known_entries(self):
        existing = miss_seeds.SeedFile({0x10: "first"})
        new = miss_seeds.SeedFile({0x10: "unknown", 0x20: "unknown", 0x30: "unknown"}, overflow=2)
        seeds, added, dropped, overflow = miss_seeds.merge(
            existing, [new], "second", known=frozenset({0x30}))
        self.assertEqual(seeds, {0x10: "first", 0x20: "second"})
        self.assertEqual((added, dropped, overflow), ([0x20], [0x30], 2))

    def test_merge_drops_a_listed_seed_that_is_now_a_known_entry_and_names_each_drop_once(self):
        existing = miss_seeds.SeedFile({0x10: "first", 0x40: "old"})
        a = miss_seeds.SeedFile({0x30: "unknown"})
        b = miss_seeds.SeedFile({0x30: "unknown", 0x20: "unknown"})
        seeds, added, dropped, _ = miss_seeds.merge(
            existing, [a, b], "second", known=frozenset({0x30, 0x40}))
        self.assertEqual(seeds, {0x10: "first", 0x20: "second"})
        self.assertEqual((added, dropped), ([0x20], [0x30, 0x40]))

    def test_an_overflow_survives_the_merged_list(self):
        text = miss_seeds.format_seed_file({0x10: "a"}, overflow=3)
        self.assertEqual(miss_seeds.parse_seed_text(text).overflow, 3)
        self.assertEqual(miss_seeds.parse_seed_text(text).seeds, {0x10: "a"})
        self.assertNotIn("overflow", miss_seeds.format_seed_file({0x10: "a"}))

    def test_parse_accepts_uppercase_hex_tabs_punctuation_labels_and_padding(self):
        """Hand-edited or tool-emitted seed files may use uppercase hex, tab separators,
        dots/underscores in run labels, and surrounding whitespace."""
        parsed = miss_seeds.parse_seed_text(
            "  # leading-space comment  \n"
            "  0x0880ABCD\trun=smoke_1.0  \n"
            "  0x00010028  \n")
        self.assertEqual(parsed.seeds, {0x0880ABCD: "smoke_1.0", 0x00010028: "unknown"})
        self.assertEqual(parsed.overflow, 0)

    def test_parse_refuses_overwide_addresses_trailing_tokens_and_inline_comments(self):
        """A seed file must fail closed on non-32-bit addresses, trailing junk, or inline
        comments, quoting the offending line so the user can fix the file."""
        for bad in ("0x100000000", "0x00010028 extra", "0x00010028 # inline"):
            with self.subTest(bad=bad):
                with self.assertRaises(miss_seeds.SeedFileError) as ctx:
                    miss_seeds.parse_seed_text(f"{bad}\n", "bad.txt")
                self.assertIn(f"bad.txt:1: not a seed record: {bad!r}", str(ctx.exception))

    def test_parse_sums_overflow_comments_on_word_boundaries_only(self):
        """Multiple runtime overflow comments accumulate so incomplete runs are not understated,
        while unrelated comment keys ending in the same suffix are ignored."""
        parsed = miss_seeds.parse_seed_text(
            "# entry_points_overflow=2\n"
            "# not_entry_points_overflow=9\n"
            "# miss_targets=1 entry_points_overflow=5\n")
        self.assertEqual(parsed.overflow, 7)

    def test_parse_keeps_the_first_run_label_for_duplicate_addresses(self):
        """When the same address appears twice in one seed file, the first run that found it
        must be preserved rather than overwritten by later lines."""
        parsed = miss_seeds.parse_seed_text(
            "0x00010028 run=first\n0x00010028 run=second\n")
        self.assertEqual(parsed.seeds, {0x00010028: "first"})

    def test_seed_file_copies_caller_seed_mapping(self):
        """SeedFile owns its own seed dictionary so later caller mutations cannot corrupt it."""
        original = {0x10: "first"}
        sf = miss_seeds.SeedFile(original)
        original[0x20] = "mutated"
        self.assertEqual(sf.seeds, {0x10: "first"})

    def test_read_seed_file_requires_ascii_and_names_the_path_on_parse_error(self):
        """Seed files are documented as ASCII; non-ASCII bytes and malformed lines must both
        raise SeedFileError naming the file path so callers handle them uniformly."""
        with tempfile.TemporaryDirectory(prefix="miss_seeds_read_") as tmp:
            non_ascii = Path(tmp) / "utf8.txt"
            non_ascii.write_bytes(b"# caf\xc3\xa9\n0x00010028\n")
            with self.assertRaisesRegex(miss_seeds.SeedFileError, r"cannot read the seed file"):
                miss_seeds.read_seed_file(non_ascii)

            bad = Path(tmp) / "malformed.txt"
            bad.write_text("not_hex\n", encoding="ascii", newline="\n")
            with self.assertRaises(miss_seeds.SeedFileError) as ctx:
                miss_seeds.read_seed_file(bad)
            self.assertIn(str(bad), str(ctx.exception))

    def test_merge_preserves_and_sums_overflow_and_sorts_added_per_file(self):
        """Merging must retain prior overflow, sum overflow across all input miss files even
        when a later file has zero overflow, and return newly added addresses in sorted order."""
        existing = miss_seeds.SeedFile({0x10: "old"}, overflow=4)
        first = miss_seeds.SeedFile({0x50: "unknown", 0x20: "unknown"}, overflow=3)
        second = miss_seeds.SeedFile({0x40: "unknown", 0x30: "unknown"}, overflow=0)
        seeds, added, dropped, overflow = miss_seeds.merge(existing, [first, second], "run-2")
        self.assertEqual(seeds, {0x10: "old", 0x20: "run-2", 0x30: "run-2",
                                 0x40: "run-2", 0x50: "run-2"})
        self.assertEqual(added, [0x20, 0x50, 0x30, 0x40])
        self.assertEqual(dropped, [])
        self.assertEqual(overflow, 7)

    def test_report_outcome_prefixes_and_sorts_ignored_lines_on_stderr(self):
        """Callers grepping logs rely on ignored seeds being sorted by address and prefixed
        with the caller's reporting tag on stderr."""
        outcome = {
            0x30: "unaligned",
            0x10: analyze.SEED_APPLIED,
            0x20: "not-code",
        }
        stdout, stderr = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(stdout), contextlib.redirect_stderr(stderr):
            miss_seeds.report_outcome(outcome, prefix="CUSTOM_PREFIX")
        self.assertEqual(
            stderr.getvalue(),
            "CUSTOM_PREFIX: ignored 0x00000020: not-code\n"
            "CUSTOM_PREFIX: ignored 0x00000030: unaligned\n")
        self.assertEqual(
            stdout.getvalue(),
            "CUSTOM_PREFIX seeds=3 applied=1 known=0 ignored=2\n")


class AnalysisSeedTests(_Fixture):
    def test_without_seeds_the_target_is_not_a_function_entry(self):
        starts = _functions(self.elf_path)
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])
        self.assertNotIn(TARGET, starts)

    def test_no_seeds_and_an_empty_seed_set_give_the_same_analysis(self):
        self.assertEqual(_functions(self.elf_path), _functions(self.elf_path, seeds=set()))

    def test_a_seed_becomes_a_function_entry_and_reports_applied(self):
        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET}, report=report)
        self.assertIn(TARGET, starts)
        self.assertEqual(report["miss_seeds"], {TARGET: analyze.SEED_APPLIED})

    def test_a_seed_that_is_already_an_entry_is_known(self):
        report: dict = {}
        starts = _functions(self.elf_path, seeds={ENTRY}, report=report)
        self.assertEqual(report["miss_seeds"], {ENTRY: analyze.SEED_KNOWN})
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])

    def test_a_seed_that_cannot_start_a_function_is_reported_and_ignored(self):
        bad = {
            TARGET + 2: analyze.SEED_UNALIGNED,
            0x00020000: analyze.SEED_OUTSIDE_CODE,
            0x00010034: analyze.SEED_NOT_CODE,   # segment padding past the last word
        }
        report: dict = {}
        starts = _functions(self.elf_path, seeds=set(bad), report=report)
        self.assertEqual(report["miss_seeds"], bad)
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])

    def test_an_all_zero_word_is_not_a_function_start(self):
        words = dict(WORDS)
        words[TARGET + 8] = 0
        path = self.work / "zero.elf"
        path.write_bytes(_synthetic_elf(words, ENTRY))
        report: dict = {}
        _functions(path, seeds={TARGET + 8}, report=report)
        self.assertEqual(report["miss_seeds"], {TARGET + 8: analyze.SEED_NOT_CODE})

    def test_a_seed_the_emitter_stubs_is_ignored_with_its_reason_and_adds_no_entry(self):
        check = _emission(lambda entries: {TARGET: "no thanks"})
        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET}, report=report, seed_check=check)
        self.assertEqual(report["miss_seeds"],
                         {TARGET: f"{analyze.SEED_UNTRANSLATABLE}: no thanks"})
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])

    def test_a_seed_on_a_gap_filled_entry_is_known_and_adds_nothing(self):
        unseeded: dict = {}
        _functions(self.elf_path, report=unseeded)
        self.assertNotIn(PADDING_FUNCTION, unseeded["hc"])
        report: dict = {}
        starts = _functions(self.elf_path, seeds={PADDING_FUNCTION}, report=report)
        self.assertEqual(report["miss_seeds"], {PADDING_FUNCTION: analyze.SEED_KNOWN})
        self.assertEqual(starts, _functions(self.elf_path))

    def test_a_stub_the_build_has_without_seeds_is_not_laid_on_the_seed(self):
        check = _emission(lambda entries: {PADDING_FUNCTION: "stubbed anyway"})
        report: dict = {}
        starts = _functions(self.elf_path, seeds={PADDING_FUNCTION}, report=report,
                            seed_check=check)
        self.assertEqual(report["miss_seeds"], {PADDING_FUNCTION: analyze.SEED_KNOWN})
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])

    def test_a_seed_that_turns_an_existing_entry_into_a_stub_is_refused(self):
        check = _emission(lambda entries: {ENTRY: "split"} if TARGET in entries else {})
        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET}, report=report, seed_check=check)
        self.assertEqual(report["miss_seeds"],
                         {TARGET: f"{analyze.SEED_UNTRANSLATABLE}: brings 0x{ENTRY:08x}: split"})
        self.assertEqual(sorted(starts), [ENTRY, PADDING_FUNCTION])

    def test_a_seed_that_is_not_emitted_is_not_applied(self):
        check = _emission(lambda entries: {})

        def without_target(entries, ranges, only=None):
            return {a: why for a, why in check(entries, ranges, only).items() if a != TARGET}

        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET}, report=report,
                            seed_check=without_target)
        self.assertEqual(report["miss_seeds"], {TARGET: analyze.SEED_NOT_EMITTED})
        self.assertIn(TARGET, starts)

    def test_only_the_seed_that_brings_a_stub_is_refused(self):
        elf = self.work / "callee_stub.elf"
        elf.write_bytes(_synthetic_elf(CALLEE_STUB_WORDS, ENTRY))
        self.assertNotIn(CALLEE, _functions(elf))
        bystanders = {TARGET + 12, CALLEE + 20}
        report: dict = {}
        starts = _functions(elf, seeds={TARGET, *bystanders}, report=report,
                            seed_check=codegen.emitter_seed_check(analyze.Elf(str(elf))))
        self.assertEqual(report["miss_seeds"], {
            TARGET + 12: analyze.SEED_APPLIED,
            TARGET: f"{analyze.SEED_UNTRANSLATABLE}: brings 0x{CALLEE:08x}: "
                    f"opcode 0x1d at 0x{CALLEE + 12:08x}",
            CALLEE + 20: analyze.SEED_APPLIED,
        })
        self.assertNotIn(CALLEE, starts)
        self.assertLessEqual(bystanders, starts)

    def test_an_innocent_seed_that_sorts_first_keeps_its_entry(self):
        stub = {ENTRY: "split"}
        check = _emission(lambda entries: stub if TARGET + 4 in entries else {})
        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET, TARGET + 4}, report=report,
                            seed_check=check)
        self.assertEqual(report["miss_seeds"], {
            TARGET: analyze.SEED_APPLIED,
            TARGET + 4: f"{analyze.SEED_UNTRANSLATABLE}: brings 0x{ENTRY:08x}: split",
        })
        self.assertIn(TARGET, starts)

    def test_the_seed_behind_a_stub_is_found_wherever_it_sorts(self):
        stub = ENTRY
        candidates = [TARGET, TARGET + 4, TARGET + 8, TARGET + 12]

        def run(seeds):
            return {stub, *seeds}, []

        for bringer in candidates:
            with self.subTest(hex(bringer)):
                check = _emission(lambda entries, b=bringer: {stub: "split"} if b in entries else {})
                self.assertEqual(analyze._seed_behind(run, check, candidates, stub), bringer)

    def test_a_seed_that_is_not_a_function_entry_is_refused_with_why(self):
        unproven = self.work / "unproven.elf"
        unproven.write_bytes(_synthetic_elf(UNPROVEN_WORDS, ENTRY))
        mid_frame = self.work / "mid_frame.elf"
        mid_frame.write_bytes(_synthetic_elf(MID_FRAME_WORDS, ENTRY))
        longjmp = self.work / "longjmp.elf"
        longjmp.write_bytes(_synthetic_elf(LONGJMP_WORDS, ENTRY))
        switch = self.work / "switch.elf"
        switch.write_bytes(_synthetic_elf(SWITCH_WORDS, ENTRY))
        for elf, seed, why in (
                (self.elf_path, ENTRY + 20, "continuation: $sp net +16 at a return"),
                (mid_frame, MID_FRAME, "continuation: $sp net +16 at a return"),
                (longjmp, CONTINUATION, "continuation: $sp net +16 at a return"),
                (unproven, UNPROVEN_TAIL, "indeterminate"),
                (unproven, RELEASED_TAIL, "continuation: $sp net +16 at a computed jump"),
                (unproven, RELOADED_SP, "indeterminate"),
                (switch, SWITCH, "indeterminate: computed jump with no frame of its own")):
            with self.subTest(hex(seed)):
                report: dict = {}
                starts = _functions(elf, seeds={seed}, report=report)
                self.assertEqual(report["miss_seeds"],
                                 {seed: f"{analyze.SEED_NOT_CALLABLE}: {why}"})
                self.assertEqual(starts, _functions(elf))

    def test_a_frame_of_its_own_makes_a_computed_exit_at_net_zero_an_entry(self):
        words = {
            **{a: w for a, w in WORDS.items() if a < TARGET},
            TARGET: 0x27BDFFF0,          # addiu sp, sp, -16
            TARGET + 4: 0xAFBF0000,      # sw ra, 0(sp)
            TARGET + 8: 0x10A00004,      # beq a1, zero, TARGET+28
            TARGET + 12: 0x00000000,     # nop (delay slot)
            TARGET + 16: 0x8FBF0000,     # lw ra, 0(sp)
            TARGET + 20: 0x03200008,     # jr t9: the tail call of a function that owns its frame
            TARGET + 24: 0x27BD0010,     # addiu sp, sp, 16 (delay slot)
            TARGET + 28: 0x8FBF0000,     # lw ra, 0(sp)
            TARGET + 32: 0x03E00008,     # jr ra
            TARGET + 36: 0x27BD0010,     # addiu sp, sp, 16 (delay slot)
        }
        elf = self.work / "framed_tail.elf"
        elf.write_bytes(_synthetic_elf(words, ENTRY))
        report: dict = {}
        self.assertIn(TARGET, _functions(elf, seeds={TARGET}, report=report))
        self.assertEqual(report["miss_seeds"], {TARGET: analyze.SEED_APPLIED})

    def test_an_unproven_seed_the_floor_cannot_run_is_an_entry(self):
        elf = self.work / "thunk.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(THUNK_WORDS, ENTRY), TARGET))
        self.assertNotIn(TARGET, _functions(elf))
        report: dict = {}
        starts = _functions(elf, seeds={TARGET}, report=report)
        self.assertEqual(report["miss_seeds"], {TARGET: analyze.SEED_APPLIED})
        self.assertIn(TARGET, starts)

    def test_a_proven_frame_release_is_refused_where_the_floor_cannot_run(self):
        elf = self.work / "mid_frame_outside.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(MID_FRAME_WORDS, ENTRY), TARGET))
        report: dict = {}
        starts = _functions(elf, seeds={MID_FRAME}, report=report)
        self.assertEqual(report["miss_seeds"], {
            MID_FRAME: f"{analyze.SEED_NOT_CALLABLE}: continuation: $sp net +16 at a return"})
        self.assertNotIn(MID_FRAME, starts)

    def test_a_frame_release_the_walk_sees_is_refused_with_no_return_or_with_a_mixed_one(self):
        for name, words, why in (
                ("tail", TAIL_RELEASE_WORDS, "continuation: $sp net +16 at a computed jump"),
                ("mixed", MIXED_RETURN_WORDS, "continuation: $sp net +16 at a return"),
                ("mixed_unknown", MIXED_UNKNOWN_WORDS, "continuation: $sp net +16 at a return"),
                ("likely_unknown", LIKELY_UNKNOWN_WORDS, "continuation: $sp net +16 at a return"),
                ("linked_likely_unknown", LINKED_LIKELY_UNKNOWN_WORDS,
                 "continuation: $sp net +16 at a return")):
            with self.subTest(name):
                elf = self.work / f"{name}_release.elf"
                elf.write_bytes(_text_ends_at(_synthetic_elf(words, ENTRY), TARGET))
                report: dict = {}
                starts = _functions(elf, seeds={TARGET}, report=report)
                self.assertEqual(report["miss_seeds"],
                                 {TARGET: f"{analyze.SEED_NOT_CALLABLE}: {why}"})
                self.assertNotIn(TARGET, starts)

    def test_a_delta_read_past_an_unmodelled_sp_write_proves_no_release(self):
        elf = self.work / "unknown_sp.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(UNKNOWN_SP_WORDS, ENTRY), TARGET))
        report: dict = {}
        _functions(elf, seeds={TARGET}, report=report)
        self.assertEqual(report["miss_seeds"], {TARGET: analyze.SEED_APPLIED})

    def test_an_unproven_seed_another_seeds_trace_owns_stays_on_the_floor(self):
        elf = self.work / "round_two.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(ROUND_WORDS, ENTRY), TARGET))
        alone: dict = {}
        self.assertIn(ROUND_C, _functions(elf, seeds={ROUND_C}, report=alone))
        self.assertEqual(alone["miss_seeds"], {ROUND_C: analyze.SEED_APPLIED})
        report: dict = {}
        starts = _functions(elf, seeds={ROUND_F, ROUND_C}, report=report)
        self.assertEqual(report["miss_seeds"], {
            ROUND_F: analyze.SEED_APPLIED,
            ROUND_C: f"{analyze.SEED_NOT_CALLABLE}: indeterminate",
        })
        self.assertNotIn(ROUND_C, starts)

    def test_of_two_unproven_seeds_that_own_each_other_one_keeps_its_entry(self):
        elf = self.work / "loop.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(LOOP_WORDS, ENTRY), TARGET))
        report: dict = {}
        _functions(elf, seeds={LOOP_HEAD, LOOP_BRANCH}, report=report)
        self.assertEqual(report["miss_seeds"], {
            LOOP_HEAD: f"{analyze.SEED_NOT_CALLABLE}: indeterminate",
            LOOP_BRANCH: analyze.SEED_APPLIED,
        })

    def test_a_seed_owned_only_by_a_seed_a_stub_refuses_keeps_its_entry(self):
        elf = self.work / "loop_stub.elf"
        elf.write_bytes(_text_ends_at(_synthetic_elf(LOOP_WORDS, ENTRY), TARGET))
        check = _emission(lambda entries: {LOOP_BRANCH: "no thanks"})
        report: dict = {}
        starts = _functions(elf, seeds={LOOP_HEAD, LOOP_BRANCH}, report=report, seed_check=check)
        self.assertEqual(report["miss_seeds"], {
            LOOP_HEAD: analyze.SEED_APPLIED,
            LOOP_BRANCH: f"{analyze.SEED_UNTRANSLATABLE}: no thanks",
        })
        self.assertIn(LOOP_HEAD, starts)

    def test_a_word_inside_a_body_with_no_frame_live_is_still_a_seed(self):
        report: dict = {}
        starts = _functions(self.elf_path, seeds={TARGET + 4}, report=report)
        self.assertEqual(report["miss_seeds"], {TARGET + 4: analyze.SEED_APPLIED})
        self.assertIn(TARGET + 4, starts)

    def test_the_report_keeps_the_discovery_state_of_the_build_it_describes(self):
        report: dict = {}
        _functions(self.elf_path, seeds={TARGET}, report=report,
                   seed_check=_emission(lambda entries: {TARGET: "no"}))
        self.assertNotIn(TARGET, report["hc"])

    def test_an_import_stub_with_no_nid_counts_as_a_stub(self):
        # The emission loop turns such an entry into an abort, as it does an untranslatable body.
        image = analyze.Elf(str(self.elf_path))
        section = {"addr": TARGET, "size": 12}
        sections = image.sec
        image.sec = lambda name: section if name == ".lib.stub" else sections(name)
        starts, ranges = analyze.analyze(image, seeds={TARGET})
        emission = codegen.emitter_seed_check(image)(starts, ranges)
        self.assertEqual(emission[TARGET], "import stub without NID mapping")
        self.assertIsNone(emission[ENTRY])

    def test_the_analyze_command_takes_a_seed_list(self):
        seeds = self.write_seeds("analyze_seeds.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        toml = self.work / "seeded.toml"
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "analyze.py"), str(self.elf_path),
             f"--miss-seeds={seeds}", f"--toml={toml}", "--quiet"],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("MISS_SEEDS_APPLIED seeds=1 applied=1 known=0 ignored=0", result.stdout)
        self.assertIn("0x00010028", toml.read_text(encoding="ascii"))

    def test_the_analyze_command_checks_seeds_under_the_images_address_space(self):
        elf = self.work / "import_site_analyze.elf"
        elf.write_bytes(_synthetic_elf(IMPORT_SITE_WORDS, ENTRY))
        seeds = self.write_seeds("import_site_analyze.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        result = _with_import_site("analyze", str(elf), f"--miss-seeds={seeds}",
                                   f"--toml={self.work / 'import_site.toml'}", "--quiet")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("MISS_SEEDS_APPLIED seeds=1 applied=0 known=0 ignored=1", result.stdout)
        self.assertIn(f"ignored 0x00010028: untranslatable: variable-import word32 reference "
                      f"on an executed word at 0x{IMPORT_SITE:08x}", result.stderr)


FUNC, OBJECT = 2, 1


def _with_sections(blob, symbols=(), debug_frame=None, relocations=None, entry_size=16, standard=None):
    """``_synthetic_elf`` bytes with a ``.symtab`` of (value, size, type, section index) added,
    and a ``.debug_frame`` and PSP relocations of (offset, type) when given. ``standard`` maps a
    section index to the (offset, type, symbol index) records of an SHT_REL table for it."""
    out = bytearray(blob)
    shoff, = struct.unpack_from("<I", out, 32)
    count, names_index = struct.unpack_from("<HH", out, 48)
    headers = [list(struct.unpack_from("<10I", out, shoff + 40 * i)) for i in range(count)]
    names = bytes(out[headers[names_index][4]:headers[names_index][4] + headers[names_index][5]])

    def add(name, kind, data, entry=0, link=0, info=0):
        nonlocal names
        out.extend(b"\0" * (-len(out) % 4))
        headers.append([len(names), kind, 0, 0, len(out), len(data), link, info, 4, entry])
        names += name + b"\0"
        out.extend(data)

    table = bytes(16) + b"".join(struct.pack("<IIIBBH", 0, value, size, kind, 0, index)
                                 for value, size, kind, index in symbols)
    add(b".symtab", 2, table, entry_size)
    symtab_index = len(headers) - 1
    if debug_frame is not None:
        add(b".debug_frame", 1, debug_frame)
    if relocations is not None:
        add(b".rel.data", 0x700000A0, b"".join(struct.pack("<II", *item) for item in relocations), 8)
    for section, records in (standard or {}).items():
        add(b".rel", 9, b"".join(struct.pack("<II", offset, symbol << 8 | kind)
                                 for offset, kind, symbol in records), 8, symtab_index, section)
    headers[names_index][4:6] = [len(out), len(names)]
    out.extend(names + b"\0" * (-len(names) % 4))
    struct.pack_into("<I", out, 32, len(out))
    struct.pack_into("<H", out, 48, len(headers))
    for header in headers:
        out.extend(struct.pack("<10I", *header))
    return bytes(out)


def _debug_frame(ranges, version=1, augmentation=b"\0"):
    """One CIE and an FDE per (start, size), as a PSP compiler lays them out."""
    cie = struct.pack("<I", 0xFFFFFFFF) + bytes([version]) + augmentation + b"\x01\x7c\x1f\x0c\x1d\0"
    cie += b"\0" * (-len(cie) % 4)
    out = struct.pack("<I", len(cie)) + cie
    for start, size in ranges:
        out += struct.pack("<4I", 12, 0, start, size)
    return out


class SymbolSeedTests(_Fixture):
    """Checked ELF symbol and DWARF evidence (#3912), on synthetic images."""

    #: Both functions of WORDS: the entry, and the target no analysis without seeds finds.
    GOOD = ((ENTRY, 32, FUNC, 1), (TARGET, 12, FUNC, 1))

    def evidence(self, symbols, e_type=2, base=None, blob=None):
        image = blob if blob is not None else _synthetic_elf(WORDS, ENTRY, e_type=e_type)
        return miss_seeds.symbol_evidence(analyze.Elf(_with_sections(image, symbols), base=base))

    def assert_reconciled(self, evidence):
        self.assertEqual(len(evidence.accepted) + sum(evidence.rejected.values()), evidence.total)

    def test_an_image_without_a_symbol_table_has_no_evidence(self):
        self.assertIsNone(miss_seeds.symbol_evidence(analyze.Elf(str(self.elf_path))))

    def test_virtual_and_section_relative_values_name_the_same_functions(self):
        functions = {ENTRY: ENTRY + 32, TARGET: TARGET + 12}
        self.assertEqual(self.evidence(self.GOOD).accepted, functions)
        relative = [(value - ENTRY, size, kind, index) for value, size, kind, index in self.GOOD]
        self.assertEqual(self.evidence(relative, e_type=1).accepted, functions)
        # The same offsets are no addresses of this image's code when read as virtual ones.
        self.assertEqual(self.evidence(relative).accepted, {})

    def test_a_rebased_module_gives_guest_addresses_and_lists_relocation_targets_only(self):
        words = {address - ENTRY: word for address, word in WORDS.items()}
        base = 0x08804000
        interior = 8                       # an address inside the entry function
        pointers = (TARGET - ENTRY, interior)
        image = _synthetic_elf(words, 0, pointers=pointers, e_type=analyze.ET_SCE_PRX)
        data = 0x100                       # where _synthetic_elf puts .data
        relocations = [(data, 2), (data + 4, 2)]   # R_MIPS_32
        symbols = [(value - ENTRY, size, kind, index) for value, size, kind, index in self.GOOD]
        elf = analyze.Elf(_with_sections(image, symbols, relocations=relocations), base=base)
        evidence = miss_seeds.symbol_evidence(elf)
        self.assertEqual(evidence.accepted, {base: base + 32, base + TARGET - ENTRY: base + TARGET - ENTRY + 12})
        self.assertEqual(evidence.relocation_candidates, {base + interior})
        self.assertNotIn(base + interior, evidence.accepted)
        # Without a load base the PSP relocations are not applied, which is no count of zero.
        unread = miss_seeds.symbol_evidence(analyze.Elf(elf.data))
        self.assertEqual(set(unread.accepted), {0, TARGET - ENTRY})
        self.assertIsNone(unread.relocation_candidates)
        self.assertIn("--base", unread.relocations_unread)

    #: jal 12; lui t1, 0; lui t0, 1; addiu t0, t0, -0x7fec, which names 0x8014 from the run of two;
    #: and an addiu of t1 whose record follows no HI16, so nothing says which address it completes.
    NAMING = {16: 0x0C000000 | (12 >> 2), 32: 0x3C090000, 36: 0x3C080001, 40: 0x25088014, 44: 0x25290018}

    def test_every_relocation_kind_that_names_code_is_counted(self):
        words = {address: 0 for address in range(0, 0x8020, 4)} | self.NAMING
        symbols = [(0, 8, FUNC, 1), (0, 0, FUNC, 0)]        # one function, one undefined symbol
        named = {8, 12, 0x8014}                              # by pointer, jal and the pair
        text = [(16, 4), (32, 5), (36, 5), (40, 6), (44, 6)]
        base, data = 0x08804000, 0x8100
        pointers = (8, 0, 4, data, 0x10)
        image = _synthetic_elf(words, 0, pointers=pointers, e_type=analyze.ET_SCE_PRX)
        evidence = miss_seeds.symbol_evidence(analyze.Elf(_with_sections(
            image, symbols, relocations=[*text, (data, 2), (data + 4, 2), (data + 12, 2)]), base=base))
        self.assertEqual(evidence.relocation_candidates, {base + target for target in named})
        # The tables a -Wl,-q link keeps. A record against the undefined symbol or no symbol names
        # nothing, and neither does a table for a section that is not loaded (here .shstrtab).
        standard = {1: [(*record, 1) for record in text],
                    2: [(data, 2, 1), (data + 4, 2, 1), (data + 8, 2, 2), (data + 12, 2, 1), (data + 16, 2, 0)],
                    3: [(data + 16, 2, 1)]}
        linked = _with_sections(_synthetic_elf(words, 0, pointers=pointers), symbols, standard=standard)
        for load, shift in ((None, 0), (base, base)):
            with self.subTest(base=load):
                evidence = miss_seeds.symbol_evidence(analyze.Elf(linked, base=load))
                self.assertEqual(evidence.accepted, {shift: shift + 8})
                self.assertEqual(evidence.relocation_candidates, {shift + target for target in named})

    def test_relocations_that_cannot_be_read_are_not_a_count_and_cost_no_seed(self):
        for e_type, record, message in ((1, (ENTRY, 2, 1), "not linked"), (2, (ENTRY, 2, 9), "names a symbol")):
            with self.subTest(message=message):
                symbols = [(0 if e_type == 1 else ENTRY, 32, FUNC, 1)]
                evidence = miss_seeds.symbol_evidence(analyze.Elf(_with_sections(
                    _synthetic_elf(WORDS, ENTRY, e_type=e_type), symbols, standard={1: [record]})))
                self.assertEqual(evidence.accepted, {ENTRY: ENTRY + 32})
                self.assertIsNone(evidence.relocation_candidates)
                self.assertIn(message, evidence.relocations_unread)

    def test_each_bad_symbol_is_counted_under_its_own_reason(self):
        text_end = max(WORDS) + 4
        cases = {
            miss_seeds.NOT_A_FUNCTION: (ENTRY, 32, OBJECT, 1),
            miss_seeds.UNDEFINED: (ENTRY, 32, FUNC, 0),
            miss_seeds.SPECIAL_SECTION: (ENTRY, 32, FUNC, 0xFFF1),
            miss_seeds.UNALIGNED: (ENTRY + 2, 32, FUNC, 1),
            miss_seeds.ZERO_SIZED: (ENTRY, 0, FUNC, 1),
            miss_seeds.OUTSIDE_SECTION: (text_end - 4, 8, FUNC, 1),
        }
        for reason, symbol in cases.items():
            with self.subTest(reason=reason):
                evidence = self.evidence([(TARGET, 12, FUNC, 1), symbol])
                self.assertEqual(evidence.accepted, {TARGET: TARGET + 12})
                expected = {miss_seeds.NOT_A_FUNCTION: 1}   # the null symbol every table starts with
                expected[reason] = expected.get(reason, 0) + 1
                self.assertEqual(evidence.rejected, expected)
                self.assert_reconciled(evidence)
        # An odd size and a data section are refused too, and a section index past the table.
        for symbol, reason in (((ENTRY, 30, FUNC, 1), miss_seeds.UNALIGNED),
                               ((ENTRY, 32, FUNC, 2), miss_seeds.OUTSIDE_SECTION),
                               ((ENTRY, 32, FUNC, 99), miss_seeds.SPECIAL_SECTION)):
            self.assertEqual(self.evidence([symbol]).rejected.get(reason), 1, symbol)

    def test_a_symbol_past_the_segments_file_bytes_is_refused(self):
        image = bytearray(_synthetic_elf(WORDS, ENTRY))
        struct.pack_into("<I", image, 52 + 16, TARGET - ENTRY + 8)   # p_filesz: one word short
        evidence = self.evidence(self.GOOD, blob=bytes(image))
        self.assertEqual(evidence.accepted, {ENTRY: ENTRY + 32})
        self.assertEqual(evidence.rejected[miss_seeds.OUTSIDE_SEGMENT], 1)
        # A segment that is not executable holds no function either.
        struct.pack_into("<I", image, 52 + 24, 6)
        self.assertEqual(self.evidence(self.GOOD, blob=bytes(image)).rejected[miss_seeds.OUTSIDE_SEGMENT], 2)

    def test_a_symbol_inside_two_executable_segments_is_refused(self):
        image = bytearray(_synthetic_elf(WORDS, ENTRY))
        image[84:116] = image[52:84]                         # a second PT_LOAD over the same bytes
        struct.pack_into("<H", image, 44, 2)                 # e_phnum
        struct.pack_into("<I", image, 84 + 16, 32)           # p_filesz: the entry function alone
        evidence = self.evidence(self.GOOD, blob=bytes(image))
        self.assertEqual(evidence.accepted, {TARGET: TARGET + 12})
        self.assertEqual(evidence.rejected[miss_seeds.OUTSIDE_SEGMENT], 1)

    def test_a_symbol_in_a_loaded_section_that_is_not_executable_is_refused(self):
        image = bytearray(_synthetic_elf(WORDS, ENTRY, pointers=(0,) * 4))
        data = 0x00010100                                    # .data, inside the executable segment
        self.assertEqual(self.evidence([(data, 16, FUNC, 2)], blob=bytes(image)).rejected.get(miss_seeds.OUTSIDE_SECTION), 1)
        shoff, = struct.unpack_from("<I", image, 32)
        struct.pack_into("<I", image, shoff + 2 * 40 + 8, 6)   # the same section, now executable
        self.assertEqual(self.evidence([(data, 16, FUNC, 2)], blob=bytes(image)).accepted, {data: data + 16})

    def test_overlapping_extents_are_all_refused_and_an_alias_counts_once(self):
        inner = (ENTRY + 8, 8, FUNC, 1)
        later = (ENTRY + 24, 8, FUNC, 1)
        evidence = self.evidence([*self.GOOD, inner, later])
        self.assertEqual(evidence.accepted, {TARGET: TARGET + 12})
        self.assertEqual(evidence.rejected[miss_seeds.OVERLAPPING], 3)
        self.assert_reconciled(evidence)
        aliased = self.evidence([*self.GOOD, self.GOOD[1]])
        self.assertEqual(set(aliased.accepted), {ENTRY, TARGET})
        self.assertEqual(aliased.rejected[miss_seeds.DUPLICATE], 1)
        self.assert_reconciled(aliased)

    def test_a_malformed_symbol_table_is_refused_by_name(self):
        image = _with_sections(_synthetic_elf(WORDS, ENTRY), self.GOOD, entry_size=12)
        with self.assertRaisesRegex(miss_seeds.SymbolEvidenceError, "entries of 12"):
            miss_seeds.symbol_evidence(analyze.Elf(image))

    def test_symbol_seeds_only_add_entries_and_spans(self):
        elf = analyze.Elf(str(self.elf_path))
        plain, plain_spans = analyze.analyze(elf)
        report: dict = {}
        accepted = self.evidence(self.GOOD).accepted
        seeded, spans = analyze.analyze(elf, seeds=set(accepted), report=report,
                                        seed_check=codegen.emitter_seed_check(elf))
        self.assertEqual(seeded, plain | {TARGET})
        self.assertEqual(report["miss_seeds"], {ENTRY: "known", TARGET: "applied"})

        def owned(ranges):
            return {address for lo, hi in ranges for address in range(lo, hi, 4)}
        self.assertLessEqual(owned(plain_spans), owned(spans))

    def test_a_symbol_table_alone_changes_no_default_output(self):
        outputs = []
        for name, blob in (("bare", self.elf_path.read_bytes()),
                           ("symbols", _with_sections(self.elf_path.read_bytes(), self.GOOD))):
            folder = self.work / name
            folder.mkdir()
            (folder / "guest.elf").write_bytes(blob)
            result = subprocess.run([sys.executable, str(ROOT / "tools" / "codegen.py"), "guest.elf", "out.c"],
                                    cwd=folder, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            outputs.append({path.name: path.read_bytes() for path in folder.glob("out*.[ch]")})
        self.assertTrue(outputs[0])
        self.assertEqual(outputs[0], outputs[1])

    def test_dwarf_ranges_are_compared_with_the_symbols(self):
        accepted = self.evidence(self.GOOD).accepted
        for ranges, expected in (
                (((ENTRY, 32), (TARGET, 12)), {"equal": 2}),
                (((ENTRY, 28), (0, 0)), {"different-end": 1, "symbol-only": 1}),
                (((ENTRY, 32), (ENTRY + 32, 8)), {"equal": 1, "symbol-only": 1, "dwarf-only": 1})):
            with self.subTest(ranges=ranges):
                elf = analyze.Elf(_with_sections(_synthetic_elf(WORDS, ENTRY), self.GOOD, _debug_frame(ranges)))
                found = miss_seeds.dwarf_frame_ranges(elf)
                self.assertEqual(found, {start: start + size for start, size in ranges if size})
                counts = miss_seeds.compare_dwarf(accepted, found)
                self.assertEqual({name: count for name, count in counts.items() if count}, expected)

    def test_the_dwarf_ranges_of_a_rebased_module_are_guest_addresses(self):
        words = {address - ENTRY: word for address, word in WORDS.items()}
        image = _synthetic_elf(words, 0, e_type=analyze.ET_SCE_PRX)
        symbols = [(value - ENTRY, size, kind, index) for value, size, kind, index in self.GOOD]
        frames = _debug_frame([(value, size) for value, size, _kind, _index in symbols])
        elf = analyze.Elf(_with_sections(image, symbols, frames), base=0x08804000)
        self.assertEqual(miss_seeds.dwarf_frame_ranges(elf), miss_seeds.symbol_evidence(elf).accepted)

    def test_a_dwarf_form_the_reader_does_not_know_is_refused_by_name(self):
        good = _debug_frame(((ENTRY, 32),))
        for blob, message in ((_debug_frame((), version=9), "unknown version"),
                              (_debug_frame((), augmentation=b"zR\0"), "augmentation"),
                              (struct.pack("<I", 0xFFFFFFFF) + good, "not 32-bit DWARF"),
                              (good[:-4], "truncated"), (good + b"\0", "truncated"),
                              (good[:-12] + struct.pack("<3I", 4, ENTRY, 32), "names no CIE")):
            with self.subTest(message=message), self.assertRaisesRegex(miss_seeds.SymbolEvidenceError, message):
                miss_seeds.dwarf_frame_ranges(analyze.Elf(
                    _with_sections(_synthetic_elf(WORDS, ENTRY), self.GOOD, blob)))
        relocatable = _with_sections(_synthetic_elf(WORDS, ENTRY, e_type=1), self.GOOD, good)
        with self.assertRaisesRegex(miss_seeds.SymbolEvidenceError, "relocations"):
            miss_seeds.dwarf_frame_ranges(analyze.Elf(relocatable))

    #: Functions written for this test: `start` calls `helper`; nothing calls `quiet`, which only a
    #: symbol names (after two breaks, as in WORDS). The last four symbols are each bad in one way.
    PSPSDK_SOURCE = """
        .macro function name
        .type \\name, @function
\\name:
        .cfi_startproc
        .endm
        .macro end name
        .cfi_endproc
        .size \\name, . - \\name
        .endm
        .set noreorder
        .cfi_sections .debug_frame
        .globl start
        function start
        addiu $sp, $sp, -16
        sw $ra, 0($sp)
        jal helper
        nop
        lw $ra, 0($sp)
        jr $ra
        addiu $sp, $sp, 16
        end start
        function helper
        jr $ra
        addiu $v0, $a0, 1
        end helper
        break
        break
        function quiet
        addu $v0, $a1, $a2
        jr $ra
        nop
        end quiet
        .type outer, @function
        .type inner, @function
        .type empty, @function
        .type spill, @function
outer:  nop
inner:
empty:
spill:  jr $ra
        nop
        .size outer, 12
        .size inner, 8
        .size empty, 0
        .size spill, 64
    """
    PSPSDK_BUILD = ("psp-gcc -c guest.S -o guest.o; ld='psp-gcc -nostdlib -Wl,-Ttext=0x08900000'; "
                    "$ld -Wl,-e,start guest.o -o guest.elf; $ld -Wl,-r guest.o -o section.o; "
                    "psp-strip guest.elf -o bare.elf")

    def test_a_pspsdk_built_image(self):
        """The same rules on what PSPSDK's own assembler and linker write (built here, or NOT_RUN)."""
        pspsdk_build(self.work, "guest.S", self.PSPSDK_SOURCE, self.PSPSDK_BUILD)
        elf = analyze.Elf(str(self.work / "guest.elf"))
        start, helper, quiet = 0x08900000, 0x0890001C, 0x0890002C
        functions = {start: helper, helper: helper + 8, quiet: quiet + 12}
        evidence = miss_seeds.symbol_evidence(elf)
        self.assertEqual(evidence.accepted, functions)
        self.assert_reconciled(evidence)
        self.assertEqual({reason: count for reason, count in evidence.rejected.items()
                          if reason != miss_seeds.NOT_A_FUNCTION},
                         {miss_seeds.ZERO_SIZED: 1, miss_seeds.OUTSIDE_SECTION: 1, miss_seeds.OVERLAPPING: 2})
        self.assertEqual(miss_seeds.dwarf_frame_ranges(elf), functions)

        # A relocatable link keeps the section address but writes each value as an offset into it.
        # Read that way only `spill` leaves the section. The file has no segment to hold the rest.
        relocatable = miss_seeds.symbol_evidence(analyze.Elf(str(self.work / "section.o")))
        self.assertEqual(relocatable.accepted, {})
        self.assert_reconciled(relocatable)
        self.assertEqual({reason: count for reason, count in relocatable.rejected.items()
                          if reason != miss_seeds.NOT_A_FUNCTION},
                         {miss_seeds.ZERO_SIZED: 1, miss_seeds.OUTSIDE_SECTION: 1, miss_seeds.OUTSIDE_SEGMENT: 5})

        plain, plain_spans = analyze.analyze(elf)
        seeded, spans = analyze.analyze(elf, seeds=set(functions), seed_check=codegen.emitter_seed_check(elf))
        self.assertNotIn(quiet, plain)
        self.assertEqual(seeded, plain | {quiet})

        def owned(ranges):
            return {address for lo, hi in ranges for address in range(lo, hi, 4)}
        self.assertLessEqual(owned(plain_spans), owned(spans))
        # The symbol table alone changes nothing: the stripped image analyzes the same.
        self.assertEqual(analyze.analyze(analyze.Elf(str(self.work / "bare.elf"))), (plain, plain_spans))

    def test_the_symbols_command_writes_a_list_the_build_takes(self):
        elf, seeds = self.work / "with_symbols.elf", self.work / "symbol_seeds.txt"
        elf.write_bytes(_with_sections(self.elf_path.read_bytes(), self.GOOD, _debug_frame(((ENTRY, 32),))))
        with contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(miss_seeds.main(["symbols", f"--elf={elf}", f"--out={seeds}"]), 0)
        self.assertEqual(output.getvalue().splitlines(), [
            "SYMBOL_SEEDS total=3 accepted=2 rejected=1 relocation_candidates=0",
            "SYMBOL_SEEDS rejected not-a-function=1",
            "SYMBOL_SEEDS debug_frame different-end=0 dwarf-only=0 equal=1 symbol-only=1",
            "SYMBOL_SEEDS merged added=2 total=2 out=symbol_seeds.txt"])
        result = subprocess.run([sys.executable, str(ROOT / "tools" / "analyze.py"), str(elf),
                                 f"--miss-seeds={seeds}", "--quiet"], cwd=ROOT, capture_output=True, text=True)
        self.assertIn("MISS_SEEDS_APPLIED seeds=2 applied=1 known=1 ignored=0", result.stdout)
        # A list that already holds seeds keeps them, with their runs and the overflow note.
        found = "0x08900050 run=night1\n"
        seeds.write_text(f"{miss_seeds.HEADER}\n# entry_points_overflow=3\n"
                         f"0x{TARGET:08x} run=night2\n{found}", encoding="ascii")
        with contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(miss_seeds.main(["symbols", f"--elf={elf}", f"--out={seeds}"]), 0)
        self.assertIn("merged added=1 total=3", output.getvalue())
        self.assertEqual(seeds.read_text(encoding="ascii"),
                         f"{miss_seeds.HEADER}\n# entry_points_overflow=3\n0x{ENTRY:08x} run=elf-symbols\n"
                         f"0x{TARGET:08x} run=night2\n{found}")
        # A file that is no seed list is refused and left as it is.
        other = self.work / "other.txt"
        other.write_text("not seeds\n", encoding="ascii")
        with contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(miss_seeds.main(["symbols", f"--elf={elf}", f"--out={other}"]), 1)
        self.assertIn("not a seed record", errors.getvalue())
        self.assertEqual(other.read_text(encoding="ascii"), "not seeds\n")
        # An image without a table writes nothing.
        with contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(miss_seeds.main(["symbols", f"--elf={self.elf_path}", f"--out={seeds}.none"]), 1)
        self.assertIn("no .symtab", errors.getvalue())
        self.assertFalse(Path(f"{seeds}.none").exists())

    def test_unreadable_dwarf_or_relocations_do_not_cost_the_seeds(self):
        elf, seeds = self.work / "odd.elf", self.work / "odd_seeds.txt"
        elf.write_bytes(_with_sections(self.elf_path.read_bytes(), self.GOOD,
                                       _debug_frame(((ENTRY, 32),), augmentation=b"zR\0"),
                                       standard={1: [(ENTRY, 2, 9)]}))
        with contextlib.redirect_stdout(io.StringIO()) as output, \
                contextlib.redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(miss_seeds.main(["symbols", f"--elf={elf}", f"--out={seeds}"]), 0)
        self.assertEqual(set(miss_seeds.read_seed_file(seeds).seeds), {ENTRY, TARGET})
        self.assertIn("relocation_candidates=not-read", output.getvalue())
        self.assertIn("SYMBOL_SEEDS debug_frame not-read", output.getvalue())
        self.assertIn("unknown version or augmentation", errors.getvalue())
        self.assertIn("names a symbol", errors.getvalue())

    @unittest.skipUnless(shutil.which("mipsel-linux-gnu-gcc"),
                         "NOT_RUN: mipsel-linux-gnu-gcc, which builds a real symbol table, is not installed")
    def test_a_compiled_image_gives_the_same_extents_twice(self):
        source, elf = self.work / "real.c", self.work / "real.elf"
        source.write_text("int leaf(int a) { return a * 3; }\n"
                          "int (*volatile table[1])(int) = { leaf };\n"
                          "int __start(void) { return table[0](1); }\n", encoding="ascii")
        subprocess.run(["mipsel-linux-gnu-gcc", "-g", "-O1", "-march=mips2", "-mabi=32", "-mno-abicalls", "-fno-pic",
                        "-G0", "-nostdlib", "-static", "-Wl,-q", "-Ttext=0x08900000", "-o", str(elf), str(source)], check=True)
        image = analyze.Elf(str(elf))
        evidence, ranges = miss_seeds.symbol_evidence(image), miss_seeds.dwarf_frame_ranges(image)
        self.assertEqual(len(evidence.accepted), 2)
        self.assertEqual(set(evidence.rejected), {miss_seeds.NOT_A_FUNCTION})
        self.assertEqual(ranges, evidence.accepted)
        # Its kept relocations name only the two functions; without leaf's symbol, one is a candidate.
        self.assertEqual(evidence.relocation_candidates, frozenset())
        leaf = min(evidence.accepted)
        self.assertEqual(miss_seeds._relocation_candidates(image, {}), {leaf})


class MergeCommandTests(_Fixture):
    def test_merge_adds_a_target_inside_a_body_and_drops_a_known_entry(self):
        miss = self.write_seeds(
            "miss.txt", "# nakagawa-miss-seeds-v1\n0x00010000\n0x00010028\n")
        out = self.work / "title_seeds.txt"
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge", f"--out={out}",
             "--run=run-1", f"--elf={self.elf_path}", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("added=1 dropped_known=1 total=1", result.stdout)
        self.assertEqual(out.read_text(encoding="ascii"),
                         "# nakagawa-miss-seeds-v1\n0x00010028 run=run-1\n")
        # A second merge keeps the run that found the seed.
        again = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge", f"--out={out}",
             "--run=run-2", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn("run=run-1", out.read_text(encoding="ascii"))
        self.assertIn("0x00010000 run=run-2", out.read_text(encoding="ascii"))

    def test_an_overflowing_run_is_called_incomplete(self):
        miss = self.write_seeds(
            "overflow.txt", "# miss_targets=1 entry_points_overflow=3\n0x00010028\n")
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
             f"--out={self.work / 'overflow_seeds.txt'}", "--run=r", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("3 interpreter entries that did not fit", result.stderr)
        # The merged list keeps the note, so it is still read back as incomplete.
        self.assertEqual(
            miss_seeds.read_seed_file(self.work / "overflow_seeds.txt").overflow, 3)

    def test_a_malformed_seed_list_is_refused(self):
        miss = self.write_seeds("bad.txt", "not a seed\n")
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
             f"--out={self.work / 'never.txt'}", "--run=r", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 1)
        self.assertFalse((self.work / "never.txt").exists())

    def test_known_entries_forwards_extra_spans_to_analysis(self):
        """Functions outside .text declared via extra_spans must be recognized as known entries
        so merge does not keep redundant seeds for them."""
        words = {
            ENTRY: 0x03E00008,        # jr ra
            ENTRY + 4: 0x00000000,    # nop
            TARGET: 0x27BDFFF0,       # addiu sp, sp, -16
            TARGET + 4: 0xAFBF0000,   # sw ra, 0(sp)
            TARGET + 8: 0x8FBF0000,   # lw ra, 0(sp)
            TARGET + 12: 0x03E00008,  # jr ra
            TARGET + 16: 0x27BD0010,  # addiu sp, sp, 16
        }
        elf = analyze.Elf(_text_ends_at(_synthetic_elf(words, ENTRY), ENTRY + 8))
        self.assertNotIn(TARGET, miss_seeds.known_entries(elf))
        self.assertIn(TARGET, miss_seeds.known_entries(elf, extra_spans=[(TARGET, TARGET + 20)]))

    def test_merge_rejects_invalid_run_label_with_exit_code_2(self):
        """Invalid --run labels would produce unparseable seed records, so merge must reject
        both fully invalid labels and labels with invalid trailing characters with exit code 2."""
        miss = self.write_seeds("valid_for_run_check.txt", "0x00010028\n")
        for label in ("bad!", "ok bad"):
            with self.subTest(label=label):
                out = self.work / f"never_{label.replace(' ', '_')}.txt"
                result = subprocess.run(
                    [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
                     f"--out={out}", f"--run={label}", str(miss)],
                    cwd=ROOT, capture_output=True, text=True,
                )
                self.assertEqual(result.returncode, 2)
                self.assertIn("--run takes letters, digits", result.stderr)
                self.assertFalse(out.exists())

    def test_merge_reports_seed_file_error_on_stderr(self):
        """When merge fails on a malformed seed file, it must explain why on stderr rather than
        exiting silently."""
        miss = self.write_seeds("bad_stderr.txt", "not a seed\n")
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
             f"--out={self.work / 'never_stderr.txt'}", "--run=r", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 1)
        self.assertIn("miss_seeds:", result.stderr)
        self.assertIn("not a seed record", result.stderr)

    def test_merge_rebases_relocatable_elf_with_hex_base(self):
        """Relocatable PRX images require --base in hex so merge drops known entries at their
        rebased guest addresses instead of their link-time offsets."""
        base = 0x0880A000
        blob = bytearray(_synthetic_elf(WORDS, 0))
        struct.pack_into("<H", blob, 16, 0xFFA0)  # ET_SCE_PRX
        prx = self.work / "rebased.prx"
        prx.write_bytes(blob)
        rebased_entry = ENTRY + base
        rebased_target = TARGET + base
        miss = self.write_seeds(
            "rebased_miss.txt", f"0x{rebased_entry:08x}\n0x{rebased_target:08x}\n")
        out = self.work / "rebased_seeds.txt"
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
             f"--out={out}", "--run=prx-1", f"--elf={prx}", f"--base=0x{base:08x}", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("added=1 dropped_known=1 total=1", result.stdout)
        self.assertEqual(
            miss_seeds.read_seed_file(out).seeds, {rebased_target: "prx-1"})

    def test_merge_creates_output_parent_writes_lf_and_prints_basename_only(self):
        """merge must create missing parent directories, write LF line endings across platforms,
        print only the output basename (never leaking local directory paths), and emit no
        overflow warning when overflow is zero."""
        miss = self.write_seeds("clean_miss.txt", "0x00010028\n")
        out = self.work / "nested" / "sub" / "clean_seeds.txt"
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge",
             f"--out={out}", "--run=r1", str(miss)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, "")
        self.assertIn("out=clean_seeds.txt", result.stdout)
        self.assertNotIn(str(out.parent), result.stdout)
        raw = out.read_bytes()
        self.assertNotIn(b"\r\n", raw)
        self.assertEqual(raw, b"# nakagawa-miss-seeds-v1\n0x00010028 run=r1\n")


class CodegenSeedTests(_Fixture):
    def build(self, name, *extra):
        out = self.work / name
        out.mkdir(exist_ok=True)
        result = _codegen(self.elf_path, out / "m_recomp.c", *extra)
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        return out, result

    def test_seed_preflight_does_not_double_codegen_statistics(self):
        words = {
            ENTRY: (0x0F << 26) | (8 << 16) | 0x1234,                  # lui t0, 0x1234
            ENTRY + 4: (0x0D << 26) | (8 << 21) | (8 << 16) | 0x5678,  # ori t0, t0, 0x5678
            ENTRY + 8: (0x0D << 26) | (9 << 16) | 1,                  # ori t1, zero, 1
            ENTRY + 12: 0x03E00008,                                   # jr ra
            ENTRY + 16: 0,
        }
        stats_elf = self.work / "stats.elf"
        stats_elf.write_bytes(_synthetic_elf(words, ENTRY))
        seeds = self.write_seeds(
            "stats_known.txt", f"# nakagawa-miss-seeds-v1\n0x{ENTRY:08x}\n")

        def run(name, *options):
            out = self.work / name
            out.mkdir()
            result = _codegen(stats_elf, out / "m_recomp.c", *options)
            self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
            return result

        prefixes = ("static-verify:", "CODEGEN_PROMOTION", "state-resume:")
        cases = (("verify_promotion", ("--static-verify", "--promote-registers")),
                 ("resume", ("--state-resume",)))
        for name, options in cases:
            with self.subTest(name=name):
                plain = run(f"stats_{name}_plain", *options)
                seeded = run(
                    f"stats_{name}_seeded", *options, f"--miss-seeds={seeds}")
                plain_stats = [line for line in plain.stdout.splitlines()
                               if line.startswith(prefixes)]
                seeded_stats = [line for line in seeded.stdout.splitlines()
                                if line.startswith(prefixes)]
                self.assertEqual(seeded_stats, plain_stats)

    @staticmethod
    def functions_line(result):
        line = next(line for line in result.stdout.splitlines()
                    if line.startswith("CODEGEN_COVERAGE "))
        return int(dict(part.split("=") for part in line.split()[1:])["functions"])

    @staticmethod
    def stubs(result):
        return [line for line in result.stderr.splitlines() if line.startswith("skip 0x")]

    def test_the_default_output_is_unchanged_by_an_empty_seed_list(self):
        plain, plain_result = self.build("plain")
        empty = self.write_seeds("empty.txt", "# nakagawa-miss-seeds-v1\n")
        seeded, _ = self.build("empty_seeded", f"--miss-seeds={empty}")
        for name in ("m_recomp.c", "m_recomp_0.c", "m_recomp_1.c", "m_recomp_funcs.h"):
            self.assertEqual((plain / name).read_bytes(), (seeded / name).read_bytes(), name)
        self.assertNotIn("CODEGEN_MISS_SEEDS", plain_result.stdout)
        report = json.loads((plain / "m_recomp_coverage.json").read_text(encoding="ascii"))
        self.assertNotIn("miss_seeds", report)

    def test_a_seed_adds_one_translated_function_and_is_listed_in_the_report(self):
        _plain, plain_result = self.build("count_plain")
        seeds = self.write_seeds(
            "one.txt", "# nakagawa-miss-seeds-v1\n0x00010028 run=r\n0x00010022 run=r\n")
        seeded, result = self.build("count_seeded", f"--miss-seeds={seeds}")
        self.assertEqual(self.functions_line(result), self.functions_line(plain_result) + 1)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=2 applied=1 known=0 ignored=1", result.stdout)
        self.assertIn("ignored 0x00010022: unaligned", result.stderr)
        self.assertTrue((seeded / "m_recomp_2.c").is_file())
        self.assertIn("void f_00010028(CpuState *s)",
                      "".join((seeded / f"m_recomp_{i}.c").read_text(encoding="ascii")
                              for i in range(3)))
        report = json.loads((seeded / "m_recomp_coverage.json").read_text(encoding="ascii"))
        self.assertEqual(report["miss_seeds"],
                         {"0x00010022": "unaligned", "0x00010028": "applied"})

    def test_a_seed_the_emitter_cannot_translate_is_reported_and_left_unregistered(self):
        for name, words in (("reserved", RESERVED_WORDS),
                            ("unexecuted", UNEXECUTED_RESERVED_WORDS)):
            with self.subTest(name):
                elf = self.work / f"{name}.elf"
                elf.write_bytes(_synthetic_elf(words, ENTRY))
                seeds = self.write_seeds(f"{name}.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
                out = self.work / f"{name}_out"
                out.mkdir()
                result = _codegen(elf, out / "m_recomp.c", f"--miss-seeds={seeds}")
                self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
                self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1",
                              result.stdout)
                self.assertIn("ignored 0x00010028: untranslatable", result.stderr)
                generated = "".join(path.read_text(encoding="ascii")
                                    for path in out.glob("m_recomp*.c"))
                self.assertNotIn("f_00010028", generated)
                report = json.loads((out / "m_recomp_coverage.json").read_text(encoding="ascii"))
                self.assertTrue(report["miss_seeds"]["0x00010028"].startswith("untranslatable"))

    def test_a_seed_on_a_gap_filled_entry_is_counted_as_known(self):
        plain, _ = self.build("gap_plain")
        seeds = self.write_seeds("gap.txt", f"# nakagawa-miss-seeds-v1\n0x{PADDING_FUNCTION:08x}\n")
        seeded, result = self.build("gap_seeded", f"--miss-seeds={seeds}")
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=1 ignored=0", result.stdout)
        self.assertEqual((plain / "m_recomp_funcs.h").read_bytes(),
                         (seeded / "m_recomp_funcs.h").read_bytes())

    def test_a_seed_left_to_the_dispatcher_is_not_applied(self):
        seeds = self.write_seeds("omitted.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        out, result = self.build("omitted", f"--miss-seeds={seeds}", "--omit-aot=10028")
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", result.stdout)
        self.assertIn("ignored 0x00010028: not-emitted", result.stderr)
        report = json.loads((out / "m_recomp_coverage.json").read_text(encoding="ascii"))
        self.assertEqual(report["miss_seeds"], {"0x00010028": "not-emitted"})

    def test_a_word_the_image_address_space_refuses_is_checked_before_applying(self):
        elf = self.work / "import_site.elf"
        elf.write_bytes(_synthetic_elf(IMPORT_SITE_WORDS, ENTRY))
        seeds = self.write_seeds("import_site.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        out = self.work / "import_site_out"
        out.mkdir()
        result = _with_import_site("codegen", str(elf), str(out / "m_recomp.c"),
                                   "--funcs-per-chunk=1", f"--miss-seeds={seeds}")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", result.stdout)
        self.assertIn(f"ignored 0x00010028: untranslatable: variable-import word32 reference "
                      f"on an executed word at 0x{IMPORT_SITE:08x}", result.stderr)
        self.assertNotIn("skip 0x00010028", result.stderr)
        generated = "".join(path.read_text(encoding="ascii") for path in out.glob("m_recomp*.c"))
        self.assertNotIn("f_00010028", generated)

    def test_a_seed_that_brings_a_stub_is_named_and_the_stub_is_not_built(self):
        elf = self.work / "brings.elf"
        elf.write_bytes(_synthetic_elf(CALLEE_STUB_WORDS, ENTRY))
        seeds = self.write_seeds("brings.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        out = self.work / "brings_out"
        out.mkdir()
        plain_out = self.work / "brings_plain"
        plain_out.mkdir()
        plain = _codegen(elf, plain_out / "m_recomp.c")
        result = _codegen(elf, out / "m_recomp.c", f"--miss-seeds={seeds}")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", result.stdout)
        self.assertIn(f"ignored 0x00010028: untranslatable: brings 0x{CALLEE:08x}: opcode 0x1d",
                      result.stderr)
        # The image has stubs of its own on the data around the seed; the seed adds none.
        self.assertEqual(self.stubs(result), self.stubs(plain))
        generated = "".join(path.read_text(encoding="ascii") for path in out.glob("m_recomp*.c"))
        self.assertNotIn(f"f_{CALLEE:08x}", generated)

    def test_a_missing_seed_list_stops_the_build(self):
        result = _codegen(self.elf_path, self.work / "gone" / "m_recomp.c",
                          f"--miss-seeds={self.work / 'absent.txt'}")
        self.assertEqual(result.returncode, 2)
        self.assertIn("cannot read the seed file", result.stderr)


def _native_toolchain():
    return shutil.which("gcc") or shutil.which("cc")


@unittest.skipIf(os.environ.get("NK_SKIP_NATIVE_FIXTURES") == "1", "NK_SKIP_NATIVE_FIXTURES=1")
@unittest.skipUnless(_native_toolchain(), "TOOLCHAIN_MISSING: needs a C compiler")
class EndToEndTests(_Fixture):
    """Miss, seed file, second build, no miss: the loop of #1848 with the real runtime."""

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.cc = _native_toolchain()
        cls.image = cls.work / "image.bin"
        cls.image.write_bytes(_image_bytes(WORDS))
        cls.config = cls.work / "title-config"
        cls.config.mkdir()
        subprocess.run(
            [sys.executable, str(ROOT / "tools" / "title_runtime_config.py"),
             "--output", str(cls.config / "sr_title_config.h")],
            cwd=ROOT, check=True, capture_output=True)
        cls.harness = cls.work / "harness.c"
        cls.harness.write_text(HARNESS, encoding="ascii", newline="\n")

    def build_and_run(self, name, *codegen_args, words=None, text_end=None, census=0, **run_env):
        elf_path, image = self.elf_path, self.image
        if words is not None:
            elf_path, image = self.work / f"{name}.elf", self.work / f"{name}.bin"
            blob = _synthetic_elf(words, ENTRY)
            elf_path.write_bytes(blob if text_end is None else _text_ends_at(blob, text_end))
            image.write_bytes(_image_bytes(words))
        out = self.work / name
        out.mkdir()
        generated = _codegen(elf_path, out / "m_recomp.c", *codegen_args)
        self.assertEqual(generated.returncode, 0, generated.stderr + generated.stdout)
        sources = [str(self.harness), *sorted(map(str, out.glob("m_recomp*.c"))),
                   *(str(ROOT / "src" / "rt" / name) for name in RUNTIME_SOURCES)]
        exe = out / "run.exe"
        build = subprocess.run(
            [self.cc, "-O0", "-fno-strict-aliasing", f"-I{ROOT / 'src' / 'rt'}",
             f"-I{ROOT / 'src' / 'core'}", f"-I{out}", f"-I{self.config}",
             "-DSR_FLIGHT_RECORDER_LINKED", f"-DPERF_AOT_INSTRUCTIONS={census}", "-DSR_PUBLIC_SAFE",
             "-o", str(exe), *sources, "-lm"],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr[-3000:])
        miss_file = out / "miss.txt"
        env = dict(os.environ, SR_MISS_SEEDS=str(miss_file), **run_env)
        run = subprocess.run(
            [str(exe), str(image), f"{ENTRY:x}", f"{ENTRY:x}", f"{TARGET:x}"],
            cwd=out, capture_output=True, text=True, env=env)
        share = next((line for line in run.stderr.splitlines()
                      if line.startswith("EXEC_SHARE ")), None)
        self.assertIsNotNone(share, f"the run stopped: {run.stderr[-1000:]}")
        fields = dict(part.split("=") for part in share.split()[1:])
        return run, fields, miss_file, generated

    def test_a_miss_is_recorded_fed_back_and_translated_next_build(self):
        # Build 1: no seeds. The computed call misses and the interpreter floor finishes it.
        first, first_fields, first_miss, first_gen = self.build_and_run("first")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertIn("RESULT v0=42", first.stdout)
        self.assertIn(f"DISPATCH_MISS_NEW[1]: target=0x{TARGET:08x}", first.stderr)
        self.assertEqual(first_fields["miss_targets"], "1")
        self.assertEqual(first_fields["entries_dispatch_miss"], "1")
        recorded = miss_seeds.read_seed_file(first_miss)
        self.assertEqual(set(recorded.seeds), {TARGET})
        self.assertEqual(recorded.overflow, 0)

        # The tool merges the run's file into the title's seed list.
        seed_list = self.work / "title_seeds.txt"
        merged = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge", f"--out={seed_list}",
             "--run=fixture-1", f"--elf={self.elf_path}", str(first_miss)],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(merged.returncode, 0, merged.stderr)

        # Build 2: the seed makes the target a translated function. The run does not miss.
        second, second_fields, second_miss, second_gen = self.build_and_run(
            "second", f"--miss-seeds={seed_list}")
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("RESULT v0=42", second.stdout)
        self.assertNotIn("DISPATCH_MISS_NEW", second.stderr)
        self.assertEqual(second_fields["miss_targets"], "0")
        self.assertEqual(second_fields["interp_entries"], "0")
        self.assertEqual(set(miss_seeds.read_seed_file(second_miss).seeds), set())

        before = CodegenSeedTests.functions_line(first_gen)
        after = CodegenSeedTests.functions_line(second_gen)
        self.assertEqual(after, before + 1)

    def test_a_census_build_counts_the_instructions_of_both_tiers(self):
        # #3910. ENTRY runs its 8 words as generated code; the floor runs the 3 words of TARGET.
        json_path = self.work / "census_share.json"
        run, fields, _miss, _gen = self.build_and_run(
            "census", census=1, SR_EXEC_SHARE_JSON=str(json_path))
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertEqual((fields["aot_instructions"], fields["interp_instructions"]), ("8", "3"))
        self.assertEqual(fields["interp_instruction_share"], "0.272727")
        report = json.loads(json_path.read_text(encoding="ascii"))
        self.assertEqual((report["aot_instructions"], report["interp_instructions"]), (8, 3))
        self.assertEqual(report["interp_instruction_share"], 0.272727)

        # A default build counts no generated instruction, and its line does not name one.
        _run, fields, _miss, _gen = self.build_and_run("no_census", SR_EXEC_SHARE_JSON=str(json_path))
        self.assertEqual(list(fields)[-1], "entry_points_overflow")
        self.assertEqual(fields["interp_instructions"], "3")
        # docs/DEBUGGING.md: only the JSON has the interpreter entry ranking (#2809).
        report = json.loads(json_path.read_text(encoding="ascii"))
        self.assertEqual(list(report)[-2:], ["entry_points_overflow", "ranked_entries"])
        for key in ("aot_instructions", "interp_instruction_share"):
            self.assertNotIn(key, fields)
            self.assertNotIn(key, report)

    def test_the_floor_stop_names_the_first_interpreter_entry(self):
        # #3910. The switch ends the run before the floor runs an instruction of TARGET.
        run, fields, _miss, _gen = self.build_and_run("floor_stop", SR_STOP_AT_FLOOR="1")
        self.assertEqual(run.returncode, 1, run.stderr)
        self.assertNotIn("RESULT", run.stdout)
        self.assertIn(f"INTERP_FLOOR_STOP: entry=0x{TARGET:08x} reason=dispatch_miss ", run.stderr)
        self.assertEqual((fields["interp_entries"], fields["interp_instructions"]), ("0", "0"))

        # "0" leaves it off; a route with a body for every target runs to its end with it on.
        run, _fields, _miss, _gen = self.build_and_run("floor_stop_off", SR_STOP_AT_FLOOR="0")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertNotIn("INTERP_FLOOR_STOP", run.stderr)
        seeds = self.write_seeds("floor_stop.txt", f"# nakagawa-miss-seeds-v1\n0x{TARGET:08x}\n")
        run, fields, _miss, _gen = self.build_and_run(
            "floor_stop_clean", f"--miss-seeds={seeds}", SR_STOP_AT_FLOOR="1")
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertEqual(fields["interp_entries"], "0")

    def test_a_seed_never_makes_a_miss_permissive(self):
        # The seed names an address no function can start at; the build ignores it, and the run
        # still misses on the real target exactly as before.
        bad = self.write_seeds("unusable.txt", "# nakagawa-miss-seeds-v1\n0x00020000\n")
        run, fields, miss_file, generated = self.build_and_run("unusable", f"--miss-seeds={bad}")
        self.assertIn("ignored 0x00020000: outside-executable-ranges", generated.stderr)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn(f"DISPATCH_MISS_NEW[1]: target=0x{TARGET:08x}", run.stderr)
        self.assertEqual(fields["miss_targets"], "1")
        self.assertEqual(set(miss_seeds.read_seed_file(miss_file).seeds), {TARGET})

    def test_a_seed_on_an_entry_codegen_would_stub_leaves_the_run_unchanged(self):
        # The first word is valid and the run returns normally, but the walk covers a reserved
        # word the run never executes. Registering the entry would stub it and abort the run on
        # entry; the seed is ignored instead and the miss keeps reaching the interpreter floor.
        seeds = self.write_seeds("stub.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        run, fields, miss_file, generated = self.build_and_run(
            "unexecuted", f"--miss-seeds={seeds}", words=UNEXECUTED_RESERVED_WORDS)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", generated.stdout)
        self.assertIn("ignored 0x00010028: untranslatable", generated.stderr)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn("sr_unimplemented", run.stderr)
        self.assertEqual(fields["miss_targets"], "1")
        self.assertEqual(set(miss_seeds.read_seed_file(miss_file).seeds), {TARGET})

    def test_a_seed_that_brings_a_stub_leaves_the_run_unchanged(self):
        # The seed's own entry translates; the entry its `jal` adds would not, and a run reaches
        # that entry. The seed is refused, so the miss keeps reaching the interpreter floor.
        seeds = self.write_seeds("brings_run.txt", "# nakagawa-miss-seeds-v1\n0x00010028\n")
        run, fields, miss_file, generated = self.build_and_run(
            "brings", f"--miss-seeds={seeds}", words=CALLEE_STUB_WORDS)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", generated.stdout)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn("sr_unimplemented", run.stderr)
        self.assertEqual(fields["miss_targets"], "1")
        self.assertEqual(set(miss_seeds.read_seed_file(miss_file).seeds), {TARGET})

    def test_a_seed_inside_a_live_frame_leaves_the_run_unchanged(self):
        # MID_FRAME has a valid body, but as a callable entry that body restores the $sp it was
        # entered with, which undoes its own epilogue. The floor hands off to any address with a
        # body, so a body here would stop a run the floor finishes.
        seeds = self.write_seeds("mid_frame.txt", f"# nakagawa-miss-seeds-v1\n0x{MID_FRAME:08x}\n")
        run, fields, miss_file, generated = self.build_and_run(
            "mid_frame", f"--miss-seeds={seeds}", words=MID_FRAME_WORDS)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", generated.stdout)
        self.assertIn(f"ignored 0x{MID_FRAME:08x}: not-callable: continuation", generated.stderr)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn("SEMANTIC_BOUNDARY", run.stderr)
        self.assertEqual(fields["miss_targets"], "1")
        self.assertEqual(set(miss_seeds.read_seed_file(miss_file).seeds), {TARGET})

    def test_a_seed_whose_frame_the_walk_cannot_see_leaves_the_run_unchanged(self):
        # The seed's exits all read net 0: a computed jump, and a return past a noreturn call. Its
        # real path is the computed jump, into an arm that releases the frame the seed is inside.
        # A body here would restore the entry $sp at that jump and stop a run the floor finishes.
        seeds = self.write_seeds("switch.txt", f"# nakagawa-miss-seeds-v1\n0x{SWITCH:08x}\n")
        run, fields, miss_file, generated = self.build_and_run(
            "switch", f"--miss-seeds={seeds}", words=SWITCH_WORDS)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", generated.stdout)
        self.assertIn(f"ignored 0x{SWITCH:08x}: not-callable: indeterminate", generated.stderr)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn("SEMANTIC_BOUNDARY", run.stderr)
        self.assertEqual(fields["miss_targets"], "1")
        self.assertEqual(set(miss_seeds.read_seed_file(miss_file).seeds), {TARGET})

    def test_a_seed_the_floor_cannot_run_finishes_the_run_it_would_have_stopped(self):
        # The thunk has no return for the walk to read, but no floor runs that address either:
        # without the seed the run stops at the fetch boundary.
        seeds = self.write_seeds("thunk.txt", f"# nakagawa-miss-seeds-v1\n0x{TARGET:08x}\n")
        run, _fields, miss_file, generated = self.build_and_run(
            "thunk", f"--miss-seeds={seeds}", words=THUNK_WORDS, text_end=TARGET)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=1 known=0 ignored=0", generated.stdout)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn(TARGET, miss_seeds.read_seed_file(miss_file).seeds)

    def test_a_second_round_seed_the_floor_ran_leaves_the_run_unchanged(self):
        # Round one seeds F, whose trace owns C, so the floor runs C and the run's file lists it.
        first_list = self.write_seeds("round_1.txt", f"# nakagawa-miss-seeds-v1\n0x{ROUND_F:08x}\n")
        first, _fields, first_miss, _gen = self.build_and_run(
            "round_1", f"--miss-seeds={first_list}", words=ROUND_WORDS, text_end=TARGET)
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertEqual(set(miss_seeds.read_seed_file(first_miss).seeds), {ROUND_C})
        # Round two names both. C stays on the floor, and the run ends as round one did.
        second_list = self.write_seeds(
            "round_2.txt", f"# nakagawa-miss-seeds-v1\n0x{ROUND_F:08x}\n0x{ROUND_C:08x}\n")
        second, _fields, _miss, generated = self.build_and_run(
            "round_2", f"--miss-seeds={second_list}", words=ROUND_WORDS, text_end=TARGET)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=2 applied=1 known=0 ignored=1", generated.stdout)
        self.assertIn(f"ignored 0x{ROUND_C:08x}: not-callable: indeterminate", generated.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("RESULT v0=42", second.stdout)
        self.assertNotIn("SEMANTIC_BOUNDARY", second.stderr)

    def test_a_frame_released_at_a_tail_call_leaves_the_run_unchanged(self):
        seeds = self.write_seeds(
            "round_tail.txt", f"# nakagawa-miss-seeds-v1\n0x{ROUND_F:08x}\n0x{ROUND_C:08x}\n")
        run, _fields, _miss, generated = self.build_and_run(
            "round_tail", f"--miss-seeds={seeds}", words=ROUND_TAIL_WORDS, text_end=TARGET)
        self.assertIn(f"ignored 0x{ROUND_C:08x}: not-callable: continuation: $sp net +16 at a "
                      "computed jump", generated.stderr)
        self.assertEqual(run.returncode, 0, run.stderr)
        self.assertIn("RESULT v0=42", run.stdout)
        self.assertNotIn("INTERP_REJECT", run.stderr)

    def test_the_loop_leaves_a_longjmp_continuation_on_the_floor(self):
        # The floor runs the continuation by design: nothing misses, yet the run's file lists it
        # and `merge` keeps it. The build refuses it, and the second run ends as the first did.
        first, _fields, first_miss, _gen = self.build_and_run("longjmp_1", words=LONGJMP_WORDS)
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertIn("RESULT v0=42", first.stdout)
        self.assertNotIn("DISPATCH_MISS_NEW", first.stderr)
        seed_list = self.work / "longjmp_seeds.txt"
        merged = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "miss_seeds.py"), "merge", f"--out={seed_list}",
             "--run=fixture-1", f"--elf={self.work / 'longjmp_1.elf'}", str(first_miss)],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(merged.returncode, 0, merged.stderr)
        self.assertEqual(set(miss_seeds.read_seed_file(seed_list).seeds), {CONTINUATION})

        second, _fields, _miss, generated = self.build_and_run(
            "longjmp_2", f"--miss-seeds={seed_list}", words=LONGJMP_WORDS)
        self.assertIn("CODEGEN_MISS_SEEDS seeds=1 applied=0 known=0 ignored=1", generated.stdout)
        self.assertIn(f"ignored 0x{CONTINUATION:08x}: not-callable: continuation", generated.stderr)
        self.assertEqual(second.returncode, 0, second.stderr)
        self.assertIn("RESULT v0=42", second.stdout)
        self.assertNotIn("SEMANTIC_BOUNDARY", second.stderr)


class PspsdkRoutineTests(unittest.TestCase):
    """The routine pairs of test_codegen_pairs, for the CI part that has PSPDEV and Unicorn (#3913).

    A workflow may name only a test file that has a record of its own, as this one has."""

    @unittest.skipUnless(test_codegen_pairs.unicorn, "NOT_RUN: the unicorn Python package is not installed")
    def test_the_routine_pairs(self):
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(test_codegen_pairs.RoutinePairTests)
        result = unittest.TextTestRunner(stream=sys.stderr, verbosity=2).run(suite)
        self.assertTrue(result.testsRun and result.wasSuccessful(), "see the routine pairs above")
        if result.skipped:
            self.skipTest(result.skipped[0][1])


if __name__ == "__main__":
    unittest.main()
