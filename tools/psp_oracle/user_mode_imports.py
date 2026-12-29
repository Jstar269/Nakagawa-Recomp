#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Link-time gate: a user-mode PSP probe may import only user-mode libraries.

A user-mode module cannot link a kernel-only library. On a PSP-3000 a
user-mode PRX that imports one is refused at load time with 0x8002013C
(library not found), so no probe code runs and the launch is lost. The
oracle fixture Makefile runs this gate on every linked probe ELF, right after
psp-fixup-imports and before psp-prxgen, and the build fails when a user-mode
module imports a kernel-only library. The failure names each such library and
the NIDs imported from it.

A library is kernel-only when its name ends in ``_driver`` or ``ForKernel``
(the naming the firmware and the PSPSDK use for kernel exports), or when it
is listed in KERNEL_ONLY_LIBRARIES. A module is in kernel mode only when its
SceModuleInfo attribute has PSP_MODULE_KERNEL (0x1000); this rule does not
apply to kernel-mode modules, and the report says so. Every stub slot must
belong to a named library: a slot the parser cannot attribute fails the gate,
because its library cannot be shown to be a user library.

The registry is persistent console state, and on PSP-3000 6.6.1 even a
"read" open of a missing category creates it. Every probe, user or kernel
mode, may therefore import only the eight read-only calls from ``sceReg``;
any import from another ``sceReg``-prefixed library is refused because its NID
set is not qualified, and any other ``sceReg`` NID (set, create, remove, flush,
exit or an unknown one) fails the gate. ``--exact-library LIB=NID[,NID...]`` further
requires a module's imports from LIB to be exactly that set (the registry
cases pin their sceReg imports this way). ``--forbid-library LIB`` requires a
module to import nothing at all from LIB (the font-list case forbids every
sceReg import, read-only or not, so the probe itself can never open a
registry category). ``--only-exact-libraries`` requires every library a module
imports from to have an ``--exact-library`` set, so the whole import list is
pinned and an import from any other library fails the gate; it also refuses
every variable import, which an ``--exact-library`` set cannot pin (the
unattended ad hoc PDP case pins its complete inventory this way).

Usage: user_mode_imports.py [--exact-library LIB=NID,...] [--forbid-library LIB]
       [--only-exact-libraries] MODULE [MODULE ...]
Exit status: 0 when every module passes, 1 when a user-mode module imports a
kernel-only library or an unattributed stub, any module imports a registry
call outside the read-only set, an --exact-library set differs, a
--forbid-library library is imported at all, or, with --only-exact-libraries,
a library without an --exact-library set or any variable is imported, 2 when a
module cannot be read, its import table is malformed, or the arguments are
malformed.

