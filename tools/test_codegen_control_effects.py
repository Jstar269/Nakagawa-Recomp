# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Execute generated control transfers and observable loads on synthetic inputs.

The emitter harness uses the public CpuState and inline tail-record implementation
with observed memory, syscall and dispatch stand-ins. The dispatch integration cell
uses the production dispatcher and a returning syscall observer. Neither is a
hardware measurement or a test of a production raw-syscall implementation.
"""

from pathlib import Path
import shutil
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import codegen  # noqa: E402
import codegen_llvm  # noqa: E402
import lowering_plan  # noqa: E402
import scratch_dir  # noqa: E402


class WordImage:
    def __init__(self, words):
        self.words = words

    def read_at_vaddr(self, address, size):
        if size == 4 and address in self.words:
            return self.words[address].to_bytes(4, "little")
        return None


_HARNESS = r"""
#include "llvm_abi.h"
#include "cpu_lle.h"
#include <assert.h>

#undef SR_YIELD
#define SR_YIELD(s, pc) ((void)0)
#undef MEM_R8
#undef MEM_R16
#undef MEM_R32
#define MEM_R8(a) observed_read((a), 1u)
#define MEM_R16(a) observed_read((a), 2u)
#define MEM_R32(a) observed_read((a), 4u)

SrTailTransfer sr_tail_transfer;
SrAotReturnBoundary *sr_aot_return_boundary_top;
static unsigned reads, read_width, guards, reject_access, syscalls;
static uint32_t read_address, syscall_code, syscall_pc, syscall_sp;
static uint32_t guard_pc, guard_branch, guard_delay;

static uint32_t observed_read(uint32_t address, unsigned width) {
    reads++;
    read_address = address;
    read_width = width;
    return 0x87654380u;
}
int sr_cpu_guard_access(CpuState *s, uint32_t address, unsigned width,
                        int is_store, uint32_t pc, uint32_t branch, unsigned delay) {
    (void)s; (void)address; (void)width;
    assert(!is_store);
    guards++;
    guard_pc = pc; guard_branch = branch; guard_delay = delay;
    return reject_access;
}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {
    sr_tail_assert_empty("syscall");
    syscalls++;
    syscall_code = code; syscall_pc = pc; syscall_sp = s->r[29];
    /* A yielding syscall can change registers. The already latched target stands. */
    s->r[25] = 0x3000u;
    s->r[31] = 0x4444u;
    s->r[2] = 6u;
}
void sr_tail_fatal(const char *what, uint32_t target) {
    fprintf(stderr, "%s: %x\n", what, target);
    abort();
}
void sr_null_code_pointer(CpuState *s, uint32_t pc) {
    (void)s;
    printf("NULL_TARGET pc=%x syscalls=%u\n", pc, syscalls);
    exit(42);
}
void sr_null_return_address(CpuState *s) { (void)s; abort(); }
void sr_unimplemented(uint32_t pc, const char *why) {
    fprintf(stderr, "UNIMPLEMENTED %x: %s\n", pc, why);
    exit(43);
}
void sr_llvm_yield(CpuState *s, uint32_t pc) { (void)s; (void)pc; }
void sr_llvm_begin(CpuState *s, uint32_t pc, uint32_t word) {
    (void)s; (void)pc; (void)word;
}
void sr_llvm_end(CpuState *s, uint32_t address, int32_t size) {
    (void)s; (void)address; (void)size;
}
void sr_llvm_return_capture(CpuState *s, uint32_t target) {
    SR_AOT_RETURN_CAPTURE(s, target);
}
void sr_llvm_tail_record(CpuState *s, uint32_t target, RecompFn fn,
                         uint32_t restore_sp, uint32_t owes_restore) {
    sr_tail_record(s, target, fn, restore_sp, owes_restore);
}
uint32_t sr_llvm_r8(uint32_t address) { return observed_read(address, 1u); }
uint32_t sr_llvm_r16(uint32_t address) { return observed_read(address, 2u); }
uint32_t sr_llvm_r32(uint32_t address) { return observed_read(address, 4u); }
"""


class GeneratedControlEffectsTests(unittest.TestCase):
    def _run(self, words, main, *, starts=(0x1000,), lle_cpu=False,
             backend="c", optimization="-O2"):
        compiler = shutil.which("clang" if backend == "llvm" else "gcc")
        if compiler is None:
            self.skipTest(f"TOOLCHAIN_MISSING: {backend} execution needs its host compiler")
        image = WordImage(words)
        ranges = [(min(words), max(words) + 4)]
        options = codegen.CodegenOptions(lle_cpu=lle_cpu)
        bodies = ["\n".join(codegen.emit_function(
            image, start, ranges, set(starts), options=options)) for start in starts]
        with scratch_dir.TemporaryDirectory(prefix="control_effects_") as tmp:
            work = Path(tmp)
            harness = work / "harness.c"
            declarations = "\n".join(f"void f_{start:08x}(CpuState *s);" for start in starts)
            implementation = "\n".join(bodies) if backend == "c" else ""
            harness.write_text(_HARNESS + declarations + implementation + main,
                               encoding="ascii", newline="\n")
            sources = [str(harness)]
            if backend == "llvm":
                lowered = [codegen_llvm.lower(
                    codegen, image, start, ranges, set(starts), c_text=body, options=options)
                    for start, body in zip(starts, bodies, strict=True)]
                ir = work / "body.ll"
                ir.write_text(codegen_llvm.chunk_module("control", lowered, {}).render(),
                              encoding="ascii", newline="\n")
                sources.append(str(ir))
            executable = work / "control_effects.exe"
            compiled = subprocess.run(
                [compiler, "-std=c11", optimization, "-DSR_SDL3VK", "-I", str(ROOT / "src/rt"),
                 *sources, "-lm", "-o", str(executable)],
                capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)
            return subprocess.run([str(executable)], capture_output=True, text=True, timeout=10)

    def test_scalar_loads_into_zero_keep_the_read_in_both_cpu_lanes(self):
        forms = ((0x20, 1), (0x21, 2), (0x23, 4), (0x24, 1), (0x25, 2))
        for backend, lle in (("c", False), ("c", True), ("llvm", False)):
            for op, width in forms:
                for in_slot in (False, True):
                    with self.subTest(backend=backend, lle=lle, opcode=op, in_slot=in_slot):
                        load = op << 26 | 4 << 21 | 0xFFFC  # load zero, -4(a0)
                        words = ({0x1000: 0x03E00008, 0x1004: load} if in_slot else
                                 {0x1000: load, 0x1004: 0x03E00008, 0x1008: 0})
                        main = f"""
