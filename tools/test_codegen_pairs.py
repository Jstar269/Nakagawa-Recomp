# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Execution pairs for generated code (#3913): every branch form, and whole routines.

``BranchPairTests`` enumerates branch kind, operand shape, condition, delay-slot word and
offset. Each case is a small guest function that the production pipeline translates. The
translated body and the production interpreter run it from the same state, and both must
report the same instruction trace, registers and memory. The path itself is also checked
against a table in this file, so a mistake the two lanes share is still a failure.
The PSP recordings below check the observed condition delays.

``RoutinePairTests`` runs three routines of the C library kind (memcpy, strlen, strtol) the
same way, over all guest RAM, and against an independent MIPS implementation when the
``unicorn`` Python package is installed. In hosted CI only ``native_tools``' ``translation`` part
installs it. The test prints which evidence each lane is.
The same runs repeat on the memcpy, strlen and strtol of PSPDEV's own C library, in a program
built from source here (``PSPSDK_SOURCE``) where PSPDEV is installed.
"""

from __future__ import annotations

import dataclasses
import hashlib
import importlib
import itertools
import os
import shutil
import struct
import subprocess
import sys
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from types import ModuleType
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

sys.path.insert(0, str(ROOT / "tests" / "fixtures" / "showcase"))

import analyze
import codegen
import scratch_dir
import showcase
from test_dispatch_call_boundary import _write_minimal_elf

unicorn: ModuleType | None
try:
    unicorn = importlib.import_module("unicorn")
except ImportError:
    unicorn = None

GCC = shutil.which("gcc")
BASE = 0x08900000
SCRATCH = 0x08C00000
STACK = 0x09F00000
RAM_LO, RAM_SIZE = 0x08000000, 0x04000000
JR_RA, NOP = 0x03E00008, 0
SAVE_RA, RESTORE_RA = 0x03E0C021, 0x0300F821   # addu t8, ra, zero; addu ra, t8, zero
FELL, TOOK = 0x24420001, 0x24420002            # addiu v0, v0, 1 / 2

# One process runs one lane over a plan: a line per run, holding the entry address, FCC0,
# the VFPU condition bits and $a0-$a2. Output is one line of end state per run, with every
# RAM byte the run changed inside the compared range, which "all" widens to all guest RAM.
HARNESS = r"""
#include "recomp.h"
#include "guest_interp.h"
#include "harness_stubs.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define RAM_LO 0x08000000u
#define RAM_SIZE 0x04000000u
#define SCRATCH 0x08C00000u
void sr_register_all(void);
static int s_native;
/* The generated registration, with its bodies left out in the interpreter lane. */
void pair_register(uint32_t addr, RecompFn fn) { if (s_native) sr_register(addr, fn); }
void sr_yield(CpuState *s) { (void)s; }
uint32_t sr_syscall(CpuState *s, uint32_t nid) { (void)s; (void)nid; abort(); }
void sr_raw_syscall(CpuState *s, uint32_t code, uint32_t pc) { (void)s; (void)code; (void)pc; abort(); }
uint64_t SDL_GetTicksNS(void) { return 0u; }

