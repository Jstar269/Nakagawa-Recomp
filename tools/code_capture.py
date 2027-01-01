#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Code a game installs at run time: captures, and their translation (#1933).

Some games copy code into memory the executable reserves (its BSS, or the heap) from their own
data files, then call it. No translation covers that code, so the call is a dispatch miss and the
run stops by name (the PR #118 floor). With ``SR_CODE_CAPTURE=<folder>`` set, the runtime also
writes the bytes around the target to that folder before it stops (src/rt/recomp.c,
``code_capture_note``). This tool reads those files and makes each one an ELF type 0xFFA8
fixed-address overlay, which ``tools/codegen.py --code-capture=PATH`` translates like the overlays
of #1938. A title build can also prove entries in a shared slot (#6296). The translation's
identity is the words it translated, and the runtime binds it at instruction-cache maintenance
only while guest memory holds exactly those words. Different bytes are never bound; a call into
them misses again and writes a capture of its own.

A capture holds bytes of the user's own game. It is private data of the same class as a
decrypted module: it stays in the title's private folder and is never committed or published
(AGENTS.md Section 5). Tests use synthetic captures only.

File format (little-endian), ``code_capture_<target>_<fnv1a64 of the bytes>.nkcap``::

    0   8  magic  b"NKCODE01"
    8   4  load       guest address of the first byte
    12  4  size       number of bytes after the header (a non-zero multiple of 4)
    16  4  target     the address the run called, inside [load, load + size)
    20  4  pc         the guest pc when the run stopped
    24  4  ra         $ra when the run stopped
    28  4  reserved   zero
    32     the bytes

    code_capture.py info CAPTURE...
    code_capture.py translate --out UNIT.c CAPTURE...

A CAPTURE is a file or a folder (every ``*.nkcap`` in it). ``translate`` writes one C translation
unit with the images' bodies and descriptors and ``sr_register_code_captures()``, which registers
them; the native self-test links it. A title build passes the folder to ``codegen.py`` instead.
"""

from __future__ import annotations

import argparse
import struct
import sys
from dataclasses import dataclass, field
from itertools import pairwise
from pathlib import Path

from analyze import FIXED_OVERLAY_ELF_TYPE, _cfg_control_transfer, is_jal_pc_read, jump_target, merge_spans

MAGIC = b"NKCODE01"
HEADER = struct.Struct("<8s6I")
SUFFIX = ".nkcap"
_ELF_HEADER_BYTES = 52
_PROGRAM_HEADER_BYTES = 32
#: Maximum capture file size: 32-byte NKCODE01 header plus 64 MiB PSP main RAM.
MAX_CAPTURE_BYTES = HEADER.size + 64 * 1024 * 1024


class CaptureError(ValueError):
    """A capture file that is not in the documented format."""


@dataclass(frozen=True)
class Capture:
    load: int
    target: int
    pc: int
    ra: int
    data: bytes
    source: str = "<capture>"

    @property
    def end(self):
        return self.load + len(self.data)


@dataclass
class CaptureImage:
    """Captures that agree on the code they share, as one image."""
    load: int
    data: bytearray
    targets: set = field(default_factory=set)
    sources: list = field(default_factory=list)
    slot: tuple | None = None
    calls: set | None = None
    snapshots: list = field(default_factory=list)
    parts: list = field(default_factory=list)  # the captures it was made from

    @property
    def end(self):
        return self.load + len(self.data)

    @property
    def name(self):
        return f"code_capture_{self.load:08x}_{fnv1a64(self.data):016x}"


def fnv1a64(data):
    """FNV-1a, 64-bit; mirrors src/rt/guest_interp.c sr_module_code_fnv1a64 (``codegen.fnv1a64`` is this)."""
    h = 0xCBF29CE484222325
    for byte in data:
        h ^= byte
        h = (h * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


def parse_capture(blob, source="<capture>"):
    blob = bytes(blob)
    if len(blob) > MAX_CAPTURE_BYTES:
        raise CaptureError(f"{source}: exceeds the {MAX_CAPTURE_BYTES}-byte code capture limit")
    if len(blob) < HEADER.size:
        raise CaptureError(f"{source}: shorter than the {HEADER.size}-byte header")
    magic, load, size, target, pc, ra, reserved = HEADER.unpack_from(blob)
    if magic != MAGIC:
        raise CaptureError(f"{source}: not a code capture (magic {magic!r})")
    if reserved != 0:
        raise CaptureError(f"{source}: reserved header word is 0x{reserved:08x}, not zero")
    if size == 0 or size & 3 or load & 3 or target & 3:
        raise CaptureError(f"{source}: load, size or target is not word aligned, or the "
                           "capture is empty")
    if HEADER.size + size != len(blob):
        raise CaptureError(f"{source}: header names 0x{size:x} bytes, the file holds "
                           f"0x{len(blob) - HEADER.size:x}")
    if load + size > 0x100000000:
        raise CaptureError(f"{source}: the window runs past the 32-bit address space")
    if not load <= target < load + size:
        raise CaptureError(f"{source}: target 0x{target:08x} lies outside the window "
                           f"[0x{load:08x},0x{load + size:08x})")
    return Capture(load, target, pc, ra, blob[HEADER.size:], source)


def capture_bytes(capture):
    """The file the runtime writes for ``capture`` (the inverse of ``parse_capture``)."""
    return HEADER.pack(MAGIC, capture.load, len(capture.data), capture.target,
                       capture.pc, capture.ra, 0) + bytes(capture.data)


def capture_file_name(capture):
    return f"code_capture_{capture.target:08x}_{fnv1a64(capture.data):016x}{SUFFIX}"


def read_capture_list(path):
    """One absolute file per line. Never rescan a folder after the cache check."""
    try:
        with Path(path).open(encoding="utf-8") as stream:
            paths = []
            for number, line in enumerate(stream, 1):
                piece = Path(line.removesuffix("\n"))
                if not piece.is_absolute():
                    raise CaptureError(f"{path} needs a full file path on line {number}.")
                if not piece.is_file():
                    raise CaptureError(f"A file is missing or can't be read: {piece}")
                paths.append(piece)
    except (OSError, UnicodeError) as exc:
        raise CaptureError(f"A file is missing or can't be read: {path}") from exc
    if not paths:
        raise CaptureError(f"The capture list {path} is empty.")
    return paths


def capture_paths(paths):
    """Every capture file ``paths`` names, a folder standing for its ``*.nkcap`` files."""
    found = []
    for given in paths:
        path = Path(given)
        if path.is_dir():
            found.extend(sorted(p for p in path.iterdir()
                                if p.suffix.lower() == SUFFIX and p.is_file()))
        elif path.is_file():
            found.append(path)
        else:
            raise CaptureError(f"{given}: no such capture file or folder")
    return found


def _read_capture_bytes(path):
    """Open *path* once and read at most ``MAX_CAPTURE_BYTES``, refusing larger files."""
    limit = MAX_CAPTURE_BYTES
    target = Path(path)
    try:
        with target.open("rb") as handle:
            blob = handle.read(limit + 1)
    except OSError as exc:
        raise CaptureError(f"{target.name}: cannot read capture: {exc}") from exc
    if len(blob) > limit:
        raise CaptureError(f"{target.name}: exceeds the {limit}-byte code capture limit")
    return blob


def read_captures(paths):
    return [parse_capture(_read_capture_bytes(path), path.name) for path in capture_paths(paths)]


def group_captures(captures):
    """The images the captures make, in a fixed order.

    Captures are taken in address order. Each one joins the first image whose window it
    overlaps and agrees with byte for byte over the overlap, which then covers both windows
    and both targets; otherwise it starts an image of its own. Two captures of the same
    address with different bytes therefore stay apart, and their translations swap at run
    time as the bytes in memory change, the way overlays that share an address do."""
    images = []
    for capture in sorted(captures, key=lambda c: (c.load, c.end, c.target, c.data, c.source)):
        for image in images:
            lo, hi = max(image.load, capture.load), min(image.end, capture.end)
            if lo >= hi:
                continue
            if image.data[lo - image.load:hi - image.load] != capture.data[lo - capture.load:
                                                                          hi - capture.load]:
                continue
            # Captures arrive in ascending load order and an image starts at its first
            # capture's load, so a joining capture never starts before the image.
            if capture.end > image.end:
                image.data.extend(capture.data[image.end - capture.load:])
            break
        else:
            image = CaptureImage(capture.load, bytearray(capture.data))
            images.append(image)
        image.targets.add(capture.target)
        image.sources.append(capture.source)
        image.parts.append(capture)
    return images


def capture_slots(elf):
    """The byte-free PT_NULL headers in #6296 share starts. Keep the largest extent."""
    ends = {}
    for segment in elf.segments:
        lo = segment["vaddr"]
        hi = lo + segment["memsz"]
        if (segment["type"] == 0 and not segment["filesz"] and not (lo | hi) & 3
                and 0x08000000 <= lo < hi <= 0x0C000000):
            ends[lo] = max(hi, ends.get(lo, 0))
    return sorted(ends.items())


def planned_images(captures, elf, covered):
    """Only a traced transfer can identify a gap between loads as a place for code."""
    images = group_captures(captures)
    if not images:
        return images
    slots = capture_slots(elf)
    loads = merge_spans(((s["vaddr"], s["vaddr"] + s["memsz"]) for s in elf.segments
                         if s["type"] == 1), drop_empty=True)
    gaps = [(left[1], right[0]) for left, right in pairwise(loads)]
    if not slots and not gaps:
        return images
    calls = set()
    for pc in covered:
        raw = elf.read_at_vaddr(pc, 4)
        if raw and len(raw) == 4:
            word = int.from_bytes(raw, "little")
            if word >> 26 in (2, 3) and not is_jal_pc_read(pc, word):
                prev = elf.read_at_vaddr(pc - 4, 4) if pc - 4 in covered else None
                if prev and _cfg_control_transfer(int.from_bytes(prev, "little")):
                    continue
                calls.add(jump_target(pc, word))
    for image in images:
        for lo, hi in slots + gaps:
            if lo <= image.load and image.end <= hi:
                targets = {a for a in calls if image.load <= a < image.end}
                if targets or (lo, hi) in slots:
                    image.slot = (lo, hi)
                    image.calls = targets
                break
    return images


def join_code(left, right, spans):
    """Keep one copy of the data only if both snapshots agree on every shared code word."""
    if left.slot is None or left.slot != right.slot or left.end <= right.load:
        return None
    # A later capture may prove code where the first two saw only data.
    snapshots = left.snapshots or [left]
    for previous in snapshots:
        for start, end in spans:
            lo, hi = max(start, right.load), min(end, previous.end, right.end)
            if lo < hi and (previous.data[lo - previous.load:hi - previous.load]
                            != right.data[lo - right.load:hi - right.load]):
                return None
    return CaptureImage(left.load, left.data + right.data[left.end - right.load:],
                        left.targets | right.targets, left.sources + right.sources,
                        left.slot, left.calls | right.calls, snapshots + [right],
                        left.parts + right.parts)


def partial_images(image, spans):
    """The captures that did not hold all of ``spans``, the image's code, each on its own.

    An image binds only while memory holds all of its code. A capture whose window ends before
    that code does says nothing about the rest, so the moment it was made in may never hold it,
    and a call that worked before the longer capture was added would stop. These images have no
    ``sources``: their captures are counted with the whole image."""
    found = {}
    for part in image.parts:
        if all(part.load <= start and end <= part.end for start, end in spans):
            continue
        partial = found.setdefault((part.load, part.data), CaptureImage(
            part.load, bytearray(part.data), slot=image.slot,
            calls=None if image.calls is None else {a for a in image.calls if part.load <= a < part.end}))
        partial.targets.add(part.target)
    return list(found.values())


def image_overlay_elf(image):
    """An ELF type 0xFFA8 overlay of ``image``: one PT_LOAD at its load address, no entry."""
    data = bytes(image.data)
    offset = _ELF_HEADER_BYTES + _PROGRAM_HEADER_BYTES
    header = (b"\x7fELF\x01\x01\x01" + bytes(9)
              + struct.pack("<HHIIIIIHHHHHH", FIXED_OVERLAY_ELF_TYPE, 8, 1, 0,
                            _ELF_HEADER_BYTES, 0, 0, _ELF_HEADER_BYTES,
                            _PROGRAM_HEADER_BYTES, 1, 40, 0, 0))
    program = struct.pack("<8I", 1, offset, image.load, image.load, len(data), len(data), 5, 4)
    return header + program + data


def translate_images(images, profile=None, cfg_gate=False, first_index=0):
    """Each image's ``codegen.RuntimeModuleTranslation``, or an int exit status."""
    import codegen
    modules = []
    for offset, image in enumerate(images):
        module = codegen.translate_code_capture(first_index + offset, image, profile=profile,
                                                cfg_gate=cfg_gate)
        if isinstance(module, int):
            return module
        modules.append(module)
    return modules


def unit_text(modules):
    """One C translation unit holding ``modules``' bodies and descriptors, registered by
    ``sr_register_code_captures()``."""
    import codegen
    lines = [
        "/* Generated by tools/code_capture.py. Do not edit by hand. */",
        '#include "recomp.h"',
        "#include <math.h>",
        "#include <string.h>",
        "#include <stdio.h>",
        "",
        "#ifndef SR_CPUSTATE_ABI_VERSION",
        '#error "generated functions require SR_CPUSTATE_ABI_VERSION"',
        f"#elif SR_CPUSTATE_ABI_VERSION != {codegen.CPU_STATE_ABI_VERSION}u",
        f'#error "generated functions require CpuState ABI version '
        f'{codegen.CPU_STATE_ABI_VERSION}u"',
        "#endif",
        "",
        "void sr_register_code_captures(void);",
    ]
    for module in modules:
        lines.append(f"extern uint32_t {module.base_symbol};")
        lines.extend(f"void {module.prefix}_{a:08x}(CpuState *s);" for a, _ in module.functions)
    lines.append("")
    for module in modules:
        lines.extend(str(text) + "\n" for text in module.texts)
    for module in modules:
        lines.extend(codegen.runtime_module_descriptor_lines(module))
    lines.append("void sr_register_code_captures(void) {")
    lines.extend(f"    sr_module_code_register(&sr_m{module.index}_code);" for module in modules)
    lines.append("}")
    return "\n".join(lines) + "\n"


def _info(ns):
    for image in group_captures(read_captures(ns.captures)):
        targets = ",".join(f"0x{t:08x}" for t in sorted(image.targets))
        print(f"{image.name} [0x{image.load:08x},0x{image.end:08x}) targets={targets} "
              f"captures={len(image.sources)}")
    return 0


def _translate(ns):
    images = group_captures(read_captures(ns.captures))
    if not images:
        sys.stderr.write("code_capture: no captures to translate\n")
        return 2
    modules = translate_images(images)
    if isinstance(modules, int):
        return modules
    Path(ns.out).write_text(unit_text(modules), encoding="ascii", newline="\n")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    info = sub.add_parser("info", help="list the images the captures make")
    info.add_argument("captures", nargs="+", metavar="CAPTURE")
    info.set_defaults(run=_info)
    translate = sub.add_parser("translate", help="write one C unit translating the captures")
    translate.add_argument("--out", required=True, metavar="UNIT.c")
    translate.add_argument("captures", nargs="+", metavar="CAPTURE")
    translate.set_defaults(run=_translate)
    ns = parser.parse_args(argv)
    try:
        return ns.run(ns)
    except CaptureError as exc:
        sys.stderr.write(f"code_capture: {exc}\n")
        return 2


if __name__ == "__main__":
    sys.exit(main())