int main(void) {{
    CpuState s = {{0}};
    s.r[4] = 0x08000104u; s.r[29] = 0x09f00000u; s.r[31] = SR_HOST_RETURN_PC;
    f_00001000(&s);
    printf("reads=%u width=%u address=%x zero=%u guards=%u\\n",
           reads, read_width, read_address, s.r[0], guards);
    assert(reads == 1u && read_width == {width}u && read_address == 0x08000100u);
    assert(s.r[0] == 0u && s.r[29] == 0x09f00000u);
    assert(guards == {int(lle)}u);
    if (guards) {{
        assert(guard_pc == {0x1004 if in_slot else 0x1000}u);
        assert(guard_branch == {0x1000 if in_slot else 0}u);
        assert(guard_delay == {int(in_slot)}u);
    }}
    return 0;
}}
"""
                        result = self._run(words, main, lle_cpu=lle, backend=backend)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_lle_refuses_a_load_into_zero_before_reading_memory(self):
        for op in (0x20, 0x21, 0x23, 0x24, 0x25):
            with self.subTest(opcode=op):
                words = {0x1000: op << 26 | 4 << 21, 0x1004: 0x03E00008, 0x1008: 0}
                result = self._run(words, r"""
int main(void) {
    CpuState s = {0}; s.r[31] = SR_HOST_RETURN_PC;
    reject_access = 1u;
    f_00001000(&s);
    assert(guards == 1u && reads == 0u && s.r[0] == 0u);
    return 0;
}
""", lle_cpu=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_syscall_slot_runs_once_then_takes_the_latched_tail_target(self):
        words = {0x1000: 0x27BDFFF0, 0x1004: 0x03200008,
                 0x1008: 0xABCDE << 6 | 0x0C,
                 0x2000: 0x03E00008, 0x2004: 0x24420001}
        for backend in ("c", "llvm"):
            for optimization in ("-O0", "-O2"):
                with self.subTest(backend=backend, optimization=optimization):
                    result = self._run(words, r"""