int main(int argc, char **argv) {
    static CpuState s;
    uint32_t len = 0u, base = 0u;
    if (argc != 7 || !sr_harness_parse_hex32(argv[3], &base)) return 2;
    s_native = strcmp(argv[1], "aot") == 0;
    uint8_t *image = sr_harness_read_image(argv[2], &len);
    FILE *plan = fopen(argv[4], "r");
    if (!image || !plan) return 2;
    sr_mem_init();
    sr_load_segment(base, image, len);
    sr_register_all();
    const int all = strcmp(argv[6], "all") == 0;
    const uint32_t lo = all ? RAM_LO : SCRATCH, size = all ? RAM_SIZE : 0x40u;
    uint8_t *before = malloc(size), *ram = g_mem + (lo - RAM_LO);
    if (!before || sr_trace_open(argv[5], "pairs", base) != 0) return 2;
    unsigned entry, fcc, cc, a0, a1, a2;
    while (fscanf(plan, "%x %x %x %x %x %x", &entry, &fcc, &cc, &a0, &a1, &a2) == 6) {
        memset(&s, 0, sizeof s);
        for (uint32_t i = 1u; i < 32u; i++) s.r[i] = 0xA5A50000u | i;
        for (uint32_t i = 0u; i < 32u; i++) s.fi[i] = 0x3F800000u + i;
        s.r[2] = 0u; s.r[4] = a0; s.r[5] = a1; s.r[6] = a2;
        s.r[29] = 0x09F00000u; s.r[31] = SR_HOST_RETURN_PC;
        s.hi = 0x11223344u; s.lo = 0x55667788u;
        s.vfpuCtrl[0] = s.vfpuCtrl[1] = 0xe4u;
        s.fpcond = fcc; s.fcr31 = fcc << 23; s.vfpuCtrl[3] = cc;
        s.pc = entry;
        if (!all) memset(ram, 0x5A, size);
        memcpy(before, ram, size);
        const int rc = dispatch_call_try(&s, entry, SR_HOST_RETURN_PC);
        printf("rc=%d", rc < 0 ? rc : 0);
        for (int i = 1; i < 32; i++) printf(" r%d=%08x", i, (unsigned)s.r[i]);
        for (int i = 0; i < 32; i++) printf(" f%d=%08x", i, (unsigned)s.fi[i]);
        printf(" hi=%08x lo=%08x fcr31=%08x fcc=%u cc=%02x", (unsigned)s.hi, (unsigned)s.lo,
               (unsigned)s.fcr31, (unsigned)s.fpcond, (unsigned)s.vfpuCtrl[3]);
        if (memcmp(before, ram, size) != 0)
            for (uint32_t i = 0u; i < size; i++)
                if (before[i] != ram[i]) printf(" m%08x=%02x", (unsigned)(lo + i), ram[i]);
        printf("\n");
    }
    sr_trace_close();
    return 0;
}
"""

RUNTIME_UNITS = ("recomp.c", "guest_interp.c", "cpu_lle.c", "domain_mode.c", "stale_code.c",
                 "vfpu_tables.c", "vfpu_interp.c", "title_config.c", "nested_frames.c",
                 "flight_recorder.c", "sr_coro.c", "perf.c", "harness_stubs.c")


def pspsdk_build(work: Path, source: str, text: str, script: str) -> None:
    """Write ``text`` to ``source`` in ``work`` and run ``script`` there with PSPDEV's tools on PATH.

    A host without PSPDEV skips the test by name. A build that fails there fails the test."""
    try:
        showcase._check_pspdev()
    except (showcase.ShowcaseError, OSError) as missing:
        raise unittest.SkipTest(f"NOT_RUN: this PSPSDK-built fixture needs PSPDEV: {missing}") from missing
    (work / source).write_text(text, encoding="ascii", newline="\n")
    _run(showcase._toolchain_shell(f"set -e; export PSPDEV=/usr/local/pspdev; export PATH=\"$PSPDEV/bin:$PATH\"; "
                                   f"cd '{showcase._host_path(work)}'; {script}"))


def _ran(argv: list[str]) -> subprocess.CompletedProcess[str]:
    done = subprocess.run(argv, capture_output=True, text=True, cwd=ROOT)
    if done.returncode != 0:
        raise AssertionError(f"{argv[:3]} exited {done.returncode}\n{done.stdout[-2000:]}{done.stderr[-4000:]}")
    return done


def _run(argv: list[str]) -> str:
    return _ran(argv).stdout


class Runtime:
    """The runtime objects every fixture of this module links, built once."""

    def __init__(self, work: Path):
        assert GCC is not None
        self.work = work
        _run([sys.executable, str(ROOT / "tools" / "title_runtime_config.py"),
              "--output", str(work / "sr_title_config.h")])
        (work / "pair_harness.c").write_text(HARNESS, encoding="ascii")
        self.flags = [GCC, "-std=gnu11", "-w", "-D_CRT_SECURE_NO_WARNINGS", "-DSR_INSTRUCTION_TRACE",
                      "-I", str(ROOT / "src" / "rt"), "-I", str(work)]
        sources = [ROOT / "src" / "rt" / name for name in RUNTIME_UNITS]
        sources += [ROOT / "src" / "core" / "nk_shared_helpers.c", work / "pair_harness.c"]
        self.objects = self.compile(sources, work, ["-O1", "-DSR_GATE_BUILD"])

    def compile(self, sources: list[Path], out: Path, extra: list[str]) -> list[str]:
        objects = [str(out / (source.stem + ".o")) for source in sources]
        with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
            list(pool.map(_run, [[*self.flags, *extra, "-c", str(source), "-o", obj]
                                 for source, obj in zip(sources, objects, strict=True)]))
        return objects


class Fixture:
    """A guest image, its translation and the executable that runs both lanes."""

    def __init__(self, runtime: Runtime, name: str, bodies: list[list[int]], *,
                 mutant: str | None = None, data: bytes = b"", linked: Path | None = None,
                 inner: dict[int, tuple[int, ...]] | None = None):
        assert GCC is not None
        # The first function calls every other one, so the analyzer owns each as an entry. ``inner``
        # gives a body (by index) further entries, at words of its own, kept in self.inner.
        inner = inner or {}
        head = 2 * (len(bodies) + sum(map(len, inner.values()))) + 2
        words: list[int] = [NOP] * head
        self.entries: list[int] = []
        self.inner: dict[int, list[int]] = {}
        for index, body in enumerate(bodies):
            self.entries.append(BASE + 4 * len(words))
            if index in inner:
                self.inner[index] = [self.entries[-1] + 4 * word for word in inner[index]]
            words += body
        for index, entry in enumerate((*self.entries, *itertools.chain(*self.inner.values()))):
            words[2 * index] = 0x0C000000 | (entry >> 2) & 0x03FFFFFF
        words[head - 2] = JR_RA
        self.dir = runtime.work / name
        self.dir.mkdir()
        self.image = self.dir / "image.bin"
        image = struct.pack(f"<{len(words)}I", *words)
        if linked is not None:
            # A linked program in place of the words: its segments, laid out from BASE.
            program = analyze.Elf(str(linked))
            image = b""
            for segment in program.segments:
                if segment["type"] == 1 and segment["vaddr"] >= BASE:
                    file_bytes = program.data[segment["off"]:segment["off"] + segment["filesz"]]
                    image = image.ljust(segment["vaddr"] - BASE, b"\0") + file_bytes
        # Data goes at SCRATCH, which the loaded image then reaches up to.
        self.image.write_bytes(image.ljust(SCRATCH - BASE, b"\0") + data if data else image)
        elf = self.dir / "guest.elf"
        if linked is not None:
            shutil.copyfile(linked, elf)
        else:
            _write_minimal_elf(elf, tuple(words), base=BASE)
        tool = ROOT / "tools" / "codegen.py"
        if mutant is not None:
            tool = self.dir / "mutant_codegen.py"
            tool.write_text(f"import sys\nsys.path.insert(0, {str(ROOT / 'tools')!r})\nimport codegen\n"
                            f"{mutant}\nsys.exit(codegen.main(sys.argv))\n", encoding="ascii")
        _run([sys.executable, str(tool), str(elf), str(self.dir / "pair.c"), "--funcs-per-chunk=400"])
        chunks = sorted(self.dir.glob("pair*.c"))
        objects = runtime.compile(chunks, self.dir, ["-O0", "-Dsr_register=pair_register", "-I", str(self.dir)])
        self.exe = self.dir / "pair.exe"
        _run([GCC, "-o", str(self.exe), *objects, *runtime.objects, "-lm"])

    def lane(self, lane: str, runs: list[tuple[int, ...]], ram: str = "scratch") -> list[tuple[str, list[str]]]:
        """(end state, instruction records) of each run. A run's first record is its entry."""
        plan, trace = self.dir / f"{lane}.plan", self.dir / f"{lane}.trace"
        plan.write_text("".join(" ".join(f"{v:x}" for v in run) + "\n" for run in runs), encoding="ascii")
        done = _ran([str(self.exe), lane, str(self.image), f"{BASE:x}", str(plan), str(trace), ram])
        states, self.errors = done.stdout.splitlines(), done.stderr
        if len(states) != len(runs):
            raise AssertionError(f"{lane}: {len(states)} of {len(runs)} runs reported")
        records: list[list[str]] = []
        starts = {f"pc=0x{run[0]:08x}" for run in runs}
        for line in trace.read_text(encoding="ascii").splitlines():
            if line.startswith("#"):
                continue
            record = line.split(" ", 1)[1]
            if record.split(" ", 1)[0] in starts:
                records.append([])
            records[-1].append(record)
        # A run refused at its first instruction has no records.
        pending = iter(records)
        head = next(pending, None)
        out = []
        for run, state in zip(runs, states, strict=True):
            mine: list[str] = []
            if head is not None and head[0].startswith(f"pc=0x{run[0]:08x} "):
                mine, head = head, next(pending, None)
            out.append((state, mine))
        if head is not None:
            raise AssertionError(f"{lane}: trace records no run owns, from {head[0]}")
        return out


# ---------------------------------------------------------------------------------------
# Branches
# ---------------------------------------------------------------------------------------

def _signed(value: int) -> int:
    return value - (1 << 32) if value & 0x80000000 else value


@dataclasses.dataclass(frozen=True)
class Kind:
    name: str
    word: int                  # the branch with a zero offset
    test: Any                  # (a0, a1, fcc, cc) -> taken, as the instruction set defines it
    likely: bool = False
    link: bool = False
    unit: str = "gpr"          # what the condition reads: gpr, fcc or vfpu