``--inspect`` looks at the whole built module, the PRX that goes to the console, before it is
loaded (#3914). It compares what it finds with the inspection of a reviewed build, kept under
``probe_inspections`` in ``manifest.json``:

* every import, by library and NID;
* every instruction that is not an ordinary user-mode one, with its count, and every word that
  is no known Allegrex instruction;
* every store whose address may be a constant outside the module, which is how code reaches
  hardware registers, VRAM or another module's memory. Where paths meet, a register may hold what
  it held on either, so the C library's NULL and small numbers show up as addresses too. A store
  into a constant block at an index only the run knows is listed as that block with ``+index``;
* every device path the module holds, so its one ``host0:`` log and nothing more;
* every ``NAKAGAWA_PSP_`` line it can print, so the fields and size of its records.

A module that is cut short, was built from another commit or names none is refused as well, and so is an
unknown word in a case with no recorded inspection. ``run_psplink.py`` calls :func:`refusals` for
each campaign PRX before it opens the connection to the PSP.

What this cannot see: a store through a pointer that was loaded from memory or passed in, one
whose address the code builds with a subtraction, a right shift, ``xori`` or ``ins``, and a path or
a line that the code puts together from pieces. The import list bounds what such code can call.

Usage: user_mode_imports.py --inspect CASE [--source-commit COMMIT] [--write] PRX
``--write`` records the PRX as the case's reviewed build. Read the difference before committing it.
Exit status: 0 when the module matches, 1 when it is refused or its case has no inspection yet,
2 when the arguments or the manifest cannot be used.
"""

from __future__ import annotations

import argparse
import bisect
from collections import Counter
from dataclasses import dataclass
import heapq
import json
from pathlib import Path
import re
import struct
import sys
from typing import Any

_TOOLS_DIR = Path(__file__).resolve().parents[1]
if str(_TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(_TOOLS_DIR))

from psp_import_table import (  # noqa: E402
    UNATTRIBUTED_LIBRARY,
    ImportTable,
    ImportTableError,
    parse_import_table,
)

#: SceModuleInfo attribute bit of a kernel-mode module (PSPSDK PSP_MODULE_KERNEL).
PSP_MODULE_KERNEL = 0x1000

#: Library-name suffixes of kernel exports.
KERNEL_ONLY_SUFFIXES = ("_driver", "ForKernel")

#: Kernel-only libraries whose names carry neither suffix. The PSPSDK ships
#: sceUmd only as libpspumd_driver.a and libpspumd_kernel.a; user code imports
#: sceUmdUser instead.
KERNEL_ONLY_LIBRARIES = frozenset({"sceUmd"})

#: The registry library, and the only calls a probe may import from it: the
#: read-only calls named by the PSPSDK sceReg.S stubs (src/registry).
REGISTRY_LIBRARY = "sceReg"
REGISTRY_READ_NIDS = {
    0x92E41280: "sceRegOpenRegistry",
    0xFA8A5739: "sceRegCloseRegistry",
    0x1D8A762E: "sceRegOpenCategory",
    0x0CAE832B: "sceRegCloseCategory",
    0x2C0DB9DD: "sceRegGetKeysNum",
    0x2D211135: "sceRegGetKeys",
    0xD4475AA8: "sceRegGetKeyInfo",
    0x28A8E98A: "sceRegGetKeyValue",
}
#: Registry calls that write, or that the gate refuses for another reason;
#: named only so a failure says which call it found.
REGISTRY_REFUSED_NIDS = {
    0x39461B4D: "sceRegFlushRegistry",
    0x0D69BF40: "sceRegFlushCategory",
    0x4CA16893: "sceRegRemoveCategory",
    0x17768E14: "sceRegSetKeyValue",
    0x57641A81: "sceRegCreateKey",
    0x3615BC87: "sceRegRemoveKey",
    0xDEDA92BF: "sceRegRemoveRegistry",
    0x9B25EDF1: "sceRegExit",
    0xC5768D02: "sceRegGetKeyInfoByName",
    0x30BE0259: "sceRegGetKeyValueByName",
}

EXIT_OK = 0
EXIT_KERNEL_IMPORT = 1
EXIT_UNREADABLE = 2


def kernel_only_reason(library: str) -> str | None:
    """Return why ``library`` is kernel-only, or None for a user library."""
    for suffix in KERNEL_ONLY_SUFFIXES:
        if library.endswith(suffix):
            return f"name ends in {suffix}"
    if library in KERNEL_ONLY_LIBRARIES:
        return "known kernel-only library"
    return None


@dataclass(frozen=True)
class LibraryViolation:
    library: str
    reason: str
    nids: tuple[int, ...]


@dataclass(frozen=True)
class GateResult:
    module_attributes: int
    libraries: tuple[str, ...]
    violations: tuple[LibraryViolation, ...]

    @property
    def kernel_mode(self) -> bool:
        return bool(self.module_attributes & PSP_MODULE_KERNEL)

    @property
    def passed(self) -> bool:
        return not self.violations


def registry_call_name(nid: int) -> str:
    """Name a sceReg NID for a report (``unknown`` when the gate does not know it)."""
    return REGISTRY_READ_NIDS.get(nid) or REGISTRY_REFUSED_NIDS.get(nid) or "unknown"


def check_import_table(
    table: ImportTable,
    exact_libraries: dict[str, frozenset[int]] | None = None,
    forbidden_libraries: frozenset[str] = frozenset(),
    only_exact_libraries: bool = False,
) -> GateResult:
    """Apply the user-mode, read-only registry, exact-library, forbidden-library and
    only-exact-libraries rules."""
    libraries = tuple(dict.fromkeys(func.library for func in table.funcs))
    nids_by_library: dict[str, list[int]] = {}
    for func in table.funcs:
        nids_by_library.setdefault(func.library, []).append(func.nid)
    violations = []
    if not table.module_attributes & PSP_MODULE_KERNEL:
        for library, nids in nids_by_library.items():
            if library == UNATTRIBUTED_LIBRARY:
                reason = "stub slots that no library window claims"
            else:
                kernel_reason = kernel_only_reason(library)
                if kernel_reason is None:
                    continue
                reason = kernel_reason
            violations.append(LibraryViolation(library, reason, tuple(nids)))
    for library, nids in nids_by_library.items():
        if not library.startswith(REGISTRY_LIBRARY):
            continue
        refused = tuple(
            nid for nid in nids
            if library != REGISTRY_LIBRARY or nid not in REGISTRY_READ_NIDS
        )
        if refused:
            names = ", ".join(registry_call_name(nid) for nid in refused)
            reason = (
                f"registry library is not the qualified read-only sceReg library ({names})"
                if library != REGISTRY_LIBRARY
                else f"registry calls outside the read-only set ({names})"
            )
            violations.append(LibraryViolation(library, reason, refused))
    for library, expected in sorted((exact_libraries or {}).items()):
        found = frozenset(nids_by_library.get(library, ()))
        if found == expected:
            continue
        missing = sorted(expected - found)
        extra = sorted(found - expected)
        parts = []
        if missing:
            parts.append("missing " + ", ".join(f"0x{nid:08X}" for nid in missing))
        if extra:
            parts.append("unexpected " + ", ".join(f"0x{nid:08X}" for nid in extra))
        violations.append(LibraryViolation(
            library, f"imports differ from the --exact-library set ({'; '.join(parts)})",
            tuple(extra) or tuple(missing)))
    for library in sorted(forbidden_libraries):
        listed = nids_by_library.get(library)
        if listed:
            violations.append(LibraryViolation(
                library, "imports from a library this case forbids (--forbid-library)",
                tuple(listed)))
    if only_exact_libraries:
        for library, nids in nids_by_library.items():
            if library not in (exact_libraries or {}):
                violations.append(LibraryViolation(
                    library, "imports from a library no --exact-library set names "
                    "(--only-exact-libraries)", tuple(nids)))
        # --exact-library pins function NIDs only, so a variable import cannot be pinned:
        # under --only-exact-libraries any variable import fails, in any library.
        for library, count in table.variables:
            violations.append(LibraryViolation(
                library, f"imports {count} variable(s), which --only-exact-libraries cannot "
                "pin", ()))
    return GateResult(table.module_attributes, libraries, tuple(violations))


def check_module(
    data: bytes,
    exact_libraries: dict[str, frozenset[int]] | None = None,
    forbidden_libraries: frozenset[str] = frozenset(),
    only_exact_libraries: bool = False,
) -> GateResult:
    """Parse a linked PSP ELF/PRX image and apply the import rules."""
    return check_import_table(parse_import_table(data), exact_libraries, forbidden_libraries,
                              only_exact_libraries)


def parse_exact_library(value: str) -> tuple[str, frozenset[int]]:
    """Parse one ``LIB=NID[,NID...]`` argument; raise ValueError when malformed."""
    library, separator, raw = value.partition("=")
    if not separator or not library or not raw:
        raise ValueError(f"--exact-library must be LIB=NID[,NID...], got {value!r}")
    nids = []
    for item in raw.split(","):
        if not item.lower().startswith("0x") or len(item) != 10:
            raise ValueError(f"--exact-library NID must be 0x and 8 hex digits: {item!r}")
        nids.append(int(item, 16))
    if len(set(nids)) != len(nids):
        raise ValueError(f"--exact-library lists a NID twice: {value!r}")
    return library, frozenset(nids)


def format_result(name: str, result: GateResult) -> str:
    """Render one module's gate outcome as developer-facing text."""
    attributes = f"SceModuleInfo attribute 0x{result.module_attributes:04X}"
    listed = ", ".join(result.libraries) or "no imports"
    if result.kernel_mode and result.passed:
        return (f"user-mode import gate: {name}: kernel-mode module ({attributes}); "
                f"rule not applicable; imports: {listed}")
    if result.passed:
        return f"user-mode import gate: OK: {name}: imports only user libraries: {listed}"
    mode = "kernel-mode" if result.kernel_mode else "user-mode"
    lines = [
        f"user-mode import gate: FAILED: {name} is a {mode} module ({attributes}) "
        "that imports libraries a user-mode module cannot link, or calls the gate refuses:"
    ]
    for violation in result.violations:
        nids = ", ".join(f"0x{nid:08X}" for nid in violation.nids)
        lines.append(f"  {violation.library} ({violation.reason}): {nids}")
    lines.append(
        "  The PSP refuses to load such a PRX (0x8002013C, library not found). "
        "Import the user library that exports the same NIDs (for example "
        "sceDisplay instead of sceDisplay_driver), or keep the call out of this case."
    )
    return "\n".join(lines)


# ---- Static inspection of a built probe before it is loaded (#3914) ----

#: The oracle manifest, whose ``probe_inspections`` object holds the reviewed builds.
MANIFEST = Path(__file__).with_name("manifest.json")

SHT_NOBITS = 8
SHT_PRXREL = 0x700000A0
SHF_ALLOC, SHF_EXECINSTR = 2, 4
R_MIPS_32, R_MIPS_HI16, R_MIPS_LO16 = 2, 5, 6

DEVICE_PATH_RE = re.compile(
    r"\b(?:host|ms|fatms|flash|lflash|flashfat|disc|umd|isofs|ef|fatef|msstor|mscmhc|irda)\d+(?:p\d+)?:",
    re.IGNORECASE)
STRING_RE = re.compile(rb"[\x09\x0a\x0d\x20-\x7e]{4,}(?=\x00)")
COMMIT_RE = re.compile(r"(?<![0-9a-f])[0-9a-f]{40}(?![0-9a-f])")
SHORT_COMMIT_RE = re.compile(r"[0-9a-f]{7,12}")   # the older probes hold the short form as a string
RECORD_PREFIX = "NAKAGAWA_PSP_"

# Allegrex instructions a user-mode module runs without touching anything but its own registers
# and the memory it addresses.
ORDINARY_SPECIAL = frozenset((0, 2, 3, 4, 6, 7, 8, 9, 10, 11, 16, 17, 18, 19, 22, 23, 24, 25, 26,
                              27, 28, 29, *range(32, 40), 42, 43, 44, 45, 46, 47))
ORDINARY_REGIMM = frozenset((0, 1, 2, 3, 16, 17, 18, 19))
ORDINARY_COP1 = frozenset((0, 2, 4, 6, 8, 16, 20))
ORDINARY_BSHFL = frozenset((2, 3, 16, 20, 24))
ORDINARY_MAJOR = frozenset((*range(2, 16), *range(20, 24), *range(32, 39), *range(40, 44), 46, 49, 57))
VFPU_MAJOR = frozenset((18, 24, 25, 27, 50, 52, 53, 54, 55, 58, 60, 61, 62, 63))
STORE_WIDTHS = {40: 1, 41: 2, 42: 4, 43: 4, 46: 4, 56: 4, 57: 4, 58: 4, 61: 16, 62: 16}


class InspectionError(ValueError):
    """A module or an inspection file that cannot be read."""


def instruction_kind(word: int) -> str | None:
    """``""`` for an ordinary instruction, the name of a special one, or None for an unknown word."""
    major, rs, funct = word >> 26, word >> 21 & 31, word & 63
    if major == 0:
        if funct in ORDINARY_SPECIAL:
            return ""
        return {12: "syscall", 13: "break", 15: "sync"}.get(funct)
    if major == 1:
        return "" if word >> 16 & 31 in ORDINARY_REGIMM else None
    if major == 16:
        return "cop0"
    if major == 17:
        return "" if rs in ORDINARY_COP1 else None
    if major == 28:
        return {0: "halt", 0x24: "mfic", 0x26: "mtic"}.get(funct)
    if major == 31:
        return "" if funct in (0, 4) or (funct == 32 and word >> 6 & 31 in ORDINARY_BSHFL) else None
    if major in VFPU_MAJOR:
        return "vfpu"
    if major in ORDINARY_MAJOR:
        return ""
    return {47: "cache", 48: "ll", 56: "sc"}.get(major)


def _sections(data: bytes) -> list[tuple[int, int, int, bytes]]:
    """(type, flags, address, bytes) of each section, every bound checked against the file."""
    if len(data) < 52 or data[:7] != b"\x7fELF\x01\x01\x01":
        raise InspectionError("not a little-endian ELF32 module")
    shoff, shentsize, shnum = struct.unpack_from("<I10xHH", data, 32)
    if shentsize != 40 or not shnum or shoff + shnum * 40 > len(data):
        raise InspectionError("the section table is missing or cut short")
    sections = []
    for index in range(shnum):
        _name, kind, flags, address, offset, size = struct.unpack_from("<6I", data, shoff + index * 40)
        if kind == SHT_NOBITS:
            size = 0
        if offset + size > len(data):
            raise InspectionError(f"section {index} is cut short")
        sections.append((kind, flags, address, data[offset:offset + size]))
    return sections


def _relocations(sections: list[tuple[int, int, int, bytes]]) -> tuple[set[int], set[int]]:
    """The addresses whose immediate the loader changes, because they name the module's own memory,
    and the addresses that a word in the module's data names, such as a jump table's entries."""
    immediates: set[int] = set()
    named: set[int] = set()
    for kind, _flags, _address, content in sections:
        if kind != SHT_PRXREL:
            continue
        for offset, info in struct.iter_unpack("<II", content[:len(content) & ~7]):
            if info & 0xFF in (R_MIPS_HI16, R_MIPS_LO16):
                immediates.add(offset)
            elif info & 0xFF == R_MIPS_32:
                named.update(struct.unpack_from("<I", held, offset - start)[0]
                             for _kind, flags, start, held in sections
                             if flags & SHF_ALLOC and start <= offset <= start + len(held) - 4)
    return immediates, named


@dataclass(frozen=True, order=True)
class Block:
    """An address in the block at a constant, at an index only the run knows."""

    base: int


#: What a register may hold: a constant, a place in a constant block, None for more values than are
#: followed one by one, or ``"unknown"``. A register that is not listed holds only the last.
Value = int | Block | str | None
Constants = dict[int, frozenset[Value]]
UNKNOWN: frozenset[Value] = frozenset(("unknown",))
MAX_CONSTANTS = 8
CALL_SAVED = frozenset((*range(16, 24), 30))
#: A constant in this range that is added to an unknown value is taken for the address of a block.
#: Below it are offsets into a structure, above it the small negative ones and large stack frames.
BLOCKS = range(0x10000, 0xFFFF0000)


def _transfer(pc: int, word: int) -> tuple[str, int]:
    """How an instruction leaves the straight line, and where to when the word says so.

    ``likely`` is a branch that runs its delay slot only when taken, ``computed`` a jump through a
    register other than $ra, and ``""`` no transfer.
    """
    major, rs, rt = word >> 26, word >> 21 & 31, word >> 16 & 31
    near = pc + 4 + (((word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)) << 2)
    far = (pc + 4) & 0xF0000000 | (word & 0x3FFFFFF) << 2
    if major in (2, 3):
        return ("jump" if major == 2 else "call"), far
    if major == 0 and word & 63 in (8, 9):
        return ("call" if word & 63 == 9 else "return" if rs == 31 else "computed"), 0
    if major == 1 and rt in (0, 1, 2, 3, 16, 17, 18, 19):
        if rt == 17 and rs == 0:
            return "call", near
        return ("likely" if rt & 2 else "branch"), near
    if major in (4, 5, 6, 7):
        return ("jump" if major == 4 and rs == rt else "branch"), near
    if major in (20, 21, 22, 23):
        return "likely", near
    if major in (17, 18) and rs == 8:
        return ("likely" if rt & 2 else "branch"), near
    return "", 0


def _names_block(value: Value) -> bool:
    return isinstance(value, Block) or isinstance(value, int) and value in BLOCKS


def _limited(values: frozenset[Value], kept: frozenset[Value] | None = None) -> frozenset[Value]:
    """``values``, or when they are more than MAX_CONSTANTS constants and blocks, ``kept`` (by
    default the first ones, blocks before constants) and None for the rest. A constant that can be
    the address of a block stays when it is the only one, so that an index added later names it."""
    ranked: list[Value] = [*sorted(value for value in values if isinstance(value, Block)),
                           *sorted(value for value in values if isinstance(value, int))]
    if len(ranked) <= MAX_CONSTANTS:
        return values
    if kept is None:
        kept = frozenset(ranked[:MAX_CONSTANTS])
    if not any(map(_names_block, kept)):
        kept |= frozenset([value for value in ranked if _names_block(value)][:1])
    return kept | {None} | values & UNKNOWN


def _sum(one: Value, two: Value, either: bool = False) -> Value:
    """What ``one + two`` is, or ``one | two`` for ``either``."""
    if one is None or two is None:   # a loop's counter and a pointer from elsewhere make no address
        return "unknown" if "unknown" in (one, two) else None
    if isinstance(one, int) and isinstance(two, int):
        return (one | two if either else one + two) & 0xFFFFFFFF
    for base, index in ((one, two), (two, one)):
        if isinstance(base, Block):
            return Block((base.base | index if either else base.base + index) & 0xFFFFFFFF) if isinstance(
                index, int) else base
        if isinstance(base, int) and _names_block(base):
            return Block(base)
    return "unknown"


def _run_constants(known: Constants, word: int, relocated: bool) -> None:
    """Apply one instruction to the values the registers may hold."""
    major, rs, rt, rd = word >> 26, word >> 21 & 31, word >> 16 & 31, word >> 11 & 31
    funct, low = word & 63, word & 0xFFFF
    immediate = low - (0x10000 if low & 0x8000 else 0)
    left, right = (known.get(register, UNKNOWN) if register else frozenset((0,)) for register in (rs, rt))
    written, values = 0, UNKNOWN
    if major == 15:
        written, values = rt, frozenset((low << 16,))
    elif major in (8, 9, 13):
        written = rt
        values = frozenset(_sum(value, low if major == 13 else immediate, major == 13) for value in left)
    elif major == 0 and funct in (32, 33, 37):   # a move has $zero as one operand
        written = rd
        values = frozenset(_sum(one, two, funct == 37) for one in left for two in right)
    elif major == 0 and funct in (10, 11):   # movz and movn may leave the old value
        written, values = rd, left | known.get(rd, UNKNOWN)
    elif major == 0 and funct == 0 and not rs:   # sll: gcc -Os scales the block together with the index
        shift = word >> 6 & 31
        written = rd
        values = frozenset(value << shift & 0xFFFFFFFF if isinstance(value, int) else
                           Block(value.base << shift & 0xFFFFFFFF) if isinstance(value, Block) else value
                           for value in right)
    elif major == 0:
        written = rd
    elif major == 28:
        written = rt if funct == 0x24 else 0
    elif 10 <= major <= 14 or 32 <= major <= 38 or major in (31, 48, 56):
        written = rd if major == 31 and funct == 32 else rt
    elif major in (16, 17, 18) and rs in (0, 2, 3):
        written = rt
    if written:
        known.pop(written, None)
        if values != UNKNOWN and not relocated:
            known[written] = _limited(values)


def _absolute_stores(code: dict[int, int], relocated: set[int], named: set[int]) -> list[str]:
    """Stores whose address may be a constant the loader does not relocate, as ``width@address``.

    ``code`` maps each address to its word. Constants are followed along every path through a
    function, and where paths meet a register may hold what it held on any of them. That can name a
    store too many, but not one too few whose address the function builds with ``lui``, ``addiu``,
    ``ori``, ``addu``, ``or``, ``sll`` and moves. A constant block at an unknown index is
    ``width@address+index``. A jump through a register may reach each address in its function that
    the module's data names. A register that takes more than ``MAX_CONSTANTS`` values, as a pointer
    in a loop does, adds ``width@more``. A call keeps only the registers a callee must preserve, and
    what a caller passes to a function is not followed into it.
    """
    transfers = {pc: found for pc, word in code.items() if (found := _transfer(pc, word))[0]}
    entries = sorted({target for kind, target in transfers.values() if kind == "call" and target in code})
    starts = {pc for pc in code if pc - 4 not in code}
    starts.update(target for _kind, target in transfers.values() if target in code)
    starts.update(pc + 8 for pc in transfers if pc + 8 in code)
    starts.update(target for target in named if target in code)
    before: dict[int, Constants | None] = dict.fromkeys(starts)   # None: no way there was followed yet
    stores: set[tuple[int, str]] = set()

    def run(pc: int, known: Constants) -> None:
        word = code[pc]
        major, base = word >> 26, word >> 21 & 31
        if major in STORE_WIDTHS and pc not in relocated:
            offset = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
            if major in (58, 61, 62):
                offset &= ~3
            for value in known.get(base, UNKNOWN) if base else (0,):
                if value is None:
                    where = "more"
                elif isinstance(value, Block):
                    where = f"0x{value.base + offset & 0xFFFFFFFF:08x}+index"
                elif isinstance(value, int):
                    where = f"0x{value + offset & 0xFFFFFFFF:08x}"
                else:
                    continue
                stores.add((pc, f"{STORE_WIDTHS[major]}@{where}"))
        _run_constants(known, word, pc in relocated)

    waiting: list[int] = []
    queued: set[int] = set()

    def reach(target: int, known: Constants) -> None:
        """Add what the registers may hold on one more way to ``target``."""
        if target not in before:
            return
        held = before[target]
        if held is None:
            merged = dict(known)
        else:
            merged = {}
            for register in held.keys() | known.keys():
                old = held.get(register, UNKNOWN)
                merged[register] = _limited(old | known.get(register, UNKNOWN), old)
        if merged != held:
            before[target] = merged
            if target not in queued:
                heapq.heappush(waiting, target)
                queued.add(target)

    # Code that is called, or that no code stands before, starts with nothing known. The rest is
    # reached from there; what is not, such as a thread's function, starts the same way in turn.
    order = sorted(starts)
    for start in order:
        if start - 4 not in code:
            reach(start, {})
    for start in entries:
        reach(start, {})
    while True:
        if not waiting:
            start = next((pc for pc in order if before[pc] is None), -1)
            if start < 0:
                break
            reach(start, {})
        pc = heapq.heappop(waiting)
        queued.remove(pc)
        known = dict(before[pc] or {})
        while pc not in transfers:
            run(pc, known)
            pc += 4
            if pc in before or pc not in code:
                reach(pc, known)
                break
        else:
            kind, target = transfers[pc]
            if kind == "likely":
                reach(pc + 8, known)
            if pc + 4 in code:
                run(pc + 4, known)
            if kind in ("branch", "likely", "jump"):
                reach(target, known)
            if kind == "branch":
                reach(pc + 8, known)
            elif kind == "call":
                reach(pc + 8, {register: values for register, values in known.items() if register in CALL_SAVED})
            elif kind == "computed":
                index = bisect.bisect_right(entries, pc)
                first = entries[index - 1] if index else 0
                last = entries[index] if index < len(entries) else 1 << 32
                for address in named:
                    if first <= address < last:
                        reach(address, known)
    return [text for _pc, text in stores]


def inspect(data: bytes) -> dict[str, Any]:
    """What one linked probe module imports, runs, stores to, opens and prints."""
    sections = _sections(data)
    try:
        table = parse_import_table(data)
    except ImportTableError as exc:
        raise InspectionError(f"its import table cannot be read: {exc}") from exc
    imports: dict[str, list[str]] = {}
    for func in table.funcs:
        imports.setdefault(func.library, []).append(f"0x{func.nid:08x}")
    stubs = {func.stub_addr + offset for func in table.funcs for offset in (0, 4)}
    relocated, named = _relocations(sections)
    special: Counter[str] = Counter()
    unknown: Counter[str] = Counter()
    strings: list[str] = []
    code: dict[int, int] = {}
    for _kind, flags, address, content in sections:
        if not flags & SHF_ALLOC or not content:
            continue
        if not flags & SHF_EXECINSTR:
            strings += [match.group().decode("ascii") for match in STRING_RE.finditer(content)]
            continue
        words = struct.unpack(f"<{len(content) // 4}I", content[:len(content) & ~3])
        for index, word in enumerate(words):
            code[address + index * 4] = word
            if address + index * 4 in stubs:   # the loader writes these; the imports name them
                continue
            kind_name = instruction_kind(word)
            if kind_name is None:
                unknown[f"0x{word:08x}"] += 1
            elif kind_name:
                special[kind_name] += 1
    if not code:
        raise InspectionError("it holds no code")
    commits = ({commit for text in strings for commit in COMMIT_RE.findall(text) if commit.strip("0")}
               or {text for text in strings if SHORT_COMMIT_RE.fullmatch(text) and text.strip("0")})
    return {
        "module_attributes": f"0x{table.module_attributes:04x}",
        "imports": {library: sorted(nids) for library, nids in sorted(imports.items())},
        "imported_variables": {library: count for library, count in sorted(table.variables)},
        "special_instructions": dict(sorted(special.items())),
        "absolute_stores": dict(sorted(Counter(_absolute_stores(code, relocated, named)).items())),
        "device_paths": sorted({text for text in strings if DEVICE_PATH_RE.search(text)}),
        "record_lines": sorted({COMMIT_RE.sub("<commit>", text) for text in strings if RECORD_PREFIX in text}),
        "unknown_instructions": dict(sorted(unknown.items())),
        "commits": sorted(commits),
    }


def load_inspections(path: Path = MANIFEST) -> dict[str, dict[str, Any]]:
    """The reviewed inspections of the oracle manifest, by campaign case."""
    try:
        cases = json.loads(path.read_text(encoding="utf-8"))["probe_inspections"]
        if not isinstance(cases, dict):
            raise ValueError("probe_inspections is not an object")
    except (OSError, ValueError, KeyError, TypeError) as exc:
        raise InspectionError(f"{path.name}: {exc!r}") from exc
    return cases


def _store_inspections(cases: dict[str, dict[str, Any]], path: Path) -> None:
    """Rewrite the manifest's ``probe_inspections`` object and leave every other line alone."""
    text = path.read_text(encoding="utf-8")
    block = json.dumps(dict(sorted(cases.items())), indent=2).replace("\n", "\n  ")
    start = text.index('\n  "probe_inspections": {') + 1
    end = text.index("},\n", start) if text.startswith('  "probe_inspections": {}', start) else (
        text.index("\n  },\n", start) + 3)
    path.write_text(text[:start] + '  "probe_inspections": ' + block + text[end + 1:],
                    encoding="utf-8", newline="\n")


def _differences(name: str, reviewed: Any, found: Any) -> list[str]:
    """One line for each thing the two sides of one field do not share."""
    if reviewed == found:
        return []
    label = name.replace("_", " ")
    if isinstance(found, dict) and isinstance(reviewed, dict):
        lines = []
        for key in sorted(reviewed.keys() | found.keys()):
            if isinstance(found.get(key, []), list) and isinstance(reviewed.get(key, []), list):
                lines += _differences(f"{label}: {key}", reviewed.get(key, []), found.get(key, []))
            elif reviewed.get(key) != found.get(key):
                lines.append(f"{label}: {key}: reviewed {reviewed.get(key, 0)}, found {found.get(key, 0)}")
        return lines
    if isinstance(found, list) and isinstance(reviewed, list):
        return ([f"{label}: unlisted {item!r}" for item in found if item not in reviewed]
                + [f"{label}: missing {item!r}" for item in reviewed if item not in found])
    return [f"{label}: reviewed {reviewed!r}, found {found!r}"]


def refusals(data: bytes, case_id: str, source_commit: str | None = None,
             cases: dict[str, dict[str, Any]] | None = None) -> tuple[bool, list[str]]:
    """Whether the case has a reviewed inspection, and every reason not to load the module."""
    if cases is None:
        cases = load_inspections()
    reviewed = cases.get(case_id)
    try:
        found = inspect(data)
    except InspectionError as exc:
        return reviewed is not None, [str(exc)]
    problems = []
    commits = found.pop("commits")
    if source_commit:
        problems += [f"it was built from commit {commit}, not {source_commit.lower()}"
                     for commit in commits if not source_commit.lower().startswith(commit)]
        if not commits:
            problems.append("it does not name the commit it was built from")
    if reviewed is None:
        problems += [f"unknown instruction {word}" for word in found["unknown_instructions"]]
    else:
        for name in sorted(reviewed.keys() | found.keys()):
            problems += _differences(name, reviewed.get(name), found.get(name))
    return reviewed is not None, problems


def _main_inspect(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="user_mode_imports.py --inspect",
                                     description="Inspect a built PSP probe before it is loaded.")
    parser.add_argument("case", help="the campaign case id the PRX was built for")
    parser.add_argument("prx", type=Path)
    parser.add_argument("--source-commit", help="the full commit the PRX must have been built from")
    parser.add_argument("--manifest", type=Path, default=MANIFEST)
    parser.add_argument("--write", action="store_true", help="record this PRX as the reviewed build")
    args = parser.parse_args(argv)
    try:
        data = args.prx.read_bytes()
        cases = load_inspections(args.manifest)
    except (OSError, InspectionError) as exc:
        print(f"PROBE_INSPECTION: {exc}", file=sys.stderr)
        return EXIT_UNREADABLE
    if args.write:
        try:
            cases[args.case] = {name: value for name, value in inspect(data).items() if name != "commits"}
        except InspectionError as exc:
            print(f"PROBE_INSPECTION: REFUSED {args.case}: {exc}", file=sys.stderr)
            return 1
    known, problems = refusals(data, args.case, args.source_commit, cases)
    for problem in problems:
        print(f"PROBE_INSPECTION: REFUSED {args.case}: {problem}", file=sys.stderr)
    if problems:
        return 1
    if args.write:
        _store_inspections(cases, args.manifest)
        print(f"PROBE_INSPECTION: WROTE {args.case}")
        return EXIT_OK
    if not known:
        print(f"PROBE_INSPECTION: NOT_RUN {args.case}: no reviewed build is recorded; see --write",
              file=sys.stderr)
        return 1
    print(f"PROBE_INSPECTION: OK {args.case}")
    return EXIT_OK


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if args[:1] == ["--inspect"]:
        return _main_inspect(args[1:])
    exact: dict[str, frozenset[int]] = {}
    forbidden: set[str] = set()
    only_exact = False
    modules: list[str] = []
    while args:
        arg = args.pop(0)
        if arg == "--only-exact-libraries":
            only_exact = True
            continue
        if arg == "--forbid-library":
            if not args or not args[0] or args[0].startswith("--"):
                print("user-mode import gate: --forbid-library needs LIB", file=sys.stderr)
                return EXIT_UNREADABLE
            forbidden.add(args.pop(0))
            continue
        if arg != "--exact-library":
            modules.append(arg)
            continue
        if not args:
            print("user-mode import gate: --exact-library needs LIB=NID[,NID...]",
                  file=sys.stderr)
            return EXIT_UNREADABLE
        try:
            library, nids = parse_exact_library(args.pop(0))
        except ValueError as exc:
            print(f"user-mode import gate: {exc}", file=sys.stderr)
            return EXIT_UNREADABLE
        if library in exact:
            print(f"user-mode import gate: --exact-library names {library} twice",
                  file=sys.stderr)
            return EXIT_UNREADABLE
        exact[library] = nids
    if not modules:
        print("usage: user_mode_imports.py [--exact-library LIB=NID,...] "
              "[--forbid-library LIB] [--only-exact-libraries] MODULE [MODULE ...]",
              file=sys.stderr)
        return EXIT_UNREADABLE
    if only_exact and not exact:
        print("user-mode import gate: --only-exact-libraries needs at least one --exact-library",
              file=sys.stderr)
        return EXIT_UNREADABLE
    status = EXIT_OK
    for arg in modules:
        try:
            data = Path(arg).read_bytes()
            result = check_module(data, exact, frozenset(forbidden), only_exact)
        except (OSError, ImportTableError) as exc:
            print(f"user-mode import gate: FAILED: {arg}: cannot read import table: {exc}",
                  file=sys.stderr)
            status = max(status, EXIT_UNREADABLE)
            continue
        text = format_result(arg, result)
        if result.passed:
            print(text)
        else:
            print(text, file=sys.stderr)
            status = max(status, EXIT_KERNEL_IMPORT)
    return status


if __name__ == "__main__":
    raise SystemExit(main())