int main(void) {
    CpuState s = {0};
    s.r[25] = 0x2003u; s.r[29] = 0x09f00000u; s.r[31] = SR_HOST_RETURN_PC;
    f_00001000(&s);
    printf("syscalls=%u code=%x pc=%x pending=%u target=%x sp=%x\n",
           syscalls, syscall_code, syscall_pc, sr_tail_transfer.pending,
           sr_tail_transfer.target, s.r[29]);
    assert(syscalls == 1u && syscall_code == 0xabcdeu && syscall_pc == 0x1008u);
    assert(syscall_sp == 0x09effff0u && s.r[29] == syscall_sp);
    assert(sr_tail_transfer.pending && sr_tail_transfer.target == 0x2000u);
    assert(sr_tail_transfer.state == &s && sr_tail_transfer.fn == NULL);
    assert(sr_tail_transfer.restore_sp == 0x09f00000u);
    assert(sr_tail_transfer.has_restore == SR_TAIL_OWES);
    sr_tail_transfer.pending = 0;
    f_00002000(&s);
    assert(s.r[2] == 7u && s.r[25] == 0x3000u && s.r[31] == 0x4444u);
    return 0;
}
""", starts=(0x1000, 0x2000), backend=backend, optimization=optimization)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_syscall_slot_refuses_a_null_tail_target_before_the_syscall(self):
        words = {0x1000: 0x03200008, 0x1004: 0xABCDE << 6 | 0x0C}
        for backend in ("c", "llvm"):
            with self.subTest(backend=backend):
                result = self._run(words, r"""
int main(void) {
    CpuState s = {0}; s.r[25] = 3u; s.r[31] = SR_HOST_RETURN_PC;
    f_00001000(&s);
    return 0;
}
""", backend=backend)
                self.assertEqual(result.returncode, 42, result.stdout + result.stderr)
                self.assertEqual(result.stdout.strip(), "NULL_TARGET pc=1000 syscalls=0")

    def test_syscall_tail_dispatch_runs_the_target_and_restores_the_callers_stack(self):
        from test_dispatch_call_boundary import (
            CC, SELFTEST, _PROBE_SP, _build_depth_probe, _probe_program, _run_depth_probe,
        )

        if not CC:
            self.skipTest("TOOLCHAIN_MISSING: gcc is required for the dispatch regression")
        words = _probe_program([
            0x27BDFFF0, 0xAFBF000C,             # 1010: allocate 16; save the caller's RA
            0x3C190000, 0x37391030,             # 1018: t9 = original target 0x1030
            0x03200008, 0xABCDE << 6 | 0x0C,   # 1020: jr t9; syscall in the delay slot
            1, 0,                              # skipped words
            0x03A02021, 0x03E02821,             # 1030: target reports its SP and live RA
            0x24420001, 0x8FBF000C,             # add one; restore the caller's RA
            0x03E00008, 0x27BD0010,             # return; release the frame in the slot
            0, 0,
            0x24020063, 0x8FBF000C,             # 1050: a wrongly late target returns 99
            0x03E00008, 0,
        ])
        # Census entries each balance their own SP. Its control saves RA in s0, so
        # independently discovered entries do not need continuation-frame ownership.
        census_words = list(words)
        census_words[4:6] = [0x03E08021, 0]       # 1010: move s0,ra; nop
        census_words[15] = census_words[21] = 0x0200F821  # restore RA from s0
        census_words[17] = 0                      # 1044: no frame to release
        wrapper = (
            '#define sr_raw_syscall unused_named_stop_syscall\n'
            f'#include "{SELFTEST.as_posix()}"\n'
            '#undef sr_raw_syscall\n'
        ) + r"""