def _kinds() -> list[Kind]:
    """Every conditional branch encoding, with $a0/$a1 operands, repeated ones and $zero."""
    kinds = []
    for name, op, wants_equal, likely in (("beq", 4, True, False), ("bne", 5, False, False),
                                          ("beql", 20, True, True), ("bnel", 21, False, True)):
        for rs, rt in ((4, 5), (5, 4), (4, 4), (4, 0), (0, 4), (0, 0)):
            def two(a0, a1, _fcc, _cc, rs=rs, rt=rt, wants_equal=wants_equal):
                value = {4: a0, 5: a1, 0: 0}
                return (value[rs] == value[rt]) == wants_equal
            kinds.append(Kind(f"{name} r{rs},r{rt}", op << 26 | rs << 21 | rt << 16, two, likely))
    signs = {"lez": lambda v: v <= 0, "gtz": lambda v: v > 0, "ltz": lambda v: v < 0, "gez": lambda v: v >= 0}
    for name, op, rt, sign, likely, link in (
            ("blez", 6, 0, "lez", False, False), ("bgtz", 7, 0, "gtz", False, False),
            ("blezl", 22, 0, "lez", True, False), ("bgtzl", 23, 0, "gtz", True, False),
            ("bltz", 1, 0, "ltz", False, False), ("bgez", 1, 1, "gez", False, False),
            ("bltzl", 1, 2, "ltz", True, False), ("bgezl", 1, 3, "gez", True, False),
            ("bltzal", 1, 16, "ltz", False, True), ("bgezal", 1, 17, "gez", False, True),
            ("bltzall", 1, 18, "ltz", True, True), ("bgezall", 1, 19, "gez", True, True)):
        for rs in (4, 0):
            def one(a0, _a1, _fcc, _cc, rs=rs, check=signs[sign]):
                return check(_signed(a0) if rs else 0)
            kinds.append(Kind(f"{name} r{rs}", op << 26 | rs << 21 | rt << 16, one, likely, link))
    for tf in (0, 1):
        for likely in (False, True):
            suffix = "ft"[tf] + "l" * likely
            kinds.append(Kind(f"bc1{suffix}", 0x45000000 | likely << 17 | tf << 16,
                              lambda _a0, _a1, fcc, _cc, tf=tf: fcc == tf, likely, unit="fcc"))
            for bit in range(6):   # the six VFPU condition bits: x, y, z, w, any, all
                kinds.append(Kind(f"bv{suffix} {bit}", 0x49000000 | bit << 18 | likely << 17 | tf << 16,
                                  lambda _a0, _a1, _fcc, cc, tf=tf, bit=bit: cc >> bit & 1 == tf,
                                  likely, unit="vfpu"))
    return kinds


#: Delay-slot words. Those that write what the branch reads tell a condition latched at the
#: branch from one read after the slot.
SLOTS = {
    "nop": NOP,
    "count": 0x24630003,       # addiu v1, v1, 3
    "flip-a0": 0x00802027,     # nor a0, a0, zero
    "a1=a0": 0x00802821,       # addu a1, a0, zero
    "read-ra": 0x03E04021,     # addu t0, ra, zero
    "load": 0x8CC30000,        # lw v1, 0(a2)
    "store": 0xACC30004,       # sw v1, 4(a2)
    "mult": 0x00850018,        # mult a0, a1
}
UNIT_SLOTS = {
    "gpr": {},
    "fcc": {"set-fcc": 0x46000032, "clear-fcc": 0x46000030},   # c.eq.s / c.f.s f0, f0
    "vfpu": {"write-cc": 0x48E40083},                          # mtvc a0, VFPU_CC
}
OFFSETS = ("forward", "next", "slot", "backward", "outside")

_CONDITION_WORDS = (0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF)
CONDITIONS: dict[str, list[tuple[int, int, int, int]]] = {   # (a0, a1, fcc, cc)
    "gpr": [(a0, a1, 0, 0) for a0 in _CONDITION_WORDS for a1 in (a0, a0 ^ 1)],
    "fcc": [(7, 9, fcc, 0) for fcc in (0, 1)],
    "vfpu": [(cc ^ 0x3F, 9, 0, cc) for bit in range(6) for cc in (1 << bit, 0x3F ^ 1 << bit)],
}


@dataclasses.dataclass(frozen=True)
class Case:
    kind: Kind
    slot: str
    offset: str
    words: list[int]
    taken: list[int]           # word indexes a taken run executes; -1 and below: the outside body
    fell: list[int]


def _case(kind: Kind, slot: str, offset: str, outside: int, at: int) -> Case:
    """Lay one case out at word index ``at`` of the image; ``outside`` is another entry's index."""
    link = kind.link
    slot_word = SLOTS.get(slot, UNIT_SLOTS[kind.unit].get(slot, NOP))
    leave = [RESTORE_RA, JR_RA, NOP] if link else [JR_RA, NOP]
    # A linked target returns to the branch's own link; any other target leaves the function.
    target = [TOOK, JR_RA, NOP]
    words = [SAVE_RA] if link else []
    if offset == "backward":
        words += [0x10000000 | len(target) + 1, NOP, *target]   # b over the target
    lead = [i for i, word in enumerate(words) if offset != "backward" or i < len(words) - len(target)]
    branch = len(words)
    fall = branch + 2
    end = list(range(fall, fall + 1 + len(leave)))
    words += [kind.word, slot_word, FELL, *leave]
    if offset == "forward":
        goal = len(words)
        words += target
    else:
        goal = {"next": fall, "slot": branch + 1, "backward": branch - len(target),
                "outside": outside - at}[offset]
    words[branch] |= goal - branch - 1 & 0xFFFF
    after = [branch] if kind.likely else [branch, branch + 1]
    if offset == "next":
        there = end
    elif offset == "slot":
        there = [branch + 1, *end]
    else:
        there = [*range(goal, goal + 3), *(end if link else [])]
    return Case(kind, slot, offset, words, [*lead, branch, branch + 1, *there], [*lead, *after, *end])


def _branch_cases(kinds: list[Kind]) -> tuple[list[Case], list[list[int]]]:
    """Every case, and the function bodies of the image (the shared outside target first)."""
    plan = [(kind, slot, offset) for kind in kinds for slot in (*SLOTS, *UNIT_SLOTS[kind.unit])
            for offset in OFFSETS
            # A linked branch to its own slot calls the rest of its own body, whose return
            # leaves the caller's frame; the return-boundary tests own that shape.
            if not (kind.link and offset == "slot")]
    outside = 2 * (len(plan) + 1) + 2
    bodies = [[TOOK, JR_RA, NOP]]
    at = outside + len(bodies[0])
    cases = []
    for kind, slot, offset in plan:
        case = _case(kind, slot, offset, outside, at)
        cases.append(case)
        bodies.append(case.words)
        at += len(case.words)
    return cases, bodies


@unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: gcc is required to execute generated C")
class BranchPairTests(unittest.TestCase):
    runtime: Runtime

    @classmethod
    def setUpClass(cls):
        tmp = scratch_dir.TemporaryDirectory(prefix="codegen_pairs_")
        cls.addClassCleanup(tmp.cleanup)
        cls.runtime = Runtime(Path(tmp.name))

    def _divergences(self, name: str, kinds: list[Kind], mutant: str | None = None) -> tuple[list[tuple[Kind, str]], int]:
        """Each run whose lanes or path disagree, as (kind, what), and the number of runs."""
        cases, bodies = _branch_cases(kinds)
        fixture = Fixture(self.runtime, name, bodies, mutant=mutant)
        runs: list[tuple[int, ...]] = []
        owners = []
        for case, entry in zip(cases, fixture.entries[1:], strict=True):
            for a0, a1, fcc, cc in CONDITIONS[case.kind.unit]:
                runs.append((entry, fcc, cc, a0, a1, SCRATCH))
                owners.append(case)
        with ThreadPoolExecutor(max_workers=2) as pool:
            native, interp = pool.map(lambda lane: fixture.lane(lane, runs), ("aot", "interp"))
        found = []
        for run, case, (state, trace), (other, other_trace) in zip(runs, owners, native, interp, strict=True):
            entry, fcc, cc, a0, a1, _ = run
            label = f"{case.kind.name} slot={case.slot} offset={case.offset} a0={a0:x} a1={a1:x} fcc={fcc} cc={cc:x}"
            taken = case.kind.test(a0, a1, fcc, cc)
            path = [f"pc=0x{entry + 4 * i:08x}" for i in (case.taken if taken else case.fell)]
            got = [record.split(" ", 1)[0] for record in trace]
            if got != path:
                found.append((case.kind, f"{label}: path {got}, expected {path}"))
            elif trace != other_trace or state != other:
                pairs = zip([*trace, *state.split()], [*other_trace, *other.split()], strict=False)
                first = next((pair for pair in pairs if pair[0] != pair[1]), ("length", "length"))
                found.append((case.kind, f"{label}: generated {first[0]}, interpreter {first[1]}"))
        return found, len(runs)

    def test_every_branch_form_matches_the_interpreter_and_the_table(self):
        found, count = self._divergences("branches", _kinds())
        print(f"branch pairs: {count} runs; evidence: project interpreter and instruction table, "
              "not PSP-measured", file=sys.stderr)
        self.assertEqual([what for _, what in found[:10]], [], f"{len(found)} of {count} runs differ")

    def test_a_fault_in_one_branch_form_is_caught_in_that_form(self):
        chosen = [kind for kind in _kinds() if kind.name.split()[0] in ("bgtz", "bgtzl", "bgezal", "bc1tl", "bvtl")]
        faults = {
            "bgtzl r4": "real = codegen.cond_expr\n"
                        "codegen.cond_expr = lambda w: real(w).replace('> 0', '>= 0') if w >> 16 == 0x5C80 else real(w)",
            "bc1tl": "real = codegen.is_likely\n"
                     "codegen.is_likely = lambda w: w >> 16 != 0x4503 and real(w)",
            "bgezal r4": "real = codegen.is_link\n"
                         "codegen.is_link = lambda w: w >> 16 != 0x0491 and real(w)",
            "bvtl 3": "real = codegen.cond_expr\n"
                      "codegen.cond_expr = lambda w: real(w).replace('>> 3', '>> 2') if w >> 16 == 0x490F else real(w)",
        }
        self.assertEqual(self._divergences("control", chosen)[0], [])
        for index, (name, mutant) in enumerate(faults.items()):
            with self.subTest(fault=name):
                found, _ = self._divergences(f"fault{index}", chosen, mutant)
                self.assertEqual({kind.name for kind, _ in found}, {name})

    def test_psp_condition_reads(self):
        # pspautotests a9b26db tests/cpu/{fpu/fpu_branch_hazard,vfpu/vbranch_hazard}.expected
        cases = []

        def branch(setup, word, taken):
            # Count the slot in v0 and the fall-through in v1.
            cases.append((old, [*setup, word | 2, FELL, 0x24030001],
                          int(taken or not word & 0x20000), 0xA5A50003 if taken else 1))

        for old in (0, 1):
            compare = 0x46000032 | old << 16  # f0 == f0 / f0 == f1
            for kind in range(4):
                branch([compare], 0x45000000 | kind << 16, (kind & 1) == old)
            for tf in (0, 1):
                branch([0x44C4F800], 0x45000000 | tf << 16, tf != old)
            cases.append((old, [compare, 0x4442F800, NOP, 0x4443F800], (1 - old) << 23, (1 - old) << 23))
            # Set f1 to 1. Replace f0 with the opposite value just before the compare.
            move = [0x3C083F80, 0x44880800, 0x3C084000 if not old else 0x3C083F80, 0x44880000, 0x44860000]
            cases.append((old, [*move, 0x46010032, 0x4442F800], (1 - old) << 23, 0xA5A50003))
            mtvc, vcmp = 0x48E50083, 0x6C000001  # mtvc a1, CC / vcmp.s EQ, S000, S000
            for gap in (0, 1, 2, 6):
                branch([mtvc] + [NOP] * gap, 0x49010000, old if gap < 3 else 1 - old)
            for gap in (0, 1):
                branch([vcmp ^ old] + [NOP] * gap, 0x49010000, 1 - old)
            # A jump directly to mtvc must not inherit the skipped vcmp.
            branch([0x1CC00002, NOP, vcmp, mtvc], 0x49010000, old)
            branch([mtvc, vcmp ^ 1], 0x49010000, False)
            branch([vcmp, 0x48E00083], 0x49010000, False)
            # PSP-VFPU-CCCMOV-001 also checks vsync and vflush before mfvc.
            for gap in ([], [NOP], [NOP] * 3, [0xFFFF0320], [0xFFFF040D]):
                cases.append((old, [vcmp, *gap, 0x48620083], 0x31 if gap else old, 0xA5A50003))
        fixture = Fixture(self.runtime, "conditions", [[*words, JR_RA, NOP] for _, words, _, _ in cases])
        runs = [(entry, old, old, (1 - old) << 23, 1 - old, 0x40000000 if old else 0x3F800000)
                for entry, (old, *_) in zip(fixture.entries, cases, strict=True)]
        for lane in ("aot", "interp"):
            for (line, _), (_, words, v0, v1) in zip(fixture.lane(lane, runs), cases, strict=True):
                with self.subTest(lane=lane, words=list(map(hex, words))):
                    state = _state(line)
                    self.assertEqual((state["rc"], state["r2"], state["r3"]), (0, v0, v1))

    def test_psp_overlap_conditions(self):
        # PSP-VFPU-OVERLAP-001. Each pair is taken with CC0 initially clear, then set.
        # mtv to S000 is outside the guest interpreter floor. Its AOT control
        # must leave CC alone. The two (0, 0) pairs do not identify a CC value.
        mtvc, mtv = 0x48E50083, 0x48E50000
        bvt, bvf = 0x49010002, 0x49000002
        cases = [(mtvc, bvt, 6, (1, 0)), (mtvc, bvf, 3, (1, 0))]
        for gap in (3, 4, 5):
            cases.extend([(mtvc, bvt, gap, (0, 1)), (mtv, bvt, gap, (0, 1)), (mtv, bvf, gap, (1, 0))])
        bodies = [[writer] + [NOP] * gap + [branch, 0x34020001, 0x34020000, JR_RA, NOP]
                  for writer, branch, gap, _ in cases]
        fixture = Fixture(self.runtime, "overlap", bodies)
        for entry, (writer, branch, gap, pair) in zip(fixture.entries, cases, strict=True):
            runs = [(entry, 0, old, 0, 1 - old, 0) for old in (0, 1)]
            for lane in ("aot", "interp"):
                with self.subTest(writer=hex(writer), branch=hex(branch), gap=gap, lane=lane):
                    states = [_state(line) for line, _ in fixture.lane(lane, runs)]
                    if writer == mtv and lane == "interp":
                        self.assertEqual([s["rc"] for s in states], [-4, -4])
                        continue
                    self.assertEqual([s["rc"] for s in states], [0, 0])
                    self.assertEqual(tuple(s["r2"] for s in states), pair)
                    self.assertEqual([s["cc"] for s in states], [1, 0] if writer == mtvc else [0, 1])

    def test_mtvc_unknown_reads_stop(self):
        # bvf 4 and 5 each fell through twice. Change one property at a time
        # from a known read: polarity, likely, CC selector, intervening word.
        readers = [(0x49000002, [NOP] * n) for n in (4, 5)]
        readers += [(word, [NOP] * 3) for word in (0x49030002, 0x49020002, 0x49050002, 0x49040002)]
        readers += [(0x49010002, [NOP, 0x24030001, NOP])]
        bodies = [[0x48E50083, *gap, word, FELL, TOOK, JR_RA, NOP] for word, gap in readers]
        fixture = Fixture(self.runtime, "unknown", bodies)
        for entry, reader in zip(fixture.entries, readers, strict=True):
            for old in (0, 1):
                with self.subTest(reader=reader, old=old):
                    run = [(entry, 0, old, 0, 1 - old, 0)]
                    with self.assertRaisesRegex(AssertionError, "Unknown branch timing after mtvc"):
                        fixture.lane("aot", run)
                    self.assertEqual(_state(fixture.lane("interp", run)[0][0])["rc"], -4)
                    self.assertIn(f"pc 0x{entry + 4 * len(reader[1]) + 4:08x}: Unknown branch timing after mtvc",
                                  fixture.errors)

    def test_mtvc_condition_crosses_an_entry(self):
        # A call names a word between the write and the branch, the branch itself included, so
        # the straight line is two functions. The line still reads what PSP-VFPU-OVERLAP-001
        # and pspautotests vbranch_hazard recorded, and a call to the second entry skips the
        # write and reads the live bit.
        bvf, bvt, bvfl, bvtl = 0x49000002, 0x49010002, 0x49020002, 0x49030002
        cases = [(gap, split, branch) for gap in range(7) for split in range(gap + 1)
                 for branch in (bvf, bvt, bvfl, bvtl)]
        # v0 is 1 after a taken branch and 0 after one that fell through.
        bodies = [[0x48E50083] + [NOP] * gap + [branch, 0x34020001, 0x34020000, JR_RA, NOP]
                  for gap, _, branch in cases]
        fixture = Fixture(self.runtime, "crossed", bodies,
                          inner={index: (1 + split,) for index, (_, split, _) in enumerate(cases)})
        fell, called, stops = [], [], []
        for index, (gap, split, branch) in enumerate(cases):
            entry, (inner,) = fixture.entries[index], fixture.inner[index]
            on = branch in (bvt, bvtl)
            known = gap < 3 or gap == 6 or branch == bvt or (branch == bvf and gap == 3)
            for old in (0, 1):
                case, seen = (gap, split, hex(branch), old), old if gap < 6 else 1 - old
                called.append(((inner, 0, old, 0, 1 - old, 0), (*case, int(old == on))))
                if known:
                    fell.append(((entry, 0, old, 0, 1 - old, 0), (*case, int(seen == on))))
            if not known:
                stops.append(((entry, 0, split & 1, 0, 1 - (split & 1), 0), entry + 4 * gap + 4))
        self.assertEqual((len(cases), len(stops)), (112, 41))
        for lane in ("aot", "interp"):
            for way, rows in (("fell through", fell), ("called", called)):
                with self.subTest(lane=lane, way=way):
                    states = [_state(line) for line, _ in fixture.lane(lane, [run for run, _ in rows])]
                    self.assertEqual({state["rc"] for state in states}, {0})
                    self.assertEqual([(*case[:-1], state["r2"]) for (_, case), state in zip(rows, states, strict=True)],
                                     [case for _, case in rows])
        for run, pc in stops:
            with self.subTest(run=run):
                with self.assertRaisesRegex(AssertionError, "Unknown branch timing after mtvc"):
                    fixture.lane("aot", [run])
                self.assertEqual(_state(fixture.lane("interp", [run])[0][0])["rc"], -4)
                self.assertIn(f"pc 0x{pc:08x}: Unknown branch timing after mtvc", fixture.errors)

    def test_mtvc_right_after_a_compare_crosses_entries(self):
        # vcmp, mtvc and the branch in one line, with one to three entries after the compare. The branch
        # sees an mtvc right after a vcmp at once (pspautotests vbranch_hazard), at every gap. With a nop
        # before the mtvc, or from an entry that skips the vcmp, the mtvc stands alone: old bit, or a stop.
        cases: list[tuple[int, int, int, tuple[int, ...]]] = [
            (lead, gap, branch, entries)
            for lead in (0, 1) for gap in (0, 1, 3, 4, 5, 6) for branch in (0x49000002, 0x49010002)
            for count in (1, 2, 3) for entries in itertools.combinations(range(1, lead + gap + 3), count)
            if lead + 1 in entries]
        for known in ((0, 1, 0x49010002, (1, 2)), (0, 3, 0x49010002, (1, 2)), (0, 4, 0x49000002, (1, 2)),
                      (1, 3, 0x49010002, (1, 2, 4))):
            self.assertIn(known, cases)
        # The compare is vcmp.s FL (never) or TR (always); the mtvc then writes the other bit.
        bodies = [[0x6C000000 | 4 * (index & 1), *[NOP] * lead, 0x48E50083, *[NOP] * gap,
                   branch, 0x34020001, 0x34020000, JR_RA, NOP] for index, (lead, gap, branch, _) in enumerate(cases)]
        fixture = Fixture(self.runtime, "compared", bodies,
                          inner={index: entries for index, (*_, entries) in enumerate(cases)})
        groups: dict[int, list[tuple[tuple[int, ...], tuple[Any, ...]]]] = {}
        stops: dict[int, list[tuple[tuple[int, ...], int]]] = {}
        for index, (lead, gap, branch, entries) in enumerate(cases):
            old, bvt = index & 1, branch == 0x49010002
            for start in (0, *entries):
                pc = fixture.entries[index] + 4 * start
                run = (pc, 0, old, 0, 1 - old, 0)
                if start > lead + 1:                    # skips the mtvc: the live bit
                    seen = old
                elif start == 0 and lead == 0:          # the vcmp just before it
                    seen = 1 - old
                elif not bvt and gap in (4, 5):
                    stops.setdefault(start, []).append((run, fixture.entries[index] + 4 * (lead + 1 + gap + 1)))
                    continue
                else:
                    seen = old if gap < 6 else 1 - old
                groups.setdefault(start, []).append((run, (lead, gap, hex(branch), entries, int(seen == bvt))))
        # Another entry of a run can't be a run's start in the same lane call.
        for lane in ("aot", "interp"):
            for start, rows in groups.items():
                with self.subTest(lane=lane, start=start):
                    states = [_state(line) for line, _ in fixture.lane(lane, [run for run, _ in rows])]
                    self.assertEqual({state["rc"] for state in states}, {0})
                    self.assertEqual([(*case[:-1], state["r2"]) for (_, case), state in zip(rows, states, strict=True)],
                                     [case for _, case in rows])
        self.assertEqual({start: len(rows) for start, rows in stops.items()}, {0: 51, 1: 51, 2: 51})
        for start, refused in stops.items():
            states = [_state(line) for line, _ in fixture.lane("interp", [run for run, _ in refused])]
            self.assertEqual({state["rc"] for state in states}, {-4})
            for run, pc in refused[::4]:
                with self.subTest(start=start, run=run):
                    with self.assertRaisesRegex(AssertionError, "Unknown branch timing after mtvc"):
                        fixture.lane("aot", [run])
                    self.assertIn(f"pc 0x{pc:08x}: Unknown branch timing after mtvc", fixture.errors)

    def test_an_entry_in_the_line_after_mtvc_by_call_and_by_branch(self):
        # Real calls of each entry, and a second way into the line, by a branch. The generator walks that
        # way first, before it has seen the mtvc.
        bvf, bvt, slow = 0x49000002, 0x49010002, 0x14C00005    # slow: bne a2, zero, to the mtvc
        end = [0x34020001, 0x34020000, JR_RA, NOP]
        layouts: list[tuple[list[int], tuple[int, ...], list[int]]] = [     # words, entries, v0 from each way in
            ([0x6C000004, 0x48E50083, NOP, bvt, *end], (1, 2), [0, 1, 1]),
            ([0x6C000004, 0x48E50083, NOP, NOP, NOP, bvt, *end], (1, 2), [0, 1, 1]),
            ([0x6C000004, NOP, 0x48E50083, NOP, NOP, NOP, bvf, *end], (1, 2, 4), [0, 0, 0, 0]),
            ([slow, NOP, 0x10000005, NOP, NOP, NOP, 0x48E50083, NOP, NOP, NOP, bvt, *end], (9,), [1, 1]),
        ]
        places = [0]
        for words, _, _ in layouts:
            places.append(places[-1] + len(words))
        callers = sum(1 + len(entries) for _, entries, _ in layouts)
        first = BASE + 4 * (4 * callers + 2)    # after the fixture's own call of every entry
        bodies = [words for words, _, _ in layouts]
        want = []
        for place, (_, entries, answers) in zip(places, layouts, strict=False):
            for start, answer in zip((0, *entries), answers, strict=True):
                target = first + 4 * (place + start)
                bodies.append([0x27BDFFF0, 0xAFBF0000, 0x0C000000 | target >> 2 & 0x03FFFFFF, NOP,
                               0x8FBF0000, 0x27BD0010, JR_RA, NOP])
                want.append(answer)
        fixture = Fixture(self.runtime, "calls", bodies, inner={i: entries for i, (_, entries, _) in enumerate(layouts)})
        self.assertEqual(fixture.entries[0], first)
        for lane in ("aot", "interp"):
            for slowly in (0, 1):   # a2: into the line by the branch over the mtvc, or through it
                with self.subTest(lane=lane, slowly=slowly):
                    runs = [(entry, 0, 1, 0, 0, slowly) for entry in fixture.entries[len(layouts):]]
                    self.assertEqual([_state(line)["r2"] for line, _ in fixture.lane(lane, runs)], want)

    def test_psp_denormal(self):
        # pspautotests a9b26db tests/cpu/fpu/denormal.expected, both FS settings and every RM.
        setup = [0x44C6F800, 0x44840000, 0x44850800]
        binary = [0x46010080 + 65 * i for i in range(4)]
        unary = [0x46000080 + 64 * i + fn for i, fn in enumerate((4, 5, 7, 6, 36, 14, 15))]
        cmp = [w for i in range(16) for w in (0x46010030 + i, 0x4448F800 + (i << 16))]
        fixture = Fixture(self.runtime, "denormal", [[*setup, *body, JR_RA, NOP] for body in (binary, unary, cmp)])
        tiny, neg, high, low = 0x400000, 0x80000001, 0x7FFFFF, 0x800000
        one, half = 0x3F800000, 0x3F000000
        pairs = [(1, 0), (neg, 0), (1, neg - 1), (high, 1), (tiny, tiny), (tiny, 0x80400000),
                 (low, 1), (low + 1, low), (tiny, one), (0x80400000, one), (tiny, 0x4B800000),
                 *((x, half) for x in (low, 0x80800000, 0xFFFFFF, 0x80FFFFFF, 0xFFFFFE, low + 1, low + 3)),
                 (one, 0x7F000000), (one + 1, 0x7E800000), (one - 1, 0x7E800000), (one, tiny), (0, tiny)]
        inputs = (pairs, [(x, 0) for x in (1, neg, tiny, high, 0x807FFFFF, low, 0x80800000)],
                  [(1, 0), (1, neg - 1), (neg, 0), (1, neg), (1, high), (high, low)])
        for lane in ("aot", "interp"):
            digest = hashlib.sha256()
            for i, rows in enumerate(inputs):
                runs = [(fixture.entries[i], 0, 0, a, b, fs | rm) for fs in (0, 0x1000000)
                        for rm in range(4 if i == 0 else 1) for a, b in rows]
                for line, _ in fixture.lane(lane, runs):
                    state = _state(line)
                    self.assertEqual(state["rc"], 0, lane)
                    if i == 2:
                        mask = sum((state[f"r{8+j}"] >> 23 & 1) << j for j in range(16))
                        digest.update(struct.pack(">H", mask))
                    else:
                        for j in range(4 if i == 0 else 7):
                            digest.update(struct.pack(">I", state[f"f{2+j}"]))
            # Big-endian result words in file order within arithmetic, unary, then 16-bit compare masks.
            self.assertEqual(digest.hexdigest(), "e1db0d5316793758be956386ad7e81ed3b06b5cc82b7148dd041f19e80a4619c", lane)

    def test_psp_link_ra(self):
        # pspautotests a9b26db tests/cpu/cpu_alu/{branch_link_ra,cpu_branch2}.expected
        bodies = [[SAVE_RA, 0x0080F821, 0x07E00005 | rt << 16, FELL, 0x03E01821,
                   RESTORE_RA, JR_RA, NOP, TOOK, JR_RA, NOP] for rt in range(16, 20)]
        fixture = Fixture(self.runtime, "link", bodies)
        runs = [(entry, 0, 0, sign, 0, 0) for entry in fixture.entries for sign in (0xFFFFFFFF, 1)]
        for lane in ("aot", "interp"):
            for i, (line, _) in enumerate(fixture.lane(lane, runs)):
                state = _state(line)
                taken = i % 4 in (0, 3)
                self.assertEqual((state["rc"], state["r2"], state["r3"]),
                                 (0, 3 if taken else int(i < 4), runs[i][0] + 16), (lane, i))

    def test_every_offset_field_names_its_word(self):
        for offset in range(0x10000):
            words = offset - 0x10000 if offset & 0x8000 else offset
            self.assertEqual(codegen.branch_target(BASE, 0x10000000 | offset), BASE + 4 + 4 * words)