static CpuState *slot_state;
static unsigned slot_calls;
static uint32_t slot_code, slot_pc, slot_sp;
static void report_syscall_slot(void) {
    printf("SYSCALL_PROBE calls=%u code=0x%x pc=0x%x sp=0x%x "
           "target_ra=0x%x t9=0x%x pending=%u\n",
           slot_calls, slot_code, slot_pc, slot_sp,
           slot_state->r[5], slot_state->r[25], sr_tail_transfer.pending);
}
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) {
    sr_tail_assert_empty("syscall-slot");
    if (slot_calls++ == 0) atexit(report_syscall_slot);
    slot_state = s; slot_code = code; slot_pc = pc; slot_sp = s->r[29];
    s->r[25] = 0x1050u; s->r[31] = 0x4444u;
    s->r[2] += 6u;
}
"""
        cases = (
            ("frame", words, (), _PROBE_SP - 16),
            ("frameless-census", tuple(census_words), ("--stack-census",), _PROBE_SP),
            ("interpreted-target", words, ("--omit-aot=0x00001030",), _PROBE_SP - 16),
        )
        for name, program, args, target_sp in cases:
            with self.subTest(name), scratch_dir.TemporaryDirectory(prefix="syscall_tail_") as tmp:
                work = Path(tmp)
                # Replace only the unsupported-syscall stop in the temporary harness. Its
                # production dispatcher drains the tail through the real caller boundary.
                (work / SELFTEST.name).write_text(wrapper, encoding="utf-8", newline="\n")
                exe, output = _build_depth_probe(program, work, codegen_args=args)
                self.assertIsNotNone(exe, output)
                assert exe is not None
                rc, output, fields = _run_depth_probe(exe, 0)
                self.assertEqual(rc, 0, output)
                self.assertEqual(fields.get("v0"), 7, output)
                self.assertEqual(fields.get("a0"), target_sp, output)
                self.assertEqual(fields.get("v1"), _PROBE_SP, output)
                self.assertEqual(fields.get("sp"), _PROBE_SP, output)
                self.assertEqual(fields.get("fatal"), 0, output)
                self.assertEqual(fields.get("unwinds"), 0, output)
                self.assertNotIn("STACK_CENSUS status=FAILED", output)
                if "--stack-census" in args:
                    self.assertIn("mismatches=0", output)
                self.assertEqual(fields.get("interp", 0) > 0,
                                 bool(args and args[0].startswith("--omit-aot=")), output)
                reports = [line for line in output.splitlines() if line.startswith("SYSCALL_PROBE ")]
                self.assertEqual(len(reports), 1, output)
                slot = {key: int(value, 0) for key, value in
                        (item.split("=", 1) for item in reports[0].split()[1:])}
                self.assertEqual(slot, {
                    "calls": 1, "code": 0xABCDE, "pc": 0x1024, "sp": target_sp,
                    "target_ra": 0x4444, "t9": 0x1050, "pending": 0,
                }, output)

    def test_return_slot_syscall_keeps_the_captured_return_and_no_tail(self):
        words = {0x1000: 0x03E00008, 0x1004: 0xABCDE << 6 | 0x0C}
        for backend in ("c", "llvm"):
            with self.subTest(backend=backend):
                result = self._run(words, r"""
int main(void) {
    CpuState s = {0}; s.r[31] = 0x2003u; s.r[29] = 0x09f00000u;
    SrAotReturnBoundary boundary = {0}; boundary.state = &s;
    sr_aot_return_boundary_top = &boundary;
    f_00001000(&s);
    assert(syscalls == 1u && syscall_code == 0xabcdeu && syscall_pc == 0x1004u);
    assert(boundary.observed_target == UINT64_C(0x100002000));
    assert(!sr_tail_transfer.pending && s.r[31] == 0x4444u);
    return 0;
}
""", backend=backend)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_always_taken_branches_execute_without_owning_skipped_data(self):
        for branch in (0x18000002, 0x58000002, 0x10840002, 0x50840002, 0x10000002):
            for backend in ("c", "llvm"):
                with self.subTest(branch=f"{branch:08x}", backend=backend):
                    words = {0x1000: branch, 0x1004: 0x24A50001, 0x1008: 1,
                             0x100C: 0x03E00008, 0x1010: 0x24020007}
                    result = self._run(words, r"""
int main(void) {
    CpuState s = {0}; s.r[4] = 0x80000000u; s.r[31] = SR_HOST_RETURN_PC;
    f_00001000(&s);
    assert(s.r[2] == 7u && s.r[5] == 1u);
    return 0;
}
""", backend=backend)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_conditional_branches_keep_both_paths_and_likely_annulment(self):
        for branch, likely in ((0x10850004, False), (0x50850004, True)):
            words = {0x1000: branch, 0x1004: 0x24C60001,
                     0x1008: 0x03E00008, 0x100C: 0x24020003,
                     0x1014: 0x03E00008, 0x1018: 0x24020007}
            for backend in ("c", "llvm"):
                with self.subTest(likely=likely, backend=backend):
                    result = self._run(words, f"""
int main(void) {{
    for (unsigned taken = 0; taken < 2; ++taken) {{
        CpuState s = {{0}};
        s.r[4] = 5u; s.r[5] = taken ? 5u : 6u; s.r[31] = SR_HOST_RETURN_PC;
        f_00001000(&s);
        assert(s.r[2] == (taken ? 7u : 3u));
        assert(s.r[6] == (taken || !{int(likely)}u ? 1u : 0u));
    }}
    return 0;
}}
""", backend=backend)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_syscall_tail_plan_retains_its_target_and_full_syscall_code(self):
        words = {0x1000: 0x03200008, 0x1004: 0xABCDE << 6 | 0x0C}
        plan = lowering_plan.plan_function(codegen, WordImage(words), 0x1000,
                                           [(0x1000, 0x1008)], {0x1000})
        transfer = next(step for step in plan.steps if isinstance(step, lowering_plan.Transfer))
        self.assertEqual((transfer.kind, transfer.target_reg, transfer.slot_syscall),
                         ("tail-computed", 25, 0xABCDE))


if __name__ == "__main__":
    unittest.main()