# ---------------------------------------------------------------------------------------
# Routines
# ---------------------------------------------------------------------------------------

# This C source, written for this test, compiled by Ubuntu 24.04's gcc-mipsel-linux-gnu 12.4.0:
#   mipsel-linux-gnu-gcc -O2 -march=mips2 -mabi=32 -mno-abicalls -fno-pic -G0 -ffreestanding
#     -fno-builtin -fno-tree-loop-distribute-patterns -mno-check-zero-division -c
# The words are kept here so the pairs run without a MIPS compiler. None depends on its address.
#
#   typedef unsigned char u8; typedef unsigned int u32;
#   void *copy(void *to, const void *from, u32 n) {
#       u8 *d = to; const u8 *s = from;
#       if ((((u32)d | (u32)s) & 3) == 0)
#           for (; n >= 4; n -= 4, d += 4, s += 4) *(u32 *)d = *(const u32 *)s;
#       while (n--) *d++ = *s++;
#       return to;
#   }
#   u32 length(const char *s) { const char *p = s; while (*p) p++; return p - s; }
#   long number(const char *s, char **end, int base) {
#       const char *start = s; u32 value = 0, limit, digit; int minus = 0, any = 0, over = 0;
#       while (*s == ' ' || (*s >= '\t' && *s <= '\r')) s++;
#       if (*s == '-' || *s == '+') minus = *s++ == '-';
#       if ((base == 0 || base == 16) && s[0] == '0' && (s[1] | 32) == 'x') { s += 2; base = 16; }
#       else if (base == 0) base = *s == '0' ? 8 : 10;
#       limit = 0x7fffffffu + minus;
#       for (;; s++) {
#           digit = (u8)*s - '0';
#           if (digit > 9) { digit = ((u8)*s | 32) - 'a'; digit = digit < 26 ? digit + 10 : 99; }
#           if (digit >= (u32)base) break;
#           any = 1;
#           if (over || value > (limit - digit) / (u32)base) over = 1; else value = value * base + digit;
#       }
#       if (over) value = limit;
#       if (end) *end = (char *)(any ? s : start);
#       return minus ? -value : value;
#   }
COPY = """
00851825 30630003 14600015 00801025 2cc30004 14600012 24c4fffc 00042082
24840001 00042080 00441821 00a04025 00403825 8d090000 24e70004 25080004
14e3fffc ace9fffc 30c60003 00a42821 14c00006 00663821 03e00008 00000000
00401825 10c0fffc 00663821 90a60000 24630001 24a50001 1467fffc a066ffff
03e00008 00000000
"""
LENGTH = """
80820000 10400007 00000000 00801025 80430001 1460fffe 24420001 03e00008
00441023 03e00008 00001025
"""
NUMBER = """
00803825 24090020 80e30000 306800ff 2502fff7 10690003 2c420005 10400003
2508ffd5 1000fff8 24e70001 310800fd 11000034 3c027fff 3442ffff 10c00038
00007025 24080010 50c80040 24080030 00006025 00006825 00005825 80e30000
34690020 306300ff 312800ff 2463ffd0 2508ff9f 2c6a000a 15400004 2d08001a
11000002 24030063 2523ffa9 0066482b 11200011 00434023 5580000a 24e70001
0106001b 00004812 012b482b 55200007 240c0001 01660018 00005812 01635821
24e70001 1000ffe5 240d0001 24e70001 1000ffe2 240d0001 51800001 01601025
10a00004 00000000 55a00001 00e02025 aca40000 55c00001 00021023 03e00008
00000000 3863002d 2c6e0001 3442ffff 80e30001 01c21021 14c0ffca 24e70001
24080030 1468ffca 2406000a 80e30001 24080078 34630020 1468ffc5 24060008
24e70002 1000ffc2 24060010 1468ffc0 24060010 80e30001 24080078 34630020
1468ffbc 00006025 1000ffba 24e70002
"""

#: strtol inputs: text, base, value, characters used.
NUMBERS = (
    (b"0", 10, 0, 1), (b"  42 apples", 10, 42, 4), (b"\t-17", 10, -17, 4), (b"+9", 0, 9, 2),
    (b"0x1fG", 0, 0x1F, 4), (b"0X7f", 16, 0x7F, 4), (b"0755", 0, 0o755, 4), (b"zz", 36, 35 * 37, 2),
    (b"1012", 2, 5, 3), (b"2147483647", 10, 0x7FFFFFFF, 10), (b"2147483648", 10, 0x7FFFFFFF, 10),
    (b"-2147483648", 10, -0x80000000, 11), (b"-99999999999x", 10, -0x80000000, 12), (b"none", 10, 0, 0),
)
HOST_RETURN_PC = 0xFFFFFFF0   # SR_HOST_RETURN_PC

#: A program written for this test. psp-gcc links it with PSPDEV's newlib, whose memcpy, strlen
#: and strtol are the routines. It holds the library's state itself, errno first, so none of the
#: library's start-up is linked.
PSPSDK_SOURCE = """
#include <stdlib.h>
#include <string.h>
struct _reent state;
struct _reent *_impure_ptr = &state;
int start(char *to, char *from) { memcpy(to, from, strlen(from)); return strtol(to, &from, 0); }
"""
PSPSDK_BUILD = (f"psp-gcc -O2 -G0 -fno-builtin -nostdlib -Wl,-Ttext=0x{BASE:x} -Wl,-e,start routines.c -lc "
                "-o routines.elf; psp-nm routines.elf > routines.nm")
ERANGE = 34


@dataclasses.dataclass(frozen=True)
class RoutineRun:
    label: str
    routine: int                         # 0 copy, 1 length, 2 number
    args: tuple[int, int, int]
    result: int                          # the $v0 the C definition of the routine gives
    writes: dict[int, int]               # and the bytes it changes, in RAM that was zero


def _routine_runs() -> tuple[bytes, list[RoutineRun]]:
    """The scratch data block, placed at SCRATCH, and the runs over it."""
    data = bytearray((7 * i + 1 & 0xFF) or 1 for i in range(0x80))
    runs = []
    target = SCRATCH + 0x1000
    for size in (0, 1, 3, 4, 7, 8, 33):
        for to, source in ((0, 0), (1, 0), (0, 1), (2, 2), (3, 1)):
            goal, blob = target + to, data[source:source + size]
            runs.append(RoutineRun(f"copy {size} bytes to +{to} from +{source}", 0,
                                   (goal, SCRATCH + source, size), goal,
                                   {goal + i: byte for i, byte in enumerate(blob)}))
        target += 0x100
    for size in (0, 1, 2, 5, 31):
        runs.append(RoutineRun(f"length {size}", 1, (SCRATCH + len(data), 0, 0), size, {}))
        data += bytes(0x80 + i for i in range(size)) + b"\0"
    for index, (text, base, value, used) in enumerate(NUMBERS):
        at, end = SCRATCH + len(data), target + 4 * index
        data += text + b"\0"
        runs.append(RoutineRun(f"number {text!r} base {base}", 2, (at, end, base), value & 0xFFFFFFFF,
                               dict(enumerate(struct.pack("<I", at + used), end))))
    return bytes(data), runs


def _state(line: str) -> dict[str, int]:
    fields = dict(field.split("=") for field in line.split())
    return {name: int(value, 10 if name == "rc" else 16) for name, value in fields.items()}


def _reference_lane(image: bytes, data: bytes, runs: list[tuple[int, ...]]) -> list[dict[str, int]]:
    """The runs on Unicorn (QEMU's MIPS32 core): $1 to $31, HI, LO and the RAM bytes changed."""
    assert unicorn is not None
    mips: Any = importlib.import_module("unicorn.mips_const")
    api: Any = unicorn
    machine = api.Uc(api.UC_ARCH_MIPS, api.UC_MODE_MIPS32 | api.UC_MODE_LITTLE_ENDIAN)
    machine.mem_map(RAM_LO, RAM_SIZE)
    machine.mem_write(BASE, image)
    machine.mem_write(SCRATCH, data)
    registers = {f"r{i}": getattr(mips, f"UC_MIPS_REG_{i}") for i in range(1, 32)}
    registers |= {"hi": mips.UC_MIPS_REG_HI, "lo": mips.UC_MIPS_REG_LO}
    before = bytes(machine.mem_read(RAM_LO, RAM_SIZE))
    out = []
    for entry, _fcc, _cc, a0, a1, a2 in runs:
        start = {f"r{i}": 0xA5A50000 | i for i in range(1, 32)}
        start |= {"r2": 0, "r4": a0, "r5": a1, "r6": a2, "r29": STACK, "r31": BASE,
                  "hi": 0x11223344, "lo": 0x55667788}
        for name, value in start.items():
            machine.reg_write(registers[name], value)
        # The core stops only at a mapped address, so $ra names the image's first word here.
        machine.emu_start(entry, BASE, count=100000)
        if machine.reg_read(mips.UC_MIPS_REG_PC) & 0xFFFFFFFF != BASE:
            raise AssertionError(f"reference run of 0x{entry:08x} did not return")
        state = {name: machine.reg_read(number) & 0xFFFFFFFF for name, number in registers.items()}
        if state["r31"] == BASE:
            state["r31"] = HOST_RETURN_PC
        after = bytes(machine.mem_read(RAM_LO, RAM_SIZE))
        state |= _changed(before, after)
        before = after
        out.append(state)
    return out


def _changed(before: bytes, after: bytes, block: int = 0x10000) -> dict[str, int]:
    return {f"m{RAM_LO + i:08x}": after[i]
            for at in range(0, len(after), block) if before[at:at + block] != after[at:at + block]
            for i in range(at, at + block) if before[i] != after[i]}


@unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: gcc is required to execute generated C")
class RoutinePairTests(unittest.TestCase):
    #: A store one byte off in the byte loop of copy.
    WRONG_STORE = ("real = codegen.effect\n"
                   "codegen.effect = lambda addr, w, *a, **k: "
                   "real(addr, 0xA0660000 if w == 0xA066FFFF else w, *a, **k)")

    runs: list[RoutineRun]
    data: bytes
    fixture: Fixture
    runtime: Runtime
    pspsdk: tuple[Fixture, list[tuple[int, ...]], int] | None = None

    @classmethod
    def setUpClass(cls):
        tmp = scratch_dir.TemporaryDirectory(prefix="codegen_routines_")
        cls.addClassCleanup(tmp.cleanup)
        cls.runtime = runtime = Runtime(Path(tmp.name))
        cls.data, cls.runs = _routine_runs()
        # The data block is guest memory both lanes load with the image.
        bodies = [[int(word, 16) for word in text.split()] for text in (COPY, LENGTH, NUMBER)]
        cls.fixture = Fixture(runtime, "routines", bodies, data=cls.data)
        cls.mutant = Fixture(runtime, "wrong_store", bodies, data=cls.data, mutant=cls.WRONG_STORE)
        cls.plan = [(cls.fixture.entries[run.routine], 0, 0, *run.args) for run in cls.runs]
        cls.native = [_state(state) for state, _ in cls.fixture.lane("aot", cls.plan, "all")]

    def _pspsdk(self) -> tuple[Fixture, list[tuple[int, ...]], int]:
        """The PSPSDK-built program, its plan and the address of its errno, built once."""
        cls = type(self)
        if cls.pspsdk is None:
            work = self.fixture.dir.parent / "pspsdk_build"
            work.mkdir(exist_ok=True)
            pspsdk_build(work, "routines.c", PSPSDK_SOURCE, PSPSDK_BUILD)
            symbols = {fields[2]: int(fields[0], 16) for line in
                       (work / "routines.nm").read_text(encoding="ascii").splitlines() if len(fields := line.split()) == 3}
            fixture = Fixture(self.runtime, "pspsdk", [], data=self.data, linked=work / "routines.elf")
            entries = [symbols[name] for name in ("memcpy", "strlen", "strtol")]
            cls.pspsdk = fixture, [(entries[run.routine], 0, 0, *run.args) for run in self.runs], symbols["state"]
        return cls.pspsdk

    def _differences(self, states: list[dict[str, int]], others: list[dict[str, int]]) -> list[str]:
        """The first field each run differs in, over the fields the second lane reports."""
        out = []
        for run, state, other in zip(self.runs, states, others, strict=True):
            names = [*other, *(name for name in state if name.startswith("m"))]
            first = next((name for name in names if state.get(name) != other.get(name)), None)
            if first is not None:
                out.append(f"{run.label}: {first}")
        return out

    def test_routines_match_the_interpreter_and_their_definition(self):
        interp = [_state(state) for state, _ in self.fixture.lane("interp", self.plan, "all")]
        print(f"routine pairs: {len(self.runs)} runs; evidence: project interpreter and the routines' C "
              "definition, not PSP-measured", file=sys.stderr)
        self.assertEqual(self._differences(self.native, interp), [])
        defined = [{"rc": 0, "r2": run.result, "r29": STACK, "r31": HOST_RETURN_PC,
                    **{f"m{at:08x}": byte for at, byte in run.writes.items() if byte}} for run in self.runs]
        self.assertEqual(self._differences(self.native, defined), [])

    @unittest.skipUnless(unicorn, "NOT_RUN: the unicorn Python package, the independent MIPS core, is not installed")
    def test_routines_match_an_independent_mips_core(self):
        assert unicorn is not None
        reference = _reference_lane(self.fixture.image.read_bytes(), self.data, self.plan)
        print(f"routine pairs: {len(self.runs)} runs; evidence: emulator-derived (Unicorn "
              f"{unicorn.__version__}), not PSP-measured", file=sys.stderr)
        self.assertEqual(self._differences(self.native, reference), [])

    def test_pspsdk_routines_match_the_interpreter_and_their_definition(self):
        fixture, plan, error = self._pspsdk()
        native, interp = ([_state(state) for state, _ in fixture.lane(lane, plan, "all")] for lane in ("aot", "interp"))
        print(f"PSPSDK routine pairs: {len(self.runs)} runs; evidence: project interpreter and the C "
              "definition of the routines, not PSP-measured", file=sys.stderr)
        self.assertEqual(self._differences(native, interp), [])
        defined = [{"rc": 0, "r2": run.result, "r29": STACK, "r31": HOST_RETURN_PC,
                    **{f"m{at:08x}": byte for at, byte in run.writes.items() if byte}} for run in self.runs]
        # The first number out of range also sets errno, which then keeps its value.
        first = next(i for i, run in enumerate(self.runs) if run.label.startswith("number b'2147483648'"))
        defined[first][f"m{error:08x}"] = ERANGE
        # PSPDEV's memcpy keeps a count in its own stack frame, which its definition says nothing about.
        # The interpreter above and the independent core below compare those bytes too.
        frame = {f"m{at:08x}" for at in range(STACK - 0x40, STACK)}
        outside = [{name: value for name, value in state.items() if name not in frame} for state in native]
        self.assertEqual(self._differences(outside, defined), [])

    @unittest.skipUnless(unicorn, "NOT_RUN: the unicorn Python package, the independent MIPS core, is not installed")
    def test_pspsdk_routines_match_an_independent_mips_core(self):
        assert unicorn is not None
        fixture, plan, _error = self._pspsdk()
        native = [_state(state) for state, _ in fixture.lane("aot", plan, "all")]
        reference = _reference_lane(fixture.image.read_bytes(), self.data, plan)
        print(f"PSPSDK routine pairs: {len(self.runs)} runs; evidence: emulator-derived (Unicorn "
              f"{unicorn.__version__}), not PSP-measured", file=sys.stderr)
        self.assertEqual(self._differences(native, reference), [])

    def test_a_wrong_store_is_caught_and_named(self):
        wrong = [_state(state) for state, _ in self.mutant.lane("aot", self.plan, "all")]
        found = self._differences(wrong, self.native)
        byte_loop = [run for run in self.runs if run.routine == 0 and run.args[2]
                     and (run.args[2] % 4 or (run.args[0] | run.args[1]) % 4)]
        self.assertEqual([what.split(":")[0] for what in found], [run.label for run in byte_loop])
        self.assertTrue(all(": m" in what for what in found), found)


if __name__ == "__main__":
    unittest.main()
