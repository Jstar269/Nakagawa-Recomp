# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Generate and qualify the source-owned PSP display smoke guest.

The committed fixture is this recipe, not a binary.  It deterministically emits
a small ELF32 PSP PRX/``~PSP`` pair into the ignored build tree.  Unlike
``tests/fixtures/production_smoke``, whose guest proves the AOT/interpreter seam with
a sentinel word, this guest proves the *presentation* path: it submits one
source-owned GE list, fills the PSP framebuffer with a moving pattern, hands
the buffer to ``sceDisplaySetFrameBuf`` and waits for vblank once per frame.

That exercises the production chain the compute fixtures never touch --
``sceGeListEnQueue`` -> GE command walk and ``sceDisplaySetFrameBuf`` -> display
latch -> vblank -> ``gui_present`` -- with no external toolchain, no retail
disc, and no private input.  The guest is
hand-assembled MIPS here for exactly the reason ``production_smoke`` is: the
fixture must build on any host in CI, and a PSPDEV toolchain is an external
input this repository does not require.

Headless (``run``) the gate asserts the guest-visible framebuffer word that the
final frame must have written, so the pattern is proven without a window.  With
``--gui`` the same image renders to the SDL3/Vulkan presenter, which is what
makes this fixture the first public-scope artifact the native player can launch
and show.

Guest program
-------------
::

    list = [GE_PRIM(type=0, vertices=0), GE_FINISH, GE_END]
    sceGeListEnQueue(list, stall=0, callback=0, callback_arg=0)
    frame = 0
    do {
        for (i = 0; i < 512 * 272; i++)
            vram[i] = colour((i >> 4) + frame);
        sceDisplaySetFrameBuf(0x04000000, 512, PSP_DISPLAY_PIXEL_FORMAT_8888, 1);
        sceDisplayWaitVblankStart();
    } while (++frame < FRAMES);

``colour(v)`` packs ``v`` into an ABGR8888 word. The index is the linear pixel
number, so the output is horizontal striping that shifts by one band per frame.
The flight gate checks every displayed RGB pixel against the stripe pattern
for the first frame accepted by the host presenter. The recording-only guest
uses the same stripe pattern and alternates two VRAM surfaces. It advances its
drawing address only after requesting the completed surface and waiting for the
VBLANK latch.
"""

from __future__ import annotations

import argparse
from collections import Counter
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
import ctypes
import hashlib
import json
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from typing import NamedTuple
import zlib


ROOT = Path(__file__).resolve().parents[3]

BASE = 0x08810000
ENTRY = BASE

# Build artifacts are named after the catalog title id because that is the only
# shape src/core/nk_launch.c probes for. Keep this equal to the Makefile's
# DISPLAY_SMOKE_NAME and to the "id" in assets/titles/display-smoke.json.
ARTIFACT_STEM = "display-smoke-v1"
TITLE_ID = ARTIFACT_STEM
DISPLAY_DISC_ID = "TEST00006"
DISPLAY_TITLE = "Nakagawa Display Smoke Fixture"

# Guest text layout. The entry body occupies [0, TEXT_SECTION_SIZE); three
# import stubs form the .sceStub.text section at STUB_OFFSET.
TEXT_SECTION_SIZE = 0xD8
STUB_OFFSET = 0xE0
SETFB_STUB = STUB_OFFSET
VBLANK_STUB = STUB_OFFSET + 8
GE_LIST_ENQUEUE_STUB = STUB_OFFSET + 16
TEXT_FILE_SIZE = 0x100

# Guest data layout, mirroring the PSP module-info/import-table shape.
DATA_VADDR = 0x1000
MODULE_INFO_SIZE = 52
LIBRARY_NAME_OFFSET = 0x34
LIBSTUB_OFFSET = 0x50
GE_LIBRARY_NAME_OFFSET = 0x40
GE_LIBSTUB_OFFSET = 0x64
LIBSTUB_END_OFFSET = 0x78
NID_TABLE_OFFSET = 0x78
GE_NID_TABLE_OFFSET = 0x80
DATA_FILE_SIZE = 0x84
DATA_MEMORY_SIZE = 0x90
BSS_SIZE = DATA_MEMORY_SIZE - DATA_FILE_SIZE

TEXT_FILE_OFFSET = 0x100
DATA_FILE_OFFSET = 0x200

LIBRARY = "sceDisplay"
GE_LIBRARY = "sceGe_user"
NID_SET_FRAME_BUF = 0x289D82FE
NID_WAIT_VBLANK_START = 0x984C27E7
NID_GE_LIST_ENQUEUE = 0xAB49E76A
NIDS = (NID_SET_FRAME_BUF, NID_WAIT_VBLANK_START, NID_GE_LIST_ENQUEUE)

# Presentation parameters. Stride must be a multiple of 64 and the format must
# be 0..3; src/rt/hle.c rejects anything else, which is part of what the gate
# proves is being honoured.
FRAMEBUFFER = 0x04000000
BACK_BUFFER = 0x04100000
GE_LIST = 0x08900000
STRIDE = 512
PIXEL_FORMAT = 3  # PSP_DISPLAY_PIXEL_FORMAT_8888
DISPLAY_WIDTH = 480
DISPLAY_HEIGHT = 272
PIXELS = STRIDE * DISPLAY_HEIGHT
DEFAULT_FRAMES = 240

# The cheats-base0 route (#2639) builds this guest a second time with its image at 0, the way a
# title manifest with "base": 0 has its image loaded, and runs it with a CWCheat file. Keep the
# stem equal to the Makefile's DISPLAY_SMOKE_BASE0_NAME.
BASE0_ARTIFACT_STEM = "display-smoke-base0"
# The address a CWCheat line's 28-bit offset counts from (NK_CHEATS_ADDRESS_BASE in
# src/core/nk_cheats.h), and where a PSP loads a relocatable main module, which is where a cheat
# written for the game counts its image from (CHEATS_PSP_IMAGE_BASE in src/rt/cheats.c).
CWCHEAT_ADDRESS_BASE = 0x08800000
PSP_IMAGE_BASE = 0x08804000
IMAGE_SIZE = DATA_VADDR + DATA_MEMORY_SIZE
# A PSP address that is user memory and no part of the guest's image.
CHEATS_OUTSIDE_IMAGE = 0x09000000

# The timing-package route (#3946) builds this guest once more with a synthetic timing package
# (category timing_frame_presentation) and runs the full runtime with the package switched on and
# off. Keep the stem equal to the Makefile's DISPLAY_SMOKE_TIMING_NAME.
TIMING_ARTIFACT_STEM = "display-smoke-timing"
TIMING_PACKAGE_ID = "display-smoke.timing.synthetic"
# The package's one site: the guest's frame-count compare (slti t9, s0, FRAMES in _entry_words).
# Its transform halves the immediate, so a run with the package on ends after half the frames.
TIMING_SITE_OFFSET = 0xBC
# A valid Ace line with Ace on, in the form the runtime writes it back (ace_format in src/rt/ace.c),
# so the bundle's stamp is this text: Ace with a timing package is the launcher's normal enhanced pairing.
TIMING_ACE_LINE = "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off"
# SR_HEADLESS_ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE in src/rt/recomp.h.
ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE = 43

_HOST_PRESENT_SUBMITTED_RE = re.compile(
    r"^HOST_PRESENT_SUBMITTED f=\d+ buf=0x[0-9a-fA-F]{8} "
    r"fmt=[0-3] stride=\d+$"
)
_OFFSCREEN_FRAME_PRESENT_RE = re.compile(
    r"^BOOT_EVENT phase=frame_present backend=offscreen frame=\d+"
    r"(?: t_ns=\d+)?$"
)

R_MIPS_NONE = 0
R_MIPS_32 = 2
R_MIPS_26 = 4
R_MIPS_HI16 = 5
R_MIPS_LO16 = 6
SHT_PRX_RELOC = 0x700000A0

# Register numbers used by the hand-assembled guest.
ZERO, A0, A1, A2, A3 = 0, 4, 5, 6, 7
T0, T1, T2, T3, T4, T5, T6, T7 = 8, 9, 10, 11, 12, 13, 14, 15
S0, S1, T8, T9, SP, RA = 16, 17, 24, 25, 29, 31


def _r(rs: int, rt: int, rd: int, shift: int, function: int) -> int:
    return (
        ((rs & 31) << 21)
        | ((rt & 31) << 16)
        | ((rd & 31) << 11)
        | ((shift & 31) << 6)
        | (function & 63)
    )


def _i(opcode: int, rs: int, rt: int, immediate: int) -> int:
    return (
        ((opcode & 63) << 26)
        | ((rs & 31) << 21)
        | ((rt & 31) << 16)
        | (immediate & 0xFFFF)
    )


def _j(opcode: int, target: int) -> int:
    return ((opcode & 63) << 26) | ((target >> 2) & 0x03FFFFFF)


def _words(values: list[int]) -> bytes:
    return struct.pack(f"<{len(values)}I", *values)


def relocation_info(relocation_type: int, offset_segment: int, target_segment: int) -> int:
    return relocation_type | (offset_segment << 8) | (target_segment << 16)


def expected_colour(value: int) -> int:
    """The ABGR8888 word the guest stores for a band index.

    Kept in Python so the gate asserts the same arithmetic the MIPS performs
    rather than a copied constant.
    """
    red = value & 0xFF
    green = red ^ 0xFF
    blue = (red << 1) & 0xFF
    return 0xFF000000 | (blue << 16) | (green << 8) | red


def final_frame_first_pixel(frames: int) -> int:
    """Framebuffer word at 0x04000000 once the last frame has been drawn."""
    return expected_colour(frames - 1)


def _expected_present_pixels(frame: int) -> bytes:
    """Build expected RGB bytes from one frame of the guest stripe pattern."""
    frame &= 0xFF
    pixels = bytearray(DISPLAY_WIDTH * DISPLAY_HEIGHT * 3)
    cursor = 0
    for y in range(DISPLAY_HEIGHT):
        for x in range(DISPLAY_WIDTH):
            word = expected_colour(((y * STRIDE + x) >> 4) + frame)
            pixels[cursor] = word & 0xFF
            pixels[cursor + 1] = (word >> 8) & 0xFF
            pixels[cursor + 2] = (word >> 16) & 0xFF
            cursor += 3
    return bytes(pixels)


def _require_exact_vram_frame(data: bytes, label: str) -> int:
    """Require a VRAM dump's framebuffer (offset 0, ABGR8888, stride STRIDE) to be exactly one
    guest frame of the stripe pattern, the one its first pixel names; return that frame."""
    frame = data[0]
    row_bytes = STRIDE * 4
    if len(data) < row_bytes * DISPLAY_HEIGHT:
        raise RuntimeError(f"{label} is {len(data)} bytes, smaller than the framebuffer")
    for y in range(DISPLAY_HEIGHT):
        expected = b"".join(
            expected_colour(((y * STRIDE + x) >> 4) + frame).to_bytes(4, "little")
            for x in range(DISPLAY_WIDTH)
        )
        if data[y * row_bytes:y * row_bytes + DISPLAY_WIDTH * 4] != expected:
            raise RuntimeError(f"{label}: framebuffer row {y} is not guest frame {frame}")
    return frame


def _present_pixels(path: Path, label: str) -> bytes:
    """Read a submitted picture in PSP-sized P6 RGB."""
    try:
        data = path.read_bytes()
    except OSError as exc:
        raise RuntimeError(f"{label} has no readable first-frame PPM at {path}") from exc

    header = f"P6\n{DISPLAY_WIDTH} {DISPLAY_HEIGHT}\n255\n".encode("ascii")
    if not data.startswith(header):
        raise RuntimeError(f"{label} first-frame PPM has an unexpected header")
    actual = data[len(header):]
    expected_length = DISPLAY_WIDTH * DISPLAY_HEIGHT * 3
    if len(actual) != expected_length:
        raise RuntimeError(
            f"{label} first-frame PPM has {len(actual)} pixel bytes; expected {expected_length}"
        )

    return actual


def _require_exact_present_pixels(path: Path, frames: int, label: str) -> int:
    """Require every captured pixel to match one complete guest frame."""
    actual = _present_pixels(path, label)
    frame = actual[0]
    if frames <= 256 and frame >= frames:
        raise RuntimeError(
            f"{label} first-frame PPM encodes frame {frame}, outside the {frames}-frame guest run"
        )
    expected = _expected_present_pixels(frame)
    for byte_index, (got, want) in enumerate(zip(actual, expected, strict=True)):
        if got != want:
            pixel_index = byte_index // 3
            x = pixel_index % DISPLAY_WIDTH
            y = pixel_index // DISPLAY_WIDTH
            component = "RGB"[byte_index % 3]
            raise RuntimeError(
                f"{label} presented pixel ({x},{y}) {component} mismatch in frame {frame}: "
                f"got=0x{got:02x} expected=0x{want:02x}"
            )
    return frame


def _entry_words(frames: int, double_buffer: bool = False) -> list[int]:
    """The guest submits a GE list, then fills and presents each frame."""
    if not 1 <= frames <= 0x7FFF:
        raise ValueError(f"frame count {frames} does not fit a signed 16-bit immediate")
    words = [
        # prologue
        _i(0x09, SP, SP, -32),           # 0x00 addiu sp, sp, -32
        _i(0x2B, SP, RA, 28),            # 0x04 sw ra, 28(sp)
        _i(0x2B, SP, S0, 24),            # 0x08 sw s0, 24(sp)
        _r(ZERO, ZERO, S0, 0, 0x21),     # 0x0C addu s0, zero, zero   (frame = 0)
        # ge_list_setup (0x10): one no-vertex PRIM, FINISH, END.
        _i(0x0F, ZERO, T0, GE_LIST >> 16),  # 0x10 lui t0, 0x0890 (GE list)
        _i(0x0F, ZERO, T1, 0x0400),      # 0x14 lui t1, 0x0400 (PRIM type 0, count 0)
        _i(0x2B, T0, T1, 0),             # 0x18 sw t1, 0(t0)
        _i(0x0F, ZERO, T1, 0x0F00),      # 0x1C lui t1, 0x0f00 (FINISH)
        _i(0x2B, T0, T1, 4),             # 0x20 sw t1, 4(t0)
        _i(0x0F, ZERO, T1, 0x0C00),      # 0x24 lui t1, 0x0c00 (END)
        _i(0x2B, T0, T1, 8),             # 0x28 sw t1, 8(t0)
        _r(ZERO, T0, A0, 0, 0x21),       # 0x2C addu a0, t0, zero
        _r(ZERO, ZERO, A1, 0, 0x21),     # 0x30 addu a1, zero, zero
        _r(ZERO, ZERO, A2, 0, 0x21),     # 0x34 addu a2, zero, zero
        _r(ZERO, ZERO, A3, 0, 0x21),     # 0x38 addu a3, zero, zero
        _j(0x03, GE_LIST_ENQUEUE_STUB),  # 0x3C jal sceGeListEnQueue
        0,                               # 0x40 nop (delay slot)
        # frame_loop (0x44)
        _i(0x0F, ZERO, T0, 0x0400),      # 0x44 lui t0, 0x0400 (vram cursor)
        _r(ZERO, ZERO, T1, 0, 0x21),     # 0x48 addu t1, zero, zero (i = 0)
        _i(0x0F, ZERO, T2, PIXELS >> 16),  # 0x4C lui t2, hi(PIXELS)
        _i(0x0D, T2, T2, PIXELS & 0xFFFF),  # 0x50 ori t2, t2, lo(PIXELS)
        # pixel_loop (0x54)
        _r(ZERO, T1, T3, 4, 0x02),       # 0x54 srl t3, t1, 4
        _r(T3, S0, T3, 0, 0x21),         # 0x58 addu t3, t3, s0
        _i(0x0C, T3, T3, 0xFF),          # 0x5C andi t3, t3, 0xFF (red)
        _i(0x0E, T3, T4, 0xFF),          # 0x60 xori t4, t3, 0xFF (green)
        _r(ZERO, T3, T5, 1, 0x00),       # 0x64 sll t5, t3, 1
        _i(0x0C, T5, T5, 0xFF),          # 0x68 andi t5, t5, 0xFF (blue)
        _r(ZERO, T5, T6, 16, 0x00),      # 0x6C sll t6, t5, 16
        _r(ZERO, T4, T7, 8, 0x00),       # 0x70 sll t7, t4, 8
        _r(T6, T7, T6, 0, 0x25),         # 0x74 or t6, t6, t7
        _r(T6, T3, T6, 0, 0x25),         # 0x78 or t6, t6, t3
        _i(0x0F, ZERO, T8, 0xFF00),      # 0x7C lui t8, 0xFF00 (alpha)
        _r(T6, T8, T6, 0, 0x25),         # 0x80 or t6, t6, t8
        _i(0x2B, T0, T6, 0),             # 0x84 sw t6, 0(t0)
        _i(0x09, T0, T0, 4),             # 0x88 addiu t0, t0, 4
        _i(0x09, T1, T1, 1),             # 0x8C addiu t1, t1, 1
        _i(0x05, T1, T2, -16),           # 0x90 bne t1, t2, pixel_loop
        0,                               # 0x94 nop (delay slot)
        # present
        _i(0x0F, ZERO, A0, FRAMEBUFFER >> 16),  # 0x98 lui a0, 0x0400
        _i(0x09, ZERO, A1, STRIDE),      # 0x9C addiu a1, zero, 512
        _i(0x09, ZERO, A2, PIXEL_FORMAT),  # 0xA0 addiu a2, zero, 3
        _i(0x09, ZERO, A3, 1),           # 0xA4 addiu a3, zero, 1 (sync = 1)
        _j(0x03, SETFB_STUB),            # 0xA8 jal sceDisplaySetFrameBuf
        0,                               # 0xAC nop (delay slot)
        _j(0x03, VBLANK_STUB),           # 0xB0 jal sceDisplayWaitVblankStart
        0,                               # 0xB4 nop (delay slot)
        _i(0x09, S0, S0, 1),             # 0xB8 addiu s0, s0, 1
        _i(0x0A, S0, T9, frames),        # 0xBC slti t9, s0, FRAMES
        _i(0x05, T9, ZERO, -32),         # 0xC0 bne t9, zero, frame_loop
        0,                               # 0xC4 nop (delay slot)
        # epilogue
        _i(0x23, SP, RA, 28),            # 0xC8 lw ra, 28(sp)
        _i(0x23, SP, S0, 24),            # 0xCC lw s0, 24(sp)
        _r(RA, 0, 0, 0, 0x08),           # 0xD0 jr ra
        _i(0x09, SP, SP, 32),            # 0xD4 addiu sp, sp, 32 (delay slot)
    ]
    if double_buffer:
        # Preserve S1 in the GE call's delay slot. Its upper address half
        # supplies both the drawing cursor and the completed display address.
        # The wait's delay slot selects the other surface for the next frame.
        words[0x40 // 4] = _i(0x2B, SP, S1, 20)
        words[0x44 // 4] = _r(ZERO, S1, T0, 16, 0x00)
        words[0x98 // 4] = _r(ZERO, S1, A0, 16, 0x00)
        words[0xB4 // 4] = _i(0x0E, S1, S1, (FRAMEBUFFER ^ BACK_BUFFER) >> 16)
        words.insert(0xD0 // 4, _i(0x23, SP, S1, 20))
        words.insert(0x44 // 4, _i(0x09, ZERO, S1, FRAMEBUFFER >> 16))
    return words


def _import_calls(double_buffer: bool) -> tuple[tuple[int, int, str], ...]:
    offset = 4 if double_buffer else 0
    return ((0x3C, GE_LIST_ENQUEUE_STUB, "sceGeListEnQueue"),
            (0xA8 + offset, SETFB_STUB, "sceDisplaySetFrameBuf"),
            (0xB0 + offset, VBLANK_STUB, "sceDisplayWaitVblankStart"))


def relocation_records(double_buffer: bool = False) -> list[tuple[int, int]]:
    """The ordered PSP type-A relocation table.

    Segment 0 is .text, segment 1 is .data. The three R_MIPS_26 records rebase the
    calls to the import stubs; the R_MIPS_32 records rebase the module-info and
    import-table pointers. The stub-table pointer is the only data word that
    targets the text segment.
    """
    return [
        *((offset, relocation_info(R_MIPS_26, 0, 0)) for offset, _, _ in _import_calls(double_buffer)),
        (0x2C, relocation_info(R_MIPS_32, 1, 1)),  # module libstub
        (0x30, relocation_info(R_MIPS_32, 1, 1)),  # module libstubend
        (0x50, relocation_info(R_MIPS_32, 1, 1)),  # display library name
        (0x5C, relocation_info(R_MIPS_32, 1, 1)),  # display NID table
        (0x60, relocation_info(R_MIPS_32, 1, 0)),  # display import stubs (into .text)
        (0x64, relocation_info(R_MIPS_32, 1, 1)),  # GE library name
        (0x70, relocation_info(R_MIPS_32, 1, 1)),  # GE NID table
        (0x74, relocation_info(R_MIPS_32, 1, 0)),  # GE import stub (into .text)
    ]


def _entry_size(double_buffer: bool) -> int:
    return TEXT_SECTION_SIZE + (8 if double_buffer else 0)


def build_text_segment(frames: int, double_buffer: bool = False) -> bytes:
    entry = _entry_words(frames, double_buffer)
    if len(entry) * 4 != _entry_size(double_buffer) or len(entry) * 4 > STUB_OFFSET:
        raise AssertionError("entry body does not fit the declared .text before the import stubs")
    text = bytearray(TEXT_FILE_SIZE)
    text[0 : len(entry) * 4] = _words(entry)
    # Three 8-byte import slots: the recompiler pairs each with its NID and routes
    # the call to the HLE handler, so the syscall word is never executed.
    text[STUB_OFFSET : STUB_OFFSET + 24] = _words(
        [0x03E00008, 0x0000000C] * len(NIDS)
    )
    return bytes(text)


def build_data_segment() -> bytes:
    data = bytearray(DATA_FILE_SIZE)
    module_name = b"display-smoke-v1"
    library_name = LIBRARY.encode("ascii") + b"\0"
    ge_library_name = GE_LIBRARY.encode("ascii") + b"\0"
    data[0:MODULE_INFO_SIZE] = struct.pack(
        "<HH28s5I",
        0,
        0x0100,
        module_name + b"\0" * (28 - len(module_name)),
        0,
        0,
        0,
        LIBSTUB_OFFSET,
        LIBSTUB_END_OFFSET,
    )
    if len(library_name) > LIBSTUB_OFFSET - LIBRARY_NAME_OFFSET:
        raise AssertionError("library name no longer fits the fixed layout")
    if len(ge_library_name) > GE_LIBSTUB_OFFSET - GE_LIBRARY_NAME_OFFSET:
        raise AssertionError("GE library name no longer fits the fixed layout")
    data[LIBRARY_NAME_OFFSET : LIBRARY_NAME_OFFSET + len(library_name)] = library_name
    data[GE_LIBRARY_NAME_OFFSET : GE_LIBRARY_NAME_OFFSET + len(ge_library_name)] = ge_library_name
    data[LIBSTUB_OFFSET : LIBSTUB_OFFSET + 20] = struct.pack(
        "<IHHBBHII",
        LIBRARY_NAME_OFFSET,
        0x0101,
        0x0009,
        5,
        0,
        2,
        NID_TABLE_OFFSET,
        STUB_OFFSET,
    )
    data[GE_LIBSTUB_OFFSET : GE_LIBSTUB_OFFSET + 20] = struct.pack(
        "<IHHBBHII",
        GE_LIBRARY_NAME_OFFSET,
        0x0101,
        0x0009,
        5,
        0,
        1,
        GE_NID_TABLE_OFFSET,
        GE_LIST_ENQUEUE_STUB,
    )
    struct.pack_into("<2I", data, NID_TABLE_OFFSET, *NIDS[:2])
    struct.pack_into("<I", data, GE_NID_TABLE_OFFSET, NID_GE_LIST_ENQUEUE)
    return bytes(data)


class _PrxSection(NamedTuple):
    """One section of a guest's data segment: its name, type, flags and extent. Not a dataclass: the
    loaders of this file do not put it in sys.modules, which one needs before Python 3.15."""

    name: str
    kind: int
    flags: int
    offset: int
    size: int
    alignment: int


def _link_prx(text: bytes, code_size: int, stub_offset: int, stub_size: int, data: bytes, data_memory_size: int,
              data_sections: tuple[_PrxSection, ...], relocations: list[tuple[int, int]],
              data_file_offset: int = DATA_FILE_OFFSET, data_vaddr: int = DATA_VADDR,
              more_section_names: bytes = b"", module_info_offset: int = 0) -> bytes:
    """A two-segment ET_SCE_PRX: .text with the import stubs behind it, then the data segment."""
    relocation_bytes = b"".join(struct.pack("<II", *record) for record in relocations)
    relocation_file_offset = data_file_offset + len(data)
    section_names = (
        b"\0.text\0.sceStub.text\0.rodata.sceModuleInfo\0.rodata\0.lib.stub\0"
        b".rodata.sceNid\0.data\0.reloc.sceModuleInfo\0.bss\0.shstrtab\0"
    ) + more_section_names

    shstr_offset = relocation_file_offset + len(relocation_bytes)
    section_table_offset = (shstr_offset + len(section_names) + 3) & ~3
    section_count = 6 + len(data_sections)

    ident = b"\x7fELF" + bytes([1, 1, 1, 0]) + b"\0" * 8
    elf_header = ident + struct.pack(
        "<HHIIIIIHHHHHH",
        0xFFA0,                         # ET_SCE_PRX
        8,                              # EM_MIPS
        1,
        0,                              # entry, rebased by the loader
        52,
        section_table_offset,
        0x10,
        52,
        32,
        2,
        40,
        section_count,
        section_count - 1,
    )
    program_headers = struct.pack(
        "<8I", 1, TEXT_FILE_OFFSET, 0, module_info_offset, len(text), len(text), 5, 0x1000,
    ) + struct.pack(
        "<8I", 1, data_file_offset, data_vaddr, data_vaddr, len(data), data_memory_size, 6, 0x1000,
    )

    def section(name: str, section_type: int, flags: int, address: int, offset: int, size: int,
                alignment: int, entry_size: int = 0) -> bytes:
        return struct.pack("<10I", section_names.index(name.encode("ascii")), section_type, flags, address, offset, size, 0, 0,
                           alignment, entry_size)

    sections = b"".join([
        struct.pack("<10I", *([0] * 10)),
        section(".text", 1, 6, 0, TEXT_FILE_OFFSET, code_size, 4),
        section(".sceStub.text", 1, 6, stub_offset, TEXT_FILE_OFFSET + stub_offset, stub_size, 4),
        *(section(entry.name, entry.kind, entry.flags, data_vaddr + entry.offset, data_file_offset + entry.offset,
                  entry.size, entry.alignment) for entry in data_sections),
        section(".reloc.sceModuleInfo", SHT_PRX_RELOC, 0, 0, relocation_file_offset, len(relocation_bytes), 4, 8),
        section(".bss", 8, 3, data_vaddr + len(data), data_file_offset + len(data),
                data_memory_size - len(data), 16),
        section(".shstrtab", 3, 0, 0, shstr_offset, len(section_names), 1),
    ])

    blob = bytearray(section_table_offset + section_count * 40)
    for offset, part in ((0, elf_header), (52, program_headers), (TEXT_FILE_OFFSET, text), (data_file_offset, data),
                         (relocation_file_offset, relocation_bytes), (shstr_offset, section_names),
                         (section_table_offset, sections)):
        blob[offset : offset + len(part)] = part
    return bytes(blob)


def build_prx(frames: int = DEFAULT_FRAMES, double_buffer: bool = False) -> bytes:
    nid_end = NID_TABLE_OFFSET + len(NIDS) * 4
    return _link_prx(
        build_text_segment(frames, double_buffer), _entry_size(double_buffer), STUB_OFFSET, len(NIDS) * 8,
        build_data_segment(), DATA_MEMORY_SIZE,
        (
            _PrxSection(".rodata.sceModuleInfo", 1, 2, 0, MODULE_INFO_SIZE, 4),
            _PrxSection(".rodata", 1, 2, LIBRARY_NAME_OFFSET, LIBSTUB_OFFSET - LIBRARY_NAME_OFFSET, 1),
            _PrxSection(".lib.stub", 1, 2, LIBSTUB_OFFSET, LIBSTUB_END_OFFSET - LIBSTUB_OFFSET, 4),
            _PrxSection(".rodata.sceNid", 1, 2, NID_TABLE_OFFSET, len(NIDS) * 4, 4),
            _PrxSection(".data", 1, 3, nid_end, DATA_FILE_SIZE - nid_end, 4),
        ),
        relocation_records(double_buffer),
    )


def build_psp_header() -> bytes:
    header = bytearray(0x80)
    header[:4] = b"~PSP"
    header[0x27] = 2
    struct.pack_into("<I", header, 0x38, BSS_SIZE)
    struct.pack_into("<4I", header, 0x54, TEXT_FILE_SIZE, DATA_MEMORY_SIZE, 0, 0)
    return bytes(header)


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_if_changed(path: Path, data: bytes) -> bool:
    if path.exists() and path.read_bytes() == data:
        return False
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return True


def evidence_failure(
    evidence: str, required: tuple[str, ...], forbidden: tuple[str, ...]
) -> str | None:
    """Describe how `evidence` misses the gate's contract, or None when it holds.

    Every runtime/player gate in this recipe asks the same two questions of the
    text it captured -- did the lifecycle prove itself, and did it stay clear of
    the forbidden markers?  Keeping the judgement here means a new gate cannot
    quietly check only one half of it, and the caller decides how much evidence to
    echo before it fails.
    """
    missing = [marker for marker in required if marker not in evidence]
    if missing:
        return "omits: " + ", ".join(missing)
    present = [marker for marker in forbidden if marker in evidence]
    if present:
        return "contains: " + ", ".join(present)
    return None


def _iso_dir_record(identifier: bytes, lba: int, size: int,
                    is_directory: bool) -> bytes:
    """Build one bounded ISO-9660 record for the synthetic launch disc."""
    record_size = 33 + len(identifier)
    if record_size & 1:
        record_size += 1
    record = bytearray(record_size)
    record[0] = record_size
    record[2:10] = struct.pack("<I", lba) + struct.pack(">I", lba)
    record[10:18] = struct.pack("<I", size) + struct.pack(">I", size)
    record[25] = 2 if is_directory else 0
    record[28] = 1
    record[31] = 1
    record[32] = len(identifier)
    record[33 : 33 + len(identifier)] = identifier
    return bytes(record)


def _display_smoke_param_sfo() -> bytes:
    entries = [
        ("DISC_ID", DISPLAY_DISC_ID.encode("ascii") + b"\0"),
        ("DISC_VERSION", b"1.00\0"),
        ("TITLE", DISPLAY_TITLE.encode("ascii") + b"\0"),
    ]
    entries.sort(key=lambda item: item[0])
    key_table = bytearray()
    data_table = bytearray()
    entry_table = bytearray()
    for key, value in entries:
        key_offset = len(key_table)
        key_table.extend(key.encode("ascii") + b"\0")
        data_offset = len(data_table)
        data_table.extend(value)
        while len(data_table) % 4:
            data_table.append(0)
        entry_table.extend(
            struct.pack("<HHIII", key_offset, 0x0204,
                        len(value), len(value), data_offset)
        )

    key_table_start = 20 + len(entry_table)
    data_table_start = key_table_start + len(key_table)
    while data_table_start % 4:
        key_table.append(0)
        data_table_start += 1
    header = struct.pack(
        "<4s4sIII", b"\x00PSF", b"\x01\x01\x00\x00",
        key_table_start, data_table_start, len(entries)
    )
    return header + bytes(entry_table) + bytes(key_table) + bytes(data_table)


def _write_display_smoke_iso(path: Path) -> None:
    """Write a synthetic PARAM.SFO disc so PLAY NOW resolves TEST00006 by ID."""
    sector_size = 2048
    root_lba, game_lba, sfo_lba = 17, 18, 19
    sfo = _display_smoke_param_sfo()
    image = bytearray(1024 * sector_size)
    pvd_offset = 16 * sector_size
    image[pvd_offset] = 1
    image[pvd_offset + 1 : pvd_offset + 6] = b"CD001"
    image[pvd_offset + 6] = 1
    image[pvd_offset + 40 : pvd_offset + 40 + len(DISPLAY_DISC_ID)] = \
        DISPLAY_DISC_ID.encode("ascii")

    root_entries = (
        _iso_dir_record(b"\x00", root_lba, sector_size, True)
        + _iso_dir_record(b"\x01", root_lba, sector_size, True)
        + _iso_dir_record(b"PSP_GAME", game_lba, sector_size, True)
    )
    game_entries = (
        _iso_dir_record(b"\x00", game_lba, sector_size, True)
        + _iso_dir_record(b"\x01", root_lba, sector_size, True)
        + _iso_dir_record(b"PARAM.SFO;1", sfo_lba, len(sfo), False)
    )
    image[root_lba * sector_size : root_lba * sector_size + len(root_entries)] = \
        root_entries
    image[game_lba * sector_size : game_lba * sector_size + len(game_entries)] = \
        game_entries
    image[sfo_lba * sector_size : sfo_lba * sector_size + len(sfo)] = sfo
    image[pvd_offset + 156 : pvd_offset + 190] = \
        _iso_dir_record(b"\x00", root_lba, sector_size, True)
    path.write_bytes(image)


#: Window classes of the presenters' own windows: SDL3's (the SDL3/Vulkan presenter and the native
#: player) and the GDI fallback's (gui.c).
_PRESENTER_WINDOW_CLASSES = ("SDL_app", "psp_recomp")


def _window_to_close(windows: list[tuple[str, bool]]) -> int:
    """Which of a process's top-level windows, as (class, visible) in enumeration order, a person
    closes: the first visible one. A graphics driver can own a hidden helper window in the same
    process, which ignores WM_CLOSE: a hidden NVIDIA Vulkan run owns temp_d3d_window_<n>, SDL_app
    and two IME windows, in that order. So with none visible (SR_WINDOW_HIDDEN, #3347) it is the
    first of a presenter's class, and without one of those the first window."""
    if not windows:
        raise ValueError("no window to close")
    ranks = [0 if visible else 1 if name in _PRESENTER_WINDOW_CLASSES else 2 for name, visible in windows]
    return ranks.index(min(ranks))


def _request_player_window_close(process: subprocess.Popen, what: str = "native player") -> bool | None:
    """Close a process's window the way a person does: WM_CLOSE to the window _window_to_close picks.

    Returns whether the closed window was visible, or None when there was nothing to close or no
    Win32 window to ask.
    """
    if process.poll() is not None:
        return None
    if os.name != "nt":
        process.terminate()
        return None

    from ctypes import wintypes

    user32 = ctypes.WinDLL("user32", use_last_error=True)
    windows: list[tuple[str, bool]] = []   # (class, visible), in enumeration order
    handles: list[object] = []
    callback_type = ctypes.WINFUNCTYPE(
        wintypes.BOOL, wintypes.HWND, wintypes.LPARAM
    )
    user32.GetWindowThreadProcessId.argtypes = [
        wintypes.HWND, ctypes.POINTER(wintypes.DWORD)
    ]
    user32.GetWindowThreadProcessId.restype = wintypes.DWORD
    user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
    user32.GetClassNameW.restype = ctypes.c_int

    @callback_type
    def collect_process_window(hwnd, _lparam):
        window_pid = wintypes.DWORD()
        user32.GetWindowThreadProcessId(hwnd, ctypes.byref(window_pid))
        if window_pid.value == process.pid:
            name = ctypes.create_unicode_buffer(64)
            user32.GetClassNameW(hwnd, name, len(name))
            windows.append((name.value, bool(user32.IsWindowVisible(hwnd))))
            handles.append(hwnd)
        return True

    user32.EnumWindows.argtypes = [callback_type, wintypes.LPARAM]
    user32.EnumWindows.restype = wintypes.BOOL
    if not user32.EnumWindows(collect_process_window, 0):
        raise OSError(ctypes.get_last_error(), "EnumWindows failed")
    if not windows:
        raise RuntimeError(f"{what} window was not found for cleanup")
    chosen = _window_to_close(windows)
    window, visible = handles[chosen], windows[chosen][1]
    user32.PostMessageW.argtypes = [
        wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM
    ]
    user32.PostMessageW.restype = wintypes.BOOL
    if not user32.PostMessageW(window, 0x0010, 0, 0):  # WM_CLOSE
        raise OSError(ctypes.get_last_error(), "PostMessage(WM_CLOSE) failed")
    return visible


def manifest_bytes(prx: bytes, psp_header: bytes, frames: int, double_buffer: bool = False) -> bytes:
    manifest = {
        "schema": 1,
        "kind": "source-owned-psp-display-smoke",
        "title_id": TITLE_ID,
        "base": f"0x{BASE:08x}",
        "entry": f"0x{ENTRY:08x}",
        "libraries": {
            LIBRARY: [f"0x{nid:08x}" for nid in NIDS[:2]],
            GE_LIBRARY: [f"0x{NID_GE_LIST_ENQUEUE:08x}"],
        },
        "stub_table": f"0x{BASE + STUB_OFFSET:08x}",
        "framebuffer": f"0x{FRAMEBUFFER:08x}",
        "stride": STRIDE,
        "pixel_format": PIXEL_FORMAT,
        "frames": frames,
        "final_first_pixel": f"0x{final_frame_first_pixel(frames):08x}",
        "load_segments": 2,
        "bss_size": BSS_SIZE,
        "relocation_count": len(relocation_records()),
        "prx_sha256": sha256(prx),
        "psp_header_sha256": sha256(psp_header),
    }
    if double_buffer:
        manifest["back_buffer"] = f"0x{BACK_BUFFER:08x}"
    return (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("ascii")


def timing_package(prx: bytes, frames: int) -> dict[str, object]:
    """The synthetic timing package of the timing-package route (#3946), for the guest ``prx``.

    Its one site halves the guest's frame count, so the rewritten logic is guest-visible: a run
    with the package on ends on frame ``frames // 2``. Codegen verifies the executable digest and
    the site's stock word before it builds anything from it (tools/enhancement_package.py).
    """
    if frames % 2:
        raise ValueError(f"the timing package halves the frame count, and {frames} is odd")
    stock = _entry_words(frames)[TIMING_SITE_OFFSET // 4]
    return {
        "schema_version": 1,
        "id": TIMING_PACKAGE_ID,
        "display_name": "Display smoke synthetic timing package",
        "version": "1.0.0",
        "category": "timing_frame_presentation",
        "target_title_id": TIMING_ARTIFACT_STEM,
        "game_version": "1.00",
        "executable_sha256": sha256(prx),
        "capabilities": ["probability_per_update_x0_5"],
        "rng_policy": {
            "mode": "rescale_probability",
            "reason": "Halve the one per-frame threshold of the synthetic guest.",
        },
        "sites": [
            {
                "id": "SMOKE_FRAMES",
                "function": "display_main",
                "insn_offset": TIMING_SITE_OFFSET,
                "stock_digest": sha256(struct.pack("<I", stock)),
                "transform": "probability_per_update_x0.5",
            },
        ],
    }


def generate(out_dir: Path, frames: int = DEFAULT_FRAMES, double_buffer: bool = False,
             with_timing_package: bool = False) -> int:
    prx = build_prx(frames, double_buffer)
    psp_header = build_psp_header()
    outputs = {
        out_dir / "guest.prx": prx,
        out_dir / "guest.psp": psp_header,
        out_dir / "manifest.json": manifest_bytes(prx, psp_header, frames, double_buffer),
    }
    if with_timing_package:
        if double_buffer:
            raise ValueError("the timing package is written for the one-buffer guest")
        # The package and the sidecar that names its one function, where codegen looks for it.
        outputs[out_dir / "timing.json"] = (
            json.dumps(timing_package(prx, frames), indent=2, sort_keys=True) + "\n").encode("ascii")
        outputs[out_dir / "timing.symbols.json"] = (
            json.dumps({"display_main": f"0x{ENTRY:08x}"}) + "\n").encode("ascii")
    changed = [str(path) for path, data in outputs.items() if write_if_changed(path, data)]
    state = "updated" if changed else "unchanged"
    print(
        f"DISPLAY_SMOKE_FIXTURE state={state} frames={frames} "
        f"prx_sha256={sha256(prx)} psp_sha256={sha256(psp_header)}"
    )
    return 0


def _read_manifest(fixture_dir: Path) -> dict[str, object]:
    return json.loads((fixture_dir / "manifest.json").read_text(encoding="ascii"))


def verify(build_dir: Path) -> int:
    """Qualify the built image against the recipe.

    The image is the rebased/relocated guest the driver actually loads, so this
    checks the two things a silent relocation bug would break: the import calls
    must resolve to the declared stub slots, and the stub slots must still be
    the import pair the NID table names.
    """
    fixture = build_dir / "fixture"
    manifest = _read_manifest(fixture)
    image_path = build_dir / f"{ARTIFACT_STEM}_image.bin"
    image = image_path.read_bytes()
    if len(image) < TEXT_FILE_SIZE:
        raise RuntimeError(f"image {image_path} is {len(image)} bytes, shorter than .text")

    for offset, expected_target, label in _import_calls("back_buffer" in manifest):
        word = struct.unpack_from("<I", image, offset)[0]
        opcode = (word >> 26) & 0x3F
        target = ((word & 0x03FFFFFF) << 2) | (BASE & 0xF0000000)
        if opcode != 0x03 or target != BASE + expected_target:
            raise RuntimeError(
                f"import call for {label} at 0x{BASE + offset:08x} does not target its stub "
                f"(op={opcode} target=0x{target:08x} expected=0x{BASE + expected_target:08x})"
            )

    for index in range(len(NIDS)):
        slot = STUB_OFFSET + index * 8
        jr_ra, syscall = struct.unpack_from("<2I", image, slot)
        if jr_ra != 0x03E00008 or syscall != 0x0000000C:
            raise RuntimeError(
                f"import stub slot {index} at 0x{BASE + slot:08x} is not a jr ra/syscall pair"
            )

    if manifest["prx_sha256"] != sha256((fixture / "guest.prx").read_bytes()):
        raise RuntimeError("fixture manifest does not describe the emitted guest.prx")

    print(
        f"DISPLAY_SMOKE_VERIFY status=PASS imports={len(NIDS)} "
        f"frames={manifest['frames']} image_sha256={sha256(image)}"
    )
    return 0


def offscreen_present_evidence_failure(combined: str) -> str | None:
    """Require native offscreen acceptance markers to follow accepted sink writes."""
    lines = combined.splitlines()
    frame_indices = []
    for index, line in enumerate(lines):
        if not line.startswith("BOOT_EVENT phase=frame_present backend=offscreen "):
            continue
        if not _OFFSCREEN_FRAME_PRESENT_RE.fullmatch(line):
            return f"malformed offscreen frame_present marker at line {index + 1}"
        frame_indices.append(index)
    submission_indices = []
    for index, line in enumerate(lines):
        if not line.startswith("HOST_PRESENT_SUBMITTED "):
            continue
        if not _HOST_PRESENT_SUBMITTED_RE.fullmatch(line):
            return f"malformed HOST_PRESENT_SUBMITTED marker at line {index + 1}"
        submission_indices.append(index)
    if not frame_indices:
        return "omits: BOOT_EVENT phase=frame_present backend=offscreen"
    if not submission_indices:
        return "omits: HOST_PRESENT_SUBMITTED"
    if len(frame_indices) != len(submission_indices):
        return (
            "offscreen frame/submit count differs: "
            f"frames={len(frame_indices)} submissions={len(submission_indices)}"
        )
    if any(
        frame >= submission
        for frame, submission in zip(frame_indices, submission_indices, strict=True)
    ):
        return "HOST_PRESENT_SUBMITTED does not follow frame_present"
    return None


def run(
    build_dir: Path,
    gui: bool = False,
    offscreen: bool = False,
    flight_output: Path | None = None,
    flight_trigger: str | None = None,
    extra_env: dict[str, str | None] | None = None,
    texdump_refused: bool = False,
    sched: bool = False,
) -> int:
    # The runtime is spawned with cwd=ROOT, so a relative build_dir would make the
    # CHILD resolve the executable/image paths against ROOT rather than the
    # caller's cwd. Resolve once so every path handed to subprocess is absolute.
    build_dir = build_dir.resolve()
    fixture = build_dir / "fixture"
    manifest = _read_manifest(fixture)
    frames = int(manifest["frames"])
    expected = final_frame_first_pixel(frames)
    final_buffer = BACK_BUFFER if "back_buffer" in manifest and frames % 2 == 0 else FRAMEBUFFER
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    if offscreen and not gui:
        raise ValueError("--offscreen requires --gui")
    command = [
        str(executable),
        "--image",
        str(image_path),
        f"0x{BASE:08x}",
        f"0x{ENTRY:08x}",
        "none",
        "none",
        *(("--sched", "--gui") if gui and (offscreen or sched) else ("--gui",) if gui else ("--sched",)),
        f"--expect-u32=0x{final_buffer:08x}:0x{expected:08x}",
    ]
    env = os.environ.copy()
    if offscreen:
        # This is an explicit no-window route. Override ambient selectors so a
        # developer's interactive presenter or SDL selector settings cannot
        # change the evidence. Pin both modern and legacy SDL spellings because
        # the no-window contract must survive a future shared initialization seam.
        env.update({
            "SDL_VIDEO_DRIVER": "dummy",
            "SDL_VIDEODRIVER": "dummy",
            "SDL_AUDIO_DRIVER": "dummy",
            "SDL_AUDIODRIVER": "dummy",
            "SR_VIDEO": "offscreen",
            "SR_PRESENT_TRACE": "1",
        })
    run_cwd = ROOT
    if flight_output is not None:
        run_cwd = flight_output.resolve().parent
        run_cwd.mkdir(parents=True, exist_ok=True)
        # Keep the 59.94 Hz guest VBLANK clock paced even if the caller inherited turbo mode.
        env.update({
            "SR_FLIGHT": "ge,present;4096",
            "SR_NOVBPACE": "0",
            "SR_FLIGHT_OUTPUT": str(flight_output.resolve()),
            "SR_FIRST_FRAME_DUMP": "1",
            # The flight smoke uses a 30 Hz host output cap. Its accepted count is paced by
            # the host clock, so the gate bounds that count while keeping guest evidence exact.
            "SR_FPS_CAP": "30",
        })
        # An inherited trigger or watch range would change what the bundle retains.
        for key in ("SR_FLIGHT_TRIGGER", "SR_WATCH"):
            env.pop(key, None)
        if flight_trigger is not None:
            env["SR_FLIGHT_TRIGGER"] = flight_trigger
    # A recording is opted into per route: an inherited one would change what this run writes.
    for key in ("SR_VIDEOREC_DIR", "SR_VIDEOREC_CODEC", "SR_VIDEOREC_SIZE", "SR_VIDEOREC_START",
                "SR_VIDEOREC_FFMPEG", "NK_VIDEOREC_FAKE_FFMPEG"):
        env.pop(key, None)
    # So is a texture dump (#1880). texdump_refused asks for one where none can run (the offscreen
    # presenter has no Vulkan GE): the run goes on, and must say the request was refused.
    env.pop("SR_TEX_DUMP", None)
    if texdump_refused:
        env["SR_TEX_DUMP"] = "1"
    # extra_env names a value to set, or None to remove the variable for this route.
    for key, value in (extra_env or {}).items():
        if value is None:
            env.pop(key, None)
        else:
            env[key] = value
    completed = subprocess.run(
        command, cwd=run_cwd, env=env, capture_output=True, text=True
    )
    mode = "gui-offscreen" if offscreen else "gui" if gui else "headless"
    # Each route keeps its own logs so a later route cannot erase an earlier one's evidence.
    log_stem = ARTIFACT_STEM if mode == "headless" else f"{ARTIFACT_STEM}.{mode}"
    write_if_changed(build_dir / f"{log_stem}.stdout.log", completed.stdout.encode("utf-8"))
    write_if_changed(build_dir / f"{log_stem}.stderr.log", completed.stderr.encode("utf-8"))
    combined = completed.stdout + completed.stderr
    if completed.returncode != 0:
        sys.stderr.write(combined)
        raise RuntimeError(f"display smoke runtime exited {completed.returncode}")
    markers = (
        "BOOT_EVENT phase=init public_safe=1",
        f"BOOT_EVENT phase=image_loaded entry=0x{ENTRY:08x}",
        f"BOOT_EVENT phase=runtime_registered entry=0x{ENTRY:08x}",
        (
            f"DRIVER_EXPECT_U32 addr=0x{final_buffer:08x} got=0x{expected:08x} "
            f"expected=0x{expected:08x} status=PASS"
        ),
    )
    forbidden = ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "status=FAIL")
    if failure := evidence_failure(combined, markers, forbidden):
        sys.stderr.write(combined)
        raise RuntimeError(f"runtime evidence {failure}")
    if offscreen and (failure := offscreen_present_evidence_failure(combined)):
        sys.stderr.write(combined)
        raise RuntimeError(f"offscreen presenter evidence {failure}")
    # The renderer's reason, checked before any folder is resolved (a refused start makes none).
    texdump_reason = "TEX_DUMP: refused (a texture dump needs Enhanced or Ace and the Vulkan renderer)"
    if texdump_refused and (texdump_reason not in combined or "TEX_DUMP: on" in combined):
        sys.stderr.write(combined)
        raise RuntimeError("SR_TEX_DUMP=1 without the Vulkan GE was not refused with the renderer's reason")
    print(
        f"DISPLAY_SMOKE_RUN status=PASS mode={mode} "
        f"frames={frames} framebuffer=0x{final_buffer:08x} value=0x{expected:08x}"
    )
    return 0


def cheats_base0_file() -> str:
    """The CWCheat file of the cheats-base0 route: three cheats that are on, addresses as on a PSP.

    The first writes the last byte of the image (in .bss, which the guest never touches), the
    second the image's first instruction, the third memory that is no part of the image.
    """
    data = PSP_IMAGE_BASE + IMAGE_SIZE - 1 - CWCHEAT_ADDRESS_BASE
    code = PSP_IMAGE_BASE - CWCHEAT_ADDRESS_BASE
    outside = CHEATS_OUTSIDE_IMAGE - CWCHEAT_ADDRESS_BASE
    return (
        "_C1 Data in the image\n"
        f"_L 0x0{data:07X} 0x000000A5\n"
        "_C1 Code in the image\n"
        f"_L 0x2{code:07X} 0x03E00008\n"
        "_C1 Outside the image\n"
        f"_L 0x2{outside:07X} 0x12345678\n"
    )


def cheats_base0_expectations(frames: int, cheats: bool) -> list[tuple[int, int]]:
    """Guest words the base-0 run must end with: (address in the run, value)."""
    last_word = IMAGE_SIZE - 4
    first_instruction = _entry_words(frames)[0]
    return [
        # The data cheat's byte, moved with the image; nothing without cheats.
        (last_word, 0xA5000000 if cheats else 0),
        # The same byte's PSP address is other memory in this run and stays as it was.
        (PSP_IMAGE_BASE + last_word, 0),
        # The code cheat changed neither the image's code nor the PSP address it names.
        (0, first_instruction),
        (PSP_IMAGE_BASE, 0),
        # The cheat that names memory outside the image wrote nothing.
        (CHEATS_OUTSIDE_IMAGE, 0),
        # The guest drew its last frame.
        (FRAMEBUFFER, final_frame_first_pixel(frames)),
    ]


def cheats_base0_evidence_failure(cheats_on: str, cheats_off: str, frames: int,
                                  file_name: str) -> str | None:
    """Judge the two runs of the cheats-base0 route from their output; None when both hold.

    With cheats on, the runtime must say where the image is, move the data cheat with it, and
    refuse by name the cheat that writes translated code and the one that names memory outside
    the image. With cheats off the same file must leave the run without a CHEATS line and the
    data byte unwritten, which is what makes the first run's byte the cheat's.
    """
    image_end = PSP_IMAGE_BASE + IMAGE_SIZE - 1
    required_on = [
        f"CHEATS: this game's image is at 0x{0:08X} here and at 0x{PSP_IMAGE_BASE:08X} on a PSP: "
        f"a cheat's address inside the image (0x{PSP_IMAGE_BASE:08X} to 0x{image_end:08X}) is "
        "moved with it, and a cheat that names any other address is refused",
        f"CHEATS: {file_name}: 1 on, 2 refused, 0 off, 0 for other discs",
        f'CHEATS: refused "Code in the image" (line 3): line 4 writes 4 byte(s) at '
        f"0x{PSP_IMAGE_BASE:08X} (0x{0:08X} in this run), inside code the recompiler translated",
        f'CHEATS: refused "Outside the image" (line 5): line 6 names 4 byte(s) at '
        f"0x{CHEATS_OUTSIDE_IMAGE:08X}, outside the game's image as a PSP loads it",
    ]
    for cheats, output, required in (
        (True, cheats_on, required_on),
        (False, cheats_off, []),
    ):
        label = "cheats on" if cheats else "cheats off"
        markers = [
            "BOOT_EVENT phase=init public_safe=1",
            f"BOOT_EVENT phase=image_loaded entry=0x{0:08x}",
            *required,
            *(
                f"DRIVER_EXPECT_U32 addr=0x{address:08x} got=0x{value:08x} "
                f"expected=0x{value:08x} status=PASS"
                for address, value in cheats_base0_expectations(frames, cheats)
            ),
        ]
        forbidden = ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "status=FAIL")
        if failure := evidence_failure(output, tuple(markers), forbidden):
            return f"{label}: {failure}"
        cheat_lines = [line for line in output.splitlines() if line.startswith("CHEATS:")]
        if not cheats and cheat_lines:
            return f"{label}: the runtime read or reported cheats: {cheat_lines[0]}"
        # The emulator-derived meaning is named once per run, at first use (AGENTS.md section 7).
        origin = sum("PPSSPP-derived, not PSP-measured" in line for line in cheat_lines)
        if cheats and origin != 1:
            return f"{label}: the PPSSPP-derived line appears {origin} times, expected once"
    return None


def _check_cheats_stamps(boot_path: Path, flight_path: Path, applied: bool) -> None:
    tools = str(ROOT / "tools")
    if tools not in sys.path:
        sys.path.append(tools)
    import boot_gate
    import flight_diff

    boot = boot_gate.parse_log(str(boot_path))
    reasons = ["cheats-applied-run"] if applied else []
    if boot["disqualifyingReasons"] != reasons:
        raise RuntimeError(f"cheats boot gate returned {boot['disqualifyingReasons']!r}, expected {reasons!r}")
    count = sum(event.get("phase") == "cheats_applied" for event in boot["events"])
    if count != int(applied):
        raise RuntimeError(f"cheats boot event count was {count}, expected {int(applied)}")
    flight = json.loads(flight_path.read_text(encoding="utf-8"))
    flight_diff.validate_bundle(flight)
    stamp = flight["runtime"].get("enhancements")
    expected = {"cheats_applied": True} if applied else None
    if stamp != expected:
        raise RuntimeError(f"cheats flight stamp was {stamp!r}, expected {expected!r}")


def cheats_base0(build_dir: Path) -> int:
    """Run the guest built at base 0 with a CWCheat file, then without cheats (#2639).

    A cheat names PSP addresses. This image is not where a PSP has it, so the full runtime has
    to move an address inside the image with it and refuse the rest by name; before that was
    modelled, all three cheats here were applied at the addresses as written.
    """
    build_dir = build_dir.resolve()
    frames = int(_read_manifest(build_dir / "fixture")["frames"])
    executable = (build_dir / f"{BASE0_ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / BASE0_ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{BASE0_ARTIFACT_STEM}_image.bin").resolve()
    cheat_file = build_dir / "cheats-base0.ini"
    codes = cheats_base0_file()
    write_if_changed(cheat_file, codes.encode("ascii"))
    refused_file = build_dir / "cheats-base0-refused.ini"
    # Skip the data cheat, leaving the code and outside-image refusals.
    write_if_changed(refused_file, "".join(codes.splitlines(keepends=True)[2:]).encode("ascii"))
    outputs = {}
    for tag, selected, switched_on, applied in (("cheats-on", cheat_file, True, True),
                                                ("cheats-off", cheat_file, False, False),
                                                ("cheats-refused", refused_file, True, False)):
        command = [
            str(executable), "--image", str(image_path), "0x00000000", "0x00000000",
            "none", "none", "--sched", "--gui",
            *(f"--expect-u32=0x{address:08x}:0x{value:08x}"
              for address, value in cheats_base0_expectations(frames, applied)),
        ]
        env = os.environ.copy()
        env.update({
            "SDL_VIDEO_DRIVER": "dummy",
            "SDL_VIDEODRIVER": "dummy",
            "SDL_AUDIO_DRIVER": "dummy",
            "SDL_AUDIODRIVER": "dummy",
            "SR_VIDEO": "offscreen",
            "SR_CHEATS": "1" if switched_on else "0",
            "SR_CHEATS_FILE": str(selected),
            "SR_FLIGHT": "ge,present;128",
        })
        # The file has no _S line, so it is for whatever disc the run names; a run that
        # records, replays or is an acceptance checkpoint refuses every cheat.
        for key in ("SR_DISC_ID", "SR_RECORD", "SR_REPLAY", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
                    "SR_VIDEOREC_DIR", "SR_TEX_DUMP", "SR_CHEATS_CHOICES", "SR_ACE", "SR_EXPERIMENTAL_60HZ",
                    "SR_PRESENT_UPSCALE", "SR_MOVIE_UPSCALE", "SR_FLIGHT_TRIGGER", "SR_WATCH",
                    "SR_EXIT_AT_VBLANK", "SR_LOADSTATE", "SR_SAVESTATE_DIR", "SR_BOOT_EVENT_FILE"):
            env.pop(key, None)
        with tempfile.TemporaryDirectory(prefix=f"{tag}-", dir=build_dir) as temp:
            boot_path = Path(temp) / "boot.log"
            flight_path = Path(temp) / "flight.json"
            env["SR_FLIGHT_OUTPUT"] = str(flight_path)
            completed = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                                       timeout=120, check=False)
            if completed.returncode == 0:
                # The display-flip milestone is written to stderr by the HLE.
                boot_path.write_text(completed.stderr, encoding="utf-8")
                try:
                    _check_cheats_stamps(boot_path, flight_path, applied)
                except (OSError, ValueError, RuntimeError):
                    sys.stderr.write(completed.stdout + completed.stderr)
                    raise
        write_if_changed(build_dir / f"{BASE0_ARTIFACT_STEM}.{tag}.stdout.log",
                         completed.stdout.encode("utf-8"))
        write_if_changed(build_dir / f"{BASE0_ARTIFACT_STEM}.{tag}.stderr.log",
                         completed.stderr.encode("utf-8"))
        outputs[tag] = completed.stdout + completed.stderr
        if completed.returncode != 0:
            sys.stderr.write(outputs[tag])
            raise RuntimeError(f"base-0 runtime with {tag} exited {completed.returncode}")
    if failure := cheats_base0_evidence_failure(outputs["cheats-on"], outputs["cheats-off"], frames,
                                                cheat_file.name):
        sys.stderr.write(outputs["cheats-on"] + outputs["cheats-off"])
        raise RuntimeError(f"base-0 cheats evidence {failure}")
    if "0 on, 2 refused, 0 off, 0 for other discs" not in outputs["cheats-refused"]:
        raise RuntimeError("the refused-only run did not reject both cheats")
    print(
        f"DISPLAY_SMOKE_CHEATS-BASE0 status=PASS frames={frames} on=1 refused=2 "
        f"data=0x{IMAGE_SIZE - 4:08x} psp_data=0x{PSP_IMAGE_BASE + IMAGE_SIZE - 4:08x} "
        "evidence=applied-off-refused"
    )
    return 0


def _window_hidden() -> str:
    """SR_WINDOW_HIDDEN for a windowed route (#3347): "1", so the presenter's window is made but
    never shown on the desktop of the machine running the gate, unless the caller asked to watch
    the run: SR_WINDOW_HIDDEN=0 or an empty value, which sdl3vk.c, gui.c and the make default
    (`?=` keeps an empty value) also read as a shown window."""
    return "0" if os.environ.get("SR_WINDOW_HIDDEN") in ("", "0") else "1"


def _cheats_route_run(executable: Path, image_path: Path, base: int, cheat_file: Path,
                      expectations: list[tuple[int, int]], video: dict[str, str],
                      log_stem: Path, ui_root: Path | None = None) -> tuple[int, str]:
    """Run the fixture once with cheats on and the given presenter: its exit code and output."""
    command = [
        str(executable), "--image", str(image_path), f"0x{base:08x}", f"0x{base:08x}",
        "none", "none", "--sched", "--gui",
        *(f"--expect-u32=0x{address:08x}:0x{value:08x}" for address, value in expectations),
    ]
    env = os.environ.copy()
    # The run picks its own presenter, and nothing else may decide or end it.
    for key in ("SR_DISC_ID", "SR_RECORD", "SR_REPLAY", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
                "SR_VIDEOREC_DIR", "SR_TEX_DUMP", "SR_VIDEO", "SR_WINDOW_HIDDEN", "SR_UI_ROOT",
                "SDL_VIDEO_DRIVER", "SDL_VIDEODRIVER", "SR_EXIT_AT_VBLANK", "SR_PADSCRIPT",
                "SR_PAUSE_SCRIPT", "SR_GE_CAPTURE_FRAME", "SR_ACE"):
        env.pop(key, None)
    env.update({
        "SDL_AUDIO_DRIVER": "dummy",
        "SDL_AUDIODRIVER": "dummy",
        "SR_CHEATS": "1",
        "SR_CHEATS_FILE": str(cheat_file),
        "SR_WINDOW_HIDDEN": _window_hidden(),
        **video,
    })
    if ui_root is not None:
        env["SR_UI_ROOT"] = str(ui_root)
    completed = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                               timeout=120, check=False)
    write_if_changed(Path(f"{log_stem}.stdout.log"), completed.stdout.encode("utf-8"))
    write_if_changed(Path(f"{log_stem}.stderr.log"), completed.stderr.encode("utf-8"))
    return completed.returncode, completed.stdout + completed.stderr


def _cheats_route_exit(returncode: int, output: str, what: str) -> None:
    if returncode != 0:
        sys.stderr.write(output)
        raise RuntimeError(f"{what} exited {returncode}")


def _cheats_expect_markers(expectations: list[tuple[int, int]]) -> tuple[str, ...]:
    return tuple(
        f"DRIVER_EXPECT_U32 addr=0x{address:08x} got=0x{value:08x} "
        f"expected=0x{value:08x} status=PASS"
        for address, value in expectations
    )


def cheats_relocated_expectations(frames: int) -> list[tuple[int, int]]:
    """Guest words the relocated-image run must end with: no cheat wrote anything."""
    last_word = IMAGE_SIZE - 4
    return [
        # The data cheat's byte, as the file wrote it and moved with the image.
        (PSP_IMAGE_BASE + last_word, 0),
        (BASE + last_word, 0),
        # The code cheat's word, as written and moved with the image.
        (PSP_IMAGE_BASE, 0),
        (BASE, _entry_words(frames)[0]),
        (CHEATS_OUTSIDE_IMAGE, 0),
        (FRAMEBUFFER, final_frame_first_pixel(frames)),
    ]


def cheats_relocated(build_dir: Path) -> int:
    """Run the fixture as its manifest places it (0x08810000) with cheats on (F-86f47689).

    A PSP loads this relocatable image at 0x08804000, so a cheat written for it names addresses
    0xC000 below where this run has them, and the run cannot tell it from an image linked at
    0x08810000. Every cheat must be refused by name and no word written; before the refusal the
    cheats were applied at the addresses as written.
    """
    build_dir = build_dir.resolve()
    frames = int(_read_manifest(build_dir / "fixture")["frames"])
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / ARTIFACT_STEM).resolve()
    cheat_file = build_dir / "cheats-relocated.ini"
    write_if_changed(cheat_file, cheats_base0_file().encode("ascii"))
    expectations = cheats_relocated_expectations(frames)
    returncode, output = _cheats_route_run(
        executable, (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve(), BASE, cheat_file,
        expectations, {"SDL_VIDEO_DRIVER": "dummy", "SDL_VIDEODRIVER": "dummy",
                       "SR_VIDEO": "offscreen"},
        build_dir / f"{ARTIFACT_STEM}.cheats-relocated")
    _cheats_route_exit(returncode, output, "the relocated-image run with cheats on")
    required = (
        f"CHEATS: refused: this game's image is at 0x{BASE:08X}, not at 0x{PSP_IMAGE_BASE:08X} "
        "where a PSP loads a relocatable main module",
        *_cheats_expect_markers(expectations),
    )
    forbidden = ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "status=FAIL",
                 f"CHEATS: {cheat_file.name}:", "PPSSPP-derived, not PSP-measured")
    if failure := evidence_failure(output, required, forbidden):
        sys.stderr.write(output)
        raise RuntimeError(f"relocated-image cheats evidence {failure}")
    print(f"DISPLAY_SMOKE_CHEATS-RELOCATED status=PASS frames={frames} base=0x{BASE:08x} applied=0")
    return 0


def cheats_windowed(build_dir: Path, win32: bool | None = None) -> int:
    """Run the base-0 guest with cheats on in the two windows that cannot show the marker (F-9b4bb8a7).

    No cheat applies without its marker (cheats.h). The GDI window has no in-game UI and says so
    (gui.c, sr_cheats_marker_unavailable at the GDI start); the Vulkan window whose UI cannot be
    made (SR_UI_ROOT at an empty folder, so no font) says so from gui_cheats_marker_init. In both
    the data cheat that cheats-base0 sees applied must leave its word unwritten. The GDI variant
    needs Win32 (SKIP elsewhere, or where the window cannot be made); the Vulkan variant needs a
    Vulkan device and a window (NOT_RUN without them, as on hosted CI's display-smoke legs).
    """
    build_dir = build_dir.resolve()
    frames = int(_read_manifest(build_dir / "fixture")["frames"])
    executable = (build_dir / f"{BASE0_ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / BASE0_ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{BASE0_ARTIFACT_STEM}_image.bin").resolve()
    cheat_file = build_dir / "cheats-windowed.ini"
    write_if_changed(cheat_file, cheats_base0_file().encode("ascii"))
    # As in the cheats-off run of cheats-base0: the data byte is the cheat's to write.
    expectations = cheats_base0_expectations(frames, False)
    forbidden = ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "status=FAIL",
                 "PPSSPP-derived, not PSP-measured")
    results = []

    if not (os.name == "nt" if win32 is None else win32):
        results.append("gdi=SKIP(no_win32_window)")
    else:
        returncode, output = _cheats_route_run(
            executable, image_path, 0, cheat_file, expectations, {"SR_VIDEO": "gdi"},
            build_dir / f"{BASE0_ARTIFACT_STEM}.cheats-gdi")
        if "BOOT_EVENT phase=window_ready backend=gdi" not in output:
            results.append("gdi=SKIP(no_gdi_window)")
        else:
            _cheats_route_exit(returncode, output, "the GDI-window run with cheats on")
            required = (
                f"CHEATS: {cheat_file.name}: 1 on, 2 refused, 0 off, 0 for other discs",
                "CHEATS: refused: the window cannot show the cheats marker (the GDI window has no "
                "in-game UI), and cheats are not applied without it",
                *_cheats_expect_markers(expectations),
            )
            if failure := evidence_failure(output, required, forbidden):
                sys.stderr.write(output)
                raise RuntimeError(f"GDI-window cheats evidence {failure}")
            results.append("gdi=PASS")

    with tempfile.TemporaryDirectory(prefix="display-smoke-no-ui-", dir=build_dir) as empty_ui:
        returncode, output = _cheats_route_run(
            executable, image_path, 0, cheat_file, expectations, {},
            build_dir / f"{BASE0_ARTIFACT_STEM}.cheats-vulkan-no-ui", ui_root=Path(empty_ui))
    # Without a Vulkan window the run is some other presenter's (the GDI fallback, or none),
    # whose own result is not this variant's evidence.
    if "BOOT_EVENT phase=window_ready backend=vulkan" not in output:
        results.append("vulkan=NOT_RUN(no_vulkan_device_or_window)")
    else:
        _cheats_route_exit(returncode, output, "the Vulkan-window-without-UI run with cheats on")
        required = (
            f"CHEATS: {cheat_file.name}: 1 on, 2 refused, 0 off, 0 for other discs",
            "CHEATS: refused: the window cannot show the cheats marker (",
            *_cheats_expect_markers(expectations),
        )
        if failure := evidence_failure(output, required, forbidden + (
                "CHEATS: refused: the window cannot show the cheats marker (the GDI window",)):
            sys.stderr.write(output)
            raise RuntimeError(f"Vulkan-window-without-UI cheats evidence {failure}")
        results.append("vulkan=PASS")
    print(f"DISPLAY_SMOKE_CHEATS-WINDOWED status=PASS frames={frames} {' '.join(results)}")
    return 0


# The twin-refusal title (#2150): the display-smoke title's own runtime objects, driver.c and its
# main included, linked with this guest instead of the recompiled one. The software renderer reports
# a refused twin allocation only through the hook driver.c registers when SR_ACE turns Ace Mode on
# (ge_set_twin_refusal_report), so a run of this title is the one place that registration can be
# seen: the selftests link ge.c without driver.c. The guest is C, because the display-smoke guest
# draws nothing through the GE (its one PRIM has no vertices) and the twin is decided at the first
# colour write. It writes a list that draws one sprite, then runs it through the production software
# renderer while the twin's slots (ge.c ge_twin_alloc: 0x100000 slots of 8 bytes) are refused as
# out of memory. The link wraps calloc (mk/smoke_gates.mk); nothing else in the runtime changes.
TWIN_REFUSAL_TITLE_STEM = "twin-refusal-title"
TWIN_REFUSAL_LIST = 0x08900000
TWIN_REFUSAL_VERTICES = 0x08900100
TWIN_REFUSAL_EVENT = "BOOT_EVENT phase=twin_refused reason=allocation_failed"
TWIN_REFUSAL_ACE_LINE = ("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                         "tess=off;twin=on")


def twin_refusal_title_source() -> str:
    """The C guest of the twin-refusal title, registered at the display-smoke entry."""
    return f"""// Written by tests/fixtures/display_smoke/generate.py (twin-refusal-title); do not edit.
#include "recomp.h"
#include "ge_shared.h"

#include <stdio.h>
#include <string.h>

void *__real_calloc(size_t count, size_t size);
void *__wrap_calloc(size_t count, size_t size);
static int s_twin_slots_armed, s_twin_slots_refused;

/* While armed, the twin's slots (ge.c ge_twin_alloc) are refused as out of memory. */
void *__wrap_calloc(size_t count, size_t size) {{
    if (s_twin_slots_armed && count == 0x00100000u && size == 8u) {{
        s_twin_slots_refused++;
        return NULL;
    }}
    return __real_calloc(count, size);
}}

static void twin_title_put32(uint32_t addr, uint32_t value) {{
    memcpy(SR_HOST(addr), &value, sizeof value);
}}

static void twin_title_vertex(uint32_t addr, uint32_t rgba, float x, float y) {{
    const float z = 0.0f;
    twin_title_put32(addr, rgba);
    memcpy(SR_HOST(addr + 4u), &x, sizeof x);
    memcpy(SR_HOST(addr + 8u), &y, sizeof y);
    memcpy(SR_HOST(addr + 12u), &z, sizeof z);
}}

/* One 16 x 16 through-mode sprite into the 8888 framebuffer at the start of VRAM. */
static void twin_title_entry(CpuState *s) {{
    static const uint32_t list[][2] = {{
        {{0x10u, 0x{TWIN_REFUSAL_VERTICES >> 24:02x}u << 16}},          /* BASE */
        {{0x9Cu, 0u}}, {{0x9Du, 512u | (0x04u << 16)}},  /* FBP, FBW */
        {{0xD2u, 3u}}, {{0xD3u, 0u}},                    /* 8888, clear mode off */
        {{0x1Du, 0u}}, {{0x1Eu, 0u}}, {{0x1Fu, 0u}},       /* no lighting, texture, fog */
        {{0x22u, 0u}}, {{0x23u, 0u}}, {{0x24u, 0u}},       /* no alpha, depth, stencil test */
        {{0x25u, 0u}}, {{0x27u, 0u}}, {{0x28u, 0u}},       /* no AA, colour test, logic op */
        {{0xE7u, 1u}}, {{0xE8u, 0u}}, {{0xE9u, 0u}},       /* no depth write, no masks */
        {{0x15u, 0u}}, {{0x16u, (271u << 10) | 479u}},   /* region */
        {{0xD4u, 0u}}, {{0xD5u, (271u << 10) | 479u}},   /* scissor */
        {{0x20u, 0u}}, {{0x21u, 0u}},                    /* no dither, no blend */
        {{0x12u, (7u << 2) | (3u << 7) | (1u << 23)}},   /* 8888 colour, float position, through */
        {{0x01u, 0x{TWIN_REFUSAL_VERTICES & 0xFFFFFF:06x}u}},                  /* VADDR */
        {{0x04u, (6u << 16) | 2u}},                      /* one sprite */
        {{0x0Fu, 0u}}, {{0x0Cu, 0u}},                    /* FINISH, END */
    }};
    for (uint32_t i = 0; i < sizeof list / sizeof list[0]; i++)
        twin_title_put32(0x{TWIN_REFUSAL_LIST:08x}u + 4u * i, (list[i][0] << 24) | list[i][1]);
    twin_title_vertex(0x{TWIN_REFUSAL_VERTICES:08x}u, 0xFF808080u, 0.0f, 0.0f);
    twin_title_vertex(0x{TWIN_REFUSAL_VERTICES + 16:08x}u, 0xFF808080u, 16.0f, 16.0f);
    s_twin_slots_armed = 1;
    const uint32_t stopped = ge_run_list(0x{TWIN_REFUSAL_LIST:08x}u, 0);
    s_twin_slots_armed = 0;
    printf("TWIN_REFUSAL_TITLE ran=%d refused=%d twin_mode=%d\\n", stopped == 0u,
           s_twin_slots_refused, ge_twin_mode());
    fflush(stdout);
    s->r[2] = 0;
    s->pc = s->r[31];
}}

void sr_register_all(void) {{
    sr_exec_span_reset();
    (void)sr_exec_span_register(0x{ENTRY:08x}u, 0x{ENTRY + 8:08x}u);
    sr_register(0x{ENTRY:08x}u, twin_title_entry);
}}
"""


def twin_refusal_title(out: Path) -> int:
    """Write the twin-refusal title's C guest (mk/smoke_gates.mk compiles and links it)."""
    write_if_changed(out, twin_refusal_title_source().encode("ascii"))
    return 0


def twin_refusal(build_dir: Path) -> int:
    """Run the twin-refusal title as the player starts a title with the twin asked for (#2150).

    The Ace line carries twin=on and SR_BOOT_EVENT_FILE names the session's event file, as the
    launcher sets them; the run is headless, so the software renderer draws. The refused allocation
    must reach the event file as exactly one allocation_failed refusal, which only driver.c's
    registration writes: a run whose driver registers no hook, or one that writes another reason,
    fails here.
    """
    build_dir = build_dir.resolve()
    executable = (build_dir / f"{TWIN_REFUSAL_TITLE_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / TWIN_REFUSAL_TITLE_STEM).resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    command = [str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}",
               "none", "none"]
    env = os.environ.copy()
    # The run's Ace line and event file are this route's; nothing else may decide its twin.
    for key in ("SR_DISC_ID", "SR_RECORD", "SR_REPLAY", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
                "SR_VIDEOREC_DIR", "SR_TEX_DUMP", "SR_VIDEO", "SR_UI_ROOT", "SR_EXIT_AT_VBLANK",
                "SR_PADSCRIPT", "SR_PAUSE_SCRIPT", "SR_GE_CAPTURE_FRAME", "SR_GPU_GE",
                "SR_GPU_TWIN_COLOR", "SR_GPU_TWIN_CAPTURE", "SR_ACE_REPORT", "SR_ACE_LOAD_AUTO",
                "SR_QUIET"):
        env.pop(key, None)
    with tempfile.TemporaryDirectory(prefix="display-smoke-twin-", dir=build_dir) as temp:
        events_path = Path(temp) / "boot.events"
        env.update({
            "SDL_AUDIO_DRIVER": "dummy",
            "SDL_AUDIODRIVER": "dummy",
            "SR_WINDOW_HIDDEN": _window_hidden(),
            "SR_ACE": TWIN_REFUSAL_ACE_LINE,
            "SR_BOOT_EVENT_FILE": str(events_path),
        })
        completed = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                                   timeout=120, check=False)
        events = events_path.read_text(encoding="utf-8") if events_path.is_file() else ""
    output = completed.stdout + completed.stderr
    stem = build_dir / TWIN_REFUSAL_TITLE_STEM
    write_if_changed(Path(f"{stem}.stdout.log"), completed.stdout.encode("utf-8"))
    write_if_changed(Path(f"{stem}.stderr.log"), completed.stderr.encode("utf-8"))
    write_if_changed(Path(f"{stem}.events.log"), events.encode("utf-8"))
    if completed.returncode != 0:
        sys.stderr.write(output)
        raise RuntimeError(f"the twin-refusal title exited {completed.returncode}")
    required = (
        "TWIN_REFUSAL_TITLE ran=1 refused=1 twin_mode=0",
        "TWIN: unavailable (the software renderer could not allocate its twin): native colour",
    )
    if failure := evidence_failure(output, required, ("UNKNOWN NID", "NONPLT_MISS", "status=FAIL")):
        sys.stderr.write(output)
        raise RuntimeError(f"twin-refusal evidence {failure}")
    refusals = [line for line in events.splitlines() if "phase=twin_refused" in line]
    if refusals != [TWIN_REFUSAL_EVENT]:
        sys.stderr.write(output)
        raise RuntimeError(f"the event file holds the twin refusals {refusals!r}, not exactly "
                           f"one {TWIN_REFUSAL_EVENT!r}")
    print("DISPLAY_SMOKE_TWIN_REFUSAL status=PASS refused=1 event=allocation_failed")
    return 0


# The display-refusal title (#4545): the display-smoke title's own runtime objects, driver.c and its
# main included, linked with this guest instead of the recompiled one, and with
# vkGetPhysicalDeviceSurfaceFormatsKHR wrapped (mk/smoke_gates.mk): the game window's surface
# answers every count with one entry and every read with that one entry, B8G8R8A8_SRGB, and
# VK_INCOMPLETE, so its format list grows on every read and the usable UNORM pair is never reached.
# Nothing else in the runtime changes. A window launch must then refuse the display by name and
# end before the game's first instruction: no GDI window, no run without a window.
DISPLAY_REFUSAL_TITLE_STEM = "display-refusal-title"
DISPLAY_REFUSAL_STOP = "BOOT_EVENT phase=stop reason=semantic-boundary boundary=display-unsupported"


def display_refusal_title_source() -> str:
    """The C guest of the display-refusal title, registered at the display-smoke entry."""
    return f"""// Written by tests/fixtures/display_smoke/generate.py (display-refusal-title); do not edit.
#include "recomp.h"

#include <stdio.h>
#include <vulkan/vulkan.h>

VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t *count, VkSurfaceFormatKHR *formats);

/* Every call is said on stderr, so a run on a host with no Vulkan window (which never asks) is
   told apart from one whose window was refused. */
VKAPI_ATTR VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(
    VkPhysicalDevice device, VkSurfaceKHR surface, uint32_t *count, VkSurfaceFormatKHR *formats) {{
    (void)device;
    (void)surface;
    fprintf(stderr, "DISPLAY_REFUSAL_TITLE surface_formats=%s\\n", formats ? "read" : "count");
    if (!formats) {{
        *count = 1u;
        return VK_SUCCESS;
    }}
    if (*count < 1u) return VK_INCOMPLETE;
    formats[0].format = VK_FORMAT_B8G8R8A8_SRGB;
    formats[0].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    *count = 1u;
    return VK_INCOMPLETE;
}}

/* The game's first instruction: a run that gets here started the game. */
static void display_refusal_entry(CpuState *s) {{
    printf("DISPLAY_REFUSAL_TITLE guest_started=1\\n");
    fflush(stdout);
    s->r[2] = 0;
    s->pc = s->r[31];
}}

void sr_register_all(void) {{
    sr_exec_span_reset();
    (void)sr_exec_span_register(0x{ENTRY:08x}u, 0x{ENTRY + 8:08x}u);
    sr_register(0x{ENTRY:08x}u, display_refusal_entry);
}}
"""


def display_refusal_title(out: Path) -> int:
    """Write the display-refusal title's C guest (mk/smoke_gates.mk compiles and links it)."""
    write_if_changed(out, display_refusal_title_source().encode("ascii"))
    return 0


def display_refusal(build_dir: Path) -> int:
    """Start the display-refusal title in a window, as the player starts a game (#4545).

    The window's surface format list grows on every read (the title's wrap), so the presenter can
    decide no pair: the launch must end with status 2 and one display-unsupported stop event,
    before the game's first instruction and before any window is ready, and never fall back to
    the GDI window or to no window. A host with no Vulkan device or window never reads the list
    (the run is another presenter's): NOT_RUN, as on hosted CI's display-smoke legs; a Vulkan
    window that opened without the wrap reading its list fails, since the route tested nothing.
    """
    build_dir = build_dir.resolve()
    executable = (build_dir / f"{DISPLAY_REFUSAL_TITLE_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / DISPLAY_REFUSAL_TITLE_STEM).resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    command = [str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}",
               "none", "none", "--sched", "--gui"]
    env = os.environ.copy()
    # The window is this route's: nothing else may choose the presenter or end the run.
    for key in ("SR_DISC_ID", "SR_RECORD", "SR_REPLAY", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
                "SR_VIDEOREC_DIR", "SR_TEX_DUMP", "SR_VIDEO", "SR_UI_ROOT", "SR_EXIT_AT_VBLANK",
                "SR_PADSCRIPT", "SR_PAUSE_SCRIPT", "SR_GE_CAPTURE_FRAME", "SR_GPU_GE", "SR_ACE",
                "SR_OFFSCREEN", "SR_QUIET"):
        env.pop(key, None)
    with tempfile.TemporaryDirectory(prefix="display-smoke-display-", dir=build_dir) as temp:
        events_path = Path(temp) / "boot.events"
        env.update({
            "SDL_AUDIO_DRIVER": "dummy",
            "SDL_AUDIODRIVER": "dummy",
            "SR_WINDOW_HIDDEN": _window_hidden(),
            "SR_BOOT_EVENT_FILE": str(events_path),
        })
        completed = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                                   timeout=120, check=False)
        events = events_path.read_text(encoding="utf-8") if events_path.is_file() else ""
    output = completed.stdout + completed.stderr
    stem = build_dir / DISPLAY_REFUSAL_TITLE_STEM
    write_if_changed(Path(f"{stem}.stdout.log"), completed.stdout.encode("utf-8"))
    write_if_changed(Path(f"{stem}.stderr.log"), completed.stderr.encode("utf-8"))
    write_if_changed(Path(f"{stem}.events.log"), events.encode("utf-8"))
    reads = output.count("DISPLAY_REFUSAL_TITLE surface_formats=read")
    if reads == 0 and "phase=window_ready backend=vulkan" in events:
        sys.stderr.write(output + events)
        raise RuntimeError("a Vulkan window opened without reading its surface formats through the "
                           "title's wrap, so the route tested nothing")
    if reads == 0:
        # NOT_RUN needs the runtime's own word that the Vulkan presenter did not start (#4724):
        # its named line, a window event of another presenter (the GDI window on Windows, or no
        # window elsewhere), and the clean exit of the run that followed. An exit before the
        # presenter (a missing image, a crash, a failed start) is a failure, not such a host.
        presenter_failed = "gui_init: SDL3/Vulkan init failed" in output
        other_window = ("phase=window_unavailable" in events
                        or "phase=window_ready backend=gdi" in events)
        if not (presenter_failed and other_window):
            sys.stderr.write(output + events)
            raise RuntimeError(f"the display-refusal title exited {completed.returncode} without reading "
                               "its surface formats, and without the line saying the Vulkan presenter "
                               "did not start and a window event of another presenter, so no "
                               "presenter was tried")
        if completed.returncode != 0:
            sys.stderr.write(output + events)
            raise RuntimeError(f"the display-refusal title ran without a Vulkan window and then exited "
                               f"{completed.returncode}, not 0")
        print("DISPLAY_SMOKE_DISPLAY_REFUSAL status=NOT_RUN reason=no_vulkan_device_or_window "
              f"exit={completed.returncode}")
        return 0
    if completed.returncode != 2:
        sys.stderr.write(output)
        raise RuntimeError(f"the display-refusal title exited {completed.returncode}, not 2")
    required = (
        "the list was still incomplete after 8 reads",
        "DISPLAY_UNSUPPORTED: display-unsupported: the display's list of picture modes kept "
        "changing while it was read",
        "the game is not started",
    )
    forbidden = ("DISPLAY_REFUSAL_TITLE guest_started=1", "falling back to GDI",
                 "running without a window", "UNKNOWN NID", "NONPLT_MISS", "status=FAIL")
    if failure := evidence_failure(output, required, forbidden):
        sys.stderr.write(output)
        raise RuntimeError(f"display-refusal evidence {failure}")
    lines = events.splitlines()
    stops = [line for line in lines if "phase=stop" in line]
    started = [line for line in lines if "phase=guest_start" in line or "phase=window_ready" in line]
    if stops != [DISPLAY_REFUSAL_STOP] or started:
        sys.stderr.write(output + events)
        raise RuntimeError(f"the event file holds the stops {stops!r} and the starts {started!r}, "
                           f"not exactly one {DISPLAY_REFUSAL_STOP!r} and no start")
    print(f"DISPLAY_SMOKE_DISPLAY_REFUSAL status=PASS reads={reads} exit=2 "
          "event=display-unsupported guest_started=0")
    return 0


# The GE scene title: the display-smoke title's own runtime objects, driver.c and its main included,
# linked with this guest instead of the recompiled one, so a drawing feature is run as a game runs it:
# guest calls through sr_syscall on a scheduled thread, the Vulkan GE, flips, VBLANK waits and the
# guest clock. NK_GE_SCENE picks the scene. After every call the guest folds its whole CpuState into
# one digest, and each frame it reads the guest clock and one framebuffer pixel nothing is drawn on
# (a CPU read of a GE target, so the renderer has to commit it). What it prints is what a game could
# tell about the run; the picture is hashed apart, because a feature may change that.
#
# The glyphs scene (#2110) draws text the way a game does: 1:1 sprites, with source-alpha blending, from
# a page of anti-aliased coverage in main RAM, whose two glyphs change places halfway through.
#
# The movie scenes (#2111) show a 480 x 272 picture a frame, converted by the title's own
# sceMpegAvcCsc calls in seventeen strips of 16 rows, or by one call with NK_GE_SCENE_WHOLE set, which
# makes the same picture. movie-texture converts into main RAM and draws
# the buffer as a textured sprite with a subtitle over it; movie-target draws a GE frame and converts
# into that framebuffer after it. The guest fills the YCbCr planes itself, in the layout a decode
# leaves (src/rt/mpeg.c), so no H.264 stream or decoder is needed.
GE_SCENE_TITLE_STEM = "ge-scene-title"
GE_SCENE_FRAMES = 24
GE_SCENE_VIDEO_SIZE = (960, 544)   # twice the guest's picture: one of Anime4K's stages, exactly
GE_SCENE_CHECKPOINT_EVERY = 12   # VBLANKs; each one hashes all of guest memory
GE_SCENE_ACE_LINE = "v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off"


def ge_scene_title_source() -> str:
    """The C guest of the GE scene title, registered at the display-smoke entry."""
    return f"""// Written by tests/fixtures/display_smoke/generate.py (ge-scene-title); do not edit.
#include "recomp.h"
#include "ge_shared.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FRAMES {GE_SCENE_FRAMES}u
#define FB(n) (0x04000000u + ((n) & 1u) * 0x00088000u)   /* two 512 x 272 8888 framebuffers */
#define LIST 0x08900000u
#define VERTS 0x08910000u
#define PAGE 0x08A00000u

#define PICTURE 0x08B00000u     /* movie-texture's decoded buffer, 512 pixels a row */
#define YCBCR 0x08C00000u
#define MPEG 0x08D00000u         /* the sceMpeg handle word, then its context and two argument blocks */

static uint64_t s_digest = 1469598103934665603ull;
static uint32_t s_calls, s_list, s_vert;

static void fold(const void *bytes, size_t n) {{
    const uint8_t *b = bytes;
    for (size_t i = 0; i < n; i++) s_digest = (s_digest ^ b[i]) * 1099511628211ull;
}}

/* One import call, as a generated stub makes it; the guest's whole CpuState joins the digest. */
static uint32_t call(CpuState *s, uint32_t nid, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) {{
    s->r[4] = a0;
    s->r[5] = a1;
    s->r[6] = a2;
    s->r[7] = a3;
    (void)sr_syscall(s, nid);
    s_calls++;
    fold(s, sizeof *s);
    return s->r[2];
}}

static void put32(uint32_t addr, uint32_t value) {{ memcpy(SR_HOST(addr), &value, sizeof value); }}

static void cmd(uint32_t op, uint32_t arg) {{
    put32(s_list, (op << 24) | (arg & 0xFFFFFFu));
    s_list += 4u;
}}

/* A through-mode sprite over texels (u0, v0) to (u1, v1); every vertex carries a texture coordinate. */
static void sprite(float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1,
                   uint32_t rgba) {{
    const float at[2][5] = {{{{u0, v0, x0, y0, 0.0f}}, {{u1, v1, x1, y1, 0.0f}}}};
    cmd(0x10u, (s_vert >> 24) << 16);                       /* BASE */
    cmd(0x01u, s_vert);                                     /* VADDR */
    for (int i = 0; i < 2; i++) {{
        memcpy(SR_HOST(s_vert), at[i], 8u);
        put32(s_vert + 8u, rgba);
        memcpy(SR_HOST(s_vert + 12u), at[i] + 2, 12u);
        s_vert += 24u;
    }}
    cmd(0x04u, (6u << 16) | 2u);
}}

/* The state every list starts with: framebuffer `fb`, through-mode vertices, no tests, no blend. */
static void frame_begin(uint32_t fb) {{
    s_list = LIST;
    s_vert = VERTS;
    cmd(0x9Cu, fb & 0x00FFFFFFu);
    cmd(0x9Du, 512u | (0x04u << 16));
    cmd(0xD2u, 3u);
    static const uint8_t off[] = {{0xD3u, 0x1Du, 0x1Eu, 0x1Fu, 0x20u, 0x21u, 0x22u, 0x23u, 0x24u, 0x25u,
                                  0x27u, 0x28u, 0xE8u, 0xE9u, 0x15u, 0xD4u}};
    for (size_t i = 0; i < sizeof off; i++) cmd(off[i], 0u);
    cmd(0xE7u, 1u);
    cmd(0x16u, (271u << 10) | 479u);
    cmd(0xD5u, (271u << 10) | 479u);
    cmd(0x12u, 3u | (7u << 2) | (3u << 7) | (1u << 23));    /* float UV, 8888, float position, through */
}}

/* Texture `addr`, 8888, `bufw` texels a row, 2^log2w x 2^log2h; replace, linear, clamped. */
static void texture(uint32_t addr, uint32_t bufw, uint32_t log2w, uint32_t log2h) {{
    cmd(0x1Eu, 1u);
    cmd(0xA0u, addr);
    cmd(0xA8u, bufw | ((addr >> 24) << 16));
    cmd(0xB8u, log2w | (log2h << 8));
    cmd(0xC2u, 0u);
    cmd(0xC3u, 3u);
    cmd(0xC6u, 1u | 0x100u);
    cmd(0xC7u, 0x101u);
    cmd(0xC9u, 3u | 0x100u);
    cmd(0xCBu, 0u);
}}

/* Runs the list and reads pixel (2, 2): in every scene the same whatever the feature does. */
static void frame_draw(CpuState *s, uint32_t fb) {{
    cmd(0x0Fu, 0u);
    cmd(0x0Cu, 0u);
    call(s, 0x79D1C3FAu, 0u, 0u, 0u, 0u);                   /* sceKernelDcacheWritebackAll */
    call(s, 0xAB49E76Au, LIST, 0u, 0xFFFFFFFFu, 0u);        /* sceGeListEnQueue */
    call(s, 0xB287BD61u, 0u, 0u, 0u, 0u);                   /* sceGeDrawSync */
    const uint32_t corner = MEM_R32(fb + (2u * 512u + 2u) * 4u);
    fold(&corner, sizeof corner);
}}

/* Flips, waits for the VBLANK and reads the clock. */
static void frame_show(CpuState *s, uint32_t fb) {{
    call(s, 0x289D82FEu, fb, 512u, 3u, 1u);                 /* sceDisplaySetFrameBuf */
    call(s, 0x984C27E7u, 0u, 0u, 0u, 0u);                   /* sceDisplayWaitVblankStart */
    call(s, 0x369ED59Du, 0u, 0u, 0u, 0u);                   /* sceKernelGetSystemTimeLow: in v0 */
}}

/* Coverage of a texel by a ring (kind 0) or a slanted bar (kind 1), 4 x 4 samples. */
static uint32_t coverage(int kind, int x, int y) {{
    int n = 0;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) {{
            const float px = (float)x + ((float)i + 0.5f) / 4.0f - 6.0f;
            const float py = (float)y + ((float)j + 0.5f) / 4.0f - 7.0f;
            const float r2 = px * px + py * py * 0.7225f;
            n += kind == 0 ? r2 <= 27.0f && r2 >= 6.76f : fabsf(px + py * 0.55f) <= 1.4f;
        }}
    return (uint32_t)(n * 255 / 16);
}}

/* The 32 x 16 page: glyph `first` in the cell at texel 0, the other at texel 16. */
static void glyph_page(int first) {{
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 32; x++) {{
            const int cell = x / 16, in = x % 16;
            const uint32_t a = in < 12 && y < 14 ? coverage(cell ? !first : first, in, y) : 0u;
            put32(PAGE + (uint32_t)(y * 32 + x) * 4u, (a << 24) | 0x00FFFFFFu);
        }}
}}

static void scene_glyphs(CpuState *s) {{
    for (uint32_t frame = 0; frame < FRAMES; frame++) {{
        const uint32_t fb = FB(frame);
        if (frame == 0u) glyph_page(0);
        if (frame == FRAMES / 2u) glyph_page(1);
        frame_begin(fb);
        sprite(0.0f, 0.0f, 480.0f, 272.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0xFF302010u);
        texture(PAGE, 32u, 5u, 4u);
        cmd(0x21u, 1u);
        cmd(0xDFu, 2u | (3u << 4));                         /* source alpha, one minus source alpha */
        for (uint32_t i = 0; i < 24u; i++) {{
            const float x = 40.0f + (float)(i % 8u) * 13.0f, y = 40.0f + (float)(i / 8u) * 16.0f;
            const float u = ((i + frame) & 1u) ? 16.0f : 0.0f;
            sprite(x, y, x + 12.0f, y + 14.0f, u, 0.0f, u + 12.0f, 14.0f, 0xFFFFFFFFu);
        }}
        frame_draw(s, fb);
        frame_show(s, fb);
    }}
}}

/* A picture of hard-edged blocks and slanted lines that move each frame, as grey YCbCr planes. */
static void movie_planes(uint32_t frame) {{
    uint32_t plane[8];
    memcpy(plane, SR_HOST(YCBCR + 16u), sizeof plane);
    put32(YCBCR, 272u / 16u);                               /* what a decode writes: height, width / 16 */
    put32(YCBCR + 4u, 480u / 16u);
    for (uint32_t y = 0; y < 272u; y++)
        for (uint32_t x = 0; x < 480u; x++) {{
            const uint32_t strip = x >> 4, at = (strip >> 1) * 8u * 272u + (y >> 1) * 16u + (x & 15u);
            const int block = (((x + frame * 3u) / 20u) ^ (y / 20u)) & 1u, line = (x + 2u * y + frame) % 37u < 2u;
            *(uint8_t *)SR_HOST(plane[(strip & 1u) + 2u * (y & 1u)] + at) = line ? 235u : block ? 170u : 40u;
        }}
    for (int i = 4; i < 8; i++) memset(SR_HOST(plane[i]), 128, 480u * 272u / 8u);
}}

static void movie_open(CpuState *s) {{
    call(s, 0x682A619Bu, 0u, 0u, 0u, 0u);                   /* sceMpegInit */
    s->r[8] = 512u;
    s->r[9] = s->r[10] = 0u;
    call(s, 0xD8C5F121u, MPEG, MPEG + 0x100u, 0x10000u, 0u);   /* sceMpegCreate, no ring */
    s->r[8] = YCBCR;
    call(s, 0x67179B1Bu, MPEG, 1u, 480u, 272u);             /* sceMpegAvcInitYCbCr */
    put32(MPEG + 0x20000u, 0u);
    put32(MPEG + 0x20004u, 3u);
    call(s, 0xA11C7026u, MPEG, MPEG + 0x20000u, 0u, 0u);    /* sceMpegAvcDecodeMode: 8888 */
}}

/* The picture into `dest`: seventeen sceMpegAvcCsc calls of 16 rows, or one of 272. The range's y never
 * selects source rows, so the header's plane pointers move down to each strip's rows (8 bytes of each
 * luma plane a row, 4 of each chroma plane) and then back. */
static void movie_convert(CpuState *s, uint32_t dest) {{
    const uint32_t rows = getenv("NK_GE_SCENE_WHOLE") ? 272u : 16u;
    uint32_t plane[8];
    memcpy(plane, SR_HOST(YCBCR + 16u), sizeof plane);
    for (uint32_t y = 0; y < 272u; y += rows) {{
        for (uint32_t i = 0; i < 8u; i++) put32(YCBCR + 16u + 4u * i, plane[i] + y * (i < 4u ? 8u : 4u));
        put32(MPEG + 0x20010u, 0u);
        put32(MPEG + 0x20014u, 0u);
        put32(MPEG + 0x20018u, 480u);
        put32(MPEG + 0x2001Cu, rows);
        s->r[8] = dest + y * 2048u;
        if (call(s, 0x31BD0272u, MPEG, YCBCR, MPEG + 0x20010u, 512u) != 0u)
            fprintf(stderr, "GE_SCENE_TITLE: a conversion status=FAIL v0=0x%08x\\n", s->r[2]);
    }}
    for (uint32_t i = 0; i < 8u; i++) put32(YCBCR + 16u + 4u * i, plane[i]);
}}

static void scene_movie(CpuState *s, int into_target) {{
    movie_open(s);
    for (uint32_t frame = 0; frame < FRAMES; frame++) {{
        const uint32_t fb = FB(frame);
        movie_planes(frame);
        if (!into_target) movie_convert(s, PICTURE);
        frame_begin(fb);
        sprite(0.0f, 0.0f, 480.0f, 272.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0xFF302010u);
        if (!into_target) {{
            texture(PICTURE, 512u, 9u, 9u);
            sprite(0.0f, 0.0f, 480.0f, 272.0f, 0.0f, 0.0f, 480.0f, 272.0f, 0xFFFFFFFFu);
            cmd(0x1Eu, 0u);
            sprite(120.0f, 240.0f, 360.0f, 256.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0xFFF0F0F0u);
        }}
        frame_draw(s, fb);
        if (into_target) movie_convert(s, fb);
        frame_show(s, fb);
    }}
}}

static void ge_scene_entry(CpuState *s) {{
    const char *scene = getenv("NK_GE_SCENE");
    const uint32_t ra = s->r[31];
    if (scene && strcmp(scene, "glyphs") == 0) scene_glyphs(s);
    else if (scene && strcmp(scene, "movie-texture") == 0) scene_movie(s, 0);
    else if (scene && strcmp(scene, "movie-target") == 0) scene_movie(s, 1);
    else fprintf(stderr, "GE_SCENE_TITLE: no scene named '%s'\\n", scene ? scene : "");
    const uint32_t clock_us = s->r[2];
    printf("GE_SCENE_TITLE scene=%s calls=%u clock_us=%u cpu=%016llx\\n", scene ? scene : "", s_calls,
           clock_us, (unsigned long long)s_digest);
    uint64_t picture = 1469598103934665603ull;
    for (uint32_t i = 0; i < 512u * 272u * 2u; i++)
        picture = (picture ^ MEM_R32(0x04000000u + i * 4u)) * 1099511628211ull;
    printf("GE_SCENE_PICTURE %016llx\\n", (unsigned long long)picture);
    fflush(stdout);
    s->r[2] = 0;
    s->pc = ra;
}}

void sr_register_all(void) {{
    sr_exec_span_reset();
    (void)sr_exec_span_register(0x{ENTRY:08x}u, 0x{ENTRY + 8:08x}u);
    sr_register(0x{ENTRY:08x}u, ge_scene_entry);
}}
"""


def ge_scene_title(out: Path) -> int:
    """Write the GE scene title's C guest (mk/smoke_gates.mk compiles and links it)."""
    write_if_changed(out, ge_scene_title_source().encode("ascii"))
    return 0


class _NoVulkanGe(RuntimeError):
    """This host has no Vulkan device or window for the GPU GE: the route is NOT_RUN."""


class _GeSceneRun(NamedTuple):
    """What one run of the GE scene title left. Not a dataclass: this file is loaded without a
    sys.modules entry, which a dataclass needs on Python 3.14."""

    guest: str                    # calls, guest clock and CpuState digest
    picture: str                  # the hash of both framebuffers
    readbacks: int                # the renderer's readbacks (GEGPU stats); 0 on the software GE
    checkpoints: list[dict[str, str]]
    flight: dict
    log: str
    video: tuple[bytes, ...] = ()   # each recorded picture's digest, when the run recorded


def _offscreen_if_headless(env: dict[str, str]) -> None:
    if os.name != "nt" and not any(env.get(key) for key in ("DISPLAY", "WAYLAND_DISPLAY", "SDL_VIDEODRIVER",
                                                            "SDL_VIDEO_DRIVER")):
        env["SDL_VIDEODRIVER"] = "offscreen"   # SDL's own no-display driver still gives a Vulkan surface


def _ge_scene_run(build_dir: Path, scene: str, work: Path, env_set: dict[str, str], title: str = "") -> _GeSceneRun:
    """Run one scene at render scale 4 in a hidden window, with checkpoints and a flight bundle.

    Every inherited SR_ variable is dropped first, so only `env_set` decides the run. An env_set with
    SR_VIDEOREC_DIR records the run as raw pictures; one with SR_GPU_GE=0 runs the software GE, whose
    frames the CPU presents. `title` is a mutant's suffix."""
    stem = GE_SCENE_TITLE_STEM + title
    executable = (build_dir / f"{stem}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / stem).resolve()
    work.mkdir(parents=True)
    env = {key: value for key, value in os.environ.items() if not key.startswith("SR_")}
    _offscreen_if_headless(env)
    env.update({
        "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
        "NK_GE_SCENE": scene,
        "SR_WINDOW_HIDDEN": _window_hidden(), "SR_GPU_GE": "1", "SR_RESOLUTION_SCALE": "4",
        "SR_VSYNC": "0", "SR_FPS_CAP": "0", "SR_GPU_STATS": "1",
        "SR_REPLAY_CHECKPOINTS": str(work / "run.ckpt"), "SR_REPLAY_CHECKPOINT_EVERY": str(GE_SCENE_CHECKPOINT_EVERY),
        "SR_FLIGHT": "ge,hle,sched,present;4096", "SR_FLIGHT_OUTPUT": str(work / "flight.json"),
        "SR_ACE_REPORT": str(work / "ace.json"),
        **env_set,
    })
    done = subprocess.run(
        [str(executable), "--image", str((build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()),
         f"0x{BASE:08x}", f"0x{ENTRY:08x}", "none", "none", "--sched", "--gui"],
        cwd=work, env=env, capture_output=True, text=True, timeout=120, check=False)
    log = done.stdout + done.stderr
    write_if_changed(build_dir / f"{GE_SCENE_TITLE_STEM}.{work.name}.log", log.encode("utf-8"))
    if done.returncode == 0 and ("gui_init: SDL3/Vulkan init failed" in log or
                                 "phase=window_ready backend=gdi" in log):
        raise _NoVulkanGe("no_vulkan_device_or_window")
    guest = re.search(r"^GE_SCENE_TITLE (scene=\S+ calls=\d+ clock_us=\d+ cpu=[0-9a-f]{16})$", log, re.MULTILINE)
    picture = re.search(r"^GE_SCENE_PICTURE ([0-9a-f]{16})$", log, re.MULTILINE)
    software = env["SR_GPU_GE"] == "0"
    stats = ["0"] if software else re.findall(r"^GEGPU stats: .* readback=(\d+) .* final=1$", log, re.MULTILINE)
    failure = evidence_failure(log, (f"BOOT_EVENT phase=render_path presenter=vulkan ge={'software' if software else 'gpu'}",),
                               ("UNKNOWN NID", "NONPLT_MISS", "status=FAIL", "GE_SCENE_TITLE: no scene"))
    if done.returncode != 0 or failure or not guest or not picture or len(stats) != 1:
        sys.stderr.write(log)
        raise RuntimeError(f"the {scene} scene ({work.name}) exited {done.returncode}: "
                           f"{failure or 'its result lines are missing'}")
    lines = [line.split() for line in (work / "run.ckpt").read_text(encoding="utf-8").splitlines()
             if line.startswith("NKCKPT v=1 ")]
    checkpoints = [dict(field.split("=", 1) for field in line[2:]) for line in lines]
    if len(checkpoints) < GE_SCENE_FRAMES // GE_SCENE_CHECKPOINT_EVERY:
        raise RuntimeError(f"the {scene} scene ({work.name}) wrote {len(checkpoints)} checkpoints")
    flight = json.loads((work / "flight.json").read_text(encoding="utf-8"))
    if flight["recorder"]["dropped"] != 0:
        raise RuntimeError(f"the {scene} scene ({work.name}) dropped flight events")
    video: list[bytes] = []
    if "SR_VIDEOREC_DIR" in env:
        record = json.loads((Path(env["SR_VIDEOREC_DIR"]) / "record.json").read_text(encoding="utf-8"))
        size = int(record["width"]) * int(record["height"]) * 4
        if record["status"] != "PASS" or (record["width"], record["height"]) != GE_SCENE_VIDEO_SIZE:
            raise RuntimeError(f"the {scene} scene ({work.name}) recorded {record['status']} "
                               f"{record['width']}x{record['height']}: {record['reason']}")
        with (Path(env["SR_VIDEOREC_DIR"]) / "video.bgr0").open("rb") as raw:
            while picture_bytes := raw.read(size):
                video.append(hashlib.sha256(picture_bytes).digest())
        if len(video) != int(record["frames"]):
            raise RuntimeError(f"the {scene} scene ({work.name}) recorded {len(video)} pictures, not {record['frames']}")
    return _GeSceneRun(guest.group(1), picture.group(1), int(stats[0]), checkpoints, flight, log, tuple(video))


def _ge_scene_runs(build_dir: Path, scene: str, temp: Path, group: str, env_sets: dict[str, dict[str, str]],
                   title: str = "") -> dict[str, _GeSceneRun]:
    """One run of the scene for each named environment, side by side: no run here follows the host's clock."""
    with ThreadPoolExecutor(max_workers=min(4, os.cpu_count() or 1)) as pool:
        jobs = {name: pool.submit(_ge_scene_run, build_dir, scene, temp / f"{scene}-{group}-{name}", env_set, title)
                for name, env_set in env_sets.items()}
        return {name: job.result() for name, job in jobs.items()}


def _ge_scene_same_guest(what: str, base: _GeSceneRun, other: _GeSceneRun, picture_same: bool | None) -> None:
    """`other` is `base` to the guest: its calls in order with their arguments and results, the clock,
    every thread's registers, the scheduler and main RAM at every checkpoint, and the renderer's
    readbacks. With picture_same, all of VRAM too; with False the picture must differ, or the
    comparison could not have seen the feature; with None it may."""
    if other.guest != base.guest:
        raise RuntimeError(f"{what} changed what the guest saw: {base.guest} against {other.guest}")
    if other.readbacks != base.readbacks:
        raise RuntimeError(f"{what} changed the renderer's readbacks: {base.readbacks} against {other.readbacks}")
    if len(base.checkpoints) != len(other.checkpoints):
        raise RuntimeError(f"{what} changed the VBLANK count: {len(base.checkpoints)} against "
                           f"{len(other.checkpoints)} checkpoints")
    for a, b in zip(base.checkpoints, other.checkpoints, strict=True):
        split = [name for name in sorted(set(a) | set(b)) if a.get(name) != b.get(name)
                 and (picture_same or not name.startswith("vram."))]
        if split:
            raise RuntimeError(f"{what} changed the guest at VBLANK {a.get('frame')}: {', '.join(split)}")
    # The host's own output events and the run's stamp are not the guest's.
    events = [[[event[key] for key in sorted(event) if key != "sequence"] for event in
               _without_host_present_events(run.flight, keep_vblank_count=True)["events"]] for run in (base, other)]
    if not events[0] or events[0] != events[1]:
        raise RuntimeError(f"{what} changed the guest's flight events ({len(events[0])} against {len(events[1])})")
    if picture_same is not None and (other.picture == base.picture) != picture_same:
        raise RuntimeError(f"{what} {'changed' if picture_same else 'did not change'} the picture")


# The scene checks guest memory at 1, 12 and 24. Include #6270's two samples too.
_GLYPH_VBLANKS = (1, 5, 12, 20, 24)


def _glyph_vram(dirs: dict[str, Path], at: str, lavapipe: bool) -> str:
    end = 2 * 512 * 272 * 4   # FB(0) and FB(1) in ge_scene_title_source, adjacent from VRAM offset 0
    peaks = {"authentic": 0, "key-on": 0}
    for frame in _GLYPH_VBLANKS:
        dumps = {}
        for name, folder in dirs.items():
            path = folder / f"vram_{frame}.bin"
            try:
                dumps[name] = path.read_bytes()
            except OSError as exc:
                raise RuntimeError(f"{name} {at} could not read {path.name}") from exc
            if len(dumps[name]) != 2 * 1024 * 1024:
                raise RuntimeError(f"{name} {at} wrote the wrong VRAM size at VBLANK {frame}")
        base = dumps["no-key"]
        if dumps["key-off"] != base:
            raise RuntimeError(f"glyphs=off {at} changed VRAM at VBLANK {frame}")
        for name in peaks:
            other = dumps[name]
            if other[end:] != base[end:]:
                raise RuntimeError(f"{name} {at} changed VRAM outside the framebuffers at VBLANK {frame}")
            if other != base:
                peak = max(abs(a - b) for a, b in zip(base[:end], other[:end], strict=True))
                peaks[name] = max(peaks[name], peak)
                if name == "authentic" and lavapipe and peak > 2:
                    raise RuntimeError(f"Authentic {at} pixel difference {peak} exceeds 2 at VBLANK {frame}")
    return (f"authentic_max={peaks['authentic']} limit={'2' if lavapipe else 'unmeasured'} "
            f"glyphs_max={peaks['key-on']}")


def glyph_scene(build_dir: Path) -> int:
    """Sharp game text (#2110) through the whole runtime: glyphs=on changes the picture and nothing else.

    On the turbo clock (SR_NOVBPACE=1) and on the deterministic one, the glyphs scene runs Authentic,
    in an Enhanced run without the glyphs key and with glyphs=off. At render scale 1 the three must be
    the same run, VRAM included. At 4x the two Enhanced ones must be, and Authentic may differ from
    them only in the framebuffers, since Enhanced filters finer there (docs/ENHANCEMENT_CONTRACT.md, section
    11.1). With glyphs=on at 4x it must draw rebuilt glyphs, before and after the page changes, and be
    the run without the key but for the picture (see _ge_scene_same_guest).
    """
    build_dir = build_dir.resolve()
    lines = {"authentic": "off", "no-key": GE_SCENE_ACE_LINE, "key-off": f"{GE_SCENE_ACE_LINE};glyphs=off",
             "key-on": f"{GE_SCENE_ACE_LINE};glyphs=on"}
    results = []
    with tempfile.TemporaryDirectory(prefix="display-smoke-glyphs-") as temp:
        for clock, scale in (("turbo", 1), ("turbo", 4), ("deterministic", 1), ("deterministic", 4)):
            env = {"SR_NOVBPACE" if clock == "turbo" else "SR_DETERMINISTIC_CLOCK": "1",
                   "SR_RESOLUTION_SCALE": str(scale)}
            at = f"on the {clock} clock at {scale}x"
            env_sets = {name: {"SR_ACE": line, **env} for name, line in lines.items() if name != "key-on" or scale > 1}
            dirs = {}
            if scale > 1:
                for name, settings in env_sets.items():
                    folder = Path(temp) / f"{clock}-{name}"
                    folder.mkdir()
                    dirs[name] = folder
                    settings.update(SR_VRAMDUMP=",".join(map(str, _GLYPH_VBLANKS)), SR_VRAMDUMP_DIR=str(folder))
            try:
                runs = _ge_scene_runs(build_dir, "glyphs", Path(temp), f"{clock}-{scale}x", env_sets)
            except _NoVulkanGe as reason:
                print(f"DISPLAY_SMOKE_GLYPHS status=NOT_RUN reason={reason}")
                return 0
            base = runs["no-key"]
            for name in ("no-key", "key-off", "authentic"):
                if "GLYPHS:" in runs[name].log:
                    raise RuntimeError(f"the {name} run {at} started sharp game text")
            _ge_scene_same_guest(f"glyphs=off {at}", base, runs["key-off"], True)
            _ge_scene_same_guest(f"Authentic {at}", base, runs["authentic"], None if scale > 1 else True)
            result = (f"{base.guest.split(' ', 1)[1]} checkpoints={len(base.checkpoints)} "
                      f"readbacks={base.readbacks}")
            if scale > 1:       # sharp game text is idle at 1x
                drawn = re.search(r"^GLYPHS: draws \(bound=(\d+), tiles_built=(\d+), ", runs["key-on"].log, re.MULTILINE)
                # Two glyphs, and two more once the page changed; every sprite of every frame bound one.
                if not drawn or int(drawn.group(1)) != 24 * GE_SCENE_FRAMES or int(drawn.group(2)) != 4:
                    raise RuntimeError(f"glyphs=on {at} drew {drawn.group(0) if drawn else 'no glyph'}")
                _ge_scene_same_guest(f"glyphs=on {at}", base, runs["key-on"], False)
                # Only lavapipe has a measured limit for the finer filter (#6270).
                lavapipe = "sdl3vk: using llvmpipe " in base.log
                result += f" bound={drawn.group(1)} " + _glyph_vram(dirs, at, lavapipe)
            results.append(f"{clock}-{scale}x[{result}]")
    print(f"DISPLAY_SMOKE_GLYPHS status=PASS {' '.join(results)} 1x:authentic=no-key=key-off:IDENTICAL "
          "4x:no-key=key-off:IDENTICAL authentic:PICTURE_AT_MOST key-on:PICTURE_ONLY")
    return 0


_MOVIE_PRESENTS_RE = re.compile(r"^sdl3vk: the movie upscaler made (\d+) (recorded )?presents, (\d+) through "
                                r"Anime4K, (\d+) of them GE movie frames$", re.MULTILINE)


MOVIE_SCENES = ("movie-texture", "movie-target")
MOVIE_MUTANT_SUFFIX = "-no-movie-match"   # ge_gpu.c built with NK_MOVIE_MUTANT_NO_MATCH (mk/smoke_gates.mk)


def movie_scene(build_dir: Path, title: str = "", scenes: tuple[str, ...] = MOVIE_SCENES) -> int:
    """The movie upscaler on movies the GE presents (#2111), through the whole runtime.

    Each movie scene runs on the deterministic clock and is recorded with the upscaler off, set to
    FSR 1 and set to Anime4K. The three runs must be one to the guest, VRAM included
    (_ge_scene_same_guest), while every picture of the movie in the recording is another picture with
    each upscaler, and the window's and the recording's upscaler both count GE movie frames. What
    Anime4K makes of movie-target's pictures must be what it makes of the same pictures when the
    software GE runs and the CPU presents them. A run that converts each picture whole must show and
    record the same pictures as the strips, so the strips are the movie. The glyphs scene, which holds no movie, must record
    the same pictures with the upscaler on and off.
    """
    build_dir = build_dir.resolve()
    results = []
    with tempfile.TemporaryDirectory(prefix="display-smoke-movie-") as temp_name:
        temp = Path(temp_name)

        def env_for(scene: str, name: str, movie: str, **more: str) -> dict[str, str]:
            return {"SR_DETERMINISTIC_CLOCK": "1", "SR_RESOLUTION_SCALE": "1", "SR_MOVIE_UPSCALE": movie,
                    "SR_VIDEOREC_DIR": str(temp / f"video-{scene}-{name}"), "SR_VIDEOREC_CODEC": "raw",
                    "SR_VIDEOREC_SIZE": f"{GE_SCENE_VIDEO_SIZE[0]}x{GE_SCENE_VIDEO_SIZE[1]}", **more}

        for scene in scenes:
            env_sets = {name: env_for(scene, name, name) for name in ("off", "fsr1", "anime4k")}
            env_sets["whole"] = env_for(scene, "whole", "off", NK_GE_SCENE_WHOLE="1")
            if scene == "movie-target":
                env_sets["cpu"] = env_for(scene, "cpu", "anime4k", SR_GPU_GE="0")
            try:
                runs = _ge_scene_runs(build_dir, scene, temp, "det", env_sets, title)
            except _NoVulkanGe as reason:
                if title:
                    raise
                print(f"DISPLAY_SMOKE_MOVIE status=NOT_RUN reason={reason}")
                return 0
            base = runs["off"]
            if _MOVIE_PRESENTS_RE.search(base.log):
                raise RuntimeError(f"the {scene} scene used the movie upscaler with it off")
            if (runs["whole"].picture, runs["whole"].video) != (base.picture, base.video):
                raise RuntimeError(f"{scene}'s strips are not the picture a whole conversion makes")
            for name in ("fsr1", "anime4k"):
                run = runs[name]
                _ge_scene_same_guest(f"{scene} with SR_MOVIE_UPSCALE={name}", base, run, True)
                counted = {bool(match[2]): (int(match[3]), int(match[4]))
                           for match in _MOVIE_PRESENTS_RE.finditer(run.log)}
                for recorded, where in ((False, "window"), (True, "recording")):
                    through, movies = counted.get(recorded, (0, 0))
                    if movies < GE_SCENE_FRAMES - 1:
                        raise RuntimeError(f"no GE movie frame: the {where}'s {name} upscaler took {movies} of "
                                           f"{scene}'s {GE_SCENE_FRAMES} pictures")
                    if (through == movies) != (name == "anime4k"):
                        raise RuntimeError(f"{through} of {scene}'s {movies} pictures in the {where} went through Anime4K")
                if len(run.video) != len(base.video):
                    raise RuntimeError(f"{scene} recorded {len(run.video)} pictures with {name} and {len(base.video)} off")
                changed = {a for a, b in zip(base.video, run.video, strict=True) if a != b}
                if len(changed) < GE_SCENE_FRAMES - 1:
                    raise RuntimeError(f"{name} changed {len(changed)} of {scene}'s pictures in the recording")
            if set(runs["fsr1"].video) & set(runs["anime4k"].video) - set(base.video):
                raise RuntimeError(f"FSR 1 and Anime4K made the same picture of {scene}'s movie")
            if "cpu" in runs:
                made = set(runs["anime4k"].video) - set(base.video)
                missing = made - set(runs["cpu"].video)
                if missing:
                    raise RuntimeError(f"{len(missing)} of {scene}'s {len(made)} pictures are not what the movie "
                                       "upscaler makes of the same pictures when the CPU presents them")
            results.append(f"{scene}[{base.guest.split(' ', 1)[1]} pictures={len(base.video)} changed={len(changed)}]")
        plain = _ge_scene_runs(build_dir, "glyphs", temp, "movie", {
            name: env_for("glyphs", name, name) for name in ("off", "anime4k")}, title)
        _ge_scene_same_guest("a scene with no movie and SR_MOVIE_UPSCALE=anime4k", plain["off"], plain["anime4k"], True)
        if plain["off"].video != plain["anime4k"].video or _MOVIE_PRESENTS_RE.search(plain["anime4k"].log):
            raise RuntimeError("the movie upscaler took a scene that holds no movie")
    print(f"DISPLAY_SMOKE_MOVIE status=PASS {' '.join(results)} guest=IDENTICAL strips=WHOLE_PICTURE cpu_presented=SAME_PICTURES "
          "no_movie=UNCHANGED")
    return 0


def movie_scene_mutant(build_dir: Path) -> int:
    """A renderer that never matches a decoded picture leaves each scene's movie to the GE: each must fail."""
    for scene in MOVIE_SCENES:
        try:
            movie_scene(build_dir, MOVIE_MUTANT_SUFFIX, (scene,))
        except _NoVulkanGe as reason:
            print(f"DISPLAY_SMOKE_MOVIE_MUTANT status=NOT_RUN reason={reason}")
            return 0
        except RuntimeError as failure:
            if "no GE movie frame" not in str(failure):
                raise
            print(f"DISPLAY_SMOKE_MOVIE_MUTANT status=PASS scene={scene} killed=\"{failure}\"")
        else:
            raise RuntimeError(f"the {scene} scene passed without the provenance match")
    return 0


def run_quit(build_dir: Path, win32: bool | None = None) -> int:
    """Close the runtime's window while the fixture guest is still running (#1377).

    A quit stops the scheduler at its next boundary and the run ends through the driver's
    teardown: the close is reported (``phase=quit_requested``), the driver's code after the
    scheduler runs (its ``done (hit_hle=`` line), and the process exits 0. Before #1377 the
    close called exit() from inside the presenter, so the driver never got there. The fixture
    registers no exit callback, so the stop is due at once (hle-thread-selftest covers the
    callback window). Windows only: the close is a WM_CLOSE to the window, which the default
    SDL3/Vulkan presenter and the GDI fallback both receive; ``SR_VIDEO`` picks between them.
    ``win32`` overrides the host check, for tests.
    """
    if not (os.name == "nt" if win32 is None else win32):
        print("DISPLAY_SMOKE_QUIT status=SKIP reason=no_win32_window")
        return 0
    build_dir = build_dir.resolve()
    frames = int(_read_manifest(build_dir / "fixture")["frames"])
    if frames < 600:
        raise RuntimeError(
            f"the quit route needs a guest that outlives the close: build it with "
            f"DISPLAY_SMOKE_BUILD_FRAMES of 600 or more (this one has {frames})"
        )
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    command = [
        str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}",
        "none", "none", "--gui",
    ]
    with tempfile.TemporaryDirectory(prefix="display-smoke-quit-", dir=build_dir) as temp:
        sandbox = Path(temp)
        events_path = sandbox / "boot.events"
        env = os.environ.copy()
        env["SR_BOOT_EVENT_FILE"] = str(events_path)
        # Closing a window needs no window on screen (#3347): WM_CLOSE reaches a hidden one too.
        env["SR_WINDOW_HIDDEN"] = _window_hidden()
        # Scripted routes end or pause the run themselves; none may decide this one.
        for key in ("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_EXIT_AT_VBLANK", "SR_PADSCRIPT",
                    "SR_PAUSE_SCRIPT", "SR_GE_CAPTURE_FRAME"):
            env.pop(key, None)
        stdout_path = sandbox / "runtime.stdout.capture"
        stderr_path = sandbox / "runtime.stderr.capture"
        events = ""
        with stdout_path.open("w", encoding="utf-8") as stdout_file, \
                stderr_path.open("w", encoding="utf-8") as stderr_file:
            process = subprocess.Popen(command, cwd=ROOT, env=env, stdout=stdout_file,
                                       stderr=stderr_file, text=True)
            try:
                deadline = time.monotonic() + 60
                while process.poll() is None and time.monotonic() < deadline:
                    if events_path.is_file():
                        events = events_path.read_text(encoding="utf-8", errors="replace")
                        if "BOOT_EVENT phase=first_frame" in events:
                            break
                    time.sleep(0.02)
                if process.poll() is not None:
                    raise RuntimeError(f"the runtime exited {process.returncode} before the close")
                if "BOOT_EVENT phase=first_frame" not in events:
                    raise RuntimeError("the runtime presented no first frame within 60 s")
                closed_at = time.monotonic()
                shown = _request_player_window_close(process, "runtime")
                if shown is not None and shown != (env["SR_WINDOW_HIDDEN"] == "0"):
                    raise RuntimeError(
                        f"the runtime's window was {'shown' if shown else 'hidden'}, but "
                        f"SR_WINDOW_HIDDEN={env['SR_WINDOW_HIDDEN']} asked for it "
                        f"{'shown' if env['SR_WINDOW_HIDDEN'] == '0' else 'hidden'}")
                try:
                    process.wait(timeout=30)
                except subprocess.TimeoutExpired as error:
                    raise RuntimeError("the runtime did not stop within 30 s of the close") from error
                stop_seconds = time.monotonic() - closed_at
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=5)
        if events_path.is_file():
            events = events_path.read_text(encoding="utf-8", errors="replace")
        stdout = stdout_path.read_text(encoding="utf-8", errors="replace")
        stderr = stderr_path.read_text(encoding="utf-8", errors="replace")
    write_if_changed(build_dir / f"{ARTIFACT_STEM}.quit.stdout.log", stdout.encode("utf-8"))
    write_if_changed(build_dir / f"{ARTIFACT_STEM}.quit.stderr.log", stderr.encode("utf-8"))
    combined = stdout + stderr
    if process.returncode != 0:
        sys.stderr.write(combined)
        raise RuntimeError(f"the runtime exited {process.returncode} after the close")
    markers = (
        "BOOT_EVENT phase=window_ready",
        "BOOT_EVENT phase=quit_requested",
        "SR_QUIT: the run stops at the scheduler's next boundary",
        "done (hit_hle=",
    )
    forbidden = ("Guest requested exit", "UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT")
    if failure := evidence_failure(combined + events, markers, forbidden):
        sys.stderr.write(combined)
        raise RuntimeError(f"quit evidence {failure}")
    print(f"DISPLAY_SMOKE_QUIT status=PASS exit=0 stop_after_close_s={stop_seconds:.2f}")
    return 0


#: How many consecutive vblanks run_vramdump asks the capture run to dump (SR_VRAMDUMP_MAX_VBLANKS),
#: from the first vblank the runtime counts. On the host clock the first presented frame moved
#: with the host's load: vblank 1 on an idle machine, 2 or 3 with 16 busy processes competing
#: (80 runs) and in both hosted failures of #2200, 6 on a loaded WSL2 host, and past the window
#: with busy loops sharing the runtime's core (#3650). Both runs now use the deterministic clock
#: (VRAMDUMP_CLOCK), where guest time no longer follows the host's. The capture is still judged on
#: what it proves, not on how early it came; the step reports the vblank on its PASS line.
VRAMDUMP_WINDOW = 8
VRAMDUMP_FIRST_VBLANK = 1
#: The clock run_vramdump runs the fixture on (#3650): the deterministic clock, not paced, as the
#: recording step runs it, so which vblank presents first does not depend on how busy the host is.
#: The runtime reports PASS only for a vblank whose frame the presenter accepted, which matters
#: here: on this clock the presenter declines most guest flips.
VRAMDUMP_CLOCK = {"SR_DETERMINISTIC_CLOCK": "1", "SR_NOVBPACE": None}


def first_presented_vblank(output: str) -> int | None:
    """The vblank of the first ``HOST_PRESENT_SUBMITTED`` line of a ``SR_PRESENT_TRACE`` run."""
    match = re.search(r"HOST_PRESENT_SUBMITTED f=(\d+)", output)
    return int(match.group(1)) if match else None


def vramdump_capture_failure(output: str, window: range) -> str | None:
    """Why a capture run's output does not prove a present-aligned VRAM capture, or None.

    Which vblank a run presents first is not something this check pins: on the host clock it
    moved with how busy the machine was (#2200, #3650), so the capture run is not required to
    present the vblank the baseline run presented first, nor by a fixed latest vblank. What stays
    strict is what the capture proves, judged on the capture run's own trace
    (``SR_PRESENT_TRACE``): the window holds the vblank it presented first (the frame
    ``frame_first.ppm`` is of), every ``VRAMDUMP vblank=N PASS`` is a vblank it presented and one
    that was requested, that first frame was captured, and none reported FAIL.
    """
    presented = {int(value) for value in re.findall(r"HOST_PRESENT_SUBMITTED f=(\d+)", output)}
    passed = [int(value) for value in re.findall(r"VRAMDUMP vblank=(\d+) PASS", output)]
    failed = re.findall(r"VRAMDUMP vblank=(\d+) FAIL", output)
    first, last = window.start, window[-1]
    if failed:
        return f"the capture reported FAIL at vblank {failed[0]}"
    first_presented = first_presented_vblank(output)
    if first_presented is None or first_presented not in window:
        return (f"the capture run's first presented vblank ({first_presented}) is not in the "
                f"requested window {first}..{last}, so its first-frame PPM has no VRAM capture")
    if not passed:
        return (f"the requested window {first}..{last} presented vblanks "
                f"{sorted(presented & set(window))} but produced no VRAM capture")
    for vblank in passed:
        if vblank not in window:
            return f"VRAM capture reported PASS for vblank {vblank}, which was not requested"
        if vblank not in presented:
            return f"VRAM capture reported PASS for vblank {vblank}, which the run did not present"
    if len(set(passed)) != len(passed):
        return f"VRAM capture reported PASS twice for one vblank: {passed}"
    if first_presented not in passed:
        return (f"the first presented vblank {first_presented} produced no VRAM capture "
                f"(captured {sorted(passed)})")
    return None


def first_frame_vram_sidecar(capture_dir: Path, first_presented: int, passes: int,
                             expected_rgb: bytes) -> Path:
    """The sidecar of the capture run's first presented vblank, once it proves that frame.

    ``expected_rgb`` is the 480x272 RGB the host sink wrote for that same first present. The
    sidecar of exactly that vblank must carry the display framebuffer's address, stride and format
    and hold those pixels, and the run must have written one sidecar per reported PASS. Another
    vblank's sidecar that happens to match does not stand in for it (#2200).
    """
    sidecars = sorted(capture_dir.glob("vram_*.json"))
    if not sidecars:
        raise RuntimeError("no selected vblank produced a VRAM sidecar")
    if len(sidecars) != passes:
        raise RuntimeError(f"{passes} vblanks reported PASS but {len(sidecars)} VRAM sidecars exist")
    candidate = capture_dir / f"vram_{first_presented}.json"
    if not candidate.is_file():
        raise RuntimeError(f"the first presented vblank {first_presented} has no VRAM sidecar")
    sidecar = json.loads(candidate.read_text(encoding="utf-8"))
    display = sidecar.get("display_framebuffer", {})
    if (display.get("addr") != f"0x{FRAMEBUFFER:08x}" or
            display.get("stride") != STRIDE or display.get("format_code") != PIXEL_FORMAT):
        raise RuntimeError(f"captured display framebuffer metadata mismatch: {display}")
    raw_image = (candidate.parent / sidecar["vram"]["image_file"]).read_bytes()
    row_bytes = STRIDE * 4
    for y in range(DISPLAY_HEIGHT):
        row = raw_image[y * row_bytes:y * row_bytes + DISPLAY_WIDTH * 4]
        rgb = bytearray(DISPLAY_WIDTH * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[0::4], row[1::4], row[2::4]
        if bytes(rgb) != expected_rgb[y * DISPLAY_WIDTH * 3:(y + 1) * DISPLAY_WIDTH * 3]:
            samples = []
            for sample_y in (0, 128, 263, 264, 265, 271):
                raw_at = sample_y * row_bytes
                ppm_at = sample_y * DISPLAY_WIDTH * 3
                samples.append(f"y{sample_y}:vram={raw_image[raw_at:raw_at + 4].hex()}"
                               f"/ppm={expected_rgb[ppm_at:ppm_at + 3].hex()}")
            raise RuntimeError(
                f"the VRAM capture of the first presented vblank {first_presented} "
                f"({len(sidecars)} captured) does not match the offscreen presented PPM at row {y}; "
                + ",".join(samples))
    return candidate


def vramdump_pass_line(output: str, pipeline_cache_exit: str) -> str:
    """The step's PASS line, naming the vblank the capture run's own trace presented first."""
    return ("DISPLAY_SMOKE_VRAMDUMP status=PASS bounded_sidecars=1..8 "
            f"first_present_vblank={first_presented_vblank(output)} "
            f"present_bytes=IDENTICAL png_pixels=IDENTICAL pipeline_cache_exit={pipeline_cache_exit}")


def run_vramdump(build_dir: Path) -> int:
    """Prove present-aligned VRAM capture and the host PNG decoder on this fixture."""
    build_dir = build_dir.resolve()
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    if not executable.is_file() or not image_path.is_file():
        raise RuntimeError("display-smoke runtime and generated image must be built first")

    command = [
        str(executable), "--image", str(image_path),
        f"0x{BASE:08x}", f"0x{ENTRY:08x}", "none", "none", "--sched", "--gui",
    ]

    def launch(work_dir: Path, *, capture_vblank: int | None) -> subprocess.CompletedProcess[str]:
        env = os.environ.copy()
        for name in ("SR_FBDUMP", "SR_FIRST_FRAME_DUMP", "SR_VRAMDUMP",
                     "SR_VRAMDUMP_DIR", "SR_EXIT_AT_VBLANK"):
            env.pop(name, None)
        env.update({
            "SDL_VIDEO_DRIVER": "dummy", "SDL_VIDEODRIVER": "dummy",
            "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
            "SR_VIDEO": "offscreen", "SR_PRESENT_TRACE": "1",
            "SR_FIRST_FRAME_DUMP": "1",
        })
        for name, value in VRAMDUMP_CLOCK.items():
            if value is None:
                env.pop(name, None)
            else:
                env[name] = value
        if capture_vblank is not None:
            env["SR_VRAMDUMP"] = capture_vblank
            env["SR_VRAMDUMP_DIR"] = str(work_dir / "capture")
            (work_dir / "capture").mkdir()
        completed = subprocess.run(
            command, cwd=work_dir, env=env, capture_output=True, text=True,
            timeout=30, check=False,
        )
        if completed.returncode:
            raise RuntimeError(
                f"display-smoke {'capture' if capture_vblank is not None else 'baseline'} exited "
                f"{completed.returncode}: {completed.stdout}{completed.stderr}"
            )
        combined = completed.stdout + completed.stderr
        if "HOST_PRESENT_SUBMITTED" not in combined:
            raise RuntimeError(
                "display-smoke VRAM check did not observe a submitted present: " + combined
            )
        return completed

    with tempfile.TemporaryDirectory(prefix="display-smoke-vramdump-") as temporary:
        root = Path(temporary)
        baseline_dir = root / "baseline"
        capture_dir = root / "capture-run"
        baseline_dir.mkdir()
        capture_dir.mkdir()
        baseline = launch(baseline_dir, capture_vblank=None)
        presents = re.findall(r"HOST_PRESENT_SUBMITTED f=(\d+)",
                              baseline.stdout + baseline.stderr)
        if not presents:
            raise RuntimeError("display-smoke baseline did not report its first presented vblank")
        # The baseline run proves a frame is presented and gives the reference PPM. The capture
        # run is another process, so the window starts at the first vblank and the run is judged
        # on its own trace (#2200), not on the vblank the baseline run presented first.
        window = range(VRAMDUMP_FIRST_VBLANK, VRAMDUMP_FIRST_VBLANK + VRAMDUMP_WINDOW)
        selection = list(window)
        selected_vblanks = ",".join(str(vblank) for vblank in selection)
        captured = launch(capture_dir, capture_vblank=selected_vblanks)
        baseline_ppm = baseline_dir / "frame_first.ppm"
        capture_ppm = capture_dir / "frame_first.ppm"
        if not baseline_ppm.is_file() or not capture_ppm.is_file():
            raise RuntimeError("offscreen host sink did not publish its first-frame PPM")
        # Each run's first frame must be exactly one guest frame of the stripe pattern (the one
        # its first pixel names), checked against its own frame (#2200). Both runs are on the
        # deterministic clock, so the guest frame each presents first is the same whatever the
        # host's load: a capture run that shows another first frame is refused by name, a check
        # on guest content that no host timing moves (#3650).
        frames = int(_read_manifest(build_dir / "fixture")["frames"])
        baseline_frame = _require_exact_present_pixels(baseline_ppm, frames, "baseline")
        capture_frame = _require_exact_present_pixels(capture_ppm, frames, "capture")
        if capture_frame != baseline_frame:
            raise RuntimeError(
                f"the capture run's first presented picture is guest frame {capture_frame}, but the "
                f"baseline run's is guest frame {baseline_frame}; on the deterministic clock both "
                "runs present the same first frame")
        if baseline_ppm.read_bytes() != capture_ppm.read_bytes():
            raise RuntimeError("enabling SR_VRAMDUMP changed the presented PPM bytes")
        captured_output = captured.stdout + captured.stderr
        if failure := vramdump_capture_failure(captured_output, window):
            raise RuntimeError(failure)
        # PASS must mean a presented frame: with no presenter (no --gui) nothing is
        # presented, so the same selection must capture nothing and never say PASS.
        headless_dir = root / "headless-run"
        (headless_dir / "capture").mkdir(parents=True)
        headless_env = os.environ.copy()
        for name in ("SR_FBDUMP", "SR_FIRST_FRAME_DUMP", "SR_EXIT_AT_VBLANK"):
            headless_env.pop(name, None)
        headless_env.update({
            "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
            "SR_VRAMDUMP": selected_vblanks,
            "SR_VRAMDUMP_DIR": str(headless_dir / "capture"),
        })
        headless = subprocess.run(
            command[:-1], cwd=headless_dir, env=headless_env, capture_output=True,
            text=True, timeout=30, check=False,
        )
        if headless.returncode:
            raise RuntimeError(
                f"display-smoke headless VRAM check exited {headless.returncode}: "
                f"{headless.stdout}{headless.stderr}"
            )
        headless_output = headless.stdout + headless.stderr
        if re.search(r"VRAMDUMP vblank=\d+ PASS", headless_output) or list(
                (headless_dir / "capture").glob("vram_*")):
            raise RuntimeError("a run with no presenter reported a VRAM capture")

        passes = len(re.findall(r"VRAMDUMP vblank=\d+ PASS", captured_output))
        ppm_header = b"P6\n480 272\n255\n"
        ppm = capture_ppm.read_bytes()
        if not ppm.startswith(ppm_header) or len(ppm) - len(ppm_header) != 480 * 272 * 3:
            raise RuntimeError("offscreen host-sink output is not the expected 480x272 P6 frame")
        expected_rgb = ppm[len(ppm_header):]
        first_presented = first_presented_vblank(captured_output)
        assert first_presented is not None  # vramdump_capture_failure refused a run without one
        matching_sidecar = first_frame_vram_sidecar(
            capture_dir / "capture", first_presented, passes, expected_rgb)

        output_dir = root / "png"
        decoded = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "vram",
             "--from-sidecar", str(matching_sidecar), "--out-dir", str(output_dir)],
            cwd=ROOT, capture_output=True, text=True, timeout=30, check=False,
        )
        if decoded.returncode:
            raise RuntimeError(f"nk_cli vram could not decode the runtime sidecar: {decoded.stderr}")
        png_path = output_dir / "display_framebuffer.png"
        png = png_path.read_bytes()
        if png[:8] != b"\x89PNG\r\n\x1a\n":
            raise RuntimeError("nk_cli vram output is not a PNG")
        offset = 8
        compressed = bytearray()
        png_width = png_height = 0
        while offset < len(png):
            size = struct.unpack_from(">I", png, offset)[0]
            kind = png[offset + 4:offset + 8]
            data = png[offset + 8:offset + 8 + size]
            offset += size + 12
            if kind == b"IHDR":
                png_width, png_height, depth, color, *_ = struct.unpack(">IIBBBBB", data)
                if depth != 8 or color != 6:
                    raise RuntimeError("nk_cli vram did not produce RGBA8 pixels")
            elif kind == b"IDAT":
                compressed.extend(data)
            elif kind == b"IEND":
                break
        raw = zlib.decompress(compressed)
        if (png_width, png_height) != (480, 272) or len(raw) != 272 * (1 + 480 * 4):
            raise RuntimeError("nk_cli vram PNG dimensions or scanline length mismatch")
        for y in range(272):
            row = raw[y * (1 + 480 * 4):(y + 1) * (1 + 480 * 4)]
            if row[0] != 0:
                raise RuntimeError("nk_cli vram emitted an unexpected PNG row filter")
            row_rgba = row[1:]
            row_rgb = expected_rgb[y * 480 * 3:(y + 1) * 480 * 3]
            for x in range(480):
                rgb = row_rgb[x * 3:x * 3 + 3]
                rgba = row_rgba[x * 4:x * 4 + 4]
                ppm_rgba = rgb + bytes((255,))
                if rgba != ppm_rgba:
                    raise RuntimeError(
                        f"decoded display pixel mismatch at ({x},{y}): "
                        f"PNG={rgba.hex()} PPM={ppm_rgba.hex()}"
                    )

        # SR_EXIT_AT_VBLANK is an orderly headless stop, but _Exit skips atexit. Run the
        # Vulkan presenter in a hidden window and require its first run to write the cache
        # and its second run to load it, just like a run that returns to the driver.
        cache_root = root / "pipeline-cache-data"
        cache_root.mkdir()

        def cache_exit_run(name: str) -> str:
            work_dir = root / name
            work_dir.mkdir()
            env = os.environ.copy()
            for key in ("SR_EXIT_AT_VBLANK", "SR_VIDEO", "SR_WINDOW_HIDDEN", "SR_GPU_GE",
                        "SR_GPU_PIPELINE_CACHE", "SR_USER_DATA_ROOT", "SDL_VIDEO_DRIVER",
                        "SDL_VIDEODRIVER", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_FBDUMP",
                        "SR_FIRST_FRAME_DUMP", "SR_VRAMDUMP", "SR_VRAMDUMP_DIR",
                        "SR_GE_CAPTURE_FRAME"):
                env.pop(key, None)
            env.update({
                "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
                "SR_WINDOW_HIDDEN": "1", "SR_GPU_GE": "1", "SR_GPU_PIPELINE_CACHE": "on",
                "SR_USER_DATA_ROOT": str(cache_root), "SR_EXIT_AT_VBLANK": "2",
            })
            completed = subprocess.run(
                command, cwd=work_dir, env=env, capture_output=True, text=True,
                timeout=30, check=False,
            )
            output = completed.stdout + completed.stderr
            if completed.returncode != 0:
                raise RuntimeError(
                    f"display-smoke {name} exited {completed.returncode}: {output}"
                )
            if "BOOT_EVENT phase=exit_at_vblank" not in output:
                raise RuntimeError(f"display-smoke {name} did not reach SR_EXIT_AT_VBLANK: {output}")
            return output

        cold_output = cache_exit_run("pipeline-cache-cold-exit")
        # With no Vulkan device or window (hosted CI's display-smoke-run legs have none) the
        # presenter never comes up and there is no cache to save: say SKIP, never a silent pass.
        # A presenter that did come up but wrote no cache still fails below.
        if ("gui_init: SDL3/Vulkan init failed" in cold_output
                or "BOOT_EVENT phase=window_ready backend=vulkan" not in cold_output):
            pipeline_cache_exit = "SKIP"
            print("DISPLAY_SMOKE_PIPELINE_CACHE status=SKIP reason=no_vulkan_device_or_window")
        else:
            pipeline_cache_exit = "PASS"
            if not re.search(r"gegpu: pipeline cache: none yet \(", cold_output):
                raise RuntimeError("display-smoke pipeline-cache cold run did not start empty: " + cold_output)
            if not re.search(r"gegpu: pipeline cache: exit \(started empty, saved \d+ bytes;", cold_output):
                raise RuntimeError(
                    "display-smoke SR_EXIT_AT_VBLANK did not save its pipeline cache: " + cold_output
                )
            # The renderer's file (vkpc), and since #6354 one for the title's small shaders (vkps).
            cache_folder = cache_root / "cache" / "gegpu"
            cache_files = sorted(cache_folder.iterdir()) if cache_folder.is_dir() else []
            kinds = sorted(path.suffix for path in cache_files)
            if (kinds != [".vkpc", ".vkps"]
                    or not all(path.is_file() and path.stat().st_size for path in cache_files)):
                raise RuntimeError("display-smoke SR_EXIT_AT_VBLANK did not leave one cache file of each kind: "
                                   + (", ".join(path.name for path in cache_files) or "none"))

            warm_output = cache_exit_run("pipeline-cache-warm-exit")
            if not re.search(r"gegpu: pipeline cache: loaded \d+ bytes \(", warm_output):
                raise RuntimeError("display-smoke second orderly exit did not load the saved cache: " + warm_output)
            if not re.search(r"gegpu: special pipelines: loaded \d+ bytes \(", warm_output):
                raise RuntimeError("display-smoke second orderly exit did not load the saved small shaders: " + warm_output)

    print(vramdump_pass_line(captured_output, pipeline_cache_exit))


FLIGHT_KIND_PRESENT_SET_FRAMEBUF = 28
FLIGHT_KIND_PRESENT_FRAME = 29


def _without_host_present_events(bundle: dict, keep_vblank_count: bool = False) -> dict:
    """Project out successful-present events and renumber the rest as a complete run.

    SetFrameBuf events keep their buffer, format and stride, but their arg3 is the
    VBLANK count at the call. Paced runs service VBLANKs on the host clock, so that
    count differs between two identical runs on a loaded runner; it is zeroed here
    and the guest-determined arguments are still compared. On the deterministic clock
    the count is guest time, so ``keep_vblank_count`` keeps it in the comparison.
    """
    projected = json.loads(json.dumps(bundle))
    kept = [
        event for event in projected["events"]
        if not (event["class"] == "present" and event["kind"] == FLIGHT_KIND_PRESENT_FRAME)
    ]
    for event in kept:
        if (not keep_vblank_count and event["class"] == "present"
                and event["kind"] == FLIGHT_KIND_PRESENT_SET_FRAMEBUF):
            event["arg3"] = 0
    for index, event in enumerate(kept, start=1):
        event["sequence"] = index
    projected["events"] = kept
    projected["recorder"]["recorded"] = len(kept)
    projected["recorder"]["dropped"] = 0
    if projected["terminal"]["sequence"]:
        projected["terminal"]["sequence"] = len(kept)
    return projected


def _require_vblank_progress(bundle: dict, label: str) -> None:
    """Refuse a run whose SetFrameBuf VBLANK counts never advance.

    The repeatability comparison zeroes this host-paced count, so this keeps a
    stalled VBLANK clock visible: the counts must be non-decreasing and the last
    must exceed the first.
    """
    counts = [event["arg3"] for event in bundle["events"]
              if event["class"] == "present" and event["kind"] == FLIGHT_KIND_PRESENT_SET_FRAMEBUF]
    if not counts:
        raise RuntimeError(f"{label} flight bundle has no SetFrameBuf events")
    if any(later < earlier for earlier, later in zip(counts, counts[1:], strict=False)):
        raise RuntimeError(f"{label} flight bundle: SetFrameBuf VBLANK counts went backwards: {counts}")
    # A single SetFrameBuf cannot show progress; flight_smoke's kind-count check owns that case.
    if len(counts) > 1 and counts[-1] <= counts[0]:
        raise RuntimeError(f"{label} flight bundle: VBLANK count never advanced ({counts[0]} throughout)")


def _require_flight_event_counts(bundle: dict, frames: int, label: str) -> int:
    """Enforce exact guest counts and bound wall-clock host output."""
    counts = Counter((event["class"], event["kind"]) for event in bundle["events"])
    expected_guest = {
        ("ge", 20): 1,   # enqueue
        ("ge", 25): 1,   # bounded PRIM event
        ("ge", 26): 1,   # list completed
        ("ge", 27): 1,   # FINISH command
        ("present", FLIGHT_KIND_PRESENT_SET_FRAMEBUF): frames,
    }
    actual_guest = {
        key: count for key, count in counts.items()
        if key != ("present", FLIGHT_KIND_PRESENT_FRAME)
    }
    if actual_guest != expected_guest:
        raise RuntimeError(
            f"{label} has unexpected deterministic GE/SetFrameBuf counts: {actual_guest}"
        )

    display = [event for event in bundle["events"] if event["class"] == "present"]
    flips = [event for event in display if event["kind"] == FLIGHT_KIND_PRESENT_SET_FRAMEBUF]
    for event in flips:
        actual = (event["arg0"], event["arg1"], event["arg2"])
        expected = (FRAMEBUFFER, PIXEL_FORMAT, STRIDE)
        if actual != expected:
            raise RuntimeError(
                f"{label} SetFrameBuf arguments {actual} differ from {expected}"
            )

    # The 30 Hz cap can skip slots (30 locally, 31 and 60 on hosted Windows).
    # This guest rewrites the active buffer. A VBLANK during the next fill can
    # show changed pixels before SetFrameBuf (61 on hosted Windows in #4862, more
    # with a slowed fill). sr_vblank_tick presents either the pending flip or
    # the changed scanout once per tick. After the last SetFrameBuf there are
    # no more pixel writes, so only one final present is possible.
    host_presents = counts.get(("present", FLIGHT_KIND_PRESENT_FRAME), 0)
    minimum = frames // 2
    first_tick, final_tick = flips[0]["arg3"], flips[-1]["arg3"]
    maximum = final_tick - first_tick + 1
    if not minimum <= host_presents <= maximum:
        raise RuntimeError(
            f"{label} host present count {host_presents} outside VBLANK range {minimum}..{maximum}"
        )

    # Check the order too. A skipped slot elsewhere must not mask a duplicate.
    if display[0]["kind"] != FLIGHT_KIND_PRESENT_SET_FRAMEBUF:
        raise RuntimeError(f"{label} host present before the first SetFrameBuf")
    last_tick = first_tick
    for event in display[1:]:
        tick = event["arg3"]
        if event["kind"] == FLIGHT_KIND_PRESENT_SET_FRAMEBUF:
            if tick < last_tick:
                raise RuntimeError(f"{label} SetFrameBuf at VBLANK {tick} precedes {last_tick}")
        elif tick <= last_tick:
            raise RuntimeError(f"{label} host present at VBLANK {tick} must follow {last_tick}")
        elif last_tick > final_tick:
            raise RuntimeError(f"{label} multiple host presents after the final SetFrameBuf")
        last_tick = tick
    return host_presents


def flight_smoke(build_dir: Path) -> int:
    """Record exact guest/pixel evidence and bounded host-paced presents."""
    build_dir = build_dir.resolve()
    manifest = _read_manifest(build_dir / "fixture")
    frames = int(manifest["frames"])
    with tempfile.TemporaryDirectory(prefix="display-smoke-flight-") as temp_dir:
        temp = Path(temp_dir)
        first_dir = temp / "first"
        second_dir = temp / "second"
        first_dir.mkdir()
        second_dir.mkdir()
        first_path = first_dir / "flight.json"
        second_path = second_dir / "flight.json"
        mutated_path = temp / "mutated.json"
        run(build_dir, gui=True, offscreen=True, flight_output=first_path)
        run(build_dir, gui=True, offscreen=True, flight_output=second_path)

        first = json.loads(first_path.read_text(encoding="utf-8"))
        second = json.loads(second_path.read_text(encoding="utf-8"))
        host_present_counts = []
        pixel_frames = []
        for label, bundle, run_dir in (
            ("first", first, first_dir), ("second", second, second_dir)
        ):
            if bundle["schema_version"] != 7:
                raise RuntimeError(f"{label} flight bundle is not schema v7")
            if bundle["recorder"]["enabled_classes"] != ["ge", "present"]:
                raise RuntimeError(f"{label} flight bundle has unexpected class coverage")
            if bundle["recorder"]["dropped"] != 0:
                raise RuntimeError(f"{label} flight bundle dropped events")
            _require_vblank_progress(bundle, label)
            host_present_counts.append(_require_flight_event_counts(bundle, frames, label))
            pixel_frames.append(
                _require_exact_present_pixels(run_dir / "frame_first.ppm", frames, label)
            )

        # Successful host presents follow wall-clock pacing, so their positions vary
        # between runs. Compare every deterministic GE event and SetFrameBuf argument
        # after projecting out host presents and the host-paced VBLANK field.
        for source, target in ((first, first_path), (second, second_path)):
            target.write_text(
                json.dumps(_without_host_present_events(source), sort_keys=True),
                encoding="utf-8")
        second = _without_host_present_events(second)

        tool = ROOT / "tools" / "flight_diff.py"
        match = subprocess.run(
            [sys.executable, str(tool), str(first_path), str(second_path)],
            capture_output=True, text=True, check=False,
        )
        if match.returncode != 0 or "MATCH:" not in match.stdout:
            raise RuntimeError(f"identical flight runs did not match: {match.stdout}{match.stderr}")

        draw = next(event for event in second["events"]
                    if event["class"] == "ge" and event["kind"] == 25)
        draw["arg3"] += 1
        mutated_path.write_text(json.dumps(second, sort_keys=True), encoding="utf-8")
        divergence = subprocess.run(
            [sys.executable, str(tool), str(first_path), str(mutated_path)],
            capture_output=True, text=True, check=False,
        )
        if (divergence.returncode != 1 or f"DIVERGENCE: sequence {draw['sequence']}" not in divergence.stdout
                or "class=ge kind=ge-draw (25)" not in divergence.stdout
                or "arg3:" not in divergence.stdout):
            raise RuntimeError(
                f"mutated draw count was not localized: {divergence.stdout}{divergence.stderr}"
            )

        # The ge-draw trigger mode (#320) on the production GE path: the record freezes at
        # the first PRIM, while the run itself still finishes with its exact pixel.
        trigger_dir = temp / "trigger"
        trigger_dir.mkdir()
        trigger_path = trigger_dir / "flight.json"
        run(build_dir, gui=True, offscreen=True, flight_output=trigger_path,
            flight_trigger="ge-draw:1")
        triggered = json.loads(trigger_path.read_text(encoding="utf-8"))
        validated = subprocess.run(
            [sys.executable, "-c",
             "import json, sys; sys.path.insert(0, sys.argv[1]); import flight_diff; "
             "flight_diff.validate_bundle(json.load(open(sys.argv[2], encoding='utf-8')))",
             str(ROOT / "tools"), str(trigger_path)],
            capture_output=True, text=True, check=False,
        )
        if validated.returncode != 0:
            raise RuntimeError(f"ge-draw trigger bundle is malformed: {validated.stderr}")
        terminal = triggered["terminal"]
        last = triggered["events"][-1] if triggered["events"] else {}
        draws = [event for event in triggered["events"]
                 if event["class"] == "ge" and event["kind"] == 25]
        if (terminal["reason"] != "trigger" or terminal["kind"] != 25 or terminal["arg0"] != 1
                or triggered["recorder"]["triggers"]["mode"] != "ge-draw"
                or triggered["recorder"]["triggers"]["ge_draw"] != 1
                or len(draws) != 1 or last is not draws[-1]
                or terminal["sequence"] != last.get("sequence")
                or triggered["recorder"]["recorded"] != terminal["sequence"]):
            raise RuntimeError(f"ge-draw trigger did not freeze at the first draw: {terminal}")

    print(
        f"DISPLAY_FLIGHT_SMOKE status=PASS ge=4 set_framebuf={frames} "
        f"host_present={host_present_counts[0]},{host_present_counts[1]} "
        f"bounds={frames // 2}..one_per_vblank pixel_frames={pixel_frames[0]},{pixel_frames[1]} "
        "pixels=EXACT identical=MATCH mutation=FIRST_GE_DRAW_COUNT "
        f"trigger=GE_DRAW_1@{terminal['sequence']}"
    )
    return 0


def _recorded_rgb(bgrx: bytes) -> bytes:
    rgb = bytearray(DISPLAY_WIDTH * DISPLAY_HEIGHT * 3)
    rgb[0::3] = bgrx[2::4]
    rgb[1::3] = bgrx[1::4]
    rgb[2::3] = bgrx[0::4]
    return bytes(rgb)


def _videorec_frames(video: Path, frames: int) -> list[int]:
    """Decode raw BGRX frames into the guest frame index each picture shows.

    The fake encoder stores what the recorder piped to it unchanged, so its video.mkv
    holds the same raw frames a raw recording's video.bgr0 does.

    Every recorded picture must be one complete guest frame of the stripe pattern, exactly,
    and the guest frame index may only stay or grow from one recorded frame to the next.
    """
    size = DISPLAY_WIDTH * DISPLAY_HEIGHT * 4
    data = video.read_bytes()
    if len(data) % size:
        raise RuntimeError(f"{video.name} is {len(data)} bytes, not a whole number of frames")
    expected_cache: dict[int, bytes] = {}
    shown: list[int] = []
    for index in range(len(data) // size):
        rgb = _recorded_rgb(data[index * size:(index + 1) * size])
        frame = rgb[0]
        if frames <= 256 and frame >= frames:
            raise RuntimeError(f"recorded frame {index} shows guest frame {frame}, outside the run")
        if frame not in expected_cache:
            expected_cache[frame] = _expected_present_pixels(frame)
        if rgb != expected_cache[frame]:
            raise RuntimeError(f"recorded frame {index} is not exactly guest frame {frame}")
        if shown and frame < shown[-1]:
            raise RuntimeError(f"recorded frame {index} goes back to guest frame {frame}")
        shown.append(frame)
    return shown


def _is_partial_stripe(picture: bytes, label: str) -> bool:
    """Whether *picture* is one guest frame drawn part way over the frame before it, and not whole."""
    upcoming = _expected_present_pixels(picture[0])
    cut = next((i for i in range(0, len(upcoming), 3) if picture[i:i+3] != upcoming[i:i+3]),
               len(upcoming))
    if cut < len(upcoming) and picture[cut:] != _expected_present_pixels(picture[0] - 1)[cut:]:
        raise RuntimeError(f"{label} capture is not an exact partial draw over the previous stripe")
    return cut < len(upcoming)


def _recorded_present_images(video: Path, vcounts: list[int], capture_dir: Path, bundle: dict) -> list[int]:
    """Compare every encoded tick to the most recent accepted presenter capture."""
    events = [event for event in bundle["events"] if event["class"] == "present"]
    presents = [event for event in events if event["kind"] == FLIGHT_KIND_PRESENT_FRAME]
    presented_vblanks = {event["arg3"] for event in presents}
    if len(presented_vblanks) != len(presents):
        raise RuntimeError("more than one accepted capture can share a recording VBLANK")
    observed = {p.name for p in capture_dir.glob("frame_v*.ppm")}
    expected = {f"frame_v{vcount}.ppm" for vcount in presented_vblanks}
    if not observed or observed != expected:
        raise RuntimeError("present captures do not match the accepted VBLANKs")
    partial = next((vcount for vcount in sorted(presented_vblanks) if _is_partial_stripe(
        _present_pixels(capture_dir / f"frame_v{vcount}.ppm", f"in-place VBLANK {vcount}"),
        f"VBLANK {vcount}")), None)
    if partial is None:
        raise RuntimeError("no submitted picture is a partial draw over the previous stripe")
    if [event["kind"] for event in events if event["arg3"] == partial] != [
            FLIGHT_KIND_PRESENT_FRAME, FLIGHT_KIND_PRESENT_SET_FRAMEBUF]:
        raise RuntimeError(f"VBLANK {partial} must submit the active image before the next guest flip")

    size = DISPLAY_WIDTH * DISPLAY_HEIGHT * 4
    data = video.read_bytes()
    if len(data) != len(vcounts) * size:
        raise RuntimeError("recorder picture count differs from frames.csv")
    seen: list[int] = []
    latest = -1
    pixels = b""
    for index, vcount in enumerate(vcounts):
        if vcount in presented_vblanks:
            latest = vcount
            pixels = _present_pixels(capture_dir / f"frame_v{vcount}.ppm", f"VBLANK {vcount}")
        if not pixels or _recorded_rgb(data[index * size:(index + 1) * size]) != pixels:
            raise RuntimeError(f"recorded VBLANK {vcount} does not match its submitted picture")
        seen.append(latest)
    if partial not in seen:
        raise RuntimeError(f"the recorder did not include the VBLANK {partial} partial picture")
    return seen


def _require_same_recording(stalled: Path, unstalled: Path) -> None:
    """Refuse two recordings of one run that differ: the stalled encoder's and the raw one."""
    size = DISPLAY_WIDTH * DISPLAY_HEIGHT * 4
    for name, other in (("frames.csv", "frames.csv"), ("video.mkv", "video.bgr0"),
                        ("audio.wav", "audio.wav")):
        first, second = (stalled / name).read_bytes(), (unstalled / other).read_bytes()
        if first == second:
            continue
        where = "their content"
        if name == "video.mkv":
            frame = next((at // size for at in range(0, min(len(first), len(second)), size)
                          if first[at:at + size] != second[at:at + size]), min(len(first), len(second)) // size)
            where = f"recorded frame {frame}"
        raise RuntimeError(f"two recordings of one run differ in {where} ({other})")


# The fake encoder stalls this long inside each frame it takes, once the frame's first byte has
# arrived, so every stall meets the recorder's write of that frame (videorec_selftest.c, #3481):
# a stall at least as long as a 4K-frame FFV1 encode on a slow host.
VIDEOREC_STALL_MS = 40


def _new_pipe_bytes() -> int:
    """How many bytes a new pipe holds on this host (Linux), or 0 where that cannot be read."""
    try:
        import fcntl
    except ImportError:
        return 0
    query = getattr(fcntl, "F_GETPIPE_SZ", None)
    if query is None:
        return 0
    read_end, write_end = os.pipe()
    try:
        return int(fcntl.fcntl(write_end, query))
    finally:
        os.close(read_end)
        os.close(write_end)


def _videorec_stalls(report: Path, frames: int, frame_bytes: int, write_ms: int) -> tuple[int, int, int]:
    """The fake encoder's stall report, checked: one stall inside every frame, each as long as asked.

    The encoder counts and times its own stalls, so the check no longer depends on how fast the
    host made the frames (#3481): with a stall between frames, a recorder that produced each
    frame slower than the stall never waited, and the write time could fall under any bound. A
    stall held the recorder when the rest of its frame was more than the recorder's pipe holds
    (a Linux pipe is smaller than a frame), and then the recorder's write took at least as long
    as the stall, so encoder_write_ms covers the stalls' time. A pipe that holds the frame (the
    Windows recorder sizes its pipe to about two frames) leaves held at 0. Returns (stalls,
    held, stalled_ms).
    """
    try:
        text = report.read_text(encoding="ascii")
    except OSError as error:
        raise RuntimeError(f"the fake encoder wrote no stall report ({error}): the stall did not happen") from None
    match = re.fullmatch(r"stalls=(\d+) held=(\d+) stalled_us=(\d+)\n", text)
    if match is None:
        raise RuntimeError(f"the fake encoder's stall report is not 'stalls=N held=N stalled_us=N': {text!r}")
    stalls, held, stalled_us = (int(group) for group in match.groups())
    stalled_ms = stalled_us // 1000
    if stalls != frames or stalled_us < frames * VIDEOREC_STALL_MS * 1000:
        raise RuntimeError(
            f"the fake encoder stalled {stalls} times for {stalled_ms} ms over {frames} frames, not once "
            f"inside each for {VIDEOREC_STALL_MS} ms: the stall did not happen")
    pipe_bytes = _new_pipe_bytes()
    want_held = frames if pipe_bytes and frame_bytes - 1 > pipe_bytes else 0
    if held != want_held:
        raise RuntimeError(
            f"{held} of the fake encoder's {stalls} stalls held the recorder in its write; a "
            f"{frame_bytes}-byte frame through a {pipe_bytes or 'unknown'}-byte pipe makes it {want_held}")
    if held and write_ms < stalled_ms:
        raise RuntimeError(
            f"encoder writes took {write_ms} ms, though the encoder held them for {stalled_ms} ms: the "
            "recorder's encoder_write_ms is not the time it waited")
    return stalls, held, stalled_ms
# Deterministic clock, not paced: recording refuses to start on the paced clock (#2080 review).
_DETERMINISTIC = {"SR_DETERMINISTIC_CLOCK": "1", "SR_NOVBPACE": None}


def videorec_smoke(build_dir: Path, fake_ffmpeg: Path, *, in_place: bool = False, mapped: bool = False) -> int:
    """Record the fixture's run through a stalled encoder and prove the guest is unchanged (#1273).

    Two offscreen runs on the deterministic clock, one recording through ``fake_ffmpeg`` (the
    videorec selftest acting as FFmpeg) that stalls every frame write. The guest's GE and
    SetFrameBuf flight events, including the VBLANK count at each SetFrameBuf, match after host
    presents are projected out, so the stall moved no guest event in guest time. Both runs finish
    with the exact framebuffer word; record.json is PASS and muxed, shows the stall in
    ``encoder_write_ms``, and the recording holds one exact guest picture per VBLANK with a
    silent WAV exactly as long as the video. The alternating-surface fixture
    checks complete stripe frames. The one-surface control checks every recorder
    tick against the actual submitted picture, including the first partial draw.
    Offscreen, the run is recorded once more by an encoder that never stalls: its pictures, their
    VBLANKs and its sound are the same bytes, so how fast the host runs is not in a recording (#6109).
    """
    build_dir = build_dir.resolve()
    fake_ffmpeg = fake_ffmpeg.resolve()
    if not fake_ffmpeg.is_file():
        raise RuntimeError(f"the fake encoder {fake_ffmpeg.name} was not built")
    manifest = _read_manifest(build_dir / "fixture")
    frames = int(manifest["frames"])
    if ("back_buffer" in manifest) == in_place:
        raise RuntimeError("the whole-frame gate requires alternating buffers and the in-place gate requires one")
    if mapped and not in_place:
        raise RuntimeError("the mapped recorder control uses the in-place guest")
    extra_env = dict(_DETERMINISTIC)
    if in_place:
        extra_env["SR_FPS_CAP"] = "0"
        # The guest draws a frame in 139 slices of this clock. At the default 100 us that is 14 ms,
        # done before the next VBLANK; at 200 us a VBLANK falls inside the drawing (#6101).
        extra_env["SR_DETERMINISTIC_SLICE_US"] = "200"
    capture_env: dict[str, str | None] = {}
    if in_place:
        capture_env.update(SR_FBSNAP_WINDOWS="0-4096", SR_FBDUMP=None, SR_FBSNAP=None, SR_FBSNAP_AFTER=None)
    if mapped:
        # The default windowed presenter, made hidden unless the caller asks to watch (#3347): the
        # control needs its present path and capture, which a hidden window keeps, not a window on screen.
        extra_env.update(SR_PRESENT_TRACE="1", SR_WINDOW_HIDDEN=_window_hidden(), SR_VIDEO=None,
                         SR_PRESENT_UPSCALE=None)
        capture_env["SR_VIDEOREC_SIZE"] = f"{DISPLAY_WIDTH}x{DISPLAY_HEIGHT}"
    with tempfile.TemporaryDirectory(prefix="display-smoke-videorec-") as temp_dir:
        temp = Path(temp_dir)
        plain_dir = temp / "plain"
        rec_dir = temp / "recorded"
        out_dir = temp / "video"
        plain_dir.mkdir()
        rec_dir.mkdir()
        plain_path = plain_dir / "flight.json"
        rec_path = rec_dir / "flight.json"
        stall_report = temp / "encoder-stalls.txt"
        run(build_dir, gui=True, offscreen=not mapped, sched=mapped, flight_output=plain_path,
            extra_env={**extra_env, **capture_env} if mapped else extra_env)
        run(build_dir, gui=True, offscreen=not mapped, sched=mapped, flight_output=rec_path,
            extra_env={**extra_env, **capture_env, "SR_VIDEOREC_DIR": str(out_dir),
                       "SR_VIDEOREC_CODEC": "ffv1", "SR_VIDEOREC_FFMPEG": str(fake_ffmpeg),
                       "NK_VIDEOREC_FAKE_FFMPEG": f"enc=slow:{VIDEOREC_STALL_MS};mux=ok",
                       "NK_VIDEOREC_FAKE_STALLS": str(stall_report)})
        log_mode = "gui" if mapped else "gui-offscreen"
        log = (build_dir / f"{ARTIFACT_STEM}.{log_mode}.stderr.log").read_text(
            encoding="utf-8", errors="replace")
        if "VIDEOREC: PASS" not in log:
            raise RuntimeError("the recording run did not report VIDEOREC: PASS")
        if mapped and not any(f"BOOT_EVENT phase=window_ready backend={backend}" in log
                              for backend in ("vulkan", "gdi")):
            raise RuntimeError("the mapped recorder control needs a windowed presenter")

        plain = json.loads(plain_path.read_text(encoding="utf-8"))
        recorded = json.loads(rec_path.read_text(encoding="utf-8"))
        for label, bundle, run_dir in (
            ("plain", plain, plain_dir), ("recorded", recorded, rec_dir)
        ):
            if bundle["recorder"]["dropped"] != 0:
                raise RuntimeError(f"{label} flight bundle dropped events")
            _require_vblank_progress(bundle, label)
            first_frame = "frame_first.ppm"
            if mapped:
                first_tick = next((event["arg3"] for event in bundle["events"]
                                   if event["class"] == "present" and event["kind"] == FLIGHT_KIND_PRESENT_FRAME),
                                  None)
                if first_tick is None:
                    raise RuntimeError(f"{label} has no accepted mapped frame")
                first_frame = f"frame_v{first_tick}.ppm"
            _require_exact_present_pixels(run_dir / first_frame, frames, label)
            flips = [event["arg0"] for event in bundle["events"]
                     if event["class"] == "present" and event["kind"] == FLIGHT_KIND_PRESENT_SET_FRAMEBUF]
            expected = [BACK_BUFFER if not in_place and frame % 2 else FRAMEBUFFER for frame in range(frames)]
            if flips != expected:
                raise RuntimeError(f"{label} guest did not flip its expected {frames} surfaces")
        plain_path.write_text(
            json.dumps(_without_host_present_events(plain, keep_vblank_count=True), sort_keys=True),
            encoding="utf-8")
        rec_path.write_text(
            json.dumps(_without_host_present_events(recorded, keep_vblank_count=True),
                       sort_keys=True),
            encoding="utf-8")
        match = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "flight_diff.py"), str(plain_path),
             str(rec_path)],
            capture_output=True, text=True, check=False,
        )
        if match.returncode != 0 or "MATCH:" not in match.stdout:
            raise RuntimeError(
                "the stalled recording changed the guest's flight events or their VBLANK "
                f"counts: {match.stdout}{match.stderr}")

        record = json.loads((out_dir / "record.json").read_text(encoding="utf-8"))
        if record["status"] != "PASS":
            raise RuntimeError(f"record.json reports {record['status']}: {record['reason']}")
        if (record["encoder"], record["muxed"], record["clock"]) != ("ffv1", True, "deterministic"):
            raise RuntimeError("record.json is not an encoded, muxed, deterministic-clock recording")
        # The fixture's guest returns to the driver, which names that end and its exit status.
        if (record["run_end"], record["exit_status"]) != ("the run returned to the driver", 0):
            raise RuntimeError(
                f"the recording ended at {record['run_end']!r} with exit status "
                f"{record['exit_status']!r}, not the driver's clean end")
        if (record["width"], record["height"]) != (DISPLAY_WIDTH, DISPLAY_HEIGHT):
            raise RuntimeError("the offscreen recording is not at the presenter's 480x272")
        count = int(record["frames"])
        write_ms = int(record["encoder_write_ms"])
        stalls, held, stalled_ms = _videorec_stalls(stall_report, count, DISPLAY_WIDTH * DISPLAY_HEIGHT * 4,
                                                    write_ms)
        rows = (out_dir / "frames.csv").read_text(encoding="utf-8").splitlines()[1:]
        if count < 2 or len(rows) != count:
            raise RuntimeError(f"record.json counts {count} frames, frames.csv {len(rows)}")
        vcounts = [int(row.split(",")[1]) for row in rows]
        if vcounts != list(range(vcounts[0], vcounts[0] + count)):
            raise RuntimeError("the recording does not hold one frame per VBLANK")
        video = out_dir / "video.mkv"
        shown = (_recorded_present_images(video, vcounts, rec_dir, recorded) if in_place
                 else _videorec_frames(video, frames))
        if len(shown) != count:
            raise RuntimeError(f"{video.name} holds {len(shown)} frames, record.json {count}")
        if (out_dir / "recording.mkv").read_bytes() != video.read_bytes():
            raise RuntimeError("the fake mux did not copy the encoded video into recording.mkv")
        cells = [row.split(",") for row in rows]
        new = sum(1 for cell in cells if cell[3] == "new")
        if new != int(record["new_frames"]) or len(set(shown)) > new:
            raise RuntimeError("new frames in frames.csv and the pictures disagree")
        flips = sum(int(cell[4]) for cell in cells)
        if flips != frames or flips != int(record["guest_flips"]):
            raise RuntimeError(f"frames.csv counts {flips} guest flips, record.json {record['guest_flips']}")
        wav = (out_dir / "audio.wav").read_bytes()
        samples = (len(wav) - 44) // 4
        if samples != count * 44144100 // 60000 or any(wav[44:]):
            raise RuntimeError(f"audio.wav holds {samples} samples; the fixture is silent")
        if not mapped:
            again_dir = temp / "video-again"
            run(build_dir, gui=True, offscreen=True, flight_output=temp / "again.json",
                extra_env={**extra_env, **capture_env, "SR_VIDEOREC_DIR": str(again_dir),
                           "SR_VIDEOREC_CODEC": "raw"})
            _require_same_recording(out_dir, again_dir)
    mode = "submitted-vblanks" if in_place else "complete-guest-frames"
    print(
        f"DISPLAY_SMOKE_VIDEOREC status=PASS mode={mode} frames={count} new={new} guest_flips={flips} "
        f"pictures={shown[0]}..{shown[-1]} audio_samples={samples} "
        f"encoder_stalls={stalls} held={held} stalled_ms={stalled_ms} encoder_write_ms={write_ms} "
        f"stall_ms_per_frame={VIDEOREC_STALL_MS} "
        "clock=deterministic guest=MATCH vblank_counts=MATCH pixels=EXACT"
        + ("" if mapped else " repeat=MATCH")
    )
    return 0


def _upscale_smoke(build_dir: Path, key: str, value: str, banner: str, count: str, tag: str,
                   stamp: str, both_keys: tuple[dict[str, str], str] | None = None) -> int:
    """An upscaler (`key`=`value`) is presentation only: the guest's frame, guest VRAM and every
    guest flight event are byte-identical with it on and off.

    Two runs on the Vulkan presenter, in a hidden window larger than the guest frame so the upscaler
    runs on every present: off, then on. Each records the flight bundle, the first presented guest
    frame and VRAM at a set of VBLANKs. The on run must say it upscaled presents (`banner`, then
    a count above zero matching `count`) and carry the stamp `stamp`; the off run must
    not. The flight bundles must match after the host present events are projected out, the
    first frames must be the exact stripe pixels and equal, every VRAM dump's framebuffer must be
    exactly the guest frame it names, and the dumps at each of the eight VBLANKs must hold
    the same VRAM bytes.

    `both_keys` (environment, stamp) adds a third run with those variables set as well as `key`: its
    flight bundle must carry that stamp whole, as the window's two upscalers name themselves together.
    """
    build_dir = build_dir.resolve()
    manifest = _read_manifest(build_dir / "fixture")
    frames = int(manifest["frames"])
    expected = final_frame_first_pixel(frames)
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()
    if not executable.is_file() or not image_path.is_file():
        raise RuntimeError("display-smoke runtime and generated image must be built first")
    command = [
        str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}",
        "none", "none", "--gui", f"--expect-u32=0x{FRAMEBUFFER:08x}:0x{expected:08x}",
    ]
    # The guest fills the live buffer. A host tick during that fill can capture a torn frame.
    vblanks = range(6, 14)

    def launch(work: Path, upscale: str | None, extra: dict[str, str] | None = None) -> tuple[dict, str] | None:
        (work / "capture").mkdir(parents=True)
        env = {key: val for key, val in os.environ.items() if not key.startswith("SR_")}
        _offscreen_if_headless(env)
        env.update({
            "SR_WINDOW_HIDDEN": "1",
            "SR_FLIGHT": "ge,present;4096",
            "SR_DETERMINISTIC_CLOCK": "1",
            "SR_FLIGHT_OUTPUT": str(work / "flight.json"),
            "SR_FIRST_FRAME_DUMP": "1",
            "SR_FPS_CAP": "0",
            "SR_VRAMDUMP": ",".join(map(str, vblanks)),
            "SR_VRAMDUMP_DIR": str(work / "capture"),
        })
        if upscale:
            env[key] = upscale
        if extra:
            env.update(extra)
        done = subprocess.run(command, cwd=work, env=env, capture_output=True, text=True,
                              timeout=120, check=False)
        combined = done.stdout + done.stderr
        (work / "run.log").write_text(combined, encoding="utf-8")
        if done.returncode:
            raise RuntimeError(f"{value} smoke ({upscale or 'off'}) exited {done.returncode}: {combined[-2000:]}")
        if "status=PASS" not in combined or "status=FAIL" in combined:
            raise RuntimeError(f"{value} smoke ({upscale or 'off'}) missed its guest check: {combined[-2000:]}")
        if "VRAMDUMP enabled selections=8" not in combined:
            raise RuntimeError(f"the {upscale or 'off'} run refused its VRAM dump selection: {combined[-2000:]}")
        if "phase=window_ready backend=vulkan" not in combined:
            if "gui_init: SDL3/Vulkan init failed" in combined and (
                    "phase=window_unavailable" in combined or "phase=window_ready backend=gdi" in combined):
                print(f"DISPLAY_SMOKE_{value.upper()} status=NOT_RUN reason=no_vulkan_device_or_window")
                return None
            raise RuntimeError(f"the {value} smoke did not report a Vulkan window")
        if upscale and "this GPU's queue has no compute" in combined:
            print(f"DISPLAY_SMOKE_{value.upper()} status=NOT_RUN reason=no_compute_queue")
            return None
        bundle = json.loads((work / "flight.json").read_text(encoding="utf-8"))
        _require_vblank_progress(bundle, upscale or "off")
        return bundle, combined

    with tempfile.TemporaryDirectory(prefix=f"display-smoke-{value}-") as temporary:
        root = Path(temporary)
        runs = {}
        for label in ("off", value):
            work = root / label
            launched = launch(work, None if label == "off" else value)
            if launched is None:
                return 0
            bundle, combined = launched
            runs[label] = (work, bundle, combined)
        off_log, on_log = runs["off"][2], runs[value][2]
        upscaled = re.search(count, on_log)
        if banner not in on_log or not upscaled or int(upscaled.group(1)) < 1:
            raise RuntimeError(f"the {value} run did not upscale any present: " + on_log[-2000:])
        # A second count, when the message has one, is the presents the Anime4K stages made (the
        # others went to FSR 1 alone): the run must show Anime4K ran, not only the movie set.
        if upscaled.re.groups > 1 and int(upscaled.group(2)) < 1:
            raise RuntimeError(f"the {value} run counted no present through its first stage: " + on_log[-2000:])
        if banner in off_log or re.search(count, off_log):
            raise RuntimeError(f"the off run reported {tag} upscaling")

        first = [runs[label][0] / "frame_first.ppm" for label in ("off", value)]
        for path, label in zip(first, ("off", value), strict=True):
            _require_exact_present_pixels(path, frames, label)
        if first[0].read_bytes() != first[1].read_bytes():
            raise RuntimeError(f"{tag} changed the first presented guest frame")

        # The upscaled run is stamped as enhanced, in its log and its bundle; the off run is not.
        if f"ACE_MODE: present upscale {stamp} " not in on_log or "ACE_MODE:" in off_log:
            raise RuntimeError(f"the {value} run's ACE_MODE stamp is missing, or the off run has one")
        # tools/boot_gate.py also reads the boot event, for a run whose stderr lines were silenced.
        if f"BOOT_EVENT phase=present_upscale mode={stamp}" not in on_log or "phase=present_upscale" in off_log:
            raise RuntimeError(f"the {value} run's present_upscale boot event is missing, or the off run has one")
        stamps = [runs[label][1]["runtime"].get("enhancements") for label in ("off", value)]
        if stamps != [None, {"present_upscale": stamp}]:
            raise RuntimeError(f"flight bundle enhancements are {stamps}, not none and {stamp}")
        if both_keys:
            extra, combined_stamp = both_keys
            launched = launch(root / "combined", value, extra)
            if launched is None:
                return 0
            both, _log = launched
            seen = both["runtime"].get("enhancements")
            if seen != {"present_upscale": combined_stamp}:
                raise RuntimeError(f"the combined run's flight bundle enhancements are {seen}, "
                                   f"not {combined_stamp}")
        paths = []
        for label in ("off", value):
            target = root / f"{label}.projected.json"
            projected = _without_host_present_events(runs[label][1], keep_vblank_count=True)
            # Compared for the guest's events only: the stamp marks the window, not the guest.
            projected["runtime"].pop("enhancements", None)
            target.write_text(json.dumps(projected, sort_keys=True), encoding="utf-8")
            paths.append(target)
        match = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "flight_diff.py"), str(paths[0]), str(paths[1])],
            capture_output=True, text=True, check=False,
        )
        if match.returncode != 0 or "MATCH:" not in match.stdout:
            raise RuntimeError(f"{tag} changed the guest's flight events: {match.stdout}{match.stderr}")

        # The deterministic clock and uncapped presenter give both runs the same eight VBLANKs.
        for frame in vblanks:
            dumps = []
            for label in ("off", value):
                dump = runs[label][0] / "capture" / f"vram_{frame}.bin"
                if not dump.is_file() or dump.stat().st_size != 2 * 1024 * 1024:
                    raise RuntimeError(f"{label} missing or incomplete {dump.name}")
                data = dump.read_bytes()
                _require_exact_vram_frame(data, f"{label} {dump.name}")
                dumps.append(data)
            if dumps[0] != dumps[1]:
                raise RuntimeError(f"{tag} changed guest VRAM at VBLANK {frame}")
    print(
        f"DISPLAY_SMOKE_{value.upper()} status=PASS upscaled_presents={upscaled.group(1)} guest=MATCH "
        f"first_frame=EXACT vram_frames={len(vblanks)} vram=IDENTICAL framebuffers=EXACT"
    )
    return 0


def fsr1_smoke(build_dir: Path) -> int:
    """SR_PRESENT_UPSCALE=fsr1 leaves the guest untouched (see _upscale_smoke)."""
    return _upscale_smoke(build_dir, "SR_PRESENT_UPSCALE", "fsr1", "FSR 1 upscaling on",
                          r"sdl3vk: FSR 1 upscaled (\d+) presents", "FSR 1", "fsr1")


def anime4k_smoke(build_dir: Path) -> int:
    """SR_MOVIE_UPSCALE=anime4k leaves the guest untouched (see _upscale_smoke). The fixture's frames
    are CPU-presented, the movie upscaler's input, so the on run must count them as upscaled."""
    return _upscale_smoke(build_dir, "SR_MOVIE_UPSCALE", "anime4k", "movie upscaling on (Anime4K CNN x2 + FSR 1",
                          r"sdl3vk: the movie upscaler made (\d+) presents, (\d+) through Anime4K",
                          "The Anime4K movie upscaler", "movie-anime4k",
                          both_keys=({"SR_PRESENT_UPSCALE": "fsr1"}, "fsr1+movie-anime4k"))


def _native_player_build() -> Path:
    """The release player `make player` writes."""
    suffix = ".exe" if os.name == "nt" else ""
    return ROOT / "build" / f"nakagawa_player{suffix}"


def run_player(build_dir: Path) -> int:
    """Drive PLAY NOW through the native player without human input.

    A small source-owned ISO exposes the display fixture's stable disc ID to
    the same ``--iso --launch-now`` route used by the UI. The player's child
    boot log is read from its sandboxed Local AppData cache while the guest runs.
    """
    player_build = _native_player_build()
    if not player_build.is_file():
        raise RuntimeError(f"native player not found: {player_build}")

    with tempfile.TemporaryDirectory(prefix="display-smoke-player-", dir=build_dir) as temp:
        sandbox = Path(temp).resolve()
        player_dir = sandbox / "player"
        player_dir.mkdir()
        player = player_dir / player_build.name
        shutil.copy2(player_build, player)
        for runtime_dll in player_build.parent.glob("*.dll"):
            shutil.copy2(runtime_dll, player_dir / runtime_dll.name)
        # The release player reads its UI fonts from beside itself and stops without them
        # (LAUNCHER_UNAVAILABLE, #4878). The sandbox gets the bundle a player package carries,
        # through the staging tools/stage_runtime_dlls.py uses for one.
        tools = str(ROOT / "tools")
        if tools not in sys.path:
            sys.path.append(tools)
        import stage_runtime_dlls
        stage_runtime_dlls.stage_ui_font_assets(player_dir, repo_root=ROOT)

        local_app_data = sandbox / "localappdata"
        iso_path = sandbox / "display-smoke.iso"
        _write_display_smoke_iso(iso_path)
        env = os.environ.copy()
        env["LOCALAPPDATA"] = str(local_app_data)
        if os.name == "nt":
            cache_dir = local_app_data / "Nakagawa" / "cache"
        else:
            xdg_cache = sandbox / "xdg-cache"
            env["XDG_CACHE_HOME"] = str(xdg_cache)
            cache_dir = xdg_cache / "nakagawa-recomp"

        command = [
            str(player),
            f"--iso={iso_path}",
            "--launch-now",
            f"--runtime-root={ROOT}",
        ]
        stdout_path = sandbox / "nakagawa_player.stdout.capture"
        stderr_path = sandbox / "nakagawa_player.stderr.capture"
        with stdout_path.open("w", encoding="utf-8") as stdout_file, \
                stderr_path.open("w", encoding="utf-8") as stderr_file:
            process = subprocess.Popen(
                command, cwd=ROOT, env=env, stdout=stdout_file, stderr=stderr_file,
                text=True,
            )
            boot_log = cache_dir / f"player-boot-{process.pid}-1.events"
            deadline = time.monotonic() + 120
            saw_boot_file = False
            events = ""
            try:
                while process.poll() is None and time.monotonic() < deadline:
                    if boot_log.is_file():
                        saw_boot_file = True
                        try:
                            events = boot_log.read_text(
                                encoding="utf-8", errors="replace"
                            )
                        except OSError:
                            pass
                    elif saw_boot_file:
                        break
                    time.sleep(0.02)

                timed_out = process.poll() is None and time.monotonic() >= deadline
                if process.poll() is None:
                    _request_player_window_close(process)
                    try:
                        process.wait(timeout=15)
                    except subprocess.TimeoutExpired as error:
                        raise RuntimeError(
                            "native player did not close after the fixture guest exited"
                        ) from error

                if boot_log.is_file():
                    try:
                        events = boot_log.read_text(
                            encoding="utf-8", errors="replace"
                        )
                    except OSError:
                        pass
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)

        player_stdout = stdout_path.read_text(encoding="utf-8", errors="replace")
        player_stderr = stderr_path.read_text(encoding="utf-8", errors="replace")
        combined = player_stdout + player_stderr
        if timed_out:
            sys.stderr.write(combined)
            raise RuntimeError("native player launch timed out before the child boot log was removed")
        if process.returncode != 0:
            sys.stderr.write(combined)
            raise RuntimeError(f"native player exited {process.returncode}")
        if not saw_boot_file:
            sys.stderr.write(combined)
            raise RuntimeError("native player launch produced no child boot evidence in its cache")

        required_parent = (
            f"-> Disc ID: {DISPLAY_DISC_ID},",
            f"[PLAYER] Launching {DISPLAY_DISC_ID} now...",
        )
        if failure := evidence_failure(combined, required_parent, ()):
            sys.stderr.write(combined)
            raise RuntimeError(f"player evidence {failure}")

        required_events = (
            "BOOT_EVENT phase=init public_safe=1",
            "BOOT_EVENT phase=image_loaded",
            "BOOT_EVENT phase=runtime_registered",
            "BOOT_EVENT phase=index_prepare_end state=2",
            "BOOT_EVENT phase=window_ready",
            "BOOT_EVENT phase=first_frame",
        )
        if failure := evidence_failure(events, required_events, ()):
            sys.stderr.write(combined)
            sys.stderr.write(events)
            raise RuntimeError(f"child boot evidence {failure}")

        forbidden = (
            "SR_DATAROOT is configured but is not a valid absolute path",
            "index initialization failed; refusing partial index",
            "UNKNOWN NID",
            "NONPLT_MISS",
            "INTERP_REJECT",
        )
        if failure := evidence_failure(combined + events, (), forbidden):
            raise RuntimeError(f"native player launch evidence {failure}")

        write_if_changed(build_dir / "nakagawa_player.stdout.log", player_stdout.encode("utf-8"))
        write_if_changed(build_dir / "nakagawa_player.stderr.log", player_stderr.encode("utf-8"))
        write_if_changed(build_dir / "nakagawa_player.boot-events.log", events.encode("utf-8"))

    print(
        f"DISPLAY_SMOKE_RUN-PLAYER status=PASS play_now=1 disc_id={DISPLAY_DISC_ID} "
        "window_ready=1 first_frame=1"
    )
    return 0


def _savestate_env(**values: str | None) -> dict[str, str | None]:
    """A save-state route's environment (#2146): the deterministic clock, checkpoints every 8
    VBLANKs, and nothing inherited that would record, replay, save, load or rename the disc."""
    env: dict[str, str | None] = {
        "SR_DETERMINISTIC_CLOCK": "1",
        "SR_NOVBPACE": None,
        "SR_REPLAY_CHECKPOINT_EVERY": "8",
        "SR_DISC_ID": None,
        "SR_RECORD": None,
        "SR_REPLAY": None,
        "SR_REPLAY_CHECKPOINTS": None,
        "SR_SAVESTATE_DIR": None,
        "SR_SAVESTATE_AT": None,
        "SR_LOADSTATE": None,
    }
    env.update(values)
    return env


def _offscreen_run(command: list[str], env: dict[str, str | None], limit: float = 300) -> tuple[int, str]:
    """Run a guest on the no-window presenter with this environment; its exit code and output. ``limit`` is
    the seconds after which it is stopped (subprocess.TimeoutExpired). Every inherited SR_ variable is dropped
    first, so only ``env`` decides the run."""
    run_env = {key: value for key, value in os.environ.items() if not key.startswith("SR_")}
    run_env.update({
        "SDL_VIDEO_DRIVER": "dummy", "SDL_VIDEODRIVER": "dummy",
        "SDL_AUDIO_DRIVER": "dummy", "SDL_AUDIODRIVER": "dummy",
        "SR_VIDEO": "offscreen",
    })
    for key, value in env.items():
        if value is None:
            run_env.pop(key, None)
        else:
            run_env[key] = value
    completed = subprocess.run(command, cwd=ROOT, env=run_env, capture_output=True, text=True, errors="replace",
                               timeout=limit, check=False)
    return completed.returncode, completed.stdout + completed.stderr


def _savestate_run(build_dir: Path, env: dict[str, str | None], scheduled: bool = True) -> tuple[int, str]:
    """Run the guest offscreen with this environment; its exit code and output, kept in its log."""
    executable = (build_dir / f"{ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / ARTIFACT_STEM).resolve()
    manifest = _read_manifest(build_dir / "fixture")
    frames = int(manifest["frames"])
    final_buffer = BACK_BUFFER if "back_buffer" in manifest and frames % 2 == 0 else FRAMEBUFFER
    command = [
        str(executable), "--image", str((build_dir / f"{ARTIFACT_STEM}_image.bin").resolve()),
        f"0x{BASE:08x}", f"0x{ENTRY:08x}", "none", "none", *(("--sched", "--gui") if scheduled else ()),
        f"--expect-u32=0x{final_buffer:08x}:0x{final_frame_first_pixel(frames):08x}",
    ]
    code, output = _offscreen_run(command, env)
    write_if_changed(build_dir / f"{ARTIFACT_STEM}.savestate.log", output.encode("utf-8"))
    return code, output


def savestate_smoke(build_dir: Path) -> int:
    """Save states, stage 1 (#2146), on the display-smoke guest in the full runtime.

    Three runs on the deterministic clock, each with a checkpoint stream: the uninterrupted run;
    one that saves at the middle VBLANK and plays on; and a fresh process that loads that state,
    replays it, is checked at the save VBLANK (every thread's registers, the scheduler, all of RAM
    and VRAM) and plays on to the guest's end. All three streams must be identical and every run
    must end in the guest's exact last frame. Then two load refusals a player can meet, a damaged
    file and the host clock, each named before anything is replayed.
    """
    build_dir = build_dir.resolve()
    manifest = _read_manifest(build_dir / "fixture")
    frames = int(manifest["frames"])
    save_at = max(1, frames // 2)
    expect_marker = "status=PASS"
    with tempfile.TemporaryDirectory(prefix="display-smoke-savestate-") as temp_dir:
        temp = Path(temp_dir)
        streams = {name: temp / f"{name}.ckpt" for name in ("plain", "saved", "loaded")}
        state = temp / "NODISC.nkstate"

        code, out = _savestate_run(build_dir, _savestate_env(SR_REPLAY_CHECKPOINTS=str(streams["plain"])))
        if code != 0 or expect_marker not in out:
            sys.stderr.write(out)
            raise RuntimeError(f"the uninterrupted run exited {code}")

        code, out = _savestate_run(build_dir, _savestate_env(
            SR_REPLAY_CHECKPOINTS=str(streams["saved"]), SR_SAVESTATE_DIR=str(temp),
            SR_SAVESTATE_AT=str(save_at)))
        saved = re.search(r"^SAVESTATE_SAVED frame=(\d+) bytes=(\d+) path=", out, re.MULTILINE)
        if code != 0 or expect_marker not in out or not saved or "SAVESTATE_REFUSED" in out:
            sys.stderr.write(out)
            raise RuntimeError(f"the saving run exited {code} or saved nothing")
        frame = int(saved.group(1))
        if frame < save_at or not state.is_file() or state.stat().st_size != int(saved.group(2)):
            raise RuntimeError(f"the state was saved at frame {frame} or is not the file it names")

        code, out = _savestate_run(build_dir, _savestate_env(
            SR_REPLAY_CHECKPOINTS=str(streams["loaded"]), SR_LOADSTATE=str(state)))
        if (code != 0 or expect_marker not in out or
                f"LOADSTATE_COMPLETE frame={frame} checkpoints=1 " not in out or
                "LOADSTATE_MISMATCH" in out or "LOADSTATE_NOT_RUN" in out):
            sys.stderr.write(out)
            raise RuntimeError(f"the loading run exited {code} without LOADSTATE_COMPLETE at frame {frame}")

        plain = streams["plain"].read_text(encoding="utf-8")
        checkpoints = plain.count("NKCKPT v=1 frame=")
        if checkpoints < 2:
            raise RuntimeError(f"the uninterrupted stream holds {checkpoints} checkpoints")
        for name in ("saved", "loaded"):
            if streams[name].read_text(encoding="utf-8") != plain:
                diff = subprocess.run(
                    [sys.executable, str(ROOT / "tools" / "nkstate.py"), "ckpt-diff", str(streams["plain"]),
                     str(streams[name])], capture_output=True, text=True, check=False)
                raise RuntimeError(f"the {name} run's checkpoints differ: {diff.stdout.strip()}")

        data = bytearray(state.read_bytes())
        refusals = []
        damaged = temp / "damaged.nkstate"
        data[len(data) // 2] ^= 0x01
        damaged.write_bytes(bytes(data))
        refusals.append(("a damaged file", _savestate_env(SR_LOADSTATE=str(damaged)), "reason=segment-hash"))
        refusals.append(("the host clock", _savestate_env(SR_LOADSTATE=str(state), SR_DETERMINISTIC_CLOCK=None),
                         "reason=clock-not-deterministic"))
        for what, env, reason in refusals:
            code, out = _savestate_run(build_dir, env)
            if code != 1 or f"LOADSTATE_REFUSED {reason} " not in out or "LOADSTATE: replaying" in out:
                sys.stderr.write(out)
                raise RuntimeError(f"a load with {what} was not refused as {reason} (exit {code})")
    print(
        f"DISPLAY_SMOKE_SAVESTATE status=PASS frames={frames} saved={frame} checkpoints={checkpoints} "
        f"refusals={len(refusals)}"
    )
    return 0


# ---- the direct save state guest (#2146, SR_DIRECT_STATE) ----------------------------------------
#
# A small homebrew program whose state at any VBLANK is spread over everything a direct state holds:
#
#   main (module_start)  sets the GE up once, then per frame reads the pad and the clock, creates a
#                        thread, draws one blended, depth-tested sprite over what is already in VRAM,
#                        flips and waits for VBLANK, and logs every answer it gets in RAM: the pad's
#                        history, the new object's id, the display list's id and state, the buffer
#                        shown and what the wait left in a register
#   worker, weaker       computes for ever, two calls deep, so it is always parked in a loop or at a
#                        function's entry, never in an import
#   ticker, stronger     sleeps some 3 ms at a time in sceKernelDelayThread and sceKernelDelayThreadCB,
#                        then wakes the sleeper and suspends or resumes the worker
#   waiter, strongest    waits on a semaphore that main signals once a frame, with and without
#                        callbacks: until the time runs out, until the signal, and without a limit
#   sleeper, stronger    sleeps in sceKernelSleepThread and sceKernelSleepThreadCB
#   joiner, stronger     starts a child that ends some 4 ms later and waits for its end, with and
#                        without callbacks: too short a time, a longer one, and without a limit
#   sender, stronger     fills two message pipes, one with a buffer and one without, and sets the bits
#                        of an event flag, every wait with a limit
#   receiver, stronger   empties the pipes and waits for the flag, with and without callbacks and limits
#   player, strongest    mixes a looping sample, a noise and a compressed voice (SAS), hands each grain
#                        to a sound channel and waits until it may hand over the next
#   speaker, strongest   does the same with what is in that buffer, on the second output, through each
#                        of its three interfaces in turn
#   caller, weaker       makes every call a state may hold that no other thread makes, on objects of
#                        its own, and a helper thread or two that it changes, releases and ends
#
# The ticker, waiter, sleeper, joiner and receiver own a callback each, which main notifies once a
# frame, and the sender more often for all but the sleeper. It runs in the owner's next or
# current wait that serves callbacks, and adds what it is given to a sum.
#
# What each of their waits answers goes into a sum that main logs.
#
# A frame's picture depends on every frame before it, and the GE registers it needs are written only
# in the first list. Two words of .data, which a test may change in a copy of the image, set the frame
# count and make the guest do something a state cannot hold.

DIRECT_BUILD_STEM = "display-smoke-direct"
DIRECT_FRAMES = 60
DIRECT_LOG = 0x08A00000            # per frame, DIRECT_LOG_BYTES: every answer the guest got (_direct_code)
DIRECT_LOG_BYTES = 256
DIRECT_DATA_VADDR = 0xC000
DIRECT_LISTS = 0x08B00000          # set-up list, frame list, vertices, pad buffers
DIRECT_FRAMES_DONE = 0x08B00800
DIRECT_FRAME_LIST = DIRECT_LISTS + 0x200
DIRECT_VERTICES = DIRECT_LISTS + 0x400
DIRECT_PAD = DIRECT_LISTS + 0x600  # the peeked samples, those main reads, the ticker's one
DIRECT_PAD_READ = DIRECT_PAD + 0x80
DIRECT_PAD_TICKER = DIRECT_PAD + 0xC0
DIRECT_PEEKED = 8
DIRECT_MIXER = DIRECT_LISTS + 0x1000   # the mixer's core, a grain of DIRECT_GRAIN samples, its two sources
DIRECT_GRAIN_BUFFER = DIRECT_LISTS + 0x2000
DIRECT_SAMPLE = DIRECT_LISTS + 0x3000
DIRECT_VAG = DIRECT_LISTS + 0x3400
DIRECT_GRAIN = 512
DIRECT_MODULE_INFO = DIRECT_LISTS + 0x3C00   # what the module calls write
DIRECT_INFO = DIRECT_LISTS + 0x3800    # what the caller's queries write
DIRECT_CALLER_GRAIN = DIRECT_LISTS + 0x4000
DIRECT_READ = DIRECT_LISTS + 0x5000    # what the reader reads, and behind it what the caller does
DIRECT_READ_BYTES = 0x5000
DIRECT_SONG = DIRECT_LISTS + 0x10000   # the singer's stream buffer, its sound, then the same for the others
DIRECT_SONG_BUFFER = 0x1800
DIRECT_SONG_PCM = DIRECT_SONG + 0x2000
DIRECT_CHORUS = DIRECT_SONG + 0x4000   # a whole track, its sound, and the caller's track
DIRECT_CHORUS_PCM = DIRECT_CHORUS + 0x8000
DIRECT_OWN_SONG = DIRECT_CHORUS + 0xA000
DIRECT_FONT = 0x08B30000           # the writer's font file, what its calls write, and the memory it gives them
DIRECT_FONT_ROOM = DIRECT_FONT + 0x4000
DIRECT_DIALOG = 0x08B50000         # a dialog's block, and what a save holds
DIRECT_SHOWN_STEP = 0x80000        # main shows FRAMEBUFFER and, every other frame, this far behind it
DIRECT_DEPTH_OFFSET = 0x110000     # the depth surface's offset in VRAM
DIRECT_MODE_NORMAL, DIRECT_MODE_NOT_HELD, DIRECT_MODE_PAD_WAIT, DIRECT_MODE_STALLED_LIST, DIRECT_MODE_LONG_CALLBACK, \
    DIRECT_MODE_OPEN_FILE, DIRECT_MODE_LITTLE, DIRECT_MODE_ALONE = range(8)

DIRECT_IMPORTS = (
    ("sceDisplay", (("sceDisplaySetMode", 0x0E20F177), ("sceDisplaySetFrameBuf", 0x289D82FE),
                    ("sceDisplayWaitVblankStart", 0x984C27E7), ("sceDisplayGetFrameBuf", 0xEEDA2E54))),
    ("sceGe_user", (("sceGeListEnQueue", 0xAB49E76A), ("sceGeDrawSync", 0xB287BD61),
                    ("sceGeListSync", 0x03444EB4))),
    ("ThreadManForUser", (("sceKernelCreateThread", 0x446D8DE6), ("sceKernelStartThread", 0xF475845D),
                          ("sceKernelDelayThread", 0xCEADEB47), ("sceKernelGetSystemTimeLow", 0x369ED59D),
                          ("sceKernelCreateSema", 0xD6DA4BA1), ("sceKernelSignalSema", 0x3F53E640),
                          ("sceKernelWaitSema", 0x4E3A1105), ("sceKernelWaitSemaCB", 0x6D212BAC),
                          ("sceKernelSleepThread", 0x9ACE131E), ("sceKernelSleepThreadCB", 0x82826F70),
                          ("sceKernelWakeupThread", 0xD59EAD2F), ("sceKernelDelayThreadCB", 0x68DA9E36),
                          ("sceKernelSuspendThread", 0x9944F31F), ("sceKernelResumeThread", 0x75156E8F),
                          ("sceKernelWaitThreadEnd", 0x278C0DF5), ("sceKernelWaitThreadEndCB", 0x840E8133),
                          ("sceKernelCreateCallback", 0xE81CAF8F), ("sceKernelNotifyCallback", 0xC11BA8C4),
                          ("sceKernelGetCallbackCount", 0x2A3D44FF), ("sceKernelCheckCallback", 0x349D6D6C),
                          ("sceKernelCreateEventFlag", 0x55C20A00), ("sceKernelSetEventFlag", 0x1FB15A32),
                          ("sceKernelWaitEventFlag", 0x402FCF22), ("sceKernelWaitEventFlagCB", 0x328C546A),
                          ("sceKernelCreateMsgPipe", 0x7C0DC2A0), ("sceKernelCancelMsgPipe", 0x349B864D),
                          ("sceKernelSendMsgPipe", 0x876DBFAD), ("sceKernelSendMsgPipeCB", 0x7C41F2C2),
                          ("sceKernelReceiveMsgPipe", 0x74829B76), ("sceKernelReceiveMsgPipeCB", 0xFBFA697D),
                          ("sceKernelTrySendMsgPipe", 0x884C9F90), ("sceKernelTryReceiveMsgPipe", 0xDF52098F),
                          ("sceKernelCreateVpl", 0x56C039B5), ("sceMp3InitResource", 0x35750070), ("sceMp3TermResource", 0x3C2FA058))),
    ("sceAudio", (("sceAudioChReserve", 0x5EC81C55), ("sceAudioOutputBlocking", 0x136CAF51),
                  ("sceAudioOutputPannedBlocking", 0x13F592BC), ("sceAudioGetChannelRestLength", 0xB011922F),
                  ("sceAudioOutput2Reserve", 0x01562BA3), ("sceAudioOutput2OutputBlocking", 0x2D53F36E),
                  ("sceAudioOutput2GetRestSample", 0x647CEF33))),
    ("sceSasCore", (("__sceSasInit", 0x42778A9F), ("__sceSasCore", 0xA3589D81), ("__sceSasSetVoice", 0x99944089),
                    ("__sceSasSetVoicePCM", 0xE1CD9561), ("__sceSasSetNoise", 0xB7660A23),
                    ("__sceSasSetPitch", 0xAD84D37F), ("__sceSasSetVolume", 0x440CA7D8),
                    ("__sceSasSetADSR", 0x019B25EB), ("__sceSasSetKeyOn", 0x76F01ACA),
                    ("__sceSasSetKeyOff", 0xA0CF2FA4), ("__sceSasGetEndFlag", 0x68A46B95),
                    ("__sceSasGetEnvelopeHeight", 0x74AE582A))),
    ("sceCtrl", (("sceCtrlSetSamplingMode", 0x1F4011E6), ("sceCtrlPeekBufferPositive", 0x3A622550),
                 ("sceCtrlReadBufferPositive", 0x1F803938))),
)
# The calls only the caller thread and the speaker make, so that the guest calls every import a state holds.
DIRECT_IMPORTS += (
    ("sceDisplay", (("sceDisplayGetMode", 0xDEA197D4), ("sceDisplayWaitVblank", 0x36CDFADE),
        ("sceDisplayGetVcount", 0x9C6EAAD7), ("sceDisplayGetFramePerSec", 0xDBA6C4C4),
        ("sceDisplayIsVblank", 0x4D4E10EC), ("sceDisplayGetCurrentHcount", 0x773DD3A3),
        ("sceDisplayGetAccumulatedHcount", 0x210EAB3A))),
    ("sceGe_user", (("sceGeListUpdateStallAddr", 0xE0D68148), ("sceGeEdramGetAddr", 0xE47E40E4),
        ("sceGeEdramGetSize", 0x1F6752AD))),
    ("ThreadManForUser", (("sceKernelExitThread", 0xAA73C935), ("sceKernelGetThreadId", 0x293B45B8),
        ("sceKernelGetThreadCurrentPriority", 0x94AA61EE), ("sceKernelGetSystemTimeWide", 0x82BC5777),
        ("sceKernelExitDeleteThread", 0x809CE29B), ("sceKernelDeleteThread", 0x9FA03CD3),
        ("sceKernelTerminateThread", 0x616403BA), ("sceKernelTerminateDeleteThread", 0x383F7BCC),
        ("sceKernelCancelWakeupThread", 0xFCCFAD26), ("sceKernelDelaySysClockThread", 0xBD123D9E),
        ("sceKernelDelaySysClockThreadCB", 0x1181E963), ("sceKernelReleaseWaitThread", 0x2C34E053),
        ("sceKernelChangeThreadPriority", 0x71BC9871), ("sceKernelChangeCurrentThreadAttr", 0xEA748E31),
        ("sceKernelGetThreadExitStatus", 0x3B183E26), ("sceKernelReferThreadStatus", 0x17C1684E),
        ("sceKernelReferThreadRunStatus", 0xFFC36A14), ("sceKernelCheckThreadStack", 0xD13BDE95),
        ("sceKernelGetThreadStackFreeSize", 0x52089CA1), ("sceKernelDeleteSema", 0x28B6489C),
        ("sceKernelPollSema", 0x58B1F937), ("sceKernelCancelSema", 0x8FFDF9A2),
        ("sceKernelReferSemaStatus", 0xBC6FEBC5), ("sceKernelDeleteCallback", 0xEDBA5844),
        ("sceKernelCancelCallback", 0xBA4051D6), ("sceKernelReferCallbackStatus", 0x730ED8BC),
        ("sceKernelDeleteEventFlag", 0xEF9E4C70), ("sceKernelClearEventFlag", 0x812346E4),
        ("sceKernelCancelEventFlag", 0xCD203292), ("sceKernelPollEventFlag", 0x30FD48F0),
        ("sceKernelReferEventFlagStatus", 0xA66B0120), ("sceKernelDeleteMsgPipe", 0xF0B7DA1C),
        ("sceKernelReferMsgPipeStatus", 0x33BE4024))),
    ("sceCtrl", (("sceCtrlSetSamplingCycle", 0x6A2774F3),)),
    ("LoadExecForUser", (("sceKernelRegisterExitCallback", 0x4AC57943),)),
    ("sceAudio", (("sceAudioChRelease", 0x6FC46853), ("sceAudioOutput", 0x8C1009B2),
        ("sceAudioOutputPanned", 0xE2D56B2D), ("sceAudioChangeChannelConfig", 0x95FD0C2D),
        ("sceAudioGetChannelRestLen", 0xE9D97901), ("sceAudioChangeChannelVolume", 0xB7E1D8E7),
        ("sceAudioSetChannelDataLen", 0xCB2E439E), ("sceAudioSRCChReserve", 0x38553111),
        ("sceAudioSRCChRelease", 0x5C37C0AE), ("sceAudioSRCOutputBlocking", 0xE0727056),
        ("sceAudioOutput2Release", 0x43196845), ("sceAudioOutput2ChangeLength", 0x63F2889C))),
    ("sceVaudio", (("sceVaudioChReserve", 0x03B6807D), ("sceVaudioChRelease", 0x67585DFD),
        ("sceVaudioOutputBlocking", 0x8986295E))),
    ("sceSasCore", (("__sceSasCoreWithMix", 0x50A14DFC), ("__sceSasSetADSRmode", 0x9EC3676A),
        ("__sceSasRevType", 0x33D4AB37), ("__sceSasRevParam", 0x267A6DD2), ("__sceSasGetPauseFlag", 0x2C8E6AB3),
        ("__sceSasSetSL", 0x5F9529F6), ("__sceSasSetPause", 0x787D04D5), ("__sceSasSetSimpleADSR", 0xCBCD4F79),
        ("__sceSasRevEVOL", 0xD5A229C9), ("__sceSasRevVON", 0xF983B186), ("__sceSasGetOutputmode", 0xE175EF66),
        ("__sceSasSetOutputmode", 0xE855BF76), ("__sceSasSetGrain", 0xD1E0A01E), ("__sceSasGetGrain", 0xBD11B7C2),
        ("__sceSasSetSteepWave", 0xD5EBBBCD), ("__sceSasSetTrianglarWave", 0xA232CBE6),
        ("__sceSasGetAllEnvelopeHeights", 0x07F58C24))),
    ("SysMemUserForUser", (("sceKernelDevkitVersion", 0x3FC9AE6A), ("sceKernelFreeMemoryBlock", 0x50F61D8A),
        ("sceKernelGetMemoryBlockAddr", 0xDB83A952), ("sceKernelAllocMemoryBlock", 0xFE707FDF),
        ("sceKernelSetCompiledSdkVersion370", 0x342061E5), ("sceKernelSetCompiledSdkVersion380_390", 0x315AD3A0),
        ("sceKernelAllocPartitionMemory", 0x237DBD4F), ("sceKernelGetBlockHeadAddr", 0x9D9A5BA1),
        ("sceKernelFreePartitionMemory", 0xB6D61D02), ("sceKernelTotalFreeMemSize", 0xF919F628),
        ("sceKernelMaxFreeMemSize", 0xA291F107), ("sceKernelSetCompiledSdkVersion", 0x7591C7DB),
        ("sceKernelSetCompiledSdkVersion600_602", 0x35669D4C),
        ("sceKernelSetCompiledSdkVersion500_505", 0x91DE343C), ("sceKernelSetCompiledSdkVersion395", 0xEBD5C3E6),
        ("sceKernelSetCompiledSdkVersion606", 0x358CA1BB), ("sceKernelSetCompilerVersion", 0xF77D77CB),
        ("sceKernelSetCompiledSdkVersion603_605", 0x1B4217BC))),
    ("ThreadManForUser", (("sceKernelCreateTlspl", 0x8DAFF657), ("sceKernelDeleteTlspl", 0x32BF938E),
        ("sceKernelFreeTlspl", 0x4A719FB2), ("sceKernelReferTlsplStatus", 0x721067F3),
        ("sceKernelGetTlsAddr", 0xFA835CDE), ("sceKernelCreateFpl", 0xC07BB470),
        ("sceKernelAllocateFpl", 0xD979E9BF), ("sceKernelAllocateFplCB", 0xE7282CB6),
        ("sceKernelFreeFpl", 0xF6414A71), ("sceKernelTryAllocateFpl", 0x623AE665),
        ("sceKernelDeleteFpl", 0xED1410E0), ("sceKernelReferFplStatus", 0xD8199E4C),
        ("sceKernelDeleteVpl", 0x89B3D48C), ("sceKernelTryAllocateVpl", 0xAF36D708),
        ("sceKernelAllocateVpl", 0xBED27435), ("sceKernelAllocateVplCB", 0xEC0A693F),
        ("sceKernelFreeVpl", 0xB736E9FF), ("sceKernelReferVplStatus", 0x39810265))),
    ("sceSuspendForUser", (("sceKernelVolatileMemLock", 0x3E0271D3), ("sceKernelVolatileMemTryLock", 0xA14F40B2),
        ("sceKernelVolatileMemUnlock", 0xA569E425))),
    ("scePower", (("scePowerVolatileMemLock", 0x23C31FFE), ("scePowerVolatileMemTryLock", 0xFA97A599),
        ("scePowerVolatileMemUnlock", 0xB3EDD801))),
    ("IoFileMgrForUser", (("sceIoOpen", 0x109F50BC), ("sceIoRename", 0x779103A0), ("sceIoLseek32", 0x68963324),
        ("sceIoLseek", 0x27EB27B8), ("sceIoIoctl", 0x63632449), ("sceIoClose", 0x810C4BC3),
        ("sceIoGetstat", 0xACE946E8), ("sceIoDopen", 0xB29DDF9C), ("sceIoDread", 0xE3EB004C),
        ("sceIoDclose", 0xEB092469), ("sceIoOpenAsync", 0x89AA9906), ("sceIoReadAsync", 0xA0B5A7C2),
        ("sceIoLseekAsync", 0x71B19E77), ("sceIoPollAsync", 0x3251EA56), ("sceIoCloseAsync", 0xFF5940B6),
        ("sceIoWriteAsync", 0x0FACAB19), ("sceIoRmdir", 0x1117C65F), ("sceIoChdir", 0x55F4717D),
        ("sceIoChangeAsyncPriority", 0xB293727F), ("sceIoLseek32Async", 0x1B385D8F), ("sceIoSync", 0xAB96437F),
        ("sceIoChstat", 0xB8A740F4), ("sceIoIoctlAsync", 0xE95A012B), ("sceIoGetAsyncStat", 0xCB05F8D6),
        ("sceIoSetAsyncCallback", 0xA12A0514), ("sceIoDevctl", 0x54F5FB11), ("sceIoMkdir", 0x06A70004),
        ("sceIoRemove", 0xF27A9C51), ("sceIoAssign", 0xB2A628C1), ("sceIoUnassign", 0x6D08A871),
        ("sceIoRead", 0x6A638D83), ("sceIoWrite", 0x42EC03AC), ("sceIoWaitAsync", 0xE23EEC33),
        ("sceIoWaitAsyncCB", 0x35DBD746))),
    ("sceUmdUser", (("sceUmdActivate", 0xC6183D47), ("sceUmdDeactivate", 0xE83742BA),
        ("sceUmdGetDriveStat", 0x6B4A146C), ("sceUmdRegisterUMDCallBack", 0xAEE7404D),
        ("sceUmdUnRegisterUMDCallBack", 0xBD2BDE07), ("sceUmdReplaceProhibit", 0x87533940),
        ("sceUmdReplacePermit", 0xCBE9F02A), ("sceUmdGetDiscInfo", 0x340B7686), ("sceUmdCheckMedium", 0x46EBB729),
        ("sceUmdGetErrorStat", 0x20628E6F), ("sceUmdWaitDriveStat", 0x8EF08FCE),
        ("sceUmdWaitDriveStatWithTimer", 0x56202973), ("sceUmdWaitDriveStatCB", 0x4A9E5E29),
        ("sceUmdCancelWaitDriveStat", 0x6AF9B50A))),
    ("sceAtrac3plus", (("sceAtracSetDataAndGetID", 0x7A20E7AF), ("sceAtracReleaseAtracID", 0x61EB33F5),
        ("sceAtracDecodeData", 0x6A8C3CD5), ("sceAtracGetRemainFrame", 0x9AE849A7),
        ("sceAtracGetStreamDataInfo", 0x5D268707), ("sceAtracAddStreamData", 0x7DB31251),
        ("sceAtracGetNextDecodePosition", 0xE23E3A35), ("sceAtracGetSoundSample", 0xA2BBA8BE),
        ("sceAtracGetLoopStatus", 0xFAA4F89B), ("sceAtracSetLoopNum", 0x868120B5),
        ("sceAtracResetPlayPosition", 0x644E5607), ("sceAtracReinit", 0x132F1ECA),
        ("sceAtracSetHalfwayBufferAndGetID", 0x0FAE370E), ("sceAtracSetHalfwayBuffer", 0x3F6E26B5),
        ("sceAtracSetData", 0x0E2A73AB), ("sceAtracGetAtracID", 0x780F88D1),
        ("sceAtracGetBufferInfoForResetting", 0x2DD3E298), ("sceAtracGetBufferInfoForReseting", 0xCA3CA3D2),
        ("sceAtracGetChannel", 0x31668BAA), ("sceAtracGetNextSample", 0x36FAABFB),
        ("sceAtracGetBitrate", 0xA554A158), ("sceAtracGetOutputChannel", 0xB3B5D042),
        ("sceAtracGetMaxSample", 0xD6A5F2F7), ("sceAtracSetAA3DataAndGetID", 0x5622B7C1),
        ("sceAtracSetAA3HalfwayBufferAndGetID", 0x5DD66588), ("sceAtracSetMOutDataAndGetID", 0x472E3825),
        ("sceAtracSetMOutHalfwayBuffer", 0x5CF9D852), ("sceAtracSetMOutHalfwayBufferAndGetID", 0x9CD7DE03),
        ("sceAtracSetMOutData", 0xF6837A1A), ("sceAtracSetSecondBuffer", 0x83BF7AFD),
        ("sceAtracGetSecondBufferInfo", 0x83E85EA0), ("sceAtracEndEntry", 0xD5C28CC0),
        ("sceAtracIsSecondBufferNeeded", 0xECA32A99), ("sceAtracGetInternalErrorInfo", 0xE88F759B),
        ("_sceAtracGetContextAddress", 0x231FC6B7))),
    ("ThreadManForUser", (("sceKernelCreateMbx", 0x8125221D), ("sceKernelDeleteMbx", 0x86255ADA),
        ("sceKernelSendMbx", 0xE9B3061E), ("sceKernelReceiveMbx", 0x18260574),
        ("sceKernelReceiveMbxCB", 0xF3986382), ("sceKernelPollMbx", 0x0D81716A),
        ("sceKernelCancelReceiveMbx", 0x87D4DD36), ("sceKernelReferMbxStatus", 0xA8E8C846),
        ("sceKernelDeleteLwMutex", 0x60107536), ("sceKernelCreateMutex", 0xB7D098C6),
        ("sceKernelDeleteMutex", 0xF8170FBE), ("sceKernelLockMutex", 0xB011B11F),
        ("sceKernelLockMutexCB", 0x5BF4DD27), ("sceKernelTryLockMutex", 0x0DDCD2C9),
        ("sceKernelUnlockMutex", 0x6B30100F), ("sceKernelCancelMutex", 0x87D9223C),
        ("sceKernelReferMutexStatus", 0xA9C2CB9A), ("sceKernelCreateLwMutex", 0x19CFF145),
        ("sceKernelReferLwMutexStatus", 0xC1734599), ("sceKernelReferLwMutexStatusByID", 0x4C145944))),
    ("Kernel_Library", (("_sceKernelLockLwMutex", 0x7CFF8CF3), ("_sceKernelLockLwMutexCB", 0x31327F19),
        ("sceKernelTryLockLwMutex", 0xDC692EE3), ("sceKernelTryLockLwMutex_600", 0x37431849),
        ("_sceKernelTryLockLwMutex", 0x71040D5C), ("sceKernelUnlockLwMutex", 0x15B6446B),
        ("_sceKernelUnlockLwMutex", 0xBEED3A47), ("sceKernelLockLwMutex", 0xBEA46419),
        ("sceKernelLockLwMutexCB", 0x1FC64E09))),
    ("sceRtc", (("sceRtcGetTime_t", 0x27C4594C), ("sceRtcTickAddYears", 0x42842C77),
        ("sceRtcGetTickResolution", 0xC41C2853), ("sceRtcGetTick", 0x6FF40ACC), ("sceRtcSetTick", 0x7ED29E40),
        ("sceRtcGetWin32FileTime", 0xCF561893), ("sceRtcGetTime64_t", 0xE1C93E47),
        ("sceRtcGetCurrentClock", 0x4CFA57B0), ("sceRtcGetCurrentClockLocalTime", 0xE7C27D1B),
        ("sceRtcGetCurrentTick", 0x3F7AD767), ("sceRtcConvertUtcToLocalTime", 0x34885E0D),
        ("sceRtcConvertLocalTimeToUTC", 0x779242A2), ("sceRtcFormatRFC2822LocalTime", 0x7DE6711B),
        ("sceRtcTickAddSeconds", 0xF2A4AFE5), ("sceRtcTickAddMicroseconds", 0x26D25A5D),
        ("sceRtcTickAddDays", 0xE51B4B7A), ("sceRtcTickAddMinutes", 0xE6605BCA),
        ("sceRtcTickAddHours", 0x26D7A24A), ("sceRtcTickAddWeeks", 0xCF3A2CA8), ("sceRtcGetDayOfWeek", 0x57726BC1),
        ("sceRtcCheckValid", 0x4B1B5E82))),
    ("ThreadManForUser", (("sceKernelSysClock2USec", 0xBA6B92E2), ("sceKernelUSec2SysClock", 0x110DEC9A),
        ("sceKernelGetSystemTime", 0xDB738F35), ("sceKernelSysClock2USecWide", 0xE1619D7C),
        ("sceKernelUSec2SysClockWide", 0xC8CD158C))),
    ("UtilsForUser", (("sceKernelLibcClock", 0x91E4F6A7), ("sceKernelLibcTime", 0x27CC57F0),
        ("sceKernelLibcGettimeofday", 0x71EC4271))),
    ("scePower", (("scePowerGetPllClockFrequencyInt", 0x34F9C463), ("scePowerGetCpuClockFrequencyInt", 0xFDB5BFE9),
        ("scePowerGetCpuClockFrequency", 0xFEE03A2F), ("scePowerGetBusClockFrequency", 0x478FE6F5),
        ("scePowerGetBusClockFrequencyInt", 0xBD681969), ("scePowerGetPllClockFrequencyFloat", 0xEA382A27),
        ("scePowerGetCpuClockFrequencyFloat", 0xB1A52C83), ("scePowerGetBusClockFrequencyFloat", 0x9BADB3EB),
        ("scePowerSetClockFrequency", 0x737486F2), ("scePowerSetClockFrequency350", 0xEBD177D6),
        ("scePowerSetClockFrequency630", 0x469989AD), ("scePowerSetCpuClockFrequency", 0x843FBF43),
        ("scePowerSetBusClockFrequency", 0xB8D7B3FB), ("scePowerIsLowBattery", 0xD3075926),
        ("scePowerRegisterCallback", 0x04B7766E), ("scePowerUnregisterCallback", 0xDFA8BAF8),
        ("scePowerGetBatteryLifePercent", 0x2085D15D), ("scePowerIsBatteryCharging", 0x1E490401),
        ("scePowerIsBatteryExist", 0x0AFD0D8B), ("scePowerIsPowerOnline", 0x87440F5E),
        ("scePowerGetBatteryChargingStatus", 0xB4432BC8), ("scePowerGetBatteryLifeTime", 0x8EFB3FA2),
        ("scePowerCheckWlanCoexistenceClock", 0xA85880D0))),
    ("sceSuspendForUser", (("sceKernelPowerLock", 0xEADB1BD7), ("sceKernelPowerUnlock", 0x3AEE7261),
        ("sceKernelPowerTick", 0x090CCB3F))),
    ("ThreadManForUser", (("sceKernelSetAlarm", 0x6652B8CA), ("sceKernelCancelAlarm", 0x7E65B999),
        ("sceKernelGetVTimerTime", 0x034A921F), ("sceKernelCreateVTimer", 0x20FFF560),
        ("sceKernelStartVTimer", 0xC68D9437), ("sceKernelStopVTimer", 0xD0AEEE87),
        ("sceKernelDeleteVTimer", 0x328F9E52), ("sceKernelGetVTimerBase", 0xB3A59970),
        ("sceKernelReferVTimerStatus", 0x5F32BEAA), ("sceKernelGetVTimerTimeWide", 0xC0B3FFD2),
        ("sceKernelSetVTimerTime", 0x542AD630), ("sceKernelSetVTimerTimeWide", 0xFB6425C3),
        ("sceKernelSetVTimerHandler", 0xD8B299AE), ("sceKernelSetVTimerHandlerWide", 0x53B00E9A),
        ("sceKernelCancelVTimerHandler", 0xD2D615EF))),
    ("Kernel_Library", (("sceKernelCpuSuspendIntr", 0x092968F4), ("sceKernelCpuResumeIntr", 0x5F10D406),
        ("sceKernelCpuResumeIntrWithSync", 0x3B84732D), ("sceKernelIsCpuIntrSuspended", 0x47A0B729),
        ("sceKernelIsCpuIntrEnable", 0xB55249D2))),
    ("InterruptManager", (("sceKernelRegisterSubIntrHandler", 0xCA04A2B9), ("sceKernelEnableSubIntr", 0xFB8E22EC),
        ("sceKernelReleaseSubIntrHandler", 0xD61E6961), ("sceKernelDisableSubIntr", 0x8A389411))),
    ("UtilsForUser", (("sceKernelIcacheInvalidateAll", 0x920F104A), ("sceKernelIcacheClearAll", 0xD8779AC6),
        ("sceKernelIcacheInvalidateRange", 0xC2DF770E), ("sceKernelDcacheWritebackAll", 0x79D1C3FA),
        ("sceKernelDcacheWritebackInvalidateAll", 0xB435DEC5), ("sceKernelDcacheWritebackRange", 0x3EE30821),
        ("sceKernelDcacheInvalidateRange", 0xBFA98062), ("sceKernelDcacheWritebackInvalidateRange", 0x34B9FA9E))),
    ("sceDmac", (("sceDmacMemcpy", 0x617F3FE6), ("sceDmacTryMemcpy", 0xD97F94D8))),
    ("sceUtility", (("sceUtilityLoadAvModule", 0xC629AF26), ("sceUtilityUnloadAvModule", 0xF7D8D092),
        ("sceUtilityLoadModule", 0x2A2B3DE0), ("sceUtilityUnloadModule", 0xE49BFE92),
        ("sceUtilityLoadNetModule", 0x1579A159), ("sceUtilityUnloadNetModule", 0x64D50C56),
        ("sceUtilityLoadUsbModule", 0x0D5BC6D2), ("sceUtilityUnloadUsbModule", 0xF64910F0),
        ("sceUtilityGetSystemParamInt", 0xA5DA2406), ("sceUtilityGetSystemParamString", 0x34B78343),
        ("sceUtilityOskGetStatus", 0xF3F76017), ("sceUtilitySavedataShutdownStart", 0x9790B33C),
        ("sceUtilitySavedataGetStatus", 0x8874DBE0), ("sceUtilitySavedataUpdate", 0xD4B95FFB),
        ("sceUtilityMsgDialogInitStart", 0x2AD8E239), ("sceUtilityMsgDialogUpdate", 0x95FC253B),
        ("sceUtilityMsgDialogGetStatus", 0x9A1C91D7), ("sceUtilityMsgDialogShutdownStart", 0x67AF3428),
        ("sceUtilityMsgDialogAbort", 0x4928BD96), ("sceUtilityNetconfInitStart", 0x4DB1E739),
        ("sceUtilityNetconfUpdate", 0x91E70E35), ("sceUtilityNetconfGetStatus", 0x6332AA39),
        ("sceUtilityNetconfShutdownStart", 0xF88155F6), ("sceUtilityGamedataInstallInitStart", 0x24AC31EB),
        ("sceUtilityGamedataInstallUpdate", 0x4AECD179), ("sceUtilityGamedataInstallGetStatus", 0xB57E95D9),
        ("sceUtilityGamedataInstallShutdownStart", 0x32E32DCB), ("sceUtilityHtmlViewerGetStatus", 0xBDA7D894),
        ("sceUtilityScreenshotGetStatus", 0xD81957B7), ("sceUtilityGameSharingInitStart", 0xC492F751),
        ("sceUtilityGameSharingUpdate", 0x7853182D), ("sceUtilityGameSharingGetStatus", 0x946963F3),
        ("sceUtilityGameSharingShutdownStart", 0xEFC6F80F), ("sceUtilitySavedataInitStart", 0x50C4CD57))),
    ("ModuleMgrForUser", (("sceKernelLoadModule", 0x977DE386), ("sceKernelLoadModuleByID", 0xB7F46618),
        ("sceKernelStartModule", 0x50F0C1EC), ("sceKernelGetModuleId", 0xF0A26395),
        ("sceKernelGetModuleIdList", 0x644395E2), ("sceKernelGetModuleIdByAddress", 0xD8B73127),
        ("sceKernelQueryModuleInfo", 0x748CBED9), ("sceKernelStopModule", 0xD1FF982A),
        ("sceKernelUnloadModule", 0x2E0911AA))),
    ("sceLibFont", (("sceFontNewLib", 0x67F17ED7), ("sceFontOpen", 0xA834319D), ("sceFontDoneLib", 0x574B6FBC),
        ("sceFontGetFontInfo", 0x0DA7535E), ("sceFontGetCharInfo", 0xDCC80C2F),
        ("sceFontGetCharGlyphImage", 0x980F4895), ("sceFontFindOptimumFont", 0x099EF33C),
        ("sceFontSetResolution", 0x48293280), ("sceFontClose", 0x3AEA8CB6), ("sceFontOpenUserMemory", 0xBB8E7FE6),
        ("sceFontOpenUserFile", 0x57FCB733), ("sceFontGetNumFontList", 0x27F6E642),
        ("sceFontGetFontList", 0xBC75D85B), ("sceFontSetAltCharacterCode", 0xEE232411),
        ("sceFontPixelToPointH", 0x74B21701), ("sceFontPixelToPointV", 0xF8F0752E),
        ("sceFontPointToPixelH", 0x472694CD), ("sceFontPointToPixelV", 0x3C4B7E82))),
    ("sceReg", (("sceRegOpenRegistry", 0x92E41280), ("sceRegCloseRegistry", 0xFA8A5739),
        ("sceRegOpenCategory", 0x1D8A762E), ("sceRegCloseCategory", 0x0CAE832B), ("sceRegGetKeyInfo", 0xD4475AA8),
        ("sceRegGetKeyInfoByName", 0xC5768D02), ("sceRegGetKeyValue", 0x28A8E98A),
        ("sceRegGetKeyValueByName", 0x30BE0259), ("sceRegGetKeysNum", 0x2C0DB9DD), ("sceRegGetKeys", 0x2D211135))),
    ("sceOpenPSID", (("sceOpenPSIDGetOpenPSID", 0xC69BEBCE),)),
    ("sceImpose", (("sceImposeSetLanguageMode", 0x36AA6E91), ("sceImposeGetLanguageMode", 0x24FD7BCF))),
    ("SysclibForKernel", (("sceKernelMemset", 0xA089ECA4), ("sceKernelMemcpy", 0x1839852A))),
    ("LoadCoreForUser", (("sceKernelGetGPI", 0x37FB5C42),)),
    ("sceGe_user", (("sceGeSetCallback", 0xA4FC06A4), ("sceGeUnsetCallback", 0x05DB22CE))),
    ("ThreadManForUser", (("sceKernelSuspendDispatchThread", 0x3AD58B8C), ("sceKernelResumeDispatchThread", 0x27E22EC2),
        ("sceKernelRotateThreadReadyQueue", 0x912354A7))),
)
V0, S2 = 2, 18


class _Assembler:
    """MIPS words with labels. ``la`` and ``call`` record the relocations a PSP linker would."""

    def __init__(self) -> None:
        self.words: list[int] = []
        self.labels: dict[str, int] = {}
        self.fixups: list[tuple[int, str, str]] = []
        self.data_fixups: list[tuple[int, int]] = []

    def label(self, name: str) -> None:
        self.labels[name] = len(self.words) * 4

    def emit(self, *words: int) -> None:
        self.words.extend(words)

    def li(self, register: int, value: int) -> None:
        self.emit(_i(0x0F, ZERO, register, value >> 16), _i(0x0D, register, register, value))

    def move(self, to: int, register: int) -> None:
        self.emit(_r(register, ZERO, to, 0, 0x21))

    def la(self, register: int, label: str) -> None:
        self.fixups.append((len(self.words) * 4, "address", label))
        self.emit(_i(0x0F, ZERO, register, 0), _i(0x09, register, register, 0))

    def la_data(self, register: int, offset: int) -> None:
        """An address in the data segment, which a module has to have relocated."""
        self.data_fixups.append((len(self.words) * 4, offset))
        self.emit(_i(0x0F, ZERO, register, (offset + 0x8000) >> 16), _i(0x09, register, register, offset))

    def call(self, label: str, delay: int = 0) -> None:
        self.fixups.append((len(self.words) * 4, "call", label))
        self.emit(0, delay)

    def call_by_pointer(self, label: str, delay: int = 0) -> None:
        """The same through a register, as a call of a C++ virtual function is."""
        self.la(T2, label)
        self.emit(_r(T2, 0, RA, 0, 0x09), delay)

    def branch(self, opcode: int, rs: int, rt: int, label: str, delay: int = 0) -> None:
        self.fixups.append((len(self.words) * 4, "branch", label))
        self.emit(_i(opcode, rs, rt, 0), delay)

    def prologue(self, *saved: int) -> None:
        self.emit(_i(0x09, SP, SP, -48), _i(0x2B, SP, RA, 44))
        for index, register in enumerate(saved):
            self.emit(_i(0x2B, SP, register, 40 - 4 * index))

    def epilogue(self, *saved: int) -> None:
        self.emit(_i(0x23, SP, RA, 44))
        for index, register in enumerate(saved):
            self.emit(_i(0x23, SP, register, 40 - 4 * index))
        self.emit(_r(RA, 0, 0, 0, 0x08), _i(0x09, SP, SP, 48))

    def link(self) -> tuple[bytes, list[tuple[int, int]]]:
        relocations = []
        for offset, kind, label in self.fixups:
            target, index = self.labels[label], offset // 4
            if kind == "branch":
                self.words[index] |= ((target - offset - 4) >> 2) & 0xFFFF
            elif kind in ("call", "jump"):
                self.words[index] = _j(0x03 if kind == "call" else 0x02, target)
                relocations.append((offset, relocation_info(R_MIPS_26, 0, 0)))
            else:
                self.words[index] |= (target + 0x8000) >> 16
                self.words[index + 1] |= target & 0xFFFF
                relocations += [(offset, relocation_info(R_MIPS_HI16, 0, 0)),
                                (offset + 4, relocation_info(R_MIPS_LO16, 0, 0))]
        for offset, _ in self.data_fixups:
            relocations += [(offset, relocation_info(R_MIPS_HI16, 0, 1)),
                            (offset + 4, relocation_info(R_MIPS_LO16, 0, 1))]
        return _words(self.words), relocations


#: The modules the guest loads while it runs: file, the function it calls there.
DIRECT_MODULES = (("one.prx", 0x0E4E0D01), ("two.prx", 0x0E4E0D02))
DIRECT_MODULE_LIBRARY = "DirectPlugin"
#: The guest's imports from them: a started module serves these, not the runtime.
DIRECT_MODULE_IMPORTS = ((DIRECT_MODULE_LIBRARY, tuple((f"ask_{name[:3]}", nid) for name, nid in DIRECT_MODULES)),)
DIRECT_MODULE_THREADS = (("sceKernelCreateThread", 0x446D8DE6), ("sceKernelStartThread", 0xF475845D),
                         ("sceKernelDelayThread", 0xCEADEB47), ("sceKernelWaitThreadEnd", 0x278C0DF5),
                         ("sceKernelDeleteThread", 0x9FA03CD3))


DIRECT_MODULE_VARIABLE = 0x0E4E0E01


def _direct_module(number: int) -> bytes:
    """A module of the guest's, placed by the runtime wherever it finds room. Its start makes a thread of
    its own, which counts, two calls deep, until its stop asks it to end and waits for that. Its one function
    answers with the count. The first module exports its count as a variable too, and the second one's answer
    adds it: the loader writes its address into the word ``other``."""
    name, nid = DIRECT_MODULES[number]
    at = {word: 4 * index for index, word in enumerate(("seed", "count", "stop", "thread", "other"))}   # the data

    asm = _Assembler()
    asm.label("module_start")
    asm.prologue(S1)
    asm.la_data(S1, 0)
    asm.la(A0, "plugin")
    asm.la(A1, "count_up")
    asm.emit(_i(0x2B, S1, ZERO, at["stop"]), _i(0x09, ZERO, A2, 0x1B - number), _i(0x09, ZERO, A3, 0x1000))
    asm.call("sceKernelCreateThread", _r(ZERO, ZERO, T0, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, at["thread"]), _r(V0, ZERO, A0, 0, 0x21), _r(ZERO, ZERO, A1, 0, 0x21))
    asm.call("sceKernelStartThread", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.move(V0, ZERO)
    asm.epilogue(S1)
    asm.label("module_stop")
    asm.prologue(S1)
    asm.la_data(S1, 0)
    asm.emit(_i(0x09, ZERO, T0, 1), _i(0x2B, S1, T0, at["stop"]), _i(0x23, S1, A0, at["thread"]))
    asm.call("sceKernelWaitThreadEnd", _r(ZERO, ZERO, A1, 0, 0x21))
    asm.call("sceKernelDeleteThread", _i(0x23, S1, A0, at["thread"]))
    asm.move(V0, ZERO)
    asm.epilogue(S1)
    # ask(value): the value plus the count, and the other module's
    asm.label("ask")
    asm.la_data(T0, 0)
    asm.emit(_i(0x23, T0, T1, at["other"]), _i(0x23, T0, T0, at["count"]))
    asm.branch(0x04, T1, ZERO, "asked", _r(A0, T0, V0, 0, 0x21))
    asm.emit(_i(0x23, T1, T1, 0), _r(V0, T1, V0, 0, 0x21))
    asm.label("asked")
    asm.emit(_r(RA, 0, 0, 0, 0x08), 0)
    asm.label("count_up")
    asm.prologue(S0, S1)
    asm.la_data(S1, 0)
    asm.emit(_i(0x23, S1, S0, at["seed"]))
    asm.label("counting")
    asm.call_by_pointer("rest", _r(S0, ZERO, A0, 0, 0x21))
    asm.move(S0, V0)
    asm.emit(_i(0x2B, S1, S0, at["count"]), _i(0x23, S1, T0, at["stop"]))
    asm.branch(0x04, T0, ZERO, "counting")
    asm.move(V0, ZERO)
    asm.epilogue(S0, S1)
    # rest(count): 31 * count + 1, after a while
    asm.label("rest")
    asm.prologue(S0)
    asm.move(S0, A0)
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 1900 + 700 * number))
    asm.emit(_r(ZERO, S0, V0, 5, 0x00), _r(V0, S0, V0, 0, 0x23), _i(0x09, V0, V0, 1))
    asm.epilogue(S0)
    code_size = len(asm.words) * 4
    stubs = (code_size + 15) & ~15
    for index, (function, _) in enumerate(DIRECT_MODULE_THREADS):
        asm.labels[function] = stubs + 8 * index
    # Behind the stubs: the module's record, its names and its tables of exports and imports.
    tables = stubs + 8 * len(DIRECT_MODULE_THREADS)
    names = bytearray()
    for string in ("plugin", DIRECT_MODULE_LIBRARY, "ThreadManForUser"):
        asm.labels[string] = tables + MODULE_INFO_SIZE + len(names)
        names += string.encode("ascii") + b"\0"
    entries = (tables + MODULE_INFO_SIZE + len(names) + 3) & ~3    # the system's exports, then the library's
    system_table, library_table = entries + 32, entries + 32 + 16
    stub_table = library_table + 16
    nids = stub_table + 20 + 24    # the threads' functions, then the variable
    variable = nids + 4 * len(DIRECT_MODULE_THREADS)
    end = variable + 16
    code, relocations = asm.link()
    text = bytearray(code.ljust(stubs, b"\0") + _words([0x03E00008, 0x0000000C] * len(DIRECT_MODULE_THREADS)))
    text += bytes(end - len(text))
    text[tables:tables + MODULE_INFO_SIZE] = struct.pack(
        "<HH28s5I", 0, 0x0101, f"direct_{name[:3]}".encode("ascii"), 0, entries, entries + 32, stub_table,
        stub_table + 20 + 24 * number)
    text[tables + MODULE_INFO_SIZE:tables + MODULE_INFO_SIZE + len(names)] = names
    struct.pack_into("<IHHBBHI", text, entries, 0, 0, 0x8000, 4, 0, 2, system_table)
    struct.pack_into("<IHHBBHI", text, entries + 16, asm.labels[DIRECT_MODULE_LIBRARY], 0x0011, 0x0001, 4,
                     1 - number, 1, library_table)
    struct.pack_into("<4I", text, system_table, 0xD632ACDB, 0xCEE8593C, asm.labels["module_start"],
                     asm.labels["module_stop"])
    # Where the data segment goes: as far behind the text in memory as in the file, so that a section of the
    # text can be named by a distance from the data.
    data_file_offset = (TEXT_FILE_OFFSET + len(text) + 0xFF) & ~0xFF
    data_vaddr = data_file_offset - TEXT_FILE_OFFSET
    if number == 0:
        struct.pack_into("<4I", text, library_table, nid, DIRECT_MODULE_VARIABLE, asm.labels["ask"],
                         data_vaddr + at["count"])
        relocations.append((library_table + 8, relocation_info(R_MIPS_32, 0, 0)))
        relocations.append((library_table + 12, relocation_info(R_MIPS_32, 0, 0)))
    else:
        struct.pack_into("<2I", text, library_table, nid, asm.labels["ask"])
        relocations.append((library_table + 4, relocation_info(R_MIPS_32, 0, 0)))
        # The variable's record: where its reference list is, and its NID. The list: one whole word, then the end.
        struct.pack_into("<IHHBBHIII", text, stub_table + 20, asm.labels[DIRECT_MODULE_LIBRARY], 0x0011, 0x0009, 6, 1,
                         0, 0, 0, variable)
        struct.pack_into("<4I", text, variable, variable + 8, DIRECT_MODULE_VARIABLE,
                         2 << 26 | (data_vaddr + at["other"]) >> 2, 0)
        relocations += [(offset, relocation_info(R_MIPS_32, 0, 0)) for offset in (
            stub_table + 20, stub_table + 20 + 20, variable)]
    struct.pack_into("<IHHBBHII", text, stub_table, asm.labels["ThreadManForUser"], 0x4001, 0x0009, 5, 0,
                     len(DIRECT_MODULE_THREADS), nids, stubs)
    for index, (_, function) in enumerate(DIRECT_MODULE_THREADS):
        struct.pack_into("<I", text, nids + 4 * index, function)
    relocations.append((tables + 0x20, relocation_info(R_MIPS_32, 0, 1)))    # $gp
    relocations += [(offset, relocation_info(R_MIPS_32, 0, 0)) for offset in (
        *range(tables + 0x24, tables + 0x34, 4), entries + 12, entries + 16, entries + 28, system_table + 8,
        system_table + 12, stub_table, stub_table + 12, stub_table + 16)]
    data = struct.pack("<5I", 0x1234 * (number + 1), 0, 0, 0, 0)
    return _link_prx(
        bytes(text), code_size, stubs, 8 * len(DIRECT_MODULE_THREADS), data, len(data) + 64,
        (_PrxSection(".rodata.sceModuleInfo", 1, 2, tables - data_vaddr, MODULE_INFO_SIZE, 4),
         _PrxSection(".rodata.names", 1, 2, tables + MODULE_INFO_SIZE - data_vaddr, len(names), 1),
         _PrxSection(".lib.ent", 1, 2, entries - data_vaddr, 32, 4),
         _PrxSection(".lib.stub", 1, 2, stub_table - data_vaddr, 20 + 24 * number, 4),
         _PrxSection(".rodata.sceNid", 1, 2, nids - data_vaddr, end - nids, 4),
         _PrxSection(".data", 1, 3, 0, len(data), 4)),
        relocations, data_file_offset, data_vaddr, b".lib.ent\0.rodata.names\0", TEXT_FILE_OFFSET + tables)


def _direct_title() -> bytes:
    """The title manifest: which file each module path names, and that the runtime places it."""
    manifest = {
        "schema_version": 1, "id": DIRECT_BUILD_STEM, "display_name": "Direct save state guest", "kind": "synthetic",
        "game_name": DIRECT_BUILD_STEM,
        "executable": {"base": BASE, "entry": ENTRY, "bss_metadata_source": "elf", "extra_executable_spans": []},
        "modules": [{"name": name, "required": True, "role": "guest-prx", "placement": "runtime",
                     "guest_path": f"disc0:/PSP_GAME/{name.upper()}"} for name, _ in DIRECT_MODULES],
        "filesystem": {"data_root": "", "memory_stick_root": f"build/{DIRECT_BUILD_STEM}/memstick",
                       "device_prefixes": ["disc0:", "ms0:"]},
        "hle_profile": "generic", "feature_requirements": ["allegrex-core"], "verification_profile": "display-smoke",
        "notes": "Source-owned guest of the direct save state gate; no retail bytes.",
    }
    return (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("ascii")


DIRECT_CALLBACK_OWNERS = ("ticker", "waiter", "sleeper", "joiner", "receiver")


#: The guest's disc and Memory Stick names, which its data segment holds as strings.
DIRECT_NAMES = ("disc0:/PSP_GAME/DATA.BIN", "disc0:/PSP_GAME/SMALL.BIN", "SMALL.BIN", "disc0:/PSP_GAME", "disc0:",
                "umd0:", "ms0:", "ms0:/DIR", "ms0:/DIR/A.BIN", "ms0:/DIR/B.BIN", "ms0:/OPEN.BIN", "fatms0:", "msstor0p1:",
                "disc0:/PSP_GAME/SONG.AT3", "disc0:/PSP_GAME/CHORUS.AT3",
                "disc0:/PSP_GAME/ONE.PRX", "disc0:/PSP_GAME/TWO.PRX", "disc0:/PSP_GAME/FONT.PGF",
                "flash0:/font/ltn8.pgf", "/CONFIG/SYSTEM/XMB", "language")


#: Four stereo ATRAC3+ units: random bytes made for the tests (tests/native/atrac3p_bridge_selftest.c) that happen
#: to be valid. Their histories hold gain points, sine waves and window shapes.
DIRECT_CHORUS_UNITS = (
    "21447b4234d4ff12ad705dc3efa0a012d0a1a3a7b385556c263ef0220cfbbb2cdb89ea8b8c4efcf4",
    "210012e94c8a1d71ec9a94dd4d32065f6eafcd3dcfec44e9b9c0722bfcb4072cd0aa6ecb107cf293",
    "3022051c351c6bd1bac9ec412ccab2a145be280b2f23c0b00bf990193adb547c9c0eb459d133cdf1",
    "2046308fab31b3d3f4e7817f62ec8f7e4b6d14fcf0316b1b330976ffb1e20dfe961721fa83dc8635",
)


def _direct_song(frames: int) -> bytes:
    """A plain stereo ATRAC3 track of project-made frames that differ (at3-synth, #3703; the C text is in
    tests/native/atrac3p_bridge_selftest.c)."""
    def unit(tag: int) -> bytes:
        lines = [0] * 8
        lines[tag % 8] = (-1 if tag // 8 & 1 else 1) * (12 + tag % 19)
        lines[tag % 8 ^ 4] = 6
        bits = "".join(f"{value & (1 << width) - 1:0{width}b}" for value, width in (
            (0x28, 6), (0, 2), (0, 3), (0, 5), (0, 5), (1, 1), (7, 3), (51, 6), *((line, 6) for line in lines)))
        return int(bits.ljust(152 * 8, "0"), 2).to_bytes(152, "big")

    data = b"".join(unit(3 * frame + 1) + unit(3 * frame + 2) for frame in range(frames))
    format_chunk = struct.pack("<HHIIHHHHIHHHH", 0x0270, 2, 44100, 13092, 304, 0, 14, 1, 4096, 0, 0, 1, 0)
    return _riff(b"fmt ", format_chunk, b"fact", struct.pack("<II", (frames - 2) * 1024, 1024), b"data", data)


def _direct_chorus(frames: int) -> bytes:
    """A stereo ATRAC3+ track of DIRECT_CHORUS_UNITS with a loop over all of it: one without a loop plays once."""
    units = [bytes.fromhex(unit).ljust(744, b"\0") for unit in DIRECT_CHORUS_UNITS]
    samples = (frames - 2) * 2048
    loop = struct.pack("<15I", 0, 0, 22676, 60, 0, 0, 0, 1, 0, 0, 0, 2048, 2048 + samples - 1, 0, 0)
    format_chunk = struct.pack("<HHIIHHH", 0xFFFE, 2, 44100, 16021, 744, 0, 34).ljust(52, b"\0")
    return _riff(b"fmt ", format_chunk, b"fact", struct.pack("<II", samples, 2048), b"smpl", loop,
                 b"data", b"".join(units[frame % 4] for frame in range(frames)))


def _riff(*chunks: bytes) -> bytes:
    """A WAVE file of these (name, contents, name, contents, ...)."""
    body = b"".join(name + struct.pack("<I", len(data)) + data for name, data in zip(chunks[::2], chunks[1::2], strict=True))
    return b"RIFF" + struct.pack("<I", 4 + len(body)) + b"WAVE" + body


def _direct_font() -> bytes:
    """A font of the guest's own: four glyphs of samples made here."""
    tools = str(Path(__file__).resolve().parents[3] / "tools")
    if tools not in sys.path:
        sys.path.append(tools)
    import pgf_writer
    return pgf_writer.build_pgf([
        pgf_writer.Glyph(code, 9, 7 + index, tuple((index * 5 + spot * spot + spot // 9) % 16 for spot in range(9 * (7 + index))))
        for index, code in enumerate((0x41, 0x42, 0x43, 0x5F))], font_name="DirectFont")


def _direct_disc(change: int | None = None) -> bytes:
    """The guest's disc image: a file it reads in long pieces and a small one, of bytes made here. ``change``:
    a sector to alter, which gives another disc."""
    root_lba, game_lba, small_lba, data_lba, song_lba, chorus_lba, two_lba, font_lba, sectors = 17, 18, 19, 21, 80, 92, 112, 116, 120
    contents = {small_lba: bytes(index * 7 & 0xFF for index in range(3000)),
                data_lba: b"".join(struct.pack("<I", index * 0x9E3779B1 & 0xFFFFFFFF) for index in range(28741)),
                song_lba: _direct_song(40), chorus_lba: _direct_chorus(40),
                two_lba: _direct_module(1), font_lba: _direct_font()}
    image = bytearray(sectors * 2048)
    root, up = (_iso_dir_record(name, root_lba, 2048, True) for name in (b"\0", b"\1"))
    image[16 * 2048:16 * 2048 + 7] = b"\1CD001\1"
    image[16 * 2048 + 156:16 * 2048 + 190] = root
    for lba, records in ((root_lba, (root, up, _iso_dir_record(b"PSP_GAME", game_lba, 2048, True))),
                         (game_lba, (_iso_dir_record(b"\0", game_lba, 2048, True), up,
                                     *(_iso_dir_record(name, start, len(contents[start]), False) for name, start in (
                                         (b"DATA.BIN;1", data_lba), (b"SMALL.BIN;1", small_lba),
                                         (b"SONG.AT3;1", song_lba), (b"CHORUS.AT3;1", chorus_lba),
                                         (b"TWO.PRX;1", two_lba), (b"FONT.PGF;1", font_lba)))))):
        data = b"".join(records)
        image[lba * 2048:lba * 2048 + len(data)] = data
    for lba, data in contents.items():
        image[lba * 2048:lba * 2048 + len(data)] = data
    if change is not None:
        image[change * 2048] ^= 0xFF
    return bytes(image)


def _direct_data() -> tuple[bytes, dict[str, int], tuple[_PrxSection, ...], list[tuple[int, int]], int]:
    """The data segment, the offsets of its named words, its sections, its relocations (the stub
    table's text words are relocated by the caller's stub offset) and its size in memory."""
    imports = DIRECT_IMPORTS + DIRECT_MODULE_IMPORTS
    names = bytearray()
    offsets: dict[str, int] = {}
    for text in ("worker", "ticker", "waiter", "sleeper", "joiner", "child", "sender", "receiver", "player", "speaker", "caller",
                 "reader", "singer", "chorus", "plugins", "writer", "asker", *DIRECT_NAMES, *(library for library, _ in imports)):
        offsets[text] = MODULE_INFO_SIZE + len(names)
        names += text.encode("ascii") + b"\0"
    libstub = (MODULE_INFO_SIZE + len(names) + 3) & ~3
    nids = libstub + 20 * len(imports)
    config = nids + 4 * sum(len(functions) for _, functions in imports)
    end = config + 8
    offsets.update(libstub=libstub, nids=nids, frames=config, mode=config + 4)
    for index, name in enumerate(("stop", "count", "value", "ticks", "tick_sum", "sema", "timeout", "wait_sum",
                                  "sleep_sum", "worker_id", "ticker_id", "waiter_id", "sleeper_id", "joiner_id",
                                  "child_id", "join_sum", "join_timeout", "ended", "callback_sum",
                                  *(f"{owner}_callback" for owner in DIRECT_CALLBACK_OWNERS),
                                  "sender_id", "receiver_id", "flag", "pipe", "direct_pipe", "sent", "send_sum",
                                  "send_moved", "send_timeout", "receive_sum", "receive_moved", "receive_timeout",
                                  "player_id", "speaker_id", "caller_id", "call_sum", "own", "own_thread",
                                  "feed_sum", "feed_moved", "give_timeout",
                                  "pool_a", "pool_b", "pool_c", "pool_d", "pool_timeout", "pool_sum",
                                  "drive_callback", "timer", "interrupt_sum", "box", "letter", "letter_kind", *(f"lock_{word}" for word in range(8)),
                                  *(f"packet_{word}" for word in range(8)), *(f"feed_{word}" for word in range(11)),
                                  "reader_id", "file", "file_sum",
                                  "singer_id", "chorus_id", "plugins_id", "plug_one", "plug_two", "plug_sum", "plug_status", "plug_count", "writer_id", "asker_id", "ask_sum", "library", "own_font", "disc_font", "system_font", "font_error", "font_next", "font_file", "font_turn", "font_sum", "flash_file", "registry", "category", "key", "song_file", "song", "song_samples", "song_end",
                                  "song_left", "song_at", "song_room", "song_offset", "song_sum", "chorus_track",
                                  "chorus_samples", "chorus_end", "chorus_left", "chorus_sum",
                                  "clock", "clock_high", "channel", "turn", "player_sum", "speaker_sum",
                                  "main_moved", "main_word", *(f"main_word_{word}" for word in range(1, 15)),
                                  *(f"send_{word}" for word in range(12)),
                                  *(f"receive_{word}" for word in range(8)))):
        offsets[name] = end + 4 * index
    data = bytearray(end)
    data[0:MODULE_INFO_SIZE] = struct.pack("<HH28s5I", 0, 0x0100, DIRECT_BUILD_STEM.encode("ascii"), 0, 0, 0,
                                           libstub, nids)
    data[MODULE_INFO_SIZE : MODULE_INFO_SIZE + len(names)] = names
    relocations = [(0x2C, relocation_info(R_MIPS_32, 1, 1)), (0x30, relocation_info(R_MIPS_32, 1, 1))]
    nid_at, stub = nids, 0
    for index, (library, functions) in enumerate(imports):
        at = libstub + 20 * index
        struct.pack_into("<IHHBBHII", data, at, offsets[library], 0x0101, 0x0009, 5, 0, len(functions), nid_at, stub)
        relocations += [(at, relocation_info(R_MIPS_32, 1, 1)), (at + 12, relocation_info(R_MIPS_32, 1, 1)),
                        (at + 16, relocation_info(R_MIPS_32, 1, 0))]
        for _, nid in functions:
            struct.pack_into("<I", data, nid_at, nid)
            nid_at += 4
            stub += 8
    struct.pack_into("<2I", data, config, DIRECT_FRAMES, DIRECT_MODE_NORMAL)
    sections = (
        _PrxSection(".rodata.sceModuleInfo", 1, 2, 0, MODULE_INFO_SIZE, 4),
        _PrxSection(".rodata", 1, 2, MODULE_INFO_SIZE, libstub - MODULE_INFO_SIZE, 1),
        _PrxSection(".lib.stub", 1, 2, libstub, nids - libstub, 4),
        _PrxSection(".rodata.sceNid", 1, 2, nids, config - nids, 4),
        _PrxSection(".data", 1, 3, config, end - config, 4),
    )
    return bytes(data), offsets, sections, relocations, end + 1216


def _direct_code(at: dict[str, int]) -> _Assembler:
    """The guest's code; ``at`` holds the data segment's offsets."""
    asm = _Assembler()

    def shared(name: str) -> int:
        """A shared word's displacement from its base register, which holds ``stop``'s address."""
        return at[name] - at["stop"]

    def shared_base(register: int) -> None:
        asm.li(register, BASE + DIRECT_DATA_VADDR + at["stop"])

    def store_list(address: int, commands: list[int]) -> None:
        asm.li(T0, address)
        for index, command in enumerate(commands):
            asm.li(T1, command)
            asm.emit(_i(0x2B, T0, T1, 4 * index))

    #: $t0 = 31 * $t0, by way of $t1: odd, so that a difference in a sum never leaves it.
    times_31 = (_r(ZERO, T0, T1, 5, 0x00), _r(T1, T0, T0, 0, 0x23))

    def add_answer(name: str, *more: str) -> None:
        """A sum = 31 * sum + the last call's answer + those shared words, so that the order counts; $s1 is
        the shared words' base."""
        asm.emit(_i(0x23, S1, T0, shared(name)), *times_31, _r(T0, V0, T0, 0, 0x21))
        for word in more:
            asm.emit(_i(0x23, S1, T1, shared(word)), _r(T0, T1, T0, 0, 0x21))
        asm.emit(_i(0x2B, S1, T0, shared(name)))

    def own_callback(owner: str) -> None:
        asm.li(A0, BASE + DIRECT_DATA_VADDR + at[owner if owner in DIRECT_CALLBACK_OWNERS else "caller"])
        asm.la(A1, "callback")
        asm.call("sceKernelCreateCallback", _i(0x09, ZERO, A2, 1 + (*DIRECT_CALLBACK_OWNERS, "drive").index(owner)))
        asm.emit(_i(0x2B, S1, V0, shared(f"{owner}_callback")))

    def pipe_call(call: str, pipe: str, buffer: str, size: int, mode: int, moved: str, timeout: str | None) -> None:
        asm.emit(_i(0x23, S1, A0, shared(pipe)), _i(0x09, S1, A1, shared(buffer)), _i(0x09, ZERO, A2, size),
                 _i(0x09, ZERO, A3, mode), _i(0x09, S1, T0, shared(moved)))
        asm.call(call, _i(0x09, S1, T1, shared(timeout)) if timeout else _r(ZERO, ZERO, T1, 0, 0x21))

    # main
    asm.prologue(S0, S1, S2)
    asm.move(S0, ZERO)
    shared_base(S1)
    # Two programs of one thread that call next to nothing: what the large one does early hides what a state
    # needs of a program that never does it. The first waits for each VBLANK, the second only looks.
    for mode, name in ((DIRECT_MODE_LITTLE, "little"), (DIRECT_MODE_ALONE, "alone")):
        asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, mode))
        asm.branch(0x05, T0, T1, f"not_{name}")
        asm.label(name)
        if mode == DIRECT_MODE_LITTLE:
            asm.call("sceDisplayWaitVblankStart")
        asm.call("sceDisplayGetVcount")
        asm.emit(_i(0x23, S1, T0, shared("frames")), _r(V0, T0, T0, 0, 0x2B))   # sltu
        asm.branch(0x05, T0, ZERO, name)
        asm.li(T0, DIRECT_FRAMES_DONE)
        asm.emit(_i(0x23, S1, T1, shared("frames")), _i(0x2B, T0, T1, 0))
        asm.move(V0, ZERO)
        asm.epilogue(S0, S1, S2)
        asm.label(f"not_{name}")
    asm.call("sceCtrlSetSamplingMode", _i(0x09, ZERO, A0, 1))
    asm.move(A0, ZERO)
    asm.emit(_i(0x09, ZERO, A1, DISPLAY_WIDTH))
    asm.call("sceDisplaySetMode", _i(0x09, ZERO, A2, DISPLAY_HEIGHT))
    # Set once: an RGBA target, its depth surface, blending half and half, depth test "greater or
    # equal", through-mode vertices of a colour and a 16-bit position. The drawing region ends inside
    # the sprites. Each frame's list sends the scissor again and not the region, whose end must hold.
    scissor_end = 0xD5000000 | (DISPLAY_HEIGHT - 1) << 10 | (DISPLAY_WIDTH - 1)
    store_list(DIRECT_LISTS, [
        0x9C000000, 0x9D040000 | STRIDE, 0xD2000000 | PIXEL_FORMAT,
        0x9E000000 | DIRECT_DEPTH_OFFSET, 0x9F040000 | STRIDE,
        0x15000000, 0x16000000 | 149 << 10 | 319, 0xD4000000, scissor_end,
        0xD6000000, 0xD700FFFF, 0x23000001, 0xDE000007, 0xE7000000,
        0x21000001, 0xDF0000AA, 0xE0808080, 0xE17F7F7F,
        0x12000000 | 1 << 23 | 7 << 2 | 2 << 7, 0x50000001, 0x0F000000, 0x0C000000,
    ])
    store_list(DIRECT_FRAME_LIST, [
        scissor_end, 0x10000000 | (DIRECT_VERTICES >> 24) << 16, 0x01000000 | (DIRECT_VERTICES & 0xFFFFFF),
        0x04000000 | 6 << 16 | 2, 0x0F000000, 0x0C000000,
    ])
    asm.li(A0, DIRECT_LISTS)
    asm.move(A1, ZERO)
    asm.emit(_i(0x09, ZERO, A2, -1))
    asm.call("sceGeListEnQueue", _r(ZERO, ZERO, A3, 0, 0x21))
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["waiter"])
    asm.move(A1, ZERO)
    asm.emit(_i(0x09, ZERO, A2, 0), _i(0x09, ZERO, A3, 10))
    asm.call("sceKernelCreateSema", _r(ZERO, ZERO, T0, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("sema")))
    # A block of the user partition that stays: from here on the partition has begun.
    asm.li(A1, BASE + DIRECT_DATA_VADDR + at["sender"])
    asm.emit(_i(0x09, ZERO, A0, 2), _i(0x09, ZERO, A2, 0), _i(0x09, ZERO, A3, 0x1300))
    asm.call("sceKernelAllocPartitionMemory", _r(ZERO, ZERO, T0, 0, 0x21))
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["sender"])
    asm.move(A1, ZERO)
    asm.move(A2, ZERO)
    asm.call("sceKernelCreateEventFlag", _r(ZERO, ZERO, A3, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("flag")))
    for name, size in (("pipe", 64), ("direct_pipe", 0)):
        asm.li(A0, BASE + DIRECT_DATA_VADDR + at["sender"])
        asm.emit(_i(0x09, ZERO, A1, 2), _i(0x09, ZERO, A2, 0), _i(0x09, ZERO, A3, size))
        asm.call("sceKernelCreateMsgPipe", _r(ZERO, ZERO, T0, 0, 0x21))
        asm.emit(_i(0x2B, S1, V0, shared(name)))
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_NOT_HELD))
    asm.branch(0x05, T0, T1, "threads")
    asm.call("sceMp3InitResource")
    asm.call("sceMp3TermResource")
    asm.label("threads")
    # A mailbox with a message that is there at every save point; the caller takes it and sends it again.
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["worker"])
    asm.move(A1, ZERO)
    asm.call("sceKernelCreateMbx", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("box")), _r(V0, ZERO, A0, 0, 0x21))
    asm.call("sceKernelSendMbx", _i(0x09, S1, A1, shared("letter")))
    # Three interrupts all through the run: an alarm, a timer's handler and one at each VBLANK.
    asm.emit(_i(0x09, ZERO, A0, 2300))
    asm.la(A1, "alarm")
    asm.call("sceKernelSetAlarm", _i(0x09, ZERO, A2, 3))
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["worker"])
    asm.call("sceKernelCreateVTimer", _r(ZERO, ZERO, A1, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("timer")), _r(V0, ZERO, A0, 0, 0x21), _i(0x09, ZERO, A2, 1700),
             _r(ZERO, ZERO, A3, 0, 0x21))
    asm.la(T0, "vtimer")
    asm.call("sceKernelSetVTimerHandlerWide", _i(0x09, ZERO, T1, 5))
    asm.call("sceKernelStartVTimer", _i(0x23, S1, A0, shared("timer")))
    asm.emit(_i(0x09, ZERO, A0, 30), _i(0x09, ZERO, A1, 2))
    asm.la(A2, "vblank")
    asm.call("sceKernelRegisterSubIntrHandler", _i(0x09, ZERO, A3, 9))
    asm.emit(_i(0x09, ZERO, A0, 30))
    asm.call("sceKernelEnableSubIntr", _i(0x09, ZERO, A1, 2))
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_OPEN_FILE))
    asm.branch(0x05, T0, T1, "started")
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["ms0:/OPEN.BIN"])
    asm.call("sceIoOpen", _i(0x09, ZERO, A1, 0x202))   # write, create: it stays open
    asm.label("started")
    for name, priority in (("worker", 0x30), ("ticker", 0x18), ("waiter", 0x14), ("sleeper", 0x16),
                           ("joiner", 0x17), ("sender", 0x19), ("receiver", 0x15),
                           ("player", 0x11), ("speaker", 0x12), ("caller", 0x1C), ("reader", 0x1A),
                           ("singer", 0x13), ("chorus", 0x1D), ("plugins", 0x1C), ("writer", 0x1E), ("asker", 0x1A)):
        asm.li(A0, BASE + DIRECT_DATA_VADDR + at[name])
        asm.la(A1, name)
        asm.emit(_i(0x09, ZERO, A2, priority), _i(0x09, ZERO, A3, 0x1000))
        asm.call("sceKernelCreateThread", _r(ZERO, ZERO, T0, 0, 0x21))
        asm.move(A0, V0)
        asm.emit(_i(0x2B, S1, V0, shared(f"{name}_id")), _i(0x09, ZERO, A1, 4))
        # The argument is one word of the caller's: the worker's seed.
        asm.call("sceKernelStartThread", _i(0x09, S1, A2, shared("frames")))
    asm.label("frame")
    asm.li(S2, DIRECT_LOG)
    asm.emit(_r(ZERO, S0, T1, DIRECT_LOG_BYTES.bit_length() - 1, 0x00), _r(S2, T1, S2, 0, 0x21))
    # The newest samples, read before or not, summed so that each one's place counts: 24.
    asm.li(A0, DIRECT_PAD)
    asm.call("sceCtrlPeekBufferPositive", _i(0x09, ZERO, A1, DIRECT_PEEKED))
    asm.li(T0, DIRECT_PAD)
    asm.emit(_i(0x09, T0, T1, 16 * DIRECT_PEEKED), _r(ZERO, ZERO, T2, 0, 0x21))
    asm.label("peeked")
    for word in (0, 4):   # the time and the buttons
        asm.emit(_i(0x23, T0, T3, word), _r(T2, T2, T2, 0, 0x21), _r(T2, T3, T2, 0, 0x21))
    asm.emit(_i(0x09, T0, T0, 16))
    asm.branch(0x05, T0, T1, "peeked")
    asm.emit(_i(0x2B, S2, T2, 24))
    # How many samples came since the last read: 16. The stronger ticker takes them all when it reads.
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_PAD_WAIT))
    asm.branch(0x04, T0, T1, "read")
    asm.li(A0, DIRECT_PAD_READ)
    asm.call("sceCtrlReadBufferPositive", _i(0x09, ZERO, A1, 4))
    asm.emit(_i(0x2B, S2, V0, 16))
    asm.label("read")
    # The next object id, of a thread that is never started: 20.
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["worker"])
    asm.la(A1, "worker")
    asm.emit(_i(0x09, ZERO, A2, 0x30), _i(0x09, ZERO, A3, 0x1000))
    asm.call("sceKernelCreateThread", _r(ZERO, ZERO, T0, 0, 0x21))
    asm.emit(_i(0x2B, S2, V0, 20))
    asm.call("sceKernelGetSystemTimeLow")
    # The worker's value, the clock, the newest buttons, the tick sum: 0 to 12.
    asm.li(T2, DIRECT_PAD + 16 * (DIRECT_PEEKED - 1))
    asm.emit(_i(0x23, S1, T3, shared("value")), _i(0x23, T2, T4, 4), _i(0x23, S1, T5, shared("tick_sum")),
             _i(0x2B, S2, T3, 0), _i(0x2B, S2, V0, 4), _i(0x2B, S2, T4, 8), _i(0x2B, S2, T5, 12))
    # One sprite: corner from the frame, colour and depth from the worker's value.
    asm.li(T0, DIRECT_VERTICES)
    asm.emit(
        _r(ZERO, S0, T1, 3, 0x00), _i(0x0C, T1, T1, 0xFF),      # x = frame * 8 & 255
        _r(ZERO, S0, T2, 2, 0x00), _i(0x0C, T2, T2, 0x7F),      # y = frame * 4 & 127
        _i(0x0C, T3, T4, 0x7FFF),                               # z
        _i(0x2B, T0, T3, 0), _i(0x29, T0, T1, 4), _i(0x29, T0, T2, 6), _i(0x29, T0, T4, 8),
        _i(0x09, T1, T1, 200), _i(0x09, T2, T2, 120),
        _i(0x2B, T0, T3, 12), _i(0x29, T0, T1, 16), _i(0x29, T0, T2, 18), _i(0x29, T0, T4, 20),
        _i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_STALLED_LIST),
    )
    asm.branch(0x05, T0, T1, "draw")
    # A list stalled at its first word, once: it holds the queue from here on.
    asm.branch(0x05, S0, ZERO, "flip")
    asm.li(A0, DIRECT_FRAME_LIST)
    asm.move(A1, A0)
    asm.emit(_i(0x09, ZERO, A2, -1))
    asm.call("sceGeListEnQueue", _r(ZERO, ZERO, A3, 0, 0x21))
    asm.branch(0x04, ZERO, ZERO, "flip")
    asm.label("draw")
    asm.li(A0, DIRECT_FRAME_LIST)
    asm.move(A1, ZERO)
    asm.emit(_i(0x09, ZERO, A2, -1))
    asm.call("sceGeListEnQueue", _r(ZERO, ZERO, A3, 0, 0x21))
    # The list's id and its state: 28 and 32.
    asm.emit(_i(0x2B, S2, V0, 28), _r(V0, ZERO, A0, 0, 0x21))
    asm.call("sceGeListSync", _i(0x09, ZERO, A1, 1))
    asm.emit(_i(0x2B, S2, V0, 32))
    asm.call("sceGeDrawSync", _r(ZERO, ZERO, A0, 0, 0x21))
    asm.label("flip")
    # The waiter is stronger: it runs inside this call. Its answer and the two sums: 44 to 52.
    asm.emit(_i(0x23, S1, A0, shared("sema")))
    asm.call("sceKernelSignalSema", _i(0x09, ZERO, A1, 1))
    asm.emit(_i(0x23, S1, T0, shared("wait_sum")), _i(0x23, S1, T1, shared("sleep_sum")),
             _i(0x2B, S2, V0, 44), _i(0x2B, S2, T0, 48), _i(0x2B, S2, T1, 52))
    # How often each callback was notified and not run, then one more time. The two sums: 56 and 60.
    for owner in DIRECT_CALLBACK_OWNERS:
        asm.call("sceKernelGetCallbackCount", _i(0x23, S1, A0, shared(f"{owner}_callback")))
        add_answer("callback_sum")
        asm.emit(_i(0x23, S1, A0, shared(f"{owner}_callback")))
        asm.call("sceKernelNotifyCallback", _r(S0, ZERO, A1, 0, 0x21))
    asm.emit(_i(0x23, S1, T0, shared("callback_sum")), _i(0x23, S1, T1, shared("join_sum")),
             _i(0x2B, S2, T0, 56), _i(0x2B, S2, T1, 60))
    # The flag, then a word into the pipe and up to 15 out of it, if that needs no wait: what they
    # answer and move, and the sender's and the receiver's sums: 64 to 84.
    asm.emit(_i(0x23, S1, A0, shared("flag")))
    asm.call("sceKernelSetEventFlag", _i(0x09, ZERO, A1, 1))
    asm.emit(_i(0x2B, S1, S0, shared("main_word")))
    for call, answer, size, mode in (("sceKernelTrySendMsgPipe", 64, 4, 0), ("sceKernelTryReceiveMsgPipe", 72, 60, 1)):
        pipe_call(call, "pipe", "main_word", size, mode, "main_moved", None)   # out of it: all there is
        asm.emit(_i(0x23, S1, T0, shared("main_moved")), _r(V0, T0, V0, 0, 0x21), _i(0x2B, S2, V0, answer),
                 _i(0x23, S1, T0, shared("main_word")), _i(0x2B, S2, T0, answer + 4))
    asm.emit(_i(0x23, S1, T0, shared("send_sum")), _i(0x23, S1, T1, shared("receive_sum")),
             _i(0x2B, S2, T0, 80), _i(0x2B, S2, T1, 84))
    # The two sound threads' sums: 88 and 92.
    asm.emit(_i(0x23, S1, T0, shared("player_sum")), _i(0x23, S1, T1, shared("speaker_sum")),
             _i(0x2B, S2, T0, 88), _i(0x2B, S2, T1, 92))
    asm.emit(_i(0x23, S1, T0, shared("call_sum")), _i(0x23, S1, T1, shared("feed_sum")),
             _i(0x2B, S2, T0, 96), _i(0x2B, S2, T1, 100))   # the caller's and the feeder's
    asm.emit(_i(0x23, S1, T0, shared("pool_sum")), _i(0x23, S1, T1, shared("file_sum")),
             _i(0x2B, S2, T0, 104), _i(0x2B, S2, T1, 108))   # the pools' waiters' and the reader's
    asm.emit(_i(0x23, S1, T0, shared("song_sum")), _i(0x23, S1, T1, shared("chorus_sum")),
             _i(0x2B, S2, T0, 112), _i(0x2B, S2, T1, 116))   # the two music threads'
    asm.emit(_i(0x23, S1, T0, shared("interrupt_sum")), _i(0x23, S1, T1, shared("plug_sum")),
             _i(0x2B, S2, T0, 120), _i(0x2B, S2, T1, 124))   # the interrupt handlers' and the modules'
    asm.emit(_i(0x23, S1, T0, shared("font_sum")), _i(0x23, S1, T1, shared("ask_sum")),
             _i(0x2B, S2, T0, 128), _i(0x2B, S2, T1, 132))   # the writer's and the asker's
    asm.li(A0, FRAMEBUFFER)
    asm.emit(_i(0x0C, S0, T0, 1), _r(ZERO, T0, T0, DIRECT_SHOWN_STEP.bit_length() - 1, 0x00), _r(A0, T0, A0, 0, 0x21))
    asm.emit(_i(0x09, ZERO, A1, STRIDE), _i(0x09, ZERO, A2, PIXEL_FORMAT))
    asm.call("sceDisplaySetFrameBuf", _i(0x09, ZERO, A3, 1))
    asm.call("sceDisplayWaitVblankStart")
    # What the wait left in $t0, and the buffer that VBLANK began to show: 36 and 40. Its answer, 0,
    # is part of the frame count: another would show in every later frame.
    asm.emit(_i(0x2B, S2, T0, 36), _r(S0, V0, S0, 0, 0x21), _i(0x09, S2, A0, 40))
    asm.move(A1, ZERO)
    asm.move(A2, ZERO)
    asm.call("sceDisplayGetFrameBuf", _r(ZERO, ZERO, A3, 0, 0x21))
    asm.emit(_i(0x09, S0, S0, 1), _i(0x23, S1, T0, shared("frames")), _r(S0, T0, T1, 0, 0x2A))
    asm.branch(0x05, T1, ZERO, "frame")
    asm.li(T0, DIRECT_FRAMES_DONE)
    asm.emit(_i(0x2B, T0, S0, 0), _i(0x09, ZERO, T1, 1), _i(0x2B, S1, T1, shared("stop")))
    # The others end when they see it: none of them may stay in a wait. A callback that runs until
    # then lets its thread go back to its wait first.
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 10000))
    asm.emit(_i(0x23, S1, A0, shared("flag")))
    asm.call("sceKernelSetEventFlag", _i(0x09, ZERO, A1, 3))
    for name in ("pipe", "direct_pipe"):
        asm.emit(_i(0x23, S1, A0, shared(name)))
        asm.move(A1, ZERO)
        asm.call("sceKernelCancelMsgPipe", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x23, S1, A0, shared("sema")))
    asm.call("sceKernelSignalSema", _i(0x09, ZERO, A1, 1))
    asm.call("sceKernelWakeupThread", _i(0x23, S1, A0, shared("sleeper_id")))
    asm.call("sceKernelResumeThread", _i(0x23, S1, A0, shared("worker_id")))
    asm.move(V0, ZERO)
    asm.epilogue(S0, S1, S2)

    # worker(arglen, argp)
    asm.label("worker")
    asm.prologue(S0, S1)
    asm.emit(_i(0x23, A1, S0, 0))
    shared_base(S1)
    asm.label("work")
    asm.call("mix", _r(ZERO, S0, A0, 0, 0x21))
    asm.move(S0, V0)
    asm.emit(_i(0x2B, S1, S0, shared("value")), _i(0x23, S1, T0, shared("count")), _i(0x09, T0, T0, 1),
             _i(0x2B, S1, T0, shared("count")), _i(0x23, S1, T1, shared("stop")))
    asm.branch(0x04, T1, ZERO, "work")
    asm.move(V0, ZERO)
    asm.epilogue(S0, S1)

    # mix(value): 400 steps
    asm.label("mix")
    asm.prologue(S0, S1)
    asm.move(S0, A0)
    asm.emit(_i(0x09, ZERO, S1, 400))
    asm.label("mix_loop")
    asm.move(A0, S0)
    asm.call("step", _r(ZERO, S1, A1, 0, 0x21))
    asm.move(S0, V0)
    asm.emit(_i(0x09, S1, S1, -1))
    asm.branch(0x05, S1, ZERO, "mix_loop")
    asm.move(V0, S0)
    asm.epilogue(S0, S1)

    # step(value, n): one xorshift, plus n
    asm.label("step")
    for shift, function in ((13, 0x00), (17, 0x02), (5, 0x00)):
        asm.emit(_r(ZERO, A0, T0, shift, function), _r(A0, T0, A0, 0, 0x26))
    asm.emit(_r(RA, 0, 0, 0, 0x08), _r(A0, A1, V0, 0, 0x21))

    # alarm(common), vtimer(id, when, now, common) and vblank(number, argument): interrupt handlers. The
    # first two come again after the time they return, until the run ends.
    for name, register, again in (("alarm", A0, 2900), ("vtimer", A3, 3700), ("vblank", A1, 0)):
        asm.label(name)
        asm.prologue(S1)
        shared_base(S1)
        if name == "vtimer":
            asm.emit(_i(0x23, A1, T0, 0), _r(A3, T0, A3, 0, 0x21))   # when it was due
        asm.move(V0, register)
        add_answer("interrupt_sum")
        # movn: 0 once the run ends
        asm.emit(_i(0x23, S1, T0, shared("stop")), _i(0x09, ZERO, V0, again), _r(ZERO, T0, V0, 0, 0x0B))
        asm.epilogue(S1)

    # record: the caller's last answer, the four words its calls write to most and the record they fill, into
    # its sum.
    asm.label("record")
    add_answer("call_sum", "pool_a", "pool_b", "pool_c", "pool_d")
    asm.li(T2, DIRECT_INFO)
    asm.emit(_i(0x09, T2, T3, 0xC0))
    asm.label("record_word")
    asm.emit(*times_31, _i(0x23, T2, T1, 0), _r(T0, T1, T0, 0, 0x21), _i(0x09, T2, T2, 4))
    asm.branch(0x05, T2, T3, "record_word")
    asm.emit(_i(0x2B, S1, T0, shared("call_sum")), _r(RA, 0, 0, 0, 0x08), _r(0, 0, 0, 0, 0))

    # callback(count, argument, common): it stays as long as it returns 0.
    asm.label("callback")
    asm.prologue(S1)
    shared_base(S1)
    asm.emit(_r(A0, A1, V0, 0, 0x21), _r(V0, A2, V0, 0, 0x21))
    add_answer("callback_sum")
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_LONG_CALLBACK))
    asm.branch(0x05, T0, T1, "called")
    asm.label("still_called")   # until the run's end
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 3000))
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x04, T2, ZERO, "still_called")
    asm.label("called")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # child(arglen, argp): its end's answer is how many ended before it.
    asm.label("child")
    asm.prologue(S1)
    shared_base(S1)
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 4000))
    asm.emit(_i(0x23, S1, V0, shared("ended")), _i(0x09, V0, V0, 1), _i(0x2B, S1, V0, shared("ended")))
    asm.epilogue(S1)

    # joiner
    asm.label("joiner")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("joiner")
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["child"])
    asm.la(A1, "child")
    asm.emit(_i(0x09, ZERO, A2, 0x15), _i(0x09, ZERO, A3, 0x1000))
    asm.call("sceKernelCreateThread", _r(ZERO, ZERO, T0, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("child_id")))
    asm.label("join")
    for limits in ((("sceKernelWaitThreadEnd", 1500), ("sceKernelWaitThreadEndCB", 1200),
                    ("sceKernelWaitThreadEndCB", 30000)),
                   (("sceKernelWaitThreadEnd", 30000),), (("sceKernelWaitThreadEnd", 0),),
                   (("sceKernelWaitThreadEndCB", 0),)):
        asm.emit(_i(0x23, S1, A0, shared("child_id")), _i(0x09, ZERO, A1, 4))
        asm.call("sceKernelStartThread", _i(0x09, S1, A2, shared("frames")))
        for call, limit in limits:
            asm.emit(_i(0x09, ZERO, T0, limit), _i(0x2B, S1, T0, shared("join_timeout")),
                     _i(0x23, S1, A0, shared("child_id")))
            asm.call(call, _i(0x09, S1, A1, shared("join_timeout")) if limit else _r(ZERO, ZERO, A1, 0, 0x21))
            add_answer("join_sum", "join_timeout")
        asm.call("sceKernelCheckCallback")
        add_answer("join_sum")
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "join_end")
    asm.branch(0x04, ZERO, ZERO, "join")
    asm.label("join_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # sender: words counted up, more than the buffer takes, so its waits run out and are ended early.
    asm.label("sender")
    asm.prologue(S1)
    shared_base(S1)
    asm.label("send")
    for call, pipe, size, mode, limit in (
            ("sceKernelSendMsgPipe", "pipe", 48, 0, 9000), ("sceKernelSendMsgPipeCB", "pipe", 40, 1, 4000),
            ("sceKernelSendMsgPipe", "direct_pipe", 24, 0, 30000), ("sceKernelSendMsgPipeCB", "direct_pipe", 12, 0, 2000)):
        asm.emit(_i(0x23, S1, T0, shared("sent")))
        for word in range(12):
            asm.emit(_i(0x09, T0, T0, 1), _i(0x2B, S1, T0, shared(f"send_{word}")))
        asm.emit(_i(0x2B, S1, T0, shared("sent")), _i(0x09, ZERO, T0, limit), _i(0x2B, S1, T0, shared("send_timeout")))
        pipe_call(call, pipe, "send_0", size, mode, "send_moved", "send_timeout")
        add_answer("send_sum", "send_moved", "send_timeout")
        asm.emit(_i(0x23, S1, A0, shared("flag")))
        asm.call("sceKernelSetEventFlag", _i(0x09, ZERO, A1, 2))
        add_answer("send_sum")
        for owner in ("ticker", "joiner", "receiver", "waiter"):   # often enough to cut their waits short
            asm.emit(_i(0x23, S1, A0, shared(f"{owner}_callback")))
            asm.call("sceKernelNotifyCallback", _i(0x09, ZERO, A1, 5))
        asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 1700))
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "send_end")
    asm.branch(0x04, ZERO, ZERO, "send")
    asm.label("send_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # receiver: every wait without a limit is one that main or the sender ends.
    asm.label("receiver")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("receiver")
    asm.label("receive")
    for call, pipe, size, mode, limit in (
            ("sceKernelReceiveMsgPipe", "pipe", 32, 1, 2500), ("sceKernelReceiveMsgPipeCB", "pipe", 32, 0, 0),
            ("sceKernelReceiveMsgPipe", "direct_pipe", 16, 0, 0), ("sceKernelReceiveMsgPipeCB", "direct_pipe", 8, 1, 3000),
            ("sceKernelReceiveMsgPipe", "pipe", 28, 0, 0), ("sceKernelReceiveMsgPipeCB", "direct_pipe", 12, 0, 0),
            ("sceKernelWaitEventFlag", "flag", 1, 0x21, 1000), ("sceKernelWaitEventFlagCB", "flag", 3, 0x20, 0),
            ("sceKernelWaitEventFlag", "flag", 1, 0x21, 0), ("sceKernelWaitEventFlagCB", "flag", 2, 0x21, 2000),
            # Nobody sets that bit, and the pipe seldom holds as much: callbacks cut both waits short.
            ("sceKernelWaitEventFlagCB", "flag", 8, 0x21, 7000), ("sceKernelReceiveMsgPipeCB", "pipe", 32, 0, 9000)):
        asm.emit(_i(0x09, ZERO, T0, limit), _i(0x2B, S1, T0, shared("receive_timeout")))
        if pipe == "flag":   # the bits, the mode (1: any of them, 0x20: take them) and where the bits go
            asm.emit(_i(0x23, S1, A0, shared("flag")), _i(0x09, ZERO, A1, size), _i(0x09, ZERO, A2, mode),
                     _i(0x09, S1, A3, shared("receive_moved")))
            asm.call(call, _i(0x09, S1, T0, shared("receive_timeout")) if limit else _r(ZERO, ZERO, T0, 0, 0x21))
        else:
            pipe_call(call, pipe, "receive_0", size, mode, "receive_moved", "receive_timeout" if limit else None)
        add_answer("receive_sum", "receive_moved", "receive_timeout", *(f"receive_{word}" for word in range(8)))
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "receive_end")
    asm.branch(0x04, ZERO, ZERO, "receive")
    asm.label("receive_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    def mixer(call: str, *arguments: int) -> None:
        """A call on the mixer's core: a1 to a3 and t0 to t3 take the arguments."""
        for register, value in zip((A1, A2, A3, T0, T1, T2, T3), arguments, strict=False):
            asm.li(register, value & 0xFFFFFFFF)
        asm.li(A0, DIRECT_MIXER)
        asm.call(call)

    # player: 400 samples of a ramp that wraps, and eight blocks of a compressed voice that loops.
    asm.label("player")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(T0, DIRECT_SAMPLE)
    asm.emit(_i(0x09, T0, T1, 800), _r(ZERO, ZERO, T2, 0, 0x21))
    asm.label("ramp")
    asm.emit(_i(0x29, T0, T2, 0), _i(0x09, T2, T2, 977), _i(0x09, T0, T0, 2))
    asm.branch(0x05, T0, T1, "ramp")
    asm.li(T0, DIRECT_VAG)
    for block in range(8):
        flags = {0: 6, 7: 3}.get(block, 0)
        for word in range(4):
            value = (0x9E3779B9 * (4 * block + word + 1)) & 0xFFFFFFFF
            asm.li(T1, value if word else value & 0xFFFF0000 | flags << 8 | (block % 5) << 4 | 3)
            asm.emit(_i(0x2B, T0, T1, 16 * block + 4 * word))
    asm.emit(_i(0x09, ZERO, A0, -1), _i(0x09, ZERO, A1, DIRECT_GRAIN))
    asm.call("sceAudioChReserve", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("channel")))
    mixer("__sceSasInit", DIRECT_GRAIN, 32, 0, 44100)
    mixer("__sceSasSetVoicePCM", 0, DIRECT_SAMPLE, 400, 100)
    mixer("__sceSasSetPitch", 0, 0xB77)   # neither is a whole step per grain
    mixer("__sceSasSetADSR", 0, 15, 90000, 3000, 100, 20000)
    mixer("__sceSasSetVolume", 0, 0xC00, -0x800, 0, 0)
    mixer("__sceSasSetNoise", 1, 0x20)
    mixer("__sceSasSetVolume", 1, 0x400, 0x300, 0, 0)
    mixer("__sceSasSetVoice", 2, DIRECT_VAG, 128, 1)
    mixer("__sceSasSetPitch", 2, 0xD35)
    # Three high voices: a step of theirs may end past the last sample of a block, up to sample 31.
    for voice, pitch in ((5, 0x3FFF), (6, 0x3D55), (7, 0x2F11)):
        mixer("__sceSasSetVoice", voice, DIRECT_VAG, 128, 1)
        mixer("__sceSasSetPitch", voice, pitch)
        mixer("__sceSasSetVolume", voice, 0x100, 0x180, 0, 0)
    mixer("__sceSasSetVoice", 8, DIRECT_VAG, 128, 1)
    for voice in (1, 2, 5, 6, 7, 8):
        mixer("__sceSasSetKeyOn", voice)
    asm.label("play")
    asm.emit(_i(0x23, S1, T0, shared("turn")), _i(0x09, T0, T0, 1), _i(0x2B, S1, T0, shared("turn")),
             _i(0x0C, T0, T0, 3))
    asm.emit(_i(0x09, ZERO, T1, 1))
    asm.branch(0x05, T0, T1, "no_key_on")
    mixer("__sceSasSetKeyOn", 0)
    asm.label("no_key_on")
    asm.emit(_i(0x23, S1, T0, shared("turn")), _i(0x0C, T0, T0, 3), _i(0x09, ZERO, T1, 3))
    asm.branch(0x05, T0, T1, "no_key_off")
    mixer("__sceSasSetKeyOff", 0)
    asm.label("no_key_off")

    def at_turn(turn: int, *arguments: object) -> None:
        """A call on the mixer's core in each fourth turn."""
        skip = f"not_turn_{turn}_{arguments[0]}"
        asm.emit(_i(0x23, S1, T0, shared("turn")), _i(0x0C, T0, T0, 3), _i(0x09, ZERO, T1, turn))
        asm.branch(0x05, T0, T1, skip)
        mixer(*arguments)
        asm.label(skip)

    # Voice 8 plays a sound while the next one is set, and takes that one at its next key-on, four turns later.
    at_turn(2, "__sceSasSetKeyOff", 8)
    at_turn(3, "__sceSasSetKeyOn", 8)
    # Voice 9 starts a sound in each turn and is given another kind of one while it plays.
    mixer("__sceSasSetVoice", 9, DIRECT_VAG, 128, 1)
    mixer("__sceSasSetKeyOn", 9)

    def early_voice(call: str, *arguments: int) -> None:
        """Voice 9 + the turn, 10 to 31, one in each of the first turns: keyed on before it has a sound."""
        asm.emit(_i(0x23, S1, T0, shared("turn")), _i(0x0A, T0, T1, 23))
        asm.branch(0x04, T1, ZERO, f"no_{call}_early")
        for register, value in zip((A2, A3, T0), arguments, strict=False):
            asm.li(register, value)
        asm.emit(_i(0x23, S1, A1, shared("turn")), _i(0x09, A1, A1, 9))
        asm.li(A0, DIRECT_MIXER)
        asm.call(call)
        asm.label(f"no_{call}_early")

    # What these set is there while the thread waits for the sound channel, until the next grain.
    for call in ("sceAudioOutputPannedBlocking", "sceAudioOutputBlocking"):
        mixer("__sceSasCore", DIRECT_GRAIN_BUFFER)
        panned = call == "sceAudioOutputPannedBlocking"
        if panned:
            early_voice("__sceSasSetKeyOn")
        else:
            at_turn(3, "__sceSasSetVoice", 8, DIRECT_VAG, 128, 1)   # one that loops, or it would be over by then
            mixer("__sceSasSetVoicePCM", 9, DIRECT_SAMPLE, 400, 100)
        asm.emit(_i(0x23, S1, A0, shared("channel")), _i(0x09, ZERO, A1, 0x5000))
        asm.li(A3 if panned else A2, DIRECT_GRAIN_BUFFER)
        asm.call(call, _i(0x09, ZERO, A2, 0x3000) if panned else 0)
        add_answer("player_sum")
        asm.call("sceAudioGetChannelRestLength", _i(0x23, S1, A0, shared("channel")))
        add_answer("player_sum")
        mixer("__sceSasGetEnvelopeHeight", 0)
        add_answer("player_sum")
        if panned:
            early_voice("__sceSasSetVoice", DIRECT_VAG + 48, 48, 0)   # it starts by itself
        for voice in (8, 9):
            mixer("__sceSasGetEnvelopeHeight", voice)
            add_answer("player_sum")
        mixer("__sceSasGetEndFlag")
        add_answer("player_sum")
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x04, T2, ZERO, "play")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # speaker: reserve, four blocks, let it play out, release; through Output2, SRC and Vaudio.
    asm.label("speaker")
    asm.prologue(S1)
    shared_base(S1)
    asm.label("speak")
    for reserve, arguments, output, release in (
            ("sceAudioOutput2Reserve", (1000,), "sceAudioOutput2OutputBlocking", "sceAudioOutput2Release"),
            ("sceAudioSRCChReserve", (512, 44100, 2), "sceAudioSRCOutputBlocking", "sceAudioSRCChRelease"),
            ("sceVaudioChReserve", (576, 44100, 2), "sceVaudioOutputBlocking", "sceVaudioChRelease")):
        for register, value in zip((A0, A1, A2), arguments, strict=False):
            asm.li(register, value)
        asm.call(reserve)
        add_answer("speaker_sum")
        for block in range(4):
            asm.li(A1, DIRECT_GRAIN_BUFFER)
            asm.call(output, _i(0x09, ZERO, A0, 0x2000 - 0x400 * block))
            add_answer("speaker_sum")
        if reserve == "sceAudioOutput2Reserve":
            asm.call("sceAudioOutput2ChangeLength", _i(0x09, ZERO, A0, 900))
            add_answer("speaker_sum")
        asm.label(f"drain_{release}")
        asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 4000))
        asm.call("sceAudioOutput2GetRestSample")
        add_answer("speaker_sum")
        asm.branch(0x05, V0, ZERO, f"drain_{release}")
        asm.call(release)
        add_answer("speaker_sum")
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "speak_end")
    asm.branch(0x04, ZERO, ZERO, "speak")
    asm.label("speak_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # helper(arglen, argp): waits until it is released or ended; gone(): ends and deletes itself.
    asm.label("helper")
    asm.prologue()
    asm.li(A0, 500000)
    asm.call("sceKernelDelayThread")
    asm.call("sceKernelExitThread", _i(0x09, ZERO, A0, 7))
    asm.label("gone")
    asm.prologue()
    asm.call("sceKernelExitDeleteThread", _i(0x09, ZERO, A0, 3))

    # feeder: 40 bytes into the caller's pipe of 48, 16 of them taken, then 44 out of it.
    asm.label("feeder")
    asm.prologue(S1)
    shared_base(S1)
    pipe_call("sceKernelSendMsgPipe", "own", "send_0", 40, 0, "feed_moved", None)
    add_answer("feed_sum", "feed_moved")
    pipe_call("sceKernelReceiveMsgPipe", "own", "feed_0", 44, 0, "feed_moved", None)
    add_answer("feed_sum", "feed_moved", "feed_0", "feed_10")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 400))   # so that it goes on inside those calls
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # giver: 16 bytes for the caller's pipe without a buffer. The caller takes them after a while, so the
    # word of the time limit ends as the time that was left.
    asm.label("giver")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(T0, 60000)
    asm.emit(_i(0x2B, S1, T0, shared("give_timeout")))
    pipe_call("sceKernelSendMsgPipe", "own", "send_0", 16, 0, "feed_moved", "give_timeout")
    add_answer("feed_sum", "feed_moved", "give_timeout")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    def pool_waiter(label: str, *calls: tuple[str, tuple[int, ...] | str, int, str]) -> None:
        """A thread that asks the caller's pool twice: a call, the size where it takes one, a limit in
        microseconds (0: none) and where the block goes. What it is given and the time left are summed."""
        asm.label(label)
        asm.prologue(S1)
        shared_base(S1)
        for call, size, limit, block in calls:
            asm.li(T0, limit)
            asm.emit(_i(0x2B, S1, T0, shared("pool_timeout")), _i(0x23, S1, A0, shared("own")))
            registers = [A1, A2, A3]
            if size:
                asm.li(registers.pop(0), size)
            asm.emit(_i(0x09, S1, registers[0], shared(block)))
            asm.call(call, _i(0x09, S1, registers[1], shared("pool_timeout")) if limit
                     else _r(ZERO, ZERO, registers[1], 0, 0x21))
            add_answer("pool_sum", block, "pool_timeout")
        asm.move(V0, ZERO)
        asm.epilogue(S1)

    pool_waiter("fixed", ("sceKernelAllocateFpl", 0, 40000, "pool_c"), ("sceKernelAllocateFplCB", 0, 0, "pool_d"))
    pool_waiter("mailman", ("sceKernelReceiveMbx", 0, 40000, "pool_c"), ("sceKernelReceiveMbxCB", 0, 0, "pool_d"),
                ("sceKernelReceiveMbx", 0, 0, "pool_c"))

    def locker(label: str, lightweight: bool, first: str, second: str, unlock: str) -> None:
        """A thread that takes the caller's mutex twice, first with a limit, and keeps it for a while."""
        asm.label(label)
        asm.prologue(S1)
        shared_base(S1)
        for call, limit in ((first, 40000), (second, 0)):
            for name, count in ((call, True), ("sceKernelDelayThread", False), (unlock, True)):
                if not count:
                    asm.call(name, _i(0x09, ZERO, A0, 400))
                    continue
                asm.li(T0, limit)
                asm.emit(_i(0x2B, S1, T0, shared("pool_timeout")),
                         _i(0x09, S1, A0, shared("lock_0")) if lightweight else _i(0x23, S1, A0, shared("own")),
                         _i(0x09, ZERO, A1, 1))
                asm.call(name, _i(0x09, S1, A2, shared("pool_timeout")) if limit else _r(ZERO, ZERO, A2, 0, 0x21))
                add_answer("pool_sum", "pool_timeout")
        asm.move(V0, ZERO)
        asm.epilogue(S1)

    locker("mutex_locker", False, "sceKernelLockMutex", "sceKernelLockMutexCB", "sceKernelUnlockMutex")
    locker("light_locker", True, "sceKernelLockLwMutex", "sceKernelLockLwMutexCB", "sceKernelUnlockLwMutex")
    pool_waiter("variable", ("sceKernelAllocateVpl", 0x200, 40000, "pool_c"),
                ("sceKernelAllocateVplCB", 0x180, 0, "pool_d"))

    # local: a block of the caller's thread-local pool, held for a while and given back by the thread's end.
    asm.label("local")
    asm.prologue(S1)
    shared_base(S1)
    asm.call("sceKernelGetTlsAddr", _i(0x23, S1, A0, shared("own")))
    asm.emit(_i(0x2B, S1, V0, shared("pool_c")))
    add_answer("pool_sum")
    asm.emit(_i(0x23, S1, T0, shared("pool_c")))
    asm.branch(0x04, T0, ZERO, "local_none")
    asm.emit(_i(0x23, T0, T1, 0), _i(0x09, T1, T1, 77), _i(0x2B, T0, T1, 0))
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 1300))
    asm.emit(_i(0x23, S1, T0, shared("pool_c")), _i(0x23, T0, V0, 0))
    add_answer("pool_sum")
    asm.label("local_none")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # locker: the volatile region, once the caller gives it up, and back.
    asm.label("locker")
    asm.prologue(S1)
    shared_base(S1)
    asm.move(A0, ZERO)
    asm.emit(_i(0x09, S1, A1, shared("pool_c")))
    asm.call("sceKernelVolatileMemLock", _i(0x09, S1, A2, shared("pool_d")))
    add_answer("pool_sum", "pool_c", "pool_d")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 300))
    asm.call("sceKernelVolatileMemUnlock", _r(ZERO, ZERO, A0, 0, 0x21))
    add_answer("pool_sum")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # reader: one file of the disc, open all through the run and read in pieces from its start to its end.
    asm.label("reader")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/DATA.BIN"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("file")))
    asm.label("reads")
    asm.li(A1, DIRECT_READ)
    asm.li(A2, DIRECT_READ_BYTES)
    asm.call("sceIoRead", _i(0x23, S1, A0, shared("file")))
    asm.move(T2, V0)
    asm.li(T3, DIRECT_READ)
    asm.emit(_i(0x23, T3, T3, 0), _r(V0, T3, V0, 0, 0x21))
    add_answer("file_sum")
    asm.li(T3, DIRECT_READ_BYTES)
    asm.branch(0x04, T2, T3, "more_reads")
    asm.emit(_i(0x23, S1, A0, shared("file")), _i(0x09, ZERO, A1, 12))
    asm.call("sceIoLseek32", _r(ZERO, ZERO, A2, 0, 0x21))
    add_answer("file_sum")
    asm.label("more_reads")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 1700))
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x04, T2, ZERO, "reads")
    asm.call("sceIoClose", _i(0x23, S1, A0, shared("file")))
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    def decode_frame(track: str, name: str, pcm: int) -> None:
        """One frame: the answer, the three words it writes and some of the sound go into the thread's sum."""
        asm.li(A1, pcm)
        asm.emit(_i(0x23, S1, A0, shared(track)), _i(0x09, S1, A2, shared(f"{name}_samples")),
                 _i(0x09, S1, A3, shared(f"{name}_end")))
        asm.call("sceAtracDecodeData", _i(0x09, S1, T0, shared(f"{name}_left")))
        add_answer(f"{name}_sum", f"{name}_samples", f"{name}_end", f"{name}_left")
        asm.li(T2, pcm)
        for offset in range(0, 4096, 508):
            asm.emit(*times_31, _i(0x23, T2, T1, offset), _r(T0, T1, T0, 0, 0x21))
        asm.emit(_i(0x2B, S1, T0, shared(f"{name}_sum")))

    # singer: streams the ATRAC3 track from the disc through a small buffer, again and again.
    asm.label("singer")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/SONG.AT3"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("song_file")))
    asm.label("song_begins")
    asm.emit(_i(0x23, S1, A0, shared("song_file")))
    asm.move(A1, ZERO)
    asm.call("sceIoLseek32", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.li(A1, DIRECT_SONG)
    asm.emit(_i(0x23, S1, A0, shared("song_file")))
    asm.call("sceIoRead", _i(0x09, ZERO, A2, DIRECT_SONG_BUFFER))
    asm.li(A0, DIRECT_SONG)
    asm.call("sceAtracSetDataAndGetID", _i(0x09, ZERO, A1, DIRECT_SONG_BUFFER))
    asm.emit(_i(0x2B, S1, V0, shared("song")))
    add_answer("song_sum")
    asm.label("song_goes_on")
    decode_frame("song", "song", DIRECT_SONG_PCM)
    asm.emit(_i(0x23, S1, A0, shared("song")), _i(0x09, S1, A1, shared("song_at")), _i(0x09, S1, A2, shared("song_room")))
    asm.call("sceAtracGetStreamDataInfo", _i(0x09, S1, A3, shared("song_offset")))
    # A piece of 0x400 bytes at a time, but whatever there is when under three frames are left: the last
    # piece of the file is smaller.
    asm.emit(_i(0x23, S1, T0, shared("song_room")), _i(0x23, S1, T1, shared("song_left")), _i(0x0B, T0, T0, 0x400),
             _i(0x0B, T1, T1, 3), _i(0x0E, T1, T1, 1), _r(T0, T1, T0, 0, 0x24))
    asm.branch(0x05, T0, ZERO, "song_is_fed")
    asm.emit(_i(0x23, S1, A0, shared("song_file")), _i(0x23, S1, A1, shared("song_offset")))
    asm.call("sceIoLseek32", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x23, S1, A0, shared("song_file")), _i(0x23, S1, A1, shared("song_at")))
    asm.call("sceIoRead", _i(0x23, S1, A2, shared("song_room")))
    asm.emit(_i(0x23, S1, A0, shared("song")))
    asm.call("sceAtracAddStreamData", _r(V0, ZERO, A1, 0, 0x21))
    add_answer("song_sum")
    asm.label("song_is_fed")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 3100))
    asm.emit(_i(0x23, S1, T2, shared("stop")), _i(0x23, S1, T3, shared("song_end")))
    asm.branch(0x05, T2, ZERO, "song_stops")
    asm.branch(0x04, T3, ZERO, "song_goes_on")
    asm.call("sceAtracReleaseAtracID", _i(0x23, S1, A0, shared("song")))
    asm.branch(0x04, ZERO, ZERO, "song_begins")
    asm.label("song_stops")
    asm.call("sceAtracReleaseAtracID", _i(0x23, S1, A0, shared("song")))
    asm.call("sceIoClose", _i(0x23, S1, A0, shared("song_file")))
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # chorus: the ATRAC3+ track, whole in memory, which repeats for ever.
    asm.label("chorus")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/CHORUS.AT3"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("chorus_track")))
    asm.li(A1, DIRECT_CHORUS)
    asm.li(A2, 0x8000)
    asm.call("sceIoRead", _i(0x23, S1, A0, shared("chorus_track")))
    asm.emit(_i(0x2B, S1, V0, shared("chorus_samples")))
    asm.call("sceIoClose", _i(0x23, S1, A0, shared("chorus_track")))
    asm.li(A0, DIRECT_CHORUS)
    asm.call("sceAtracSetDataAndGetID", _i(0x23, S1, A1, shared("chorus_samples")))
    asm.emit(_i(0x2B, S1, V0, shared("chorus_track")))
    add_answer("chorus_sum")
    asm.emit(_i(0x23, S1, A0, shared("chorus_track")))
    asm.call("sceAtracSetLoopNum", _i(0x09, ZERO, A1, -1))
    add_answer("chorus_sum")
    asm.label("chorus_goes_on")
    decode_frame("chorus_track", "chorus", DIRECT_CHORUS_PCM)
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 5300))
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x04, T2, ZERO, "chorus_goes_on")
    asm.call("sceAtracReleaseAtracID", _i(0x23, S1, A0, shared("chorus_track")))
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # plugins: a module that stays, and another that comes and goes.
    def module_call(call: str, module: str, *arguments: int) -> None:
        asm.emit(_i(0x23, S1, A0, shared(module)))
        for register, value in zip((A1, A2, A3), arguments, strict=False):
            asm.li(register, value)
        asm.call(call, _r(ZERO, ZERO, T0, 0, 0x21))   # no option of a start or a stop
        add_answer("plug_sum", "plug_status")

    asm.label("plugins")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/ONE.PRX"])
    asm.move(A1, ZERO)
    asm.call("sceKernelLoadModule", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("plug_one")))
    status = BASE + DIRECT_DATA_VADDR + at["plug_status"]
    module_call("sceKernelStartModule", "plug_one", 0, 0, status)
    asm.label("plugging")
    asm.call("ask_one", _i(0x09, ZERO, A0, 5))
    add_answer("plug_sum")
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/TWO.PRX"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("plug_count")), _r(V0, ZERO, A0, 0, 0x21), _r(ZERO, ZERO, A1, 0, 0x21))
    asm.call("sceKernelLoadModuleByID", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("plug_two")))
    asm.call("sceIoClose", _i(0x23, S1, A0, shared("plug_count")))
    module_call("sceKernelStartModule", "plug_two", 0, 0, status)
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 6500))
    asm.call("ask_two", _i(0x09, ZERO, A0, 7))
    add_answer("plug_sum")
    asm.li(T0, DIRECT_MODULE_INFO)
    asm.emit(_i(0x09, ZERO, T1, 96), _i(0x2B, T0, T1, 0))
    module_call("sceKernelQueryModuleInfo", "plug_two", DIRECT_MODULE_INFO)
    asm.li(A0, DIRECT_MODULE_INFO + 0x80)
    asm.emit(_i(0x09, ZERO, A1, 32))
    asm.call("sceKernelGetModuleIdList", _i(0x09, S1, A2, shared("plug_count")))
    add_answer("plug_sum", "plug_count")
    asm.li(T0, DIRECT_MODULE_INFO)
    asm.call("sceKernelGetModuleIdByAddress", _i(0x23, T0, A0, 0x30))
    add_answer("plug_sum")
    asm.call("sceKernelGetModuleId")
    add_answer("plug_sum")
    module_call("sceKernelStopModule", "plug_two", 0, 0, status)
    module_call("sceKernelUnloadModule", "plug_two")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 3700))
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x04, T2, ZERO, "plugging")
    module_call("sceKernelStopModule", "plug_one", 0, 0, status)
    module_call("sceKernelUnloadModule", "plug_one")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # writer: a font library with a font of its own, whose file it then overwrites, and one of the system's; it
    # measures and draws, and opens and closes others, again and again.
    font_info, font_image, font_params = DIRECT_FONT + 0x3000, DIRECT_FONT + 0x3800, DIRECT_FONT + 0x3F00
    error = BASE + DIRECT_DATA_VADDR + at["font_error"]

    def font_call(call: str, first: str, *arguments: int) -> None:
        asm.emit(_i(0x23, S1, A0, shared(first)))
        for register, value in zip((A1, A2, A3), arguments, strict=False):
            asm.li(register, value)
        asm.call(call)
        add_answer("font_sum")

    def add_written(address: int, size: int) -> None:
        asm.li(A0, address)
        asm.call("font_adds", _i(0x09, A0, A1, size))

    asm.label("writer")
    asm.prologue(S1)
    shared_base(S1)
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/FONT.PGF"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("font_file")), _r(V0, ZERO, A0, 0, 0x21))
    asm.li(A1, DIRECT_FONT)
    asm.call("sceIoRead", _i(0x09, ZERO, A2, 0x3000))
    asm.emit(_i(0x2B, S1, V0, shared("font_turn")))
    asm.call("sceIoClose", _i(0x23, S1, A0, shared("font_file")))
    asm.li(T0, DIRECT_FONT_ROOM)
    asm.emit(_i(0x2B, S1, T0, shared("font_next")))
    asm.li(T1, font_params)
    asm.emit(_i(0x09, ZERO, T0, 4), _i(0x2B, T1, T0, 4))
    asm.la(T0, "font_room")
    asm.emit(_i(0x2B, T1, T0, 12))
    asm.la(T0, "font_given_back")
    asm.emit(_i(0x2B, T1, T0, 16))
    asm.li(A0, font_params)
    asm.li(A1, error)
    asm.call("sceFontNewLib")
    asm.emit(_i(0x2B, S1, V0, shared("library")))
    add_answer("font_sum", "font_error")
    asm.li(T0, 0x42C80000)                               # 100.0 and 90.0
    asm.li(T1, 0x42B40000)
    asm.emit((0x11 << 26) | (4 << 21) | (T0 << 16) | (12 << 11), (0x11 << 26) | (4 << 21) | (T1 << 16) | (13 << 11))
    font_call("sceFontSetResolution", "library")
    asm.emit(_i(0x23, S1, A0, shared("library")), _i(0x23, S1, A2, shared("font_turn")))
    asm.li(A1, DIRECT_FONT)
    asm.li(A3, error)
    asm.call("sceFontOpenUserMemory")
    asm.emit(_i(0x2B, S1, V0, shared("own_font")))
    add_answer("font_sum", "font_error")
    asm.li(A0, DIRECT_FONT)                              # the runtime has a copy: the file is no longer needed
    asm.call("font_clears", _i(0x09, A0, A1, 0x3000))
    font_call("sceFontOpen", "library", 2, 0, error)
    asm.emit(_i(0x2B, S1, V0, shared("system_font")), _i(0x2B, S1, ZERO, shared("font_turn")))
    asm.li(T1, font_image + 0x40)
    for offset, value in enumerate((3, 0, 0, 16 | 16 << 16, 16, font_image)):   # 8 bits, 16 by 16 dots
        asm.li(T0, value)
        asm.emit(_i(0x2B, T1, T0, 0x100 + 4 * offset))
    asm.li(A0, BASE + DIRECT_DATA_VADDR + at["flash0:/font/ltn8.pgf"])
    asm.emit(_i(0x09, ZERO, A1, 1))
    asm.call("sceIoOpen", _r(ZERO, ZERO, A2, 0, 0x21))
    asm.emit(_i(0x2B, S1, V0, shared("flash_file")))
    asm.label("writing")
    asm.emit(_i(0x23, S1, T0, shared("font_turn")), _i(0x09, T0, T0, 1), _i(0x2B, S1, T0, shared("font_turn")))
    font_call("sceIoRead", "flash_file", font_info, 0x40)   # a font file of the console's, open all the time
    add_written(font_info, 0x40)
    font_call("sceFontOpen", "library", 1, 0, error)
    asm.emit(_i(0x2B, S1, V0, shared("disc_font")))
    for font, letter in (("own_font", 0x43), ("own_font", 0xFFFF), ("system_font", 0x67), ("disc_font", 0x41)):
        font_call("sceFontGetCharInfo", font, letter, font_info)
        add_written(font_info, 0x3C)
        asm.li(A0, font_image)
        asm.call("font_clears", _i(0x09, A0, A1, 256))
        font_call("sceFontGetCharGlyphImage", font, letter, font_image + 0x140)
        add_written(font_image, 256)
        font_call("sceFontGetFontInfo", font, font_info)
        add_written(font_info, 0x108)
    font_call("sceFontClose", "disc_font")
    font_call("sceFontOpenUserFile", "library", BASE + DIRECT_DATA_VADDR + at["disc0:/PSP_GAME/FONT.PGF"], 1, error)
    asm.emit(_i(0x2B, S1, V0, shared("disc_font")))
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 2100))
    # A missing letter is drawn as this one, until the next turn.
    asm.emit(_i(0x23, S1, A0, shared("library")), _i(0x23, S1, T0, shared("font_turn")), _i(0x0C, T0, T0, 1))
    asm.call("sceFontSetAltCharacterCode", _i(0x09, T0, A1, 0x41))
    font_call("sceFontGetCharInfo", "disc_font", 0x42, font_info)
    add_written(font_info, 0x3C)
    font_call("sceFontClose", "disc_font")
    font_call("sceFontGetNumFontList", "library", error)
    font_call("sceFontGetFontList", "library", font_info, 1)
    add_written(font_info, 0xA8)
    font_call("sceFontFindOptimumFont", "library", font_info, error)
    for call in ("sceFontPixelToPointH", "sceFontPixelToPointV", "sceFontPointToPixelH", "sceFontPointToPixelV"):
        asm.li(T0, 0x40A00000)                           # 5.0
        asm.emit((0x11 << 26) | (4 << 21) | (T0 << 16) | (12 << 11), _i(0x23, S1, A0, shared("library")))
        asm.li(A1, error)
        asm.call(call)
        asm.emit((0x11 << 26) | (V0 << 16))
        add_answer("font_sum", "font_error")
    asm.li(A0, 4300)
    asm.call("delay_by_jump")
    asm.emit(_i(0x23, S1, T2, shared("stop")))
    asm.branch(0x05, T2, ZERO, "written")
    asm.fixups.append((len(asm.words) * 4, "jump", "writing"))
    asm.emit(0, 0)
    asm.label("written")
    font_call("sceIoClose", "flash_file")
    font_call("sceFontClose", "own_font")
    font_call("sceFontDoneLib", "library")
    asm.move(V0, ZERO)
    asm.epilogue(S1)
    # Two that end with the wait itself, as compiled code ends in its last call: by a jump, and by one
    # through a register.
    asm.label("delay_by_jump")
    asm.fixups.append((len(asm.words) * 4, "jump", "sceKernelDelayThread"))
    asm.emit(0, _i(0x09, A0, A0, 8))
    asm.label("delay_by_pointer")
    asm.la(T2, "delay_in_a_frame")   # the wait is a call below the jump
    asm.emit(_r(T2, 0, 0, 0, 0x08), _i(0x09, A0, A0, 8))
    asm.label("delay_in_a_frame")
    asm.prologue()
    asm.call("sceKernelDelayThread")
    asm.epilogue()
    # From $a0 to $a1: the words go into the sum, or are cleared.
    asm.label("font_adds")
    asm.emit(_i(0x23, S1, T0, shared("font_sum")))
    asm.label("font_adding")
    asm.emit(*times_31, _i(0x23, A0, T1, 0), _r(T0, T1, T0, 0, 0x21), _i(0x09, A0, A0, 4))
    asm.branch(0x05, A0, A1, "font_adding")
    asm.emit(_r(RA, 0, 0, 0, 0x08), _i(0x2B, S1, T0, shared("font_sum")))
    asm.label("font_clears")
    asm.emit(_i(0x2B, A0, ZERO, 0), _i(0x09, A0, A0, 4))
    asm.branch(0x05, A0, A1, "font_clears")
    asm.emit(_r(RA, 0, 0, 0, 0x08), 0)
    # What the library asks for memory with: the next piece. The writer closes first what it opened last, so the
    # lowest piece that comes back is the next one again.
    asm.label("font_room")
    asm.li(T1, BASE + DIRECT_DATA_VADDR + at["font_next"])
    asm.emit(_i(0x23, T1, V0, 0), _r(V0, A1, T0, 0, 0x21), _r(RA, 0, 0, 0, 0x08), _i(0x2B, T1, T0, 0))
    asm.label("font_given_back")
    asm.li(T1, BASE + DIRECT_DATA_VADDR + at["font_next"])
    asm.emit(_i(0x23, T1, T0, 0), _r(A1, T0, T2, 0, 0x2B), _r(A1, T2, T0, 0, 0x0B),   # sltu, movn
             _r(ZERO, ZERO, V0, 0, 0x21), _r(RA, 0, 0, 0, 0x08), _i(0x2B, T1, T0, 0))

    # asker: one dialog after another, each from its start to its end. Nobody is at the window, so each has the
    # answer it has then. It writes a save again and again and never reads one: a state does not hold the
    # Memory Stick.
    def text_words(offset: int, text: str) -> dict[int, int]:
        padded = text.encode("ascii") + bytes(4 - len(text) % 4)
        return {offset + index: struct.unpack_from("<I", padded, index)[0] for index in range(0, len(padded), 4)}

    save = {0x30: 1, **text_words(0x3C, "NKDIRECT1"), **text_words(0x4C, "SAVE"), **text_words(0x64, "DATA.BIN"),
            0x74: DIRECT_DIALOG + 0x800, 0x78: 0x200, 0x7C: 0x200, **text_words(0x80, "Direct")}
    asm.label("asker")
    asm.prologue(S1)
    shared_base(S1)
    asm.label("asking")
    for index, (start, update, status, shutdown, abort, size, words) in enumerate((
            ("sceUtilitySavedataInitStart", "sceUtilitySavedataUpdate", "sceUtilitySavedataGetStatus",
             "sceUtilitySavedataShutdownStart", None, 0x600, save),
            ("sceUtilityMsgDialogInitStart", "sceUtilityMsgDialogUpdate", "sceUtilityMsgDialogGetStatus",
             "sceUtilityMsgDialogShutdownStart", None, 0x244, {0x34: 1, **text_words(0x3C, "Go on?"), 0x23C: 0x110}),
            ("sceUtilityNetconfInitStart", "sceUtilityNetconfUpdate", "sceUtilityNetconfGetStatus",
             "sceUtilityNetconfShutdownStart", None, 0x38, {}),
            ("sceUtilitySavedataInitStart", "sceUtilitySavedataUpdate", "sceUtilitySavedataGetStatus",
             "sceUtilitySavedataShutdownStart", None, 0x600, {**save, 0x30: 0, **text_words(0x4C, "NONE")}),
            ("sceUtilityMsgDialogInitStart", "sceUtilityMsgDialogUpdate", "sceUtilityMsgDialogGetStatus",
             "sceUtilityMsgDialogShutdownStart", "sceUtilityMsgDialogAbort", 0x2C4, {0x34: 1}),
            ("sceUtilityGamedataInstallInitStart", "sceUtilityGamedataInstallUpdate",
             "sceUtilityGamedataInstallGetStatus", "sceUtilityGamedataInstallShutdownStart", None, 0x590, {}),
            ("sceUtilityGameSharingInitStart", "sceUtilityGameSharingUpdate", "sceUtilityGameSharingGetStatus",
             "sceUtilityGameSharingShutdownStart", None, 0x50, {}))):
        asm.li(A0, DIRECT_DIALOG)
        asm.call("font_clears", _i(0x09, A0, A1, 0x600))
        asm.li(T1, DIRECT_DIALOG)
        for offset, value in {0: size, **words}.items():
            asm.li(T0, value)
            asm.emit(_i(0x2B, T1, T0, offset))
        asm.li(A0, DIRECT_DIALOG)
        asm.call(start)
        add_answer("ask_sum")
        asm.li(A0, 5200)
        asm.call("delay_by_pointer")
        if abort:
            asm.li(A0, 17000)
            asm.call("sceKernelDelayThread")
            asm.call(abort)
            add_answer("ask_sum")
        # Update until the dialog is at its end (3), then until its shutdown is over (0).
        for step, call, end in (("runs", update, 3), ("ends", None, 0)):
            asm.label(f"dialog_{step}_{index}")
            if call:
                asm.call(call, _i(0x09, ZERO, A0, 1))
                add_answer("ask_sum")
            asm.li(A0, 3300)
            asm.call("sceKernelDelayThread")
            asm.call(status)
            add_answer("ask_sum")
            asm.emit(_i(0x09, ZERO, T1, end))
            asm.branch(0x05, V0, T1, f"dialog_{step}_{index}")
            if call:
                asm.li(T2, DIRECT_DIALOG)
                asm.emit(_i(0x23, S1, T0, shared("ask_sum")))
                for offset in (0x1C, *((0x240,) if size in (0x244, 0x2C4) else ())):
                    asm.emit(*times_31, _i(0x23, T2, T1, offset), _r(T0, T1, T0, 0, 0x21))
                asm.emit(_i(0x2B, S1, T0, shared("ask_sum")))
                asm.call(shutdown)
                add_answer("ask_sum")
        # The other dialogs' states: none of them holds the slot.
        for call in ("sceUtilityOskGetStatus", "sceUtilityHtmlViewerGetStatus", "sceUtilityScreenshotGetStatus"):
            asm.call(call)
            add_answer("ask_sum")
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x04, T2, ZERO, f"next_dialog_{index}")
        asm.fixups.append((len(asm.words) * 4, "jump", "asked_all"))
        asm.emit(0, 0)
        asm.label(f"next_dialog_{index}")
    asm.fixups.append((len(asm.words) * 4, "jump", "asking"))
    asm.emit(0, 0)
    asm.label("asked_all")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # drive: waits for the stopped drive in each of the ways there are.
    asm.label("drive")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("drive")
    for call, limit in (("sceUmdWaitDriveStatWithTimer", 600), ("sceUmdWaitDriveStatCB", 9000),
                        ("sceUmdWaitDriveStatCB", 0), ("sceUmdWaitDriveStat", 0)):
        asm.emit(_i(0x09, ZERO, A0, 0x20))
        asm.call(call, _i(0x09, ZERO, A1, limit))
        add_answer("file_sum")
    asm.call("sceKernelDeleteCallback", _i(0x23, S1, A0, shared("drive_callback")))
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # caller: a table of calls. An argument is a number, "name" (that shared word), "&name" (its
    # address), "'name" (a string) or "code:name"; "own = call" keeps the answer, and "size" says how
    # long the record is that the call is to write at DIRECT_INFO.
    info, mixed, own_read = DIRECT_INFO, DIRECT_CALLER_GRAIN, DIRECT_READ + DIRECT_READ_BYTES
    moment, date = DIRECT_INFO + 0x80, DIRECT_INFO + 0x90
    thread_calls = (("own_thread = sceKernelCreateThread", "'caller", "code:helper", 0x1A, 0x1000, 0, 0),
                    ("sceKernelStartThread", "own_thread", 0, 0))
    groups = (
        (("sceRegOpenRegistry", info, 1, "&registry"),
         ("sceRegOpenCategory", "registry", "'/CONFIG/SYSTEM/XMB", 1, "&category"),
         ("sceRegGetKeyInfo", "category", "'language", "&key", info + 4, info + 8), ("sceKernelDelayThread", 6100),
         ("sceRegGetKeyValue", "category", "key", info + 12, 4), ("sceRegGetKeysNum", "category", info + 16),
         ("sceRegGetKeys", "category", info + 0x40, 2),
         ("sceRegGetKeyInfoByName", "category", "'language", info, info + 4),
         ("sceRegGetKeyValueByName", "category", "'language", info, 4), ("sceRegCloseCategory", "category"),
         ("sceRegCloseRegistry", "registry")),
        (("sceKernelMemset", info, 0x5A, 100), ("sceKernelMemcpy", info + 3, info + 80, 40), ("sceKernelGetGPI",),
         ("own = sceGeSetCallback", info), ("sceKernelDelayThread", 900), ("sceGeUnsetCallback", "own"),
         ("sceOpenPSIDGetOpenPSID", 0), ("sceImposeSetLanguageMode", 5, 1), ("sceKernelDelayThread", 5900),
         ("sceImposeGetLanguageMode", info, info + 4), ("sceImposeSetLanguageMode", 1, 0)),
        (("sceDisplayGetMode", info, info + 4, info + 8), ("sceDisplayWaitVblank",), ("sceDisplayGetVcount",),
         ("sceDisplayGetFramePerSec",), ("sceDisplayIsVblank",), ("sceDisplayGetCurrentHcount",),
         ("sceDisplayGetAccumulatedHcount",), ("sceGeListUpdateStallAddr", 0, 0), ("sceGeEdramGetAddr",),
         ("sceGeEdramGetSize",), ("sceKernelGetThreadId",), ("sceKernelGetThreadCurrentPriority",),
         ("sceKernelGetSystemTimeWide",), ("sceCtrlSetSamplingCycle", 0), ("sceKernelCheckThreadStack",),
         ("sceKernelGetThreadStackFreeSize", 0), ("sceKernelCancelWakeupThread", 0),
         ("sceKernelChangeCurrentThreadAttr", 0, 0),
         ("sceKernelDelaySysClockThreadCB", "&clock")),
        (*thread_calls, ("sceKernelReferThreadStatus", "own_thread", info, "size 104"),
         ("sceKernelReferThreadRunStatus", "own_thread", info, "size 44"),
         ("sceKernelChangeThreadPriority", "own_thread", 0x19), ("sceKernelReleaseWaitThread", "own_thread"),
         ("sceKernelGetThreadExitStatus", "own_thread"), ("sceKernelDeleteThread", "own_thread"),
         *thread_calls, ("sceKernelTerminateThread", "own_thread"), ("sceKernelGetThreadExitStatus", "own_thread"),
         ("sceKernelTerminateDeleteThread", "own_thread"), *thread_calls,
         ("sceKernelTerminateDeleteThread", "own_thread"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:gone", 0x1A, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelGetThreadExitStatus", "own_thread")),
        (("own = sceKernelCreateSema", "'caller", 0, 2, 9, 0), ("sceKernelPollSema", "own", 1),
         ("sceKernelReferSemaStatus", "own", info, "size 56"), ("sceKernelCancelSema", "own", 5, info),
         ("sceKernelPollSema", "own", 4), ("sceKernelDelayThread", 900), ("sceKernelPollSema", "own", 4),
         ("sceKernelDeleteSema", "own"), ("sceKernelPollSema", "own", 1)),
        (("own = sceKernelCreateCallback", "'caller", "code:callback", 7),
         ("sceKernelRegisterExitCallback", "own"), ("sceKernelNotifyCallback", "own", 2),
         ("sceKernelReferCallbackStatus", "own", info, "size 56"), ("sceKernelDelayThread", 900),
         ("sceKernelCancelCallback", "own"), ("sceKernelGetCallbackCount", "own"),
         ("sceKernelNotifyCallback", "own", 3), ("sceKernelCheckCallback",), ("sceKernelDeleteCallback", "own"),
         ("sceKernelRegisterExitCallback", "sleeper_callback")),
        (("own = sceKernelCreateEventFlag", "'caller", 0, 0x35, 0), ("sceKernelClearEventFlag", "own", 0x31),
         ("sceKernelPollEventFlag", "own", 0x11, 0x20, info), ("sceKernelDelayThread", 900),
         ("sceKernelReferEventFlagStatus", "own", info, "size 52"),
         ("sceKernelCancelEventFlag", "own", 0x42, info), ("sceKernelPollEventFlag", "own", 0x42, 0, info),
         ("sceKernelDeleteEventFlag", "own"), ("sceKernelPollEventFlag", "own", 1, 0, info)),
        (("own = sceKernelCreateMsgPipe", "'caller", 2, 0, 48, 0),
         ("sceKernelTrySendMsgPipe", "own", "&send_0", 28, 0, info), ("sceKernelDelayThread", 900),
         ("sceKernelReferMsgPipeStatus", "own", info, "size 56"),
         ("sceKernelTryReceiveMsgPipe", "own", mixed, 12, 0, info),
         # The feeder, stronger, waits for room and then for more than there is: the next two calls end those.
         ("own_thread = sceKernelCreateThread", "'caller", "code:feeder", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelTryReceiveMsgPipe", "own", mixed, 16, 0, info),
         ("sceKernelTrySendMsgPipe", "own", "&send_0", 4, 0, info),
         ("sceKernelTerminateDeleteThread", "own_thread"), ("sceKernelDeleteMsgPipe", "own"),
         ("sceKernelReferMsgPipeStatus", "own", info, "size 56")),
        (("own = sceKernelCreateMsgPipe", "'caller", 2, 0, 0, 0),
         ("own_thread = sceKernelCreateThread", "'caller", "code:giver", 0x1B, 0x1000, 0, 0),
         # The only call of its kind: a thread inside it means that the giver waits (DIRECT_POINTS).
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelaySysClockThread", "&clock"),
         ("sceKernelTryReceiveMsgPipe", "own", mixed, 16, 0, info), ("sceKernelDelayThread", 200),
         ("sceKernelTerminateDeleteThread", "own_thread"), ("sceKernelDeleteMsgPipe", "own")),
        (("own = sceKernelAllocPartitionMemory", 2, "'caller", 0, 0x1000, 0), ("sceKernelGetBlockHeadAddr", "own"),
         ("own_thread = sceKernelAllocPartitionMemory", 2, "'caller", 1, 0x700, 0), ("sceKernelTotalFreeMemSize",),
         ("sceKernelMaxFreeMemSize",), ("sceKernelDelayThread", 900),
         # A hole: the first block goes while the one behind it stays, and a smaller one takes its start.
         ("pool_a = sceKernelAllocPartitionMemory", 2, "'caller", 0, 0x800, 0), ("sceKernelFreePartitionMemory", "own"),
         ("sceKernelMaxFreeMemSize",), ("sceKernelDelayThread", 900),
         ("own = sceKernelAllocPartitionMemory", 2, "'caller", 0, 0x400, 0), ("sceKernelGetBlockHeadAddr", "own"),
         ("sceKernelFreePartitionMemory", "pool_a"), ("sceKernelFreePartitionMemory", "own"),
         ("own = sceKernelAllocMemoryBlock", "'caller", 0, 0x2300, 0), ("sceKernelGetMemoryBlockAddr", "own", info),
         ("sceKernelDelayThread", 900), ("sceKernelFreePartitionMemory", "own_thread"),
         ("sceKernelFreeMemoryBlock", "own"), ("sceKernelTotalFreeMemSize",), ("sceKernelDevkitVersion",),
         ("sceKernelSetCompiledSdkVersion", 0x02070110), ("sceKernelSetCompiledSdkVersion370", 0x03070010),
         ("sceKernelSetCompiledSdkVersion380_390", 0x03080010), ("sceKernelSetCompiledSdkVersion395", 0x03090500),
         ("sceKernelSetCompiledSdkVersion500_505", 0x05000010), ("sceKernelSetCompiledSdkVersion600_602", 0x06000010),
         ("sceKernelSetCompiledSdkVersion603_605", 0x06030010), ("sceKernelSetCompiledSdkVersion606", 0x06060010),
         ("sceKernelSetCompilerVersion", 0x00030306)),
        # The pools' waiters are stronger: each block that comes back goes on to them at once.
        (("own = sceKernelCreateFpl", "'caller", 2, 0, 0x40, 2, 0), ("sceKernelAllocateFpl", "own", "&pool_a", 0),
         ("sceKernelTryAllocateFpl", "own", "&pool_b"), ("sceKernelTryAllocateFpl", "own", "&pool_d"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:fixed", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 900),
         ("sceKernelFreeFpl", "own", "pool_a"), ("sceKernelReferFplStatus", "own", info, "size 56"),
         ("sceKernelDelayThread", 900), ("sceKernelFreeFpl", "own", "pool_b"), ("sceKernelDeleteFpl", "own"),
         ("sceKernelTerminateDeleteThread", "own_thread")),
        (("own = sceKernelCreateVpl", "'caller", 2, 0, 0x400, 0), ("sceKernelTryAllocateVpl", "own", 0x100, "&pool_a"),
         ("sceKernelAllocateVpl", "own", 0x200, "&pool_b", 0),
         ("own_thread = sceKernelCreateThread", "'caller", "code:variable", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 900),
         ("sceKernelFreeVpl", "own", "pool_b"), ("sceKernelReferVplStatus", "own", info, "size 52"),
         ("sceKernelDelayThread", 900), ("sceKernelFreeVpl", "own", "pool_a"), ("sceKernelFreeVpl", "own", "pool_c"),
         ("sceKernelDeleteVpl", "own"), ("sceKernelTerminateDeleteThread", "own_thread")),
        (("own = sceKernelCreateTlspl", "'caller", 2, 0, 0x40, 3, 0), ("sceKernelGetTlsAddr", "own"),
         ("sceKernelDelayThread", 900), ("sceKernelReferTlsplStatus", "own", info, "size 60"),
         ("sceKernelGetTlsAddr", "own"), ("sceKernelFreeTlspl", "own"), ("sceKernelDelayThread", 300),
         ("sceKernelGetTlsAddr", "own"), ("sceKernelFreeTlspl", "own"), ("sceKernelDeleteTlspl", "own")),
        # Two blocks, both held, and a third thread waits while the search is to go on from the second one.
        (("own = sceKernelCreateTlspl", "'caller", 2, 0, 0x40, 2, 0), ("sceKernelGetTlsAddr", "own"),
         ("sceKernelFreeTlspl", "own"), ("sceKernelGetTlsAddr", "own"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:local", 0x1B, 0x1000, 0, 0),
         ("pool_b = sceKernelCreateThread", "'caller", "code:local", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelStartThread", "pool_b", 0, 0),
         ("sceKernelDelayThread", 900), ("sceKernelFreeTlspl", "own"), ("sceKernelDelayThread", 2600),
         ("sceKernelDeleteTlspl", "own"), ("sceKernelTerminateDeleteThread", "own_thread"),
         ("sceKernelTerminateDeleteThread", "pool_b")),
        # One block: the other thread waits for the caller's, the caller for the other's, and then the pool
        # goes while the other one waits again.
        (("own = sceKernelCreateTlspl", "'caller", 2, 0, 0x40, 1, 0), ("sceKernelGetTlsAddr", "own"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:local", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 900),
         ("sceKernelReferTlsplStatus", "own", info, "size 60"), ("sceKernelFreeTlspl", "own"),
         ("sceKernelGetTlsAddr", "own"), ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 300),
         ("sceKernelDeleteTlspl", "own"), ("sceKernelDelayThread", 300),
         ("sceKernelTerminateDeleteThread", "own_thread")),
        (("sceKernelVolatileMemTryLock", 0, "&pool_a", "&pool_b"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:locker", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("scePowerVolatileMemTryLock", 0, "&pool_a", "&pool_b"),
         ("sceKernelDelayThread", 900), ("sceKernelVolatileMemUnlock", 0),
         ("scePowerVolatileMemLock", 0, "&pool_a", "&pool_b"), ("scePowerVolatileMemUnlock", 0),
         ("sceKernelVolatileMemLock", 0, "&pool_a", "&pool_b"), ("sceKernelVolatileMemUnlock", 0),
         ("sceKernelTerminateDeleteThread", "own_thread")),
        # The first call is on the player's channel, which is busy while the player waits.
        (("sceAudioSetChannelDataLen", "channel", DIRECT_GRAIN),
         ("sceAudioChReserve", 2, 256, 0), ("sceAudioChangeChannelConfig", 2, 0x10),
         ("sceAudioSetChannelDataLen", 2, 128), ("sceAudioChangeChannelVolume", 2, 0x1000, 0x2000),
         ("sceAudioOutput", 2, 0x3000, mixed), ("sceAudioGetChannelRestLen", 2), ("sceKernelDelayThread", 3000),
         ("sceAudioGetChannelRestLen", 2), ("sceAudioOutputPanned", 2, -1, 0x800, mixed),
         ("sceKernelDelayThread", 900), ("sceAudioChRelease", 2)),
        *(tuple((call, DIRECT_MIXER, *arguments) for call, *arguments in calls) for calls in (
            (("__sceSasSetGrain", DIRECT_GRAIN), ("__sceSasGetGrain",), ("__sceSasSetOutputmode", 0),
             ("__sceSasGetOutputmode",), ("__sceSasRevType", -1), ("__sceSasRevParam", 0x40, 0x20),
             ("__sceSasRevEVOL", 0x200, 0x300), ("__sceSasRevVON", 1, 0), ("__sceSasSetNoise", 3, 0x11),
             ("__sceSasSetADSRmode", 3, 1, 0, 0, 0, 0), ("__sceSasSetSimpleADSR", 3, 0x80FF, 0x1FC0),
             ("__sceSasSetSL", 3, 0x20000000), ("__sceSasSetVolume", 3, 0x300, 0x200, 0, 0),
             ("__sceSasSetKeyOn", 3), ("__sceSasCoreWithMix", mixed, 0x800, 0x700),
             ("__sceSasSetPause", 8, 1), ("__sceSasGetPauseFlag",), ("__sceSasGetAllEnvelopeHeights", info)),
            (("__sceSasSetPause", 8, 0), ("__sceSasSetKeyOff", 3), ("__sceSasSetSteepWave", 4, 1),
             ("__sceSasSetTrianglarWave", 4, 1)))),
        # The calendar begins at the first question, and what later ones answer goes into the sum.
        (("sceRtcGetCurrentTick", moment), ("sceRtcGetCurrentClock", date, 60), ("sceRtcGetCurrentClockLocalTime", date),
         ("sceKernelLibcTime", 0), ("sceKernelLibcClock",), ("sceKernelLibcGettimeofday", info, info + 8),
         ("sceKernelDelayThread", 900), ("sceRtcGetCurrentTick", moment), ("sceRtcGetTickResolution",),
         ("sceRtcSetTick", date, moment), ("sceRtcGetTick", date, info), ("sceRtcCheckValid", date),
         ("sceRtcGetDayOfWeek", 2012, 1, 1), ("sceRtcGetTime_t", date, info), ("sceRtcGetTime64_t", date, info),
         ("sceRtcGetWin32FileTime", date, info), ("sceRtcConvertUtcToLocalTime", moment, info),
         ("sceRtcConvertLocalTimeToUTC", moment, info), ("sceRtcFormatRFC2822LocalTime", own_read, moment),
         *((name, info, moment, 3, 0) for name in (
             "sceRtcTickAddMicroseconds", "sceRtcTickAddSeconds", "sceRtcTickAddMinutes", "sceRtcTickAddHours",
             "sceRtcTickAddDays", "sceRtcTickAddWeeks", "sceRtcTickAddYears")), ("sceKernelGetSystemTime", info),
         ("sceKernelUSec2SysClock", 1234567, info), ("sceKernelSysClock2USec", info, info + 8, info + 12),
         ("sceKernelUSec2SysClockWide", 1234567), ("sceKernelSysClock2USecWide", 1234567, 0, info, info + 4)),
        (("scePowerSetClockFrequency", 222, 222, 111), ("scePowerSetBusClockFrequency", 95),
         ("scePowerSetClockFrequency350", 333, 333, 166), ("scePowerSetClockFrequency630", 300, 266, 133),
         ("scePowerSetCpuClockFrequency", 200),
         *((name,) for name in (
             "scePowerGetPllClockFrequencyInt", "scePowerGetCpuClockFrequencyInt", "scePowerGetCpuClockFrequency",
             "scePowerGetBusClockFrequency", "scePowerGetBusClockFrequencyInt", "scePowerGetPllClockFrequencyFloat",
             "scePowerGetCpuClockFrequencyFloat", "scePowerGetBusClockFrequencyFloat", "scePowerIsLowBattery",
             "scePowerGetBatteryLifePercent", "scePowerIsBatteryCharging", "scePowerIsBatteryExist",
             "scePowerIsPowerOnline", "scePowerGetBatteryChargingStatus", "scePowerGetBatteryLifeTime",
             "scePowerCheckWlanCoexistenceClock")),
         # One callback, one lock and the clocks stay as they are.
         ("scePowerRegisterCallback", 5, "ticker_callback"), ("scePowerRegisterCallback", 6, "sleeper_callback"),
         ("sceKernelPowerLock", 0), ("sceKernelPowerLock", 0), ("sceKernelPowerTick", 0),
         ("sceKernelDelayThread", 900), ("sceKernelPowerUnlock", 0), ("scePowerUnregisterCallback", 6)),
        (("own = sceKernelCreateVTimer", "'caller", 0), ("sceKernelSetVTimerHandler", "own", "&clock", "code:vtimer", 7),
         ("sceKernelStartVTimer", "own"), ("sceKernelDelayThread", 900), ("sceKernelGetVTimerTime", "own", info),
         ("sceKernelGetVTimerTimeWide", "own"), ("sceKernelGetVTimerBase", "own", info),
         ("sceKernelSetVTimerTime", "own", info), ("sceKernelSetVTimerTimeWide", "own", 0, 500, 0),
         ("sceKernelReferVTimerStatus", "own", info, "size 72"), ("sceKernelCancelVTimerHandler", "own"),
         ("sceKernelStopVTimer", "own"), ("sceKernelDeleteVTimer", "own"),
         ("own = sceKernelSetAlarm", 5000, "code:alarm", 1), ("sceKernelDelayThread", 900), ("sceKernelCancelAlarm", "own"),
         ("sceKernelRegisterSubIntrHandler", 30, 3, "code:vblank", 4), ("sceKernelEnableSubIntr", 30, 3),
         ("sceKernelDelayThread", 900), ("sceKernelDisableSubIntr", 30, 3), ("sceKernelReleaseSubIntrHandler", 30, 3),
         ("own = sceKernelCpuSuspendIntr",), ("sceKernelIsCpuIntrEnable",), ("sceKernelIsCpuIntrSuspended", "own"),
         ("sceKernelCpuResumeIntr", "own"), ("own = sceKernelCpuSuspendIntr",),
         ("sceKernelCpuResumeIntrWithSync", "own")),
        # A stronger thread is due at once when the interrupts, or the switches, come back.
        (("own = sceKernelCpuSuspendIntr",), ("sceKernelWakeupThread", "sleeper_id"), ("sceKernelCpuResumeIntr", "own"),
         ("sceKernelDelayThread", 900), ("own = sceKernelCpuSuspendIntr",), ("sceKernelWakeupThread", "sleeper_id"),
         ("sceKernelCpuResumeIntrWithSync", "own"), ("sceKernelDelayThread", 900),
         ("own = sceKernelSuspendDispatchThread",), ("sceKernelWakeupThread", "sleeper_id"),
         ("sceKernelResumeDispatchThread", "own"), ("sceKernelRotateThreadReadyQueue", 0),
         ("sceKernelRotateThreadReadyQueue", 0x19)),
        (("sceKernelDcacheWritebackAll",), ("sceKernelDcacheWritebackInvalidateAll",),
         *((name, own_read, 0x400) for name in (
             "sceKernelDcacheWritebackRange", "sceKernelDcacheInvalidateRange", "sceKernelDcacheWritebackInvalidateRange",
             "sceKernelIcacheInvalidateRange")), ("sceKernelIcacheInvalidateAll",), ("sceKernelIcacheClearAll",),
         ("sceDmacMemcpy", own_read, DIRECT_READ, 0x2000), ("sceDmacTryMemcpy", own_read + 0x2000, DIRECT_READ, 0x800),
         # Not the mixer's module or ATRAC's: unloading one of those empties what the other threads play.
         ("sceUtilityLoadModule", 0x300), ("sceUtilityLoadAvModule", 5), ("sceUtilityLoadModule", 0x303),
         ("sceUtilityLoadNetModule", 1), ("sceUtilityLoadUsbModule", 1), ("sceUtilityLoadUsbModule", 2),
         ("sceKernelDelayThread", 900),
         ("sceUtilityUnloadModule", 0x303), ("sceUtilityUnloadAvModule", 5), ("sceUtilityUnloadNetModule", 1),
         ("sceUtilityUnloadUsbModule", 1), ("sceUtilityGetSystemParamInt", 8, info),
         ("sceUtilityGetSystemParamString", 1, info, 64)),
        # The other thread is stronger: it runs whenever the caller gives up the mutex.
        (("own = sceKernelCreateMutex", "'caller", 0x300, 0, 0), ("sceKernelLockMutex", "own", 1, 0),
         ("sceKernelTryLockMutex", "own", 1),
         ("own_thread = sceKernelCreateThread", "'caller", "code:mutex_locker", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 900),
         ("sceKernelReferMutexStatus", "own", info, "size 60"), ("sceKernelUnlockMutex", "own", 2),
         ("sceKernelLockMutexCB", "own", 1, 0), ("sceKernelDelayThread", 900), ("sceKernelUnlockMutex", "own", 1),
         ("sceKernelLockMutex", "own", 1, 0), ("sceKernelCancelMutex", "own", 0, info), ("sceKernelDeleteMutex", "own"),
         ("sceKernelTerminateDeleteThread", "own_thread")),
        (("sceKernelCreateLwMutex", "&lock_0", "'caller", 0x300, 0, 0), ("_sceKernelLockLwMutex", "&lock_0", 1, 0),
         ("sceKernelTryLockLwMutex", "&lock_0", 1), ("sceKernelTryLockLwMutex_600", "&lock_0", 1),
         ("_sceKernelTryLockLwMutex", "&lock_0", 1),
         ("own_thread = sceKernelCreateThread", "'caller", "code:light_locker", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceKernelDelayThread", 900),
         ("sceKernelReferLwMutexStatus", "&lock_0", info, "size 64"),
         ("sceKernelReferLwMutexStatusByID", "lock_4", info, "size 64"), ("sceKernelUnlockLwMutex", "&lock_0", 4),
         ("_sceKernelLockLwMutexCB", "&lock_0", 1, 0), ("sceKernelDelayThread", 900),
         ("_sceKernelUnlockLwMutex", "&lock_0", 1), ("sceKernelLockLwMutex", "&lock_0", 1, 0),
         ("sceKernelDeleteLwMutex", "&lock_0"), ("sceKernelTerminateDeleteThread", "own_thread")),
        (("sceKernelReferMbxStatus", "box", info, "size 52"), ("sceKernelPollMbx", "box", "&pool_a"),
         ("sceKernelSendMbx", "box", "&letter"), ("own = sceKernelCreateMbx", "'caller", 0, 0), ("sceKernelPollMbx", "own", "&pool_a"),
         ("sceKernelSendMbx", "own", "&packet_6"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:mailman", 0x1B, 0x1000, 0, 0),
         ("sceKernelSendMbx", "own", "&packet_4"), ("sceKernelDelayThread", 900), ("sceKernelPollMbx", "own", "&pool_a"),
         ("sceKernelPollMbx", "own", "&pool_a"), ("sceKernelStartThread", "own_thread", 0, 0),
         ("sceKernelDelayThread", 900), ("sceKernelSendMbx", "own", "&packet_0"),
         ("sceKernelReferMbxStatus", "own", info, "size 52"), ("sceKernelDelayThread", 900),
         ("sceKernelSendMbx", "own", "&packet_2"), ("sceKernelDelayThread", 900),
         ("sceKernelCancelReceiveMbx", "own", info), ("sceKernelDeleteMbx", "own"),
         ("sceKernelTerminateDeleteThread", "own_thread")),
        (("own = sceIoOpenAsync", "'disc0:/PSP_GAME/SMALL.BIN", 1, 0), ("sceIoGetAsyncStat", "own", 0, info),
         ("sceIoChangeAsyncPriority", "own", 0x10), ("sceIoSetAsyncCallback", "own", "ticker_callback", 5),
         ("sceIoReadAsync", "own", own_read, 0x900), ("sceKernelDelayThread", 900), ("sceIoWaitAsync", "own", info),
         ("sceIoLseek32Async", "own", 0x40, 0), ("sceIoWaitAsyncCB", "own", info),
         ("sceIoLseekAsync", "own", 0, 0x80, 0, 0), ("sceIoPollAsync", "own", info), ("sceIoWaitAsync", "own", info),
         ("sceIoIoctlAsync", "own", 0x01020004, 0, 0, info, 4), ("sceKernelDelayThread", 900),
         ("sceIoPollAsync", "own", info), ("sceIoCloseAsync", "own"), ("sceKernelDelayThread", 900),
         ("sceIoWaitAsync", "own", info)),
        (("own = sceIoOpen", "'disc0:/PSP_GAME/SMALL.BIN", 1, 0), ("sceIoLseek", "own", 0, 0x100, 0, 0),
         ("sceIoIoctl", "own", 0x01020004, 0, 0, info, 4), ("sceIoRead", "own", own_read, 64),
         ("sceIoClose", "own"), ("sceIoChdir", "'disc0:/PSP_GAME"), ("sceKernelDelayThread", 900),
         ("sceIoGetstat", "'disc0:/PSP_GAME/SMALL.BIN", info), ("own = sceIoOpen", "'SMALL.BIN", 1, 0),
         ("sceIoRead", "own", own_read, 0x700), ("sceIoClose", "own"), ("own = sceIoDopen", "'disc0:/PSP_GAME"),
         ("sceIoDread", "own", own_read), ("sceIoDread", "own", own_read), ("sceIoDclose", "own"),
         ("sceIoDevctl", "'umd0:", 0x01F20001, 0, 0, info, 8),
         ("sceIoAssign", "'fatms0:", "'msstor0p1:", "'fatms0:", 0, 0, 0), ("sceKernelDelayThread", 900),
         ("sceIoUnassign", "'fatms0:")),
        (("own = sceIoOpen", "'disc0:/PSP_GAME/SONG.AT3", 1, 0), ("sceIoRead", "own", DIRECT_OWN_SONG, 0x6000),
         ("sceIoClose", "own"), ("own = sceAtracSetHalfwayBufferAndGetID", DIRECT_OWN_SONG, 0x1000, 0x6000),
         ("sceAtracAddStreamData", "own", 0x800), ("sceAtracGetAtracID", 0x1001),
         *((call, "own", info) for call in (
             "sceAtracGetRemainFrame", "sceAtracGetNextDecodePosition", "sceAtracGetChannel", "sceAtracGetNextSample",
             "sceAtracGetBitrate", "sceAtracGetOutputChannel", "sceAtracGetMaxSample", "sceAtracGetInternalErrorInfo")),
         ("sceAtracGetSoundSample", "own", info, info + 4, info + 8), ("sceAtracGetLoopStatus", "own", info, info + 4),
         ("_sceAtracGetContextAddress", "own"), ("sceAtracDecodeData", "own", own_read, info, info + 4, info + 8),
         ("sceKernelDelayThread", 900), ("sceAtracDecodeData", "own", own_read, info, info + 4, info + 8),
         ("sceAtracGetBufferInfoForResetting", "own", 2048, info), ("sceAtracGetBufferInfoForReseting", "own", 2048, info),
         ("sceAtracResetPlayPosition", "own", 2048, 0x800, 0), ("sceKernelDelayThread", 900),
         ("sceAtracDecodeData", "own", own_read, info, info + 4, info + 8)),
        (("sceAtracIsSecondBufferNeeded", "own"), ("sceAtracGetSecondBufferInfo", "own", info, info + 4),
         ("sceAtracSetSecondBuffer", "own", DIRECT_OWN_SONG, 0x1000), ("sceAtracSetData", "own", DIRECT_OWN_SONG, 0x5600),
         ("sceAtracDecodeData", "own", own_read, info, info + 4, info + 8),
         ("sceAtracSetHalfwayBuffer", "own", DIRECT_OWN_SONG, 0x1000, 0x5600),
         ("sceAtracDecodeData", "own", own_read, info, info + 4, info + 8),
         ("sceAtracSetMOutData", "own", DIRECT_OWN_SONG, 0x5600),
         ("sceAtracSetMOutHalfwayBuffer", "own", DIRECT_OWN_SONG, 0x1000, 0x5600),
         ("sceAtracSetMOutDataAndGetID", DIRECT_OWN_SONG, 0x5600),
         ("sceAtracSetMOutHalfwayBufferAndGetID", DIRECT_OWN_SONG, 0x1000, 0x5600),
         ("sceAtracSetAA3DataAndGetID", DIRECT_OWN_SONG, 0x5600, 0x5600, info),
         ("sceAtracSetAA3HalfwayBufferAndGetID", DIRECT_OWN_SONG, 0x1000, 0x5600, 0x5600),
         ("sceAtracReinit", 2, 2), ("sceAtracEndEntry",), ("sceAtracReleaseAtracID", "own")),
        # The Memory Stick, without a wait in between: it is no part of a state.
        (("sceIoMkdir", "'ms0:/DIR", 0x1FF), ("own = sceIoOpen", "'ms0:/DIR/A.BIN", 0x602, 0x1FF),
         ("sceIoWrite", "own", mixed, 32), ("sceIoWriteAsync", "own", mixed, 16), ("sceIoWaitAsync", "own", info),
         ("sceIoSync", "'ms0:", 0), ("sceIoClose", "own"), ("sceIoChstat", "'ms0:/DIR/A.BIN", info, 0),
         ("sceIoRename", "'ms0:/DIR/A.BIN", "'ms0:/DIR/B.BIN"), ("sceIoRemove", "'ms0:/DIR/B.BIN"),
         ("sceIoRmdir", "'ms0:/DIR")),
        (("sceUmdCheckMedium",), ("sceUmdGetDiscInfo", info, "size 8"), ("sceUmdGetErrorStat",),
         ("sceUmdRegisterUMDCallBack", "sleeper_callback"), ("sceUmdReplacePermit",),
         ("sceUmdDeactivate", 1, "'disc0:"),
         ("own_thread = sceKernelCreateThread", "'caller", "code:drive", 0x1B, 0x1000, 0, 0),
         ("sceKernelStartThread", "own_thread", 0, 0), ("sceUmdGetDriveStat",), ("sceKernelDelayThread", 3000),
         # The drive's thread runs its callback inside a wait with a limit, and waits for the rest of it.
         ("sceKernelNotifyCallback", "drive_callback", 9), ("sceKernelDelayThread", 12000),
         # Two finished requests, a read and a close, and a Memory Stick callback are there while the drive starts:
         # the full tier always takes a state then.
         *((f"pool_{name} = sceIoOpen", "'disc0:/PSP_GAME/SMALL.BIN", 1, 0) for name in "ab"),
         ("sceIoReadAsync", "pool_a", own_read, 0x300), ("sceIoCloseAsync", "pool_b"), ("sceKernelDelayThread", 900),
         ("sceIoDevctl", "'ms0:", 0x02415821, "&ticker_callback", 4, 0, 0),
         ("sceUmdCancelWaitDriveStat",), ("sceUmdActivate", 1, "'disc0:"),
         ("sceIoDevctl", "'ms0:", 0x02415822, "&ticker_callback", 4, 0, 0),
         ("sceIoWaitAsync", "pool_a", info), ("sceIoWaitAsync", "pool_b", info), ("sceIoClose", "pool_a"),
         ("sceKernelDelayThread", 900),
         ("sceUmdReplaceProhibit",),
         ("sceUmdUnRegisterUMDCallBack", "sleeper_callback"), ("sceKernelTerminateDeleteThread", "own_thread")),
    )
    asm.label("caller")
    asm.prologue(S1)
    shared_base(S1)
    asm.emit(_i(0x09, ZERO, T0, 700), _i(0x2B, S1, T0, shared("clock")))
    asm.label("calls")
    for group in groups:
        for call, *arguments in group:
            if arguments and str(arguments[-1]).startswith("size "):
                asm.li(T0, info)
                asm.emit(_i(0x09, ZERO, T1, int(arguments.pop()[5:])), _i(0x2B, T0, T1, 0))
            for register, value in zip((A0, A1, A2, A3, T0, T1, T2, T3), arguments, strict=False):
                if isinstance(value, int):
                    asm.li(register, value & 0xFFFFFFFF)
                elif value[0] == "&":
                    asm.emit(_i(0x09, S1, register, shared(value[1:])))
                elif value[0] == "'":
                    asm.li(register, BASE + DIRECT_DATA_VADDR + at[value[1:]])
                elif value.startswith("code:"):
                    asm.la(register, value[5:])
                else:
                    asm.emit(_i(0x23, S1, register, shared(value)))
            keep, _, name = call.rpartition(" = ")
            asm.call(name)
            if keep:
                asm.emit(_i(0x2B, S1, V0, shared(keep)))
            asm.call("record")
        asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 700))
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "calls_end")
    asm.branch(0x04, ZERO, ZERO, "calls")
    asm.label("calls_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # ticker
    asm.label("ticker")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("ticker")
    asm.label("tick")
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_PAD_WAIT))
    asm.branch(0x04, T0, T1, "tick_pad")
    asm.emit(_i(0x23, S1, T0, shared("ticks")), _i(0x0C, T0, T0, 1))
    asm.branch(0x04, T0, ZERO, "tick_plain")
    asm.call("sceKernelDelayThreadCB", _i(0x09, ZERO, A0, 2500))
    asm.branch(0x04, ZERO, ZERO, "ticked")
    asm.label("tick_plain")
    asm.call("sceKernelDelayThread", _i(0x09, ZERO, A0, 3000))
    asm.branch(0x04, ZERO, ZERO, "ticked")
    asm.label("tick_pad")
    asm.li(A0, DIRECT_PAD_TICKER)
    asm.call("sceCtrlReadBufferPositive", _i(0x09, ZERO, A1, 1))
    asm.label("ticked")
    # The wait's answer and what it left in $t0 go into the sum the main thread logs.
    asm.emit(_r(V0, T0, V0, 0, 0x21), _i(0x23, S1, T0, shared("tick_sum")), _r(T0, V0, T0, 0, 0x21), _i(0x2B, S1, T0, shared("tick_sum")))
    asm.call("sceKernelGetSystemTimeLow")
    asm.emit(_i(0x23, S1, T0, shared("tick_sum")), _r(T0, V0, T0, 0, 0x21), _i(0x2B, S1, T0, shared("tick_sum")),
             _i(0x23, S1, T1, shared("ticks")), _i(0x09, T1, T1, 1), _i(0x2B, S1, T1, shared("ticks")),
             _i(0x23, S1, T2, shared("stop")))
    asm.branch(0x05, T2, ZERO, "tick_end")
    asm.emit(_i(0x23, S1, T0, shared("mode")), _i(0x09, ZERO, T1, DIRECT_MODE_PAD_WAIT))
    asm.branch(0x04, T0, T1, "tick")   # it is never anywhere but in its wait for the pad
    # The sleeper is stronger too; the worker rests every other tick.
    asm.call("sceKernelWakeupThread", _i(0x23, S1, A0, shared("sleeper_id")))
    add_answer("tick_sum")
    asm.emit(_i(0x23, S1, T0, shared("ticks")), _i(0x0C, T0, T0, 1))
    asm.branch(0x04, T0, ZERO, "tick_resume")
    asm.call("sceKernelSuspendThread", _i(0x23, S1, A0, shared("worker_id")))
    asm.branch(0x04, ZERO, ZERO, "tick_next")
    asm.label("tick_resume")
    asm.call("sceKernelResumeThread", _i(0x23, S1, A0, shared("worker_id")))
    asm.label("tick_next")
    add_answer("tick_sum")
    asm.branch(0x04, ZERO, ZERO, "tick")
    asm.label("tick_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # waiter: with and without callbacks, a wait that runs out, one main's signal ends early (the
    # timeout word then holds the time left) and one without a limit.
    asm.label("waiter")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("waiter")
    asm.label("wait")
    for call, limit in (("sceKernelWaitSema", 5000), ("sceKernelWaitSema", 40000),
                        ("sceKernelWaitSemaCB", 7000), ("sceKernelWaitSemaCB", 40000),
                        ("sceKernelWaitSema", 0), ("sceKernelWaitSemaCB", 0)):
        asm.emit(_i(0x09, ZERO, T0, limit), _i(0x2B, S1, T0, shared("timeout")),
                 _i(0x23, S1, A0, shared("sema")), _i(0x09, ZERO, A1, 1))
        asm.call(call, _i(0x09, S1, A2, shared("timeout")) if limit else _r(ZERO, ZERO, A2, 0, 0x21))
        add_answer("wait_sum", "timeout")
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "wait_end")
    asm.branch(0x04, ZERO, ZERO, "wait")
    asm.label("wait_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)

    # sleeper
    asm.label("sleeper")
    asm.prologue(S1)
    shared_base(S1)
    own_callback("sleeper")
    asm.label("sleep")
    for call in ("sceKernelSleepThread", "sceKernelSleepThreadCB"):
        asm.call_by_pointer(call)   # the import's stub, below a call no translation knows the target of
        add_answer("sleep_sum", "ticks")
        asm.emit(_i(0x23, S1, T2, shared("stop")))
        asm.branch(0x05, T2, ZERO, "sleep_end")
    asm.branch(0x04, ZERO, ZERO, "sleep")
    asm.label("sleep_end")
    asm.move(V0, ZERO)
    asm.epilogue(S1)
    return asm


def build_direct_prx() -> tuple[bytes, bytes, dict[str, int]]:
    """The direct-state guest, its ~PSP header and the image offsets of its two settings."""
    imports = DIRECT_IMPORTS + DIRECT_MODULE_IMPORTS
    data, at, sections, data_relocations, memory_size = _direct_data()
    asm = _direct_code(at)
    code_size = len(asm.words) * 4
    stub_offset = (code_size + 15) & ~15
    stubs = [name for _, functions in imports for name, _ in functions]
    for index, name in enumerate(stubs):
        asm.labels[name] = stub_offset + 8 * index
    code, relocations = asm.link()
    text = code.ljust(stub_offset, b"\0") + _words([0x03E00008, 0x0000000C] * len(stubs))
    if len(text) > DIRECT_DATA_VADDR:
        raise AssertionError("the direct-state guest's text reaches its data segment")
    table = bytearray(data)
    for index in range(len(imports)):
        struct.pack_into("<I", table, at["libstub"] + 20 * index + 16,
                         stub_offset + struct.unpack_from("<I", data, at["libstub"] + 20 * index + 16)[0])
    prx = _link_prx(text, code_size, stub_offset, 8 * len(stubs), bytes(table), memory_size, sections,
                    relocations + data_relocations, (TEXT_FILE_OFFSET + len(text) + 0xFF) & ~0xFF, DIRECT_DATA_VADDR)
    header = bytearray(build_psp_header())
    struct.pack_into("<I", header, 0x38, memory_size - len(data))
    struct.pack_into("<4I", header, 0x54, len(text), memory_size, 0, 0)
    return prx, bytes(header), {"frames": DIRECT_DATA_VADDR + at["frames"], "mode": DIRECT_DATA_VADDR + at["mode"]}


def generate_direct(out_dir: Path) -> int:
    prx, psp_header, settings = build_direct_prx()
    manifest = {"schema": 1, "kind": "source-owned-psp-direct-state", "base": f"0x{BASE:08x}", "settings": settings,
                "prx_sha256": sha256(prx)}
    outputs = {out_dir / "guest.prx": prx, out_dir / "guest.psp": psp_header,
               out_dir / "disc.iso": _direct_disc(), out_dir / "title.json": _direct_title(),
               **{out_dir / name: _direct_module(number) for number, (name, _) in enumerate(DIRECT_MODULES)},
               out_dir / "manifest.json": (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("ascii")}
    changed = [path for path, contents in outputs.items() if write_if_changed(path, contents)]
    print(f"DISPLAY_SMOKE_DIRECT_FIXTURE state={'updated' if changed else 'unchanged'} prx_sha256={sha256(prx)}")
    return 0


#: Guest time charged per scheduler boundary: ten times the default, so a run computes a tenth as long.
DIRECT_SLICE_US = "1000"
DIRECT_FILE = "NODISC-direct.nkstate"


def _direct_run(build_dir: Path, *, frames: int = DIRECT_FRAMES, mode: int = DIRECT_MODE_NORMAL,
                executable: Path | None = None, limit: float = 300, **values: str | None) -> tuple[int, str]:
    """Run the direct-state guest, with its two settings written into a copy of its image."""
    if executable is None:
        executable = build_dir / f"{DIRECT_BUILD_STEM}.exe"
        if not executable.exists():
            executable = build_dir / DIRECT_BUILD_STEM
    settings = _read_manifest(build_dir / "fixture")["settings"]
    image = bytearray((build_dir / f"{DIRECT_BUILD_STEM}_image.bin").read_bytes())
    struct.pack_into("<I", image, settings["frames"], frames)
    struct.pack_into("<I", image, settings["mode"], mode)
    with tempfile.TemporaryDirectory(prefix="display-smoke-direct-image-") as temp_dir:
        image_path = Path(temp_dir) / "image.bin"
        image_path.write_bytes(bytes(image))
        memory_stick = Path(temp_dir) / "memstick"
        memory_stick.mkdir()
        # Without it the run also finds the fonts that whoever runs this has imported.
        user_data = Path(temp_dir) / "user"
        user_data.mkdir()
        return _offscreen_run(
            [str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}", "none", "none",
             "--sched", "--gui", f"--expect-u32=0x{DIRECT_FRAMES_DONE:08x}:0x{frames:08x}"],
            _savestate_env(**{"SR_DETERMINISTIC_SLICE_US": DIRECT_SLICE_US, "SR_REPLAY_CHECKPOINT_EVERY": "56",
                              "SR_REAL_MODULE_START": None,
                              # Presses all through the run, so the pad's history differs from the boot's.
                              "SR_PADPERIOD": "9", "SR_PADWIDTH": "4",
                              "PSP_ISO": str(build_dir / "fixture" / "disc.iso"), "SR_MEMSTICK": str(memory_stick),
                              "SR_USER_DATA_ROOT": str(user_data),
                              "SR_MODULE_DIR": str(build_dir / "fixture"),
                              **values}), limit)


def _direct_stream(path: Path) -> dict[int, str]:
    """A checkpoint stream as its lines by VBLANK."""
    lines = path.read_text(encoding="utf-8").splitlines()
    return {int(line.split()[2].removeprefix("frame=")): line for line in lines if line.startswith("NKCKPT v=1 ")}


# The calls in which a thread can be when a state is taken.
DIRECT_WAITS = (
    "sceAtracDecodeData", "sceAudioOutput2OutputBlocking", "sceAudioOutputBlocking", "sceAudioOutputPannedBlocking",
    "sceAudioSRCOutputBlocking", "sceDisplayWaitVblank", "sceDisplayWaitVblankStart", "sceIoRead",
    "sceKernelCpuResumeIntr", "sceKernelCpuResumeIntrWithSync", "sceKernelResumeDispatchThread",
    "sceKernelAllocateFpl", "sceKernelAllocateFplCB", "sceKernelAllocateVpl", "sceKernelAllocateVplCB",
    "sceKernelDelaySysClockThread", "sceKernelDelaySysClockThreadCB", "sceKernelDelayThread",
    "sceKernelDelayThreadCB", "sceKernelDeleteTlspl", "sceKernelFreeFpl", "sceKernelFreeTlspl",
    "sceKernelGetTlsAddr", "sceKernelFreeVpl", "sceKernelLockLwMutex",
    "sceKernelLockLwMutexCB", "sceKernelLockMutex", "sceKernelLockMutexCB", "sceKernelReceiveMbx",
    "sceKernelReceiveMbxCB", "sceKernelReceiveMsgPipe", "sceKernelReceiveMsgPipeCB", "sceKernelReleaseWaitThread",
    "sceKernelSendMbx", "sceKernelSendMsgPipe", "sceKernelSendMsgPipeCB", "sceKernelSetEventFlag",
    "sceKernelSignalSema", "sceKernelSleepThread", "sceKernelSleepThreadCB", "sceKernelStartThread",
    "sceKernelTryReceiveMsgPipe", "sceKernelTrySendMsgPipe", "sceKernelUnlockLwMutex", "sceKernelUnlockMutex",
    "sceKernelVolatileMemLock", "sceKernelVolatileMemUnlock", "sceKernelWaitEventFlag", "sceKernelWaitEventFlagCB",
    "sceKernelWaitSema", "sceKernelWaitSemaCB", "sceKernelWaitThreadEnd", "sceKernelWaitThreadEndCB",
    "sceKernelWakeupThread", "scePowerVolatileMemLock", "sceUmdActivate", "sceUmdWaitDriveStat",
    "sceUmdWaitDriveStatCB", "sceUmdWaitDriveStatWithTimer", "sceVaudioOutputBlocking")
# Where the gate asks for a state: a frame, a call some thread has to be in ("" for any) and how many such
# points are passed over. Three in every run, the last in a wait on a pipe without a buffer that ends
# before its time is up; in the full tier (_direct_full_tier) each call of the list, and a grid.
DIRECT_POINTS = ((9, "", 4), (12, "sceKernelTryReceiveMsgPipe", 0), (12, "sceKernelDelaySysClockThread", 0))
#: Where each loaded run saves once more, for a comparison with the uninterrupted run's state.
DIRECT_LATER = "50"
DIRECT_FULL_POINTS = (*DIRECT_POINTS, *((9, call, 0) for call in DIRECT_WAITS),
                      *((frame, "", skip) for frame in (2, 11, 24, 37) for skip in range(1, 72, 10)))


def _direct_waits(payload: bytes) -> set[str]:
    """The imports the saved threads are inside, from a state's FRMS segment: each innermost import point."""
    names = {nid: name for _, functions in DIRECT_IMPORTS for name, nid in functions}
    found, at = set(), 4
    for _ in range(struct.unpack_from("<I", payload)[0]):
        count = struct.unpack_from("<I", payload, at + 4)[0]
        at += 8 + 44 * count
        if count:
            found.add(names.get(struct.unpack_from("<I", payload, at - 40)[0], ""))
    return found - {""}


# The process's own variables, at the moment of a save and right after its load (SR_DIRECT_STATE_IMAGE):
# the check that sees a field a walk forgot, also one that the running guest would soon set again. Two
# identical runs give the words that differ anyway, addresses and host clocks. What differs beyond them is
# one of these, each the host's: it decides nothing the guest can observe. A static variable is named with
# its file, and one inside a function with that function too. A new name here needs its reason.
DIRECT_HOST_ONLY = {
    # lld makes the three hidden globals local to hle_kernel_module.c.
    "the buffer a module's file is laid out in before it goes to guest memory, which each load begins anew": (
        "hle_kernel_module.c:s_prx_stage s_prx_stage_base s_prx_stage_len s_prx_stage_cap "
        "hle_kernel_module.c:s_prx_stage_base hle_kernel_module.c:s_prx_stage_len hle_kernel_module.c:s_prx_stage_cap"),
    "how often code was bound, which only makes the lookup cache forget what it holds": "sr_code_generation",
    "which calls from one module into another the log has named": "hle.c:link_started_export.s_linked_n hle.c:link_started_export.s_linked_seen",
    "the host's sound device and its queue, which starts empty (the whole file)": (
        "audio_sdl3.c"),
    "what the save, the load and the checkpoints keep of themselves (two whole files, and their hooks)": (
        "replay_checkpoint.c state_direct.c recomp.c:s_resume sr_sched_state_restore sr_sched_state_point "
        "sr_import_note"),
    "switches of the developer's tools, read or set up when first asked: the loaded process has not asked yet": (
        "flight_recorder.c:s_tw_configured ge.c:thru_ztest.no2dz ge.c:trace_mtx_write.on ge.c:texdump_maybe.on ge.c:dump_xform_debug.on ge.c:ge_note_unhandled_cmd.on ge.c:s_capture_configured ge.c:s_ge_arm_rect "
        "ge.c:s_gelog ge.c:s_gewatch ge.c:s_gewatch_after ge.c:s_gewatch_limit ge.c:s_primitive_profile "
        "ge.c:s_cpu_profile ge.c:s_scene_fn ge.c:s_stat_on ge.c:s_tr_enabled ge.c:s_who_x ge.c:s_who_y ge.c:ge_run_list_inner.snap "
        "hle_audio.c:s_sas_log hle_ge.c:s_ge_async_mode hle_route.c:s_debug_cmd "
        "gui.c:s_present_cap gui.c:gui_present.s_present_trace hle.c:hle_log_on.enabled hle.c:hle_nidlog_on.enabled hle.c:hle_syslog_on.enabled hle.c:hle_wakelog_on.enabled hle.c:audio_stat_on.on hle.c:s_ge_log_enabled "
        "hle.c:s_alloc_guard hle_audio.c:on hle_kernel_interrupt.c:hle_debug_thread_log_on.enabled hle_data.c:data_io_log_on.enabled hle_data.c:data_font_log_on.enabled hle_io.c:s_io_statlog_enabled "
        "hle_io.c:s_io_iolog_enabled hle_display.c:hle_present_trace_on.enabled hle_display.c:sr_vblank_tick.exit_init hle_display.c:s_fbdiag "
        "hle_display.c:display_after_present.fbdu hle_display.c:h_DisplaySetFrameBuf.gw hle_display.c:vramdump_init_once.initialized hle_display.c:sr_vblank_tick.profile_dump_period "
        "hle_display.c:s_fbsnap_win_parsed hle_input.c:s_inlog_enabled hle_kernel_memory.c:pool_trace_on.on "
        "hle_kernel_sync.c:msg_pipe_log_on.s_msglog hle_mpeg.c:psmf_log_on.v hle_mpeg.c:psmf_av_on.v hle_route.c:ge_enqueue_trace_enabled.enabled hle_route.c:s_sample_count "
        "recomp.c:dispatch_try_with_boundary.s_displog savedata.c:sdlog.v sched.c:sched_vblog_on.enabled sched.c:sched_pcsample_on.enabled sched.c:sched_cbsnap_on.enabled sched.c:sched_delaylog_on.enabled sched.c:sched_wakelog_on.enabled sched.c:sched_blocklog_on.enabled sched.c:s_vblank_q_us sched.c:sr_yield.s_yieldlog"),
    "which refusals of an ATRAC call stderr has named": (
        "hle_audio_codec.c:s_atrac_refusals_named hle_audio_codec.c:s_atrac_refusals_named_count"),
    "traces and the names of what ran last, for reports": (
        "flight_recorder.c:s_watch_vblank g_dtrace g_dtrace_idx hle.c:s_hle sr_last_nid sr_rt_nid sr_rt_phase "
        "sr_exec_tier"),
    "counts of drawing and other work, and figures of the last list": (
        "g_frame_prims g_ge_list_commands g_ge_list_sig g_ge_list_through_cmds g_ge_list_through_sprites "
        "g_ge_list_through_vertices g_ge_pixels g_ge_prim_count g_list_nonblack g_list_writes "
        "ge.c:s_fb_direct_accesses ge.c:s_ge_ms_acc ge.c:s_ge_run_serial ge.c:s_ge_run_tail_words "
        "ge.c:s_primitive_profile_through "
        "ge.c:s_sprite_shaded_px "
        "ge.c:s_stat ge_gpu.c:s_hm_flips hle_kernel_sync.c:lwmutex_acquire_timeout.blocks hle_audio_codec.c:s_atrac_prime_decodes "
        "hle_audio_codec.c:s_atrac_last_block_us hle_audio_codec.c:s_atrac_release_count "
        "hle_audio_codec.c:s_atrac_reinit_count gui.c:s_offscreen_frames perf.c:s_exec sched.c:sr_yield.spun ace.c:s_title"),
    "the ATRAC3 decoder's constant tables, with the marks that they are there: the first song a process opens "
    "computes them, and a state without an open one leaves that to the next": (
        "atrac.c:qmf_window atrac.c:ff_atrac_generate_tables.init_static_once atrac3.c:mdct_window atrac3.c:atrac3_vlc_table "
        "atrac3.c:spectral_coeff_tab atrac3.c:atrac3_decode_init.init_static_once fft_float.c:cos_tabs_init_once ff_cos_128 "
        "ff_atrac_sf_table"),
    "the SIGNAL state of the list that ran last: each run starts with its own list's": "g_ge_signal_state",
    "caches, and buffers filled before each use": (
        "recomp.c:s_lookup_cache recomp.c:g_dtab ge.c:s_ge_state_serial ge.c:s_vtx_addr hle_audio.c:s_output_lr "
        "hle.c:s_hle_recent "
        "savedata.c:sfo_build.filelist hle_system.c:h_RegGetKeysNum.entries hle_system.c:h_RegGetKeys.entries iso_public.c:s_folders iso_public.c:s_folder_clock "
        "iso_public.c:s_folder"),
    "the host's Memory Stick folder, which no state holds: its free space, and whether new files are noted": (
        "hle_io.c:s_ms_running hle_data.c:s_claims_state"),
    "stacks for nested guest calls, all free at a save point, and buffers that grow when needed": (
        "nested_frames.c:s_frames nested_frames.c:s_region_checked nested_frames.c:s_region_ok "
        "recomp.c:sr_aot_return_boundaries recomp.c:sr_aot_return_boundary_capacity"),
    "a completion run that has ended: only one that is active counts, and with one a state is refused": (
        "hle_route.c:s_ge_finish_runs"),
    "the old window's retry after a refused present; the new window presents the active frame at load": (
        "hle_display.c:s_refused_present"),
    "the picture the host showed last": (
        "gui.c:convert_fb.s_first_frame hle_display.c:h_DisplaySetFrameBuf.first_present hle_display.c:s_shown_scanout videorec.c:s_state"),
    "host clocks and pacing; a thread gets a new slice and the host's stack bounds each time it runs": (
        "hle_display.c:s_flip_input_ns hle_display.c:s_flip_unshown_input_ns hle_input.c:s_ctrl_last_read_poll_ns "
        "s_ctrl_live_poll_ns hle_input.c:s_ctrl_ring_poll_ns sched.c:s_away_floor_ns sched.c:s_away_pending_ns "
        "sched.c:s_clock_epoch_ns sched.c:s_ff_host_anchor_ns sched.c:s_ff_pace_anchor_ns "
        "sched.c:s_host_pump_entry_host_ns sched.c:s_host_pump_entry_pace_ns sched.c:s_host_pump_entry_raw_ns "
        "sched.c:s_host_pump_ns sched.c:s_last_vblank_ns sched.c:s_pause_request_ns "
        "sched.c:s_pause_script_audio_wait_ns sched.c:s_pause_script_deferred_ns sched.c:s_pause_total_ns "
        "sched.c:s_preempt_timer_asleep_for_ns sched.c:s_preempt_timer_at_ns sched.c:s_vbl_latch_ns "
        "sched.c:s_vbl_next_ns ace.c:s_win_start_ns ace.c:s_win_gpu_wait_ns ace.c:s_limited_ns "
        "ace.c:s_gpu_limited_ns perf.c:s_hud_start_ns gui.c:s_pause_next_ns gui.c:s_host_toast_until_ns "
        "gui.c:s_ace_first_frame_ns gui.c:s_last_ns gui.c:s_input_poll_ns gui.c:s_present_next_ns "
        "sdl3vk.c:s_pts_period_ns sdl3vk.c:s_pts_ns sdl3vk.c:s_poll_end_ns sdl3vk.c:s_aim_last_ns "
        "sdl3vk.c:s_aim_clock_ns ge_gpu.c:s_ts_ns ge_gpu.c:s_ts_period_ns ge_gpu.c:s_ts_total_ns "
        "ge_gpu.c:s_pcache_create_ns ge_gpu.c:s_pcache_slowest_ns ge_gpu.c:s_hm_frame_ns "
        "sched.c:s_det_pace_next_ns sched.c:s_det_pace_rem sched.c:s_det_pace_vcount sched.c:s_host_pump_valid "
        "sched.c:s_preempt_timer_spent sr_timeslice sr_host_stack_window"),
    "Ace Mode's switch, decided at its first use; a state refuses Ace Mode": (
        "ge.c:s_twin_mode"),
}


def _direct_image_symbols(executable: Path) -> list[tuple[int, int, str]]:
    """(offset in the image, size, name) of each variable, by the linker's own table, but for the host's own
    (DIRECT_HOST_ONLY). In the table's order a file's name comes before its own symbols."""
    listing = subprocess.run(["nm", "-a", "-p", "-S", str(executable)], check=True, capture_output=True,
                             text=True).stdout
    host_only = {name for names in DIRECT_HOST_ONLY.values() for name in names.split()}
    by_number = {re.sub(r":\w+\.", ":", name) for name in host_only}
    rows = [line.split() for line in listing.splitlines()]
    start = next(int(row[0], 16) for row in rows if row[-1] == "__data_start")
    found, file = [], ""
    for row in rows:
        if row[-2] == "a":
            file = row[-1]
        elif len(row) == 4 and row[2] in "bBdD" and int(row[0], 16) >= start:
            name = re.sub(r"\.\d+$", "", row[3])
            if row[2] in "bd":
                # A function's own variable is function.variable from Clang, variable.number from GCC.
                if file in host_only or name != row[3] and f"{file}:{name}" in by_number:
                    continue
                name = f"{file}:{name}"
            if name in host_only or name.endswith(("noted", "logged")):
                continue   # by their endings: what was said once on stderr
            found.append((int(row[0], 16) - start, int(row[1], 16), name))
    return found


def direct_image_differences(symbols: list[tuple[int, int, str]], plain: bytes, same: bytes, loaded: bytes,
                             gone: Callable[[int], bool]) -> list[str]:
    """The variables that differ in the loaded run and not between the two identical runs (``plain``,
    ``same``), or are zero in one of them alone. ``gone`` says of a thread's id whether the thread was
    deleted before the save: its record keeps old registers until it is cleared for the next thread."""
    host_bytes = next(struct.unpack_from("<I", plain, offset)[0] for offset, _, name in symbols
                      if name == "sched_state_thread_host_bytes")
    found = []
    for offset, size, name in symbols:
        ours, theirs, again = (image[offset:offset + size] for image in (plain, loaded, same))
        if ours == theirs:
            continue
        record = size // 128 if name == "sched.c:s_tcb" else 0
        for at in range(0, size, 8):
            if record and (at % record >= record - host_bytes
                           or gone(struct.unpack_from("<I", ours, at - at % record)[0])):
                continue
            word, other = ours[at:at + 8], theirs[at:at + 8]
            # An address differs between any two runs; one that is there in only one of them does not.
            if word != other and (word == again[at:at + 8] or any(word) != any(other)):
                found.append(f"{name}+{at}")
                break
    return found


#: How many changed states the gate loads, in every run and in the full tier.
DIRECT_CHANGED_STATES = (12, 240)


def direct_changed_segments(segments: list[tuple[str, bytes]], seed: int) -> tuple[str, bytes, str]:
    """One segment of a state with one to three words changed: its tag, its new bytes and what was done. Guest
    memory and the registers stay: whatever a program does with those is the program's own."""
    rng = random.Random(seed)
    tag, payload = rng.choice([(tag, payload) for tag, payload in segments
                               if tag not in ("PAGE", "CPU ") and len(payload) >= 4])
    changed, what = bytearray(payload), []
    for _ in range(rng.randint(1, 3)):
        at = 4 * rng.randrange(len(changed) // 4)
        old = struct.unpack_from("<I", changed, at)[0]
        new = rng.choice((0, 1, 2, 7, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x10000, old ^ 1 << rng.randrange(32),
                          old + 1 & 0xFFFFFFFF, old - 1 & 0xFFFFFFFF, rng.getrandbits(32)))
        struct.pack_into("<I", changed, at, new)
        what.append(f"+{at}: 0x{old:x} -> 0x{new:x}")
    if changed == payload:
        changed[0] ^= 1
        what.append("flipped bit 0 at +0 after a no-op")
    return tag, bytes(changed), f"seed {seed}, {tag!r} " + ", ".join(what)


def _direct_changed_load(what: str, run: Callable[[], tuple[int, str]]) -> bool:
    """True for a completed load, False for an explicit refusal. Anything else fails the gate."""
    try:
        code, out = run()
    except subprocess.TimeoutExpired as exc:
        raise RuntimeError(f"changed state timed out ({what})") from exc
    loaded = out.count("DIRECTSTATE_LOADED ")
    refused = out.count("DIRECTSTATE_LOAD_REFUSED ")
    if (code, loaded, refused) not in ((0, 1, 0), (1, 0, 1)):
        raise RuntimeError(f"unexpected changed state outcome ({what}, exit {code})\n{out[-2000:]}")
    return bool(loaded)


def _direct_full_tier() -> bool:
    """NK_TEST_TIER=full, as for the Python suite's slow cases; without it, a nightly or manual hosted run."""
    tier = os.environ.get("NK_TEST_TIER")
    return tier == "full" if tier else os.environ.get("GITHUB_EVENT_NAME") in ("schedule", "workflow_dispatch")


def _direct_gone(segments: dict[str, bytes]) -> Callable[[int], bool]:
    """Of an id: one handed out before that state, of a thread that it does not hold. The CPU segment is a
    count, then per thread its uid and registers; the KERN segment begins with the next id."""
    cpu = segments["CPU "]
    size = (len(cpu) - 4) // struct.unpack_from("<I", cpu)[0]
    alive = {struct.unpack_from("<I", cpu, at)[0] for at in range(4, len(cpu), size)}
    following = struct.unpack_from("<I", segments["KERN"])[0]
    return lambda uid: uid < following and uid not in alive


def direct_state_smoke(build_dir: Path, plain_build_dir: Path | None = None) -> int:
    """Direct save states (#2146, #2172) on the direct-state guest in the full runtime.

    The uninterrupted run, a run that saves mid-way and a fresh process that loads that state must
    agree: the saving run's checkpoint stream is the uninterrupted one, and every checkpoint after
    the save (each thread's registers, the scheduler, all of RAM and VRAM) is the same in the loaded
    run, which replays nothing. The loaded run saves again, and that state continues the same way.
    As a control, a state with one changed register word and correct hashes loads and does not agree.
    Then the refusals: a state this build may not load, each before the guest runs, and a program or
    a moment a state cannot hold, each by name, with nothing written and the run going on.
    """
    build_dir = build_dir.resolve()
    tools = str(ROOT / "tools")
    if tools not in sys.path:
        sys.path.append(tools)
    import nkstate

    executable = build_dir / f"{DIRECT_BUILD_STEM}.exe"
    if not executable.exists():
        executable = build_dir / DIRECT_BUILD_STEM
    other = executable.with_name(f"{DIRECT_BUILD_STEM}-other{executable.suffix}")

    def need(condition: bool, what: str, output: str) -> None:
        if not condition:
            sys.stderr.write(output)
            raise RuntimeError(what)

    def saved_frame(output: str) -> int:
        match = re.search(r"^DIRECTSTATE_SAVED frame=(\d+) asked=\d+ bytes=\d+ threads=\d+ path=", output, re.MULTILINE)
        need(match is not None and "DIRECTSTATE_REFUSED" not in output, "the saving run saved nothing", output)
        assert match is not None
        return int(match.group(1))

    def same_after(frame: int, stream: Path, plain: dict[int, str]) -> bool:
        loaded = _direct_stream(stream)
        later = [at for at in plain if at > frame]
        return len(later) >= 1 and all(loaded.get(at) == plain[at] for at in later)

    with tempfile.TemporaryDirectory(prefix="display-smoke-direct-") as temp_dir, ThreadPoolExecutor(3) as pool:
        temp = Path(temp_dir)
        folders = {name: temp / name for name in ("first", "second", "refused", "no fonts", "no Korean font", "another font")}
        for folder in folders.values():
            folder.mkdir()
        for font in (build_dir / "font").glob("*.pgf"):
            if font.name != "nkkr.pgf":
                shutil.copy(font, folders["no Korean font"])
            # The one served as ltn8.pgf has another last byte.
            contents = font.read_bytes()
            (folders["another font"] / font.name).write_bytes(
                contents[:-1] + bytes([contents[-1] ^ (0xFF if font.name == "nkltns.pgf" else 0)]))
        on = {"SR_DIRECT_STATE": "1"}

        plain_run = pool.submit(_direct_run, build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "plain.ckpt"))
        saving_run = pool.submit(_direct_run, build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "saved.ckpt"),
                                 SR_SAVESTATE_DIR=str(folders["first"]), SR_SAVESTATE_AT="13", **on)
        for name, future in (("uninterrupted", plain_run), ("saving", saving_run)):
            code, out = future.result()
            need(code == 0 and "status=PASS" in out, f"the {name} run exited {code}", out)
        first = saved_frame(out)
        plain = _direct_stream(temp / "plain.ckpt")
        need((temp / "saved.ckpt").read_bytes() == (temp / "plain.ckpt").read_bytes(),
             "the saving run's checkpoints differ from the uninterrupted run's", out)

        state = folders["first"] / DIRECT_FILE
        contents = state.read_bytes()
        parsed = nkstate.parse(contents)

        def rebuilt(segments: list[nkstate.Segment], **changes: object) -> bytes:
            identity = nkstate.Identity(**{**vars(parsed.identity), **changes})
            return nkstate.build(identity, segments)

        # The control: the computing thread's loop counter ($s1), changed in a file that is otherwise
        # valid. The CPU segment is a count, then per thread its uid and registers; the first is the
        # live register file, and the worker is the third.
        def with_changed_word(segment: nkstate.Segment) -> nkstate.Segment:
            if segment.tag != "CPU ":
                return segment
            payload = bytearray(segment.payload)
            payload[4 + 2 * (4 + nkstate.CPUSTATE_SIZE) + 4 + 4 * S1] ^= 1
            return nkstate.Segment(segment.tag, segment.version, bytes(payload))

        # And a decoder that starts anew: the history of each plain ATRAC3 track cleared, which is what a
        # reset leaves. The segment is a track's size, 40 bytes, then per track its record, two words, the
        # stream window (its size is the record's word 6), and the history's size and bytes, where the
        # first two words are the errors. None without a track in the middle of its sound.
        def with_reset_decoders(segment: nkstate.Segment) -> nkstate.Segment | None:
            payload = bytearray(segment.payload)
            size, at, playing = struct.unpack_from("<I", payload)[0], 44, 0
            for _ in range(8):
                window_size, end_sample, position = (
                    struct.unpack_from("<I", payload, at + offset)[0] for offset in (24, 80, 84))
                window, decoder = struct.unpack_from("<2I", payload, at + size)
                at += size + 8 + (window_size if window else 0)
                if decoder:
                    length = struct.unpack_from("<I", payload, at)[0]
                    if decoder == 0x1001:
                        playing += any(payload[at + 12:at + 4 + length]) and 4096 < position < end_sample - 8192
                        payload[at + 12:at + 4 + length] = bytes(length - 8)
                    at += 4 + length
            assert at == len(payload)
            return nkstate.Segment(segment.tag, segment.version, bytes(payload)) if playing else None

        # The first of these frames at which the song is in its middle: that depends on everything the guest does.
        for frame in (13, 16, 19, 22, 25, 28, 31):
            song = parsed
            if frame != 13:
                folder = temp / f"song{frame}"
                folder.mkdir()
                _direct_run(build_dir, SR_SAVESTATE_DIR=str(folder), SR_SAVESTATE_AT=str(frame), **on)
                song = nkstate.parse((folder / DIRECT_FILE).read_bytes())
            reset = [with_reset_decoders(entry) for entry in song.segments if entry.tag == "ATRC"]
            if reset[0] is not None:
                break
        need(reset[0] is not None, "no state was taken in the middle of the song", out)

        control, no_history = temp / "control.nkstate", temp / "reset.nkstate"
        control.write_bytes(rebuilt([with_changed_word(segment) for segment in parsed.segments]))
        no_history.write_bytes(rebuilt([reset[0] if segment.tag == "ATRC" else segment for segment in song.segments]))

        loading = pool.submit(_direct_run, build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "loaded.ckpt"),
                              SR_LOADSTATE=str(state), SR_SAVESTATE_DIR=str(folders["second"]),
                              SR_SAVESTATE_AT="37", **on)
        control_run = pool.submit(_direct_run, build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "control.ckpt"),
                                  SR_LOADSTATE=str(control), **on)
        reset_run = pool.submit(_direct_run, build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "reset.ckpt"),
                                SR_LOADSTATE=str(no_history), **on)
        code, out = loading.result()
        modes = re.findall(r"^DIRECTSTATE_GE (renderer=\w+ worker=\w+)$", out, re.MULTILINE)
        need(len(modes) == 1, "missing or ambiguous GE mode", out)
        need(code == 0 and "status=PASS" in out and f"DIRECTSTATE_LOADED frame={first} " in out
             and "replaying" not in out, f"the loading run exited {code}", out)
        need(same_after(first, temp / "loaded.ckpt", plain),
             f"the run loaded at frame {first} differs from the uninterrupted run", out)
        second = saved_frame(out)
        code, out = control_run.result()
        need(code == 0 and "DIRECTSTATE_LOADED " in out, f"the run with a changed register exited {code}", out)
        need(not same_after(first, temp / "control.ckpt", plain), "a state with a changed register went unnoticed", out)
        code, out = reset_run.result()
        need(code == 0 and "DIRECTSTATE_LOADED " in out, f"the run with decoders that begin anew exited {code}", out)
        need(not same_after(frame, temp / "reset.ckpt", plain),
             "a state whose decoders begin anew went unnoticed", out)

        code, out = _direct_run(build_dir, SR_REPLAY_CHECKPOINTS=str(temp / "again.ckpt"),
                                SR_LOADSTATE=str(folders["second"] / DIRECT_FILE), **on)
        need(code == 0 and "status=PASS" in out and f"DIRECTSTATE_LOADED frame={second} " in out
             and same_after(second, temp / "again.ckpt", plain),
             f"the state saved at frame {second} of a loaded run does not continue", out)

        # The same from other places of the program. Two saves meet few of the calls a thread can wait
        # in, so these pass over that many possible points first, and together they must have met each.
        # On Linux each also compares the two processes' own variables.
        symbols = _direct_image_symbols(executable) if sys.platform == "linux" else None

        nids = {name: nid for _, functions in DIRECT_IMPORTS for name, nid in functions}

        # The state of an uninterrupted run at a later frame. A run loaded from any point has to have the same
        # there, in every segment: that covers what the runtime holds on its heap, which no image shows.
        later_folder = temp / "later"
        later_folder.mkdir()
        code, out = _direct_run(build_dir, SR_SAVESTATE_DIR=str(later_folder), SR_SAVESTATE_AT=DIRECT_LATER, **on)
        need(code == 0 and saved_frame(out) >= int(DIRECT_LATER), "the later state was not saved", out)
        later = {segment.tag: segment.payload for segment in
                 nkstate.parse((later_folder / DIRECT_FILE).read_bytes()).segments}

        def from_point(point: tuple[int, str, int]) -> tuple[str, str]:
            frame, call, skip = point
            folder = temp / f"point{frame}-{call}-{skip}"
            folder.mkdir()
            images = [folder / name for name in ("plain", "same", "loaded")]

            def save(path: Path) -> tuple[int, str]:
                """Up to the save, whose moment is what the image shows."""
                image = {"SR_DIRECT_STATE_IMAGE": f"stop:{path}"} if symbols else {}
                return _direct_run(build_dir, SR_SAVESTATE_DIR=str(folder), SR_SAVESTATE_AT=str(frame),
                                   SR_DIRECT_STATE_INSIDE=f"{nids[call]:x}" if call else None,
                                   SR_DIRECT_STATE_SKIP=str(skip), **image, **on)

            code, out = save(images[0])
            saved = re.search(r"^DIRECTSTATE_SAVED frame=(\d+) ", out, re.MULTILINE)
            if code or not saved:
                return f"the run asked at {point} saved nothing (exit {code})", out
            path = folder / DIRECT_FILE
            if symbols:
                save(images[1])
            (folder / "later").mkdir()
            code, out = _direct_run(build_dir, SR_REPLAY_CHECKPOINTS=str(folder / "loaded.ckpt"), SR_LOADSTATE=str(path),
                                    SR_SAVESTATE_DIR=str(folder / "later"), SR_SAVESTATE_AT=DIRECT_LATER,
                                    **({"SR_DIRECT_STATE_IMAGE": str(images[2])} if symbols else {}), **on)
            if code or not same_after(int(saved[1]), folder / "loaded.ckpt", plain):
                return f"the state saved at {point} does not continue (exit {code})", out
            segments = {segment.tag: segment.payload for segment in nkstate.parse(path.read_bytes()).segments}
            ours = {segment.tag: segment.payload for segment in
                    nkstate.parse((folder / "later" / DIRECT_FILE).read_bytes()).segments}
            differing = [tag for tag in later if ours.get(tag) != later[tag]]
            if differing or ours.keys() != later.keys():
                return f"a run loaded from {point} has another state at frame {DIRECT_LATER} in {differing}", out
            if symbols:
                differing = direct_image_differences(symbols, *(name.read_bytes() for name in images),
                                                     _direct_gone(segments))
                for name in images:
                    name.unlink()
                if differing:
                    return f"a load from {point} leaves other values in {', '.join(differing[:12])}", out
            if call and call not in _direct_waits(segments["FRMS"]):
                return f"the state asked for at {point} holds no thread inside that call", out
            return "", out

        full = _direct_full_tier()
        points = DIRECT_FULL_POINTS if full else DIRECT_POINTS
        for wrong, out in pool.map(from_point, points):
            need(not wrong, wrong, out)

        # Loads this build must refuse, each before a guest instruction runs.
        def load(name: str, data: bytes) -> str:
            path = temp / f"{name}.nkstate"
            path.write_bytes(data)
            return str(path)

        # A run under a pad script, of each of the two kinds: a state taken in the middle of it goes on in it,
        # and has the uninterrupted run's state at a later frame.
        def scripted(name: str, at: int, lines: str) -> tuple[str, str, Path]:
            folder = temp / f"{name}{at}"
            script = folder / "script.pad"
            for part in (folder, folder / "plain", folder / "loaded"):
                part.mkdir()
            script.write_text(lines, encoding="ascii")
            on_script = {**on, "SR_PADSCRIPT": str(script), "SR_PADPERIOD": None, "SR_PADWIDTH": None}
            _direct_run(build_dir, SR_SAVESTATE_DIR=str(folder), SR_SAVESTATE_AT=str(at), **on_script)
            _direct_run(build_dir, SR_SAVESTATE_DIR=str(folder / "plain"), SR_SAVESTATE_AT=DIRECT_LATER, **on_script)
            code, out = _direct_run(build_dir, SR_LOADSTATE=str(folder / DIRECT_FILE), SR_SAVESTATE_AT=DIRECT_LATER,
                                    SR_SAVESTATE_DIR=str(folder / "loaded"), **on_script)
            states = [folder / part / DIRECT_FILE for part in ("plain", "loaded")]
            if code or not all(path.exists() for path in states):
                return f"a run under the pad script {name} saved or loaded nothing (exit {code})", out, folder
            ours, theirs = ({entry.tag: entry.payload for entry in nkstate.parse(path.read_bytes()).segments}
                            for path in states)
            differing = [tag for tag in ours if ours[tag] != theirs.get(tag)]
            return f"a run loaded in the pad script {name} has another state in {differing}" if differing else "", out, folder

        program = ("DELAY 12\nPRESS CROSS 6\nDELAY 5\nWAIT_NID sceKernelLoadModuleByID 200\nPRESS TRIANGLE 3\n"
                   "PRESS_UNTIL_NID sceUtilityGameSharingInitStart CIRCLE 2 9 200\nPRESS SQUARE 2\nEND\n")
        table = "5 4000 9\n18 1000 7\n31 8000 4\n44 2000 12\n"
        scripts = [pool.submit(scripted, *script) for script in (
            ("program", 20, program), ("table", 20, table),
            ("program", 27, program), ("program", 36, program))]   # inside the two steps that wait for a call
        for future in scripts:
            what, out, script_folder = future.result()
            need(not what, what, out)
        with_script = script_folder / DIRECT_FILE

        damaged = bytearray(contents)
        damaged[len(damaged) // 2] ^= 1

        def with_moved_point(segment: nkstate.Segment, thread: int) -> nkstate.Segment:
            """That thread's innermost frame at a point its body does not have. The segment is a
            count, then per thread its uid, its frame count and its frames of four words."""
            if segment.tag != "FRMS":
                return segment
            payload = bytearray(segment.payload)
            at = 4
            for _ in range(thread):
                at += 8 + 44 * struct.unpack_from("<I", payload, at + 4)[0]
            innermost = at + 8 + 44 * (struct.unpack_from("<I", payload, at + 4)[0] - 1)
            struct.pack_into("<I", payload, innermost + 4, 0x12345678)
            return nkstate.Segment(segment.tag, segment.version, bytes(payload))

        def with_bytes(tag: str, offset: int, value: bytes) -> bytes:
            """The state with these bytes in one segment and correct hashes: a file somebody made."""
            segments = []
            for entry in parsed.segments:
                payload = entry.payload
                if entry.tag == tag:
                    payload = payload[:offset] + value + payload[offset + len(value):]
                segments.append(nkstate.Segment(entry.tag, entry.version, payload))
            return rebuilt(segments)

        def load_disc(name: str, data: bytes) -> str:
            path = temp / f"{name}.iso"
            path.write_bytes(data)
            return str(path)

        def with_other_file(segment: nkstate.Segment) -> nkstate.Segment:
            """The reader's open file under the name of the small one."""
            if segment.tag != "FILE":
                return segment
            name = b"disc0:/PSP_GAME/DATA.BIN\0\0"
            assert segment.payload.count(name) == 1
            return nkstate.Segment(segment.tag, segment.version,
                                   segment.payload.replace(name, b"disc0:/PSP_GAME/SMALL.BIN\0"))

        # GELQ is 64 lists of 96 bytes, a word of 64 bits, then the 64 free slots (hle_ge.c). The GE
        # segment opens with GeState, whose world matrix cursor is at byte 248 (ge_shared.h).
        duplicate = with_bytes("GELQ", 64 * 96 + 8, bytes(64))
        short = with_bytes("GELQ", 64 * 96 + 8 + 64 + 4, struct.pack("<I", 63))
        slots = with_bytes("GELQ", 64 * 96 + 8, b"\xff" * 64)
        cursor = with_bytes("GE  ", 248, struct.pack("<i", -1000))

        shutil.copy2(executable, other)
        with other.open("ab") as stream:
            stream.write(b"\0")
        # (what, the refusal's reason, a text its line holds, settings)
        refusals = [
            ("another executable", "executable-identity", "", {"executable": other, "SR_LOADSTATE": str(state)}),
            ("another runtime build", "runtime-identity", "",
             {"SR_LOADSTATE": load("runtime", rebuilt(parsed.segments, runtime="0" * 40))}),
            ("another CpuState ABI", "abi-version", "",
             {"SR_LOADSTATE": load("abi", nkstate.build(parsed.identity, parsed.segments,
                                                        abi_version=parsed.abi_version + 1))}),
            ("a damaged file", "segment-hash", "", {"SR_LOADSTATE": load("damaged", bytes(damaged))}),
            ("a missing segment", "missing-segment", "GELQ",
             {"SR_LOADSTATE": load("missing", rebuilt([entry for entry in parsed.segments if entry.tag != "GELQ"]))}),
            ("a point the computing thread's body has not", "segment-payload", "",
             {"SR_LOADSTATE": load("point", rebuilt([with_moved_point(entry, 1) for entry in parsed.segments]))}),
            ("a wait in an import the thread is not in", "segment-payload", "",
             {"SR_LOADSTATE": load("import", rebuilt([with_moved_point(entry, 2) for entry in parsed.segments]))}),
            ("another clock setting", "segment-payload", "SR_DETERMINISTIC_SLICE_US",
             {"SR_LOADSTATE": str(state), "SR_DETERMINISTIC_SLICE_US": "500"}),
            ("another GE time model", "segment-payload", "SR_GE_TIMING",
             {"SR_LOADSTATE": str(state), "SR_GE_TIMING": "1"}),
            ("another wait model", "segment-payload", "SR_WAIT_TIMING",
             {"SR_LOADSTATE": str(state), "SR_WAIT_TIMING": "1"}),
            ("another module policy", "segment-payload", "SR_REAL_MODULE_START",
             {"SR_LOADSTATE": str(state), "SR_REAL_MODULE_START": "0"}),
            ("a previously unsampled sector", "segment-payload", "the disc image is not the one",
             {"SR_LOADSTATE": str(state), "PSP_ISO": load_disc("sector41", _direct_disc(change=41))}),
            ("another disc", "segment-payload", "the disc image is not the one",
             {"SR_LOADSTATE": str(state), "PSP_ISO": load_disc("other", _direct_disc(change=39))}),
            ("no disc", "segment-payload", "is not open", {"SR_LOADSTATE": str(state), "PSP_ISO": None}),
            ("a pad script", "segment-payload", "a pad script (SR_PADSCRIPT) runs here and none did",
             {"SR_LOADSTATE": str(state), "SR_PADSCRIPT": str(script_folder / "script.pad")}),
            ("another pad script", "segment-payload", "is not the one it was saved with",
             {"SR_LOADSTATE": str(with_script), "SR_PADSCRIPT": load("pad", b"5 0008 4\n")}),
            ("no pad script", "segment-payload", "it was saved with a pad script",
             {"SR_LOADSTATE": str(with_script)}),
            ("no fonts", "segment-payload", "the open font flash0:/font/ltn8.pgf is not installed here",
             {"SR_LOADSTATE": str(state), "SR_FONTDIR": str(folders["no fonts"])}),
            ("another font behind an open name", "segment-payload", "the open font flash0:/font/ltn8.pgf is another one",
             {"SR_LOADSTATE": str(state), "SR_FONTDIR": str(folders["another font"])}),
            ("other fonts", "segment-payload", "the fonts installed here are not the ones",
             {"SR_LOADSTATE": str(state), "SR_FONTDIR": str(folders["no Korean font"])}),
            ("another file behind an open name", "segment-payload", "is not where it was",
             {"SR_LOADSTATE": load("file", rebuilt([with_other_file(entry) for entry in parsed.segments]))}),
            ("another limit of an allocation", "segment-payload", "SR_ALLOC_MAX",
             {"SR_LOADSTATE": str(state), "SR_ALLOC_MAX": "200000"}),
            ("another drawing switch", "segment-payload", "SR_NO2DZ", {"SR_LOADSTATE": str(state), "SR_NO2DZ": "1"}),
            ("duplicate slots", "segment-payload", "duplicate GE", {"SR_LOADSTATE": load("dup", duplicate)}),
            ("a lost slot", "segment-payload", "free-list count", {"SR_LOADSTATE": load("lost", short)}),
            ("a free slot past the list table", "segment-payload", "free-list index",
             {"SR_LOADSTATE": load("slots", slots)}),
            ("a matrix cursor before its matrix", "segment-payload", "GE register",
             {"SR_LOADSTATE": load("cursor", cursor)}),
        ]
        # Programs and moments a state cannot hold: (what, settings, the refusal's reason and text). A request
        # "waits" for a moment that can still pass: it says so by name after 60 VBLANKs, and in the end saves or
        # is refused.
        # DLOG starts with nine words, then four UtilityDialog records. Give each kind
        # a valid block but leave its Update suspended with no continuation to finish it.
        for kind, (name, size) in enumerate(zip(("savedata", "message", "netconf", "gamedata", "game sharing"),
                                                (0x600, 0x244, 0x38, 0x590, 0x50), strict=True), 1):
            words = [kind, 0, 0, 0, 0, 0, 1, 0, 0]
            if kind == 1:
                words[2:] = [2, BASE, size, 0, 2, 1, 0]
            for slot in range(2, 6):
                words.extend([BASE, size, 0, 0, 2, 2, slot, 9, 0, 0, 0] if kind == slot else
                             [0, 0, 0, 0, 1, 0, slot, 0, 0, 0, 0])
            busy = with_bytes("DLOG", 0, struct.pack("<53I", *words))
            refusals.append((name, "segment-payload", name + " dialog", {"SR_LOADSTATE": load(name, busy)}))
        osk = with_bytes("DLOG", 0, struct.pack("<I", 6))
        refusals.append(("keyboard", "segment-payload", "OSK dialog", {"SR_LOADSTATE": load("osk", osk)}))
        wrong = with_bytes("DLOG", 0, struct.pack("<I", 1))
        refusals.append(("wrong owner", "segment-payload", "message dialog", {"SR_LOADSTATE": load("owner", wrong)}))

        holds = [
            ("an incomplete digest", {"PSP_ISO": load_disc("large", _direct_disc() + bytes(4 << 20))},
             "disc-image", "disc image digest pending"),
            ("an MP3 decoder", {"mode": DIRECT_MODE_NOT_HELD}, "missing-exporter", "sceMp3InitResource"),
            ("a wait in sceCtrlReadBufferPositive", {"mode": DIRECT_MODE_PAD_WAIT}, "waits", "0x1f803938"),
            ("a callback that does not end", {"mode": DIRECT_MODE_LONG_CALLBACK}, "waits", "a callback is running"),
            ("a file open on the Memory Stick", {"mode": DIRECT_MODE_OPEN_FILE}, "waits", "ms0:/OPEN.BIN"),
            ("a stalled display list", {"mode": DIRECT_MODE_STALLED_LIST}, "waits", "display list"),
            ("a route that is recorded", {"SR_ROUTE_LEARN": "1"}, "missing-exporter", "SR_ROUTE_LEARN"),
            ("an enhanced run", {"SR_ACE": TIMING_ACE_LINE}, "missing-exporter", "Ace Mode"),
            ("a request past the run's end", {"SR_SAVESTATE_AT": "5000"}, "not-reached", "5000"),
            ("a run that ends first", {"mode": DIRECT_MODE_STALLED_LIST, "frames": 40}, "not-quiet", "the run ended"),
        ]
        try:
            loads = [pool.submit(_direct_run, build_dir, **{**on, **settings}) for _, _, _, settings in refusals]
            asking = {**on, "frames": 90, "SR_SAVESTATE_DIR": str(folders["refused"]), "SR_SAVESTATE_AT": "20"}
            for index in range(len(holds)):
                (temp / f"hold{index}").mkdir()
            saves = [pool.submit(_direct_run, build_dir, **{
                **asking, "SR_SAVESTATE_DIR": str(temp / f"hold{index}"), **settings})
                     for index, (_, settings, _, _) in enumerate(holds)]
            for (what, reason, text, _), future in zip(refusals, loads, strict=True):
                code, out = future.result()
                line = re.search(r"^DIRECTSTATE_LOAD_REFUSED .*$", out, re.MULTILINE)
                need(code == 1 and line is not None and f"reason={reason} " in line.group(0) and text in line.group(0)
                     and "DISPLAY_SET_MODE" not in out,
                     f"a load with {what} was not refused as {reason} naming {text or 'nothing'} (exit {code})", out)
            for index, ((what, _, reason, text), future) in enumerate(zip(holds, saves, strict=True)):
                code, out = future.result()
                if reason == "waits":
                    wait = re.search(r"^DIRECTSTATE_WAITING frame=80 asked=20 .*$", out, re.MULTILINE)
                    end = re.search(r"^DIRECTSTATE_(?:SAVED|REFUSED reason=not-quiet) .*$", out, re.MULTILINE)
                    need(code == 0 and "status=PASS" in out and wait is not None and text in wait.group(0)
                         and end is not None and wait.start() < end.start(),
                         f"a request during {what} did not wait, naming {text} (exit {code})", out)
                    continue
                line = re.search(r"^DIRECTSTATE_REFUSED .*$", out, re.MULTILINE)
                need(code == 0 and "status=PASS" in out and line is not None and f"reason={reason} " in line.group(0)
                     and text in line.group(0) and not any((temp / f"hold{index}").iterdir()),
                     f"{what} was not refused as {reason} naming {text} (exit {code})", out)
        finally:
            other.unlink()

        code, out = _direct_run(build_dir, **{**asking, "mode": DIRECT_MODE_NOT_HELD})
        need(re.findall(r"^DIRECTSTATE_NOT_HELD import=(\w+) nid=0x[0-9a-f]{8} first_frame=[01]$", out, re.MULTILINE)
             == ["sceMp3InitResource", "sceMp3TermResource"], "a refusal did not list each import that is not held", out)
        code, out = _direct_run(build_dir, SR_LOADSTATE=str(state), SR_DETERMINISTIC_CLOCK=None, **on)
        need(code == 1 and "DIRECTSTATE_REFUSED reason=clock-not-deterministic " in out, "the host clock was taken", out)

        # Changed files with correct hashes must either be refused or run to the requested exit.
        plain_segments = [(segment.tag, segment.payload) for segment in parsed.segments]

        def load_changed(seed: int) -> bool:
            tag, payload, what = direct_changed_segments(plain_segments, seed)
            path = temp / f"changed-{seed}.nkstate"
            path.write_bytes(rebuilt([segment if segment.tag != tag else
                                      nkstate.Segment(segment.tag, segment.version, payload)
                                      for segment in parsed.segments]))
            try:
                return _direct_changed_load(what, lambda: _direct_run(
                    build_dir, limit=30, SR_LOADSTATE=str(path), SR_EXIT_AT_VBLANK=str(first + 8), **on))
            finally:
                path.unlink()

        changed_states = DIRECT_CHANGED_STATES[_direct_full_tier()]
        accepted = sum(pool.map(load_changed, range(changed_states)))

        # The programs that call next to nothing. The saving run is the uninterrupted one, the loaded one goes
        # on as it does, and a request is taken at its frame though no other thread ever runs.
        for name, mode in (("little", DIRECT_MODE_LITTLE), ("alone", DIRECT_MODE_ALONE)):
            small = temp / name
            small.mkdir()
            often = {"mode": mode, "frames": 60, "SR_REPLAY_CHECKPOINT_EVERY": "5"}
            code, out = _direct_run(build_dir, SR_REPLAY_CHECKPOINTS=str(small / "plain.ckpt"), **often)
            need(code == 0 and "status=PASS" in out, f"the {name} program exited {code}", out)
            code, out = _direct_run(build_dir, SR_REPLAY_CHECKPOINTS=str(small / "saved.ckpt"), SR_SAVESTATE_AT="20",
                                    SR_SAVESTATE_DIR=str(small), **often, **on)
            need(code == 0 and re.search(r"^DIRECTSTATE_SAVED frame=20 asked=20 .* threads=1 ", out, re.MULTILINE)
                 is not None, f"the {name} program was not saved at the frame asked for", out)
            need((small / "saved.ckpt").read_bytes() == (small / "plain.ckpt").read_bytes(),
                 f"saving changed the {name} program's run", out)
            code, out = _direct_run(build_dir, SR_REPLAY_CHECKPOINTS=str(small / "loaded.ckpt"),
                                    SR_LOADSTATE=str(small / DIRECT_FILE), **often, **on)
            need(code == 0 and "status=PASS" in out
                 and same_after(20, small / "loaded.ckpt", _direct_stream(small / "plain.ckpt")),
                 f"the {name} program does not go on from its state (exit {code})", out)
        code, out = _direct_run(build_dir, **{**asking, "mode": DIRECT_MODE_ALONE, "frames": 30, "SR_SAVESTATE_AT": "30"})
        need(code == 0 and "threads=0" not in out and "DIRECTSTATE_" in out, "a program that had ended was saved", out)
        # Every point is passed over, so the request still stands when the only thread ends.
        code, out = _direct_run(build_dir, **{**asking, "mode": DIRECT_MODE_ALONE, "frames": 30,
                                              "SR_DIRECT_STATE_SKIP": "1000000"})
        need(code == 0 and re.findall(r"^DIRECTSTATE_\w+ .*$", out, re.MULTILINE)[-1:]
             and re.search(r"^DIRECTSTATE_REFUSED reason=ended .*no guest thread is left$", out, re.MULTILINE) is not None
             and "DIRECTSTATE_SAVED" not in out, "a request that outlived the last thread was not refused as ended", out)
        # A run that is ended from outside, by an exit that runs no exit handlers.
        code, out = _direct_run(build_dir, **{**asking, "mode": DIRECT_MODE_STALLED_LIST, "SR_EXIT_AT_VBLANK": "40"})
        need(len(re.findall(r"^DIRECTSTATE_REFUSED reason=not-quiet .*the run ended", out, re.MULTILINE)) == 1,
             f"a run ended at a VBLANK lost its request without a word (exit {code})", out)

        if plain_build_dir is not None:
            code, out = _savestate_run(plain_build_dir.resolve(), _savestate_env(
                SR_SAVESTATE_DIR=str(folders["refused"]), **on))
            need(code == 1 and "DIRECTSTATE_REFUSED reason=no-resume-points " in out,
                 "a program with no resume points was taken", out)
        # Without the scheduler nothing could load it: the game started at its beginning, without a word.
        code, out = _savestate_run((plain_build_dir or build_dir).resolve(), _savestate_env(
            SR_LOADSTATE=str(state), **on), scheduled=False)
        need(code == 1 and "DIRECTSTATE_REFUSED reason=no-scheduler " in out,
             "a load without the scheduler was not refused", out)
    print(f"DISPLAY_SMOKE_DIRECT_STATE status=PASS saved={first},{second} checkpoints={len(plain)} "
          f"load_refusals={len(refusals) + 2} save_refusals={len(holds) + (plain_build_dir is not None)} "
          f"{modes[0]} accepted={accepted} refused={changed_states - accepted} "
          f"changed_states={changed_states} points={len(points)} images={len(points) if symbols else 'NOT_RUN(linux_only)'} "
          f"tier={'full' if full else 'short(NK_TEST_TIER=full runs all)'}")
    return 0


_TIMING_REFUSAL = "TIMING_PACKAGE: the acceptance checkpoint needs an authentic run; refused"
_TIMING_ACTIVE = f"BOOT_EVENT phase=timing_active package={TIMING_PACKAGE_ID}"
_CHECKPOINT = "BOOT_EVENT phase=headless_acceptance status="


def timing_checkpoint_evidence_failure(active: bool, returncode: int, output: str) -> str | None:
    """Judge one acceptance-checkpoint launch of the timing build; None when it holds (#3946).

    The launch asks for the checkpoint on the no-window presenter, which can never grant one, so
    no window is needed: what is judged is the reason the runtime names first (gui_init in
    src/rt/gui.c). With the package on it must be the package, said before the presenter is even
    looked at. With the package off the same build must not name it: it gets the presenter's
    reason, as a build with no package does.
    """
    if active:
        required = (_TIMING_ACTIVE, _TIMING_REFUSAL, f"{_CHECKPOINT}FAIL reason=timing_package")
        forbidden = (f"{_CHECKPOINT}PASS", f"{_CHECKPOINT}FAIL reason=offscreen_presenter")
    else:
        required = (f"{_CHECKPOINT}FAIL reason=offscreen_presenter",)
        forbidden = (f"{_CHECKPOINT}PASS", "phase=timing_active", "TIMING_PACKAGE:",
                     f"{_CHECKPOINT}FAIL reason=timing_package")
    if failure := evidence_failure(output, required, forbidden):
        return failure
    if returncode != ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE:
        return f"exited {returncode}, not the checkpoint's refusal ({ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE})"
    return None


def timing_bundle_evidence_failure(active: bool, bundle_text: str) -> str | None:
    """Judge the flight bundle of one plain run of the timing build; None when it holds (#3946).

    With the package and Ace on, the bundle the runtime wrote must parse as JSON, pass the
    schema, and name both in ``runtime.enhancements``: a writer that left the separator out
    between the two would write a file no tool can read. With both off the same build's bundle
    carries no ``enhancements`` block at all, as an authentic run's does.
    """
    try:
        bundle = json.loads(bundle_text)
    except json.JSONDecodeError as error:
        return f"is not JSON: {error}"
    # tools/flight_diff.py owns the bundle's schema check.
    tools = str(ROOT / "tools")
    if tools not in sys.path:
        sys.path.append(tools)
    import flight_diff
    try:
        flight_diff.validate_bundle(bundle)
    except ValueError as error:
        return f"does not pass the schema: {error}"
    enhancements = bundle["runtime"].get("enhancements")
    expected = {"ace": TIMING_ACE_LINE, "timing": TIMING_PACKAGE_ID} if active else None
    if enhancements != expected:
        return f"has runtime.enhancements {enhancements!r}, expected {expected!r}"
    return None


def _timing_route_run(build_dir: Path, tag: str, switch: str | None, arguments: list[str],
                      extra_env: dict[str, str]) -> tuple[int, str]:
    """Run the timing build once on the no-window presenter: its exit code and output.

    ``switch`` is SR_EXPERIMENTAL_60HZ for the run, or None to leave it unset.
    """
    executable = (build_dir / f"{TIMING_ARTIFACT_STEM}.exe").resolve()
    if not executable.exists():
        executable = (build_dir / TIMING_ARTIFACT_STEM).resolve()
    image_path = (build_dir / f"{TIMING_ARTIFACT_STEM}_image.bin").resolve()
    command = [str(executable), "--image", str(image_path), f"0x{BASE:08x}", f"0x{ENTRY:08x}",
               "none", "none", "--sched", "--gui", *arguments]
    env = os.environ.copy()
    # Each run names its own switch, checkpoint, Ace line and recorder; nothing inherited may
    # decide them, silence the lines that are judged, or end the run another way.
    for key in ("SR_EXPERIMENTAL_60HZ", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES", "SR_ACE", "SR_ACE_REPORT",
                "SR_ACE_LOAD_AUTO", "SR_FLIGHT", "SR_FLIGHT_OUTPUT", "SR_FLIGHT_TRIGGER", "SR_WATCH",
                "SR_PRESENT_UPSCALE", "SR_MOVIE_UPSCALE", "SR_DISC_ID", "SR_RECORD", "SR_REPLAY",
                "SR_CHEATS", "SR_QUIET", "SR_BOOT_EVENT_FILE", "SR_EXIT_AT_VBLANK", "SR_PADSCRIPT",
                "SR_PAUSE_SCRIPT", "SR_GE_CAPTURE_FRAME", "SR_VIDEOREC_DIR", "SR_TEX_DUMP"):
        env.pop(key, None)
    env.update({
        "SDL_VIDEO_DRIVER": "dummy",
        "SDL_VIDEODRIVER": "dummy",
        "SDL_AUDIO_DRIVER": "dummy",
        "SDL_AUDIODRIVER": "dummy",
        "SR_VIDEO": "offscreen",
        **extra_env,
    })
    if switch is not None:
        env["SR_EXPERIMENTAL_60HZ"] = switch
    completed = subprocess.run(command, cwd=ROOT, env=env, capture_output=True, text=True,
                               timeout=120, check=False)
    write_if_changed(build_dir / f"{TIMING_ARTIFACT_STEM}.{tag}.stdout.log", completed.stdout.encode("utf-8"))
    write_if_changed(build_dir / f"{TIMING_ARTIFACT_STEM}.{tag}.stderr.log", completed.stderr.encode("utf-8"))
    return completed.returncode, completed.stdout + completed.stderr


def timing_package_smoke(build_dir: Path) -> int:
    """Run the guest built with a timing package, with the package on and off (#3946).

    A run with a timing package on executes rewritten game logic, so it is never Authentic
    evidence. Asked for the acceptance checkpoint, the full runtime must refuse and name the
    package; and its flight bundle must name the package beside an Ace line in one block that is
    valid JSON and passes the schema. The same build with the package off (the switch unset, "0",
    or any value that is not exactly "1") must do neither.
    """
    build_dir = build_dir.resolve()
    frames = int(_read_manifest(build_dir / "fixture")["frames"])
    for tag, switch in (("checkpoint-on", "1"), ("checkpoint-unset", None), ("checkpoint-0", "0"),
                        ("checkpoint-01", "01")):
        returncode, output = _timing_route_run(
            build_dir, tag, switch, [], {"SR_HEADLESS_ACCEPT_PRESENTED_FRAMES": "1"})
        if failure := timing_checkpoint_evidence_failure(switch == "1", returncode, output):
            sys.stderr.write(output)
            raise RuntimeError(f"timing-package checkpoint evidence ({tag}) {failure}")
    with tempfile.TemporaryDirectory(prefix="display-smoke-timing-") as temp_dir:
        for tag, active in (("flight-on", True), ("flight-off", False)):
            # The package's site halves the frame count, so the frame the guest ends on says
            # whether the rewritten logic ran.
            final_pixel = final_frame_first_pixel(frames // 2 if active else frames)
            bundle_path = Path(temp_dir) / f"{tag}.json"
            returncode, output = _timing_route_run(
                build_dir, tag, "1" if active else None,
                [f"--expect-u32=0x{FRAMEBUFFER:08x}:0x{final_pixel:08x}"],
                {"SR_FLIGHT": "ge,present;4096", "SR_FLIGHT_OUTPUT": str(bundle_path),
                 **({"SR_ACE": TIMING_ACE_LINE} if active else {})})
            markers = (f"DRIVER_EXPECT_U32 addr=0x{FRAMEBUFFER:08x} got=0x{final_pixel:08x} "
                       f"expected=0x{final_pixel:08x} status=PASS",
                       *((_TIMING_ACTIVE,) if active else ()))
            forbidden = ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "status=FAIL",
                         *(() if active else ("phase=timing_active",)))
            failure = evidence_failure(output, markers, forbidden)
            if failure is None and returncode != 0:
                failure = f"exited {returncode}"
            if failure:
                sys.stderr.write(output)
                raise RuntimeError(f"timing-package run evidence ({tag}) {failure}")
            if failure := timing_bundle_evidence_failure(active, bundle_path.read_text(encoding="utf-8")):
                raise RuntimeError(f"timing-package flight bundle ({tag}) {failure}")
    print(
        f"DISPLAY_SMOKE_TIMING-PACKAGE status=PASS package={TIMING_PACKAGE_ID} "
        f"checkpoint_on=refused:timing_package checkpoint_off=3 "
        f"bundle_on=ace+timing bundle_off=none frames_on={frames // 2} frames_off={frames}"
    )
    return 0


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="command", required=True)
    generate_parser = subparsers.add_parser("generate")
    generate_parser.add_argument("--out-dir", type=Path, required=True)
    generate_parser.add_argument("--frames", type=int, default=DEFAULT_FRAMES)
    generate_parser.add_argument("--double-buffer", action="store_true",
                                 help="alternate the two drawing surfaces for complete recording frames")
    generate_parser.add_argument("--timing-package", action="store_true",
                                 help="also write the synthetic timing package the timing-package route builds with")
    verify_parser = subparsers.add_parser("verify")
    verify_parser.add_argument("--build-dir", type=Path, required=True)
    run_parser = subparsers.add_parser("run")
    run_parser.add_argument("--build-dir", type=Path, required=True)
    run_parser.add_argument("--gui", action="store_true")
    run_parser.add_argument(
        "--offscreen", action="store_true",
        help="run --sched --gui with the explicit no-window host presenter",
    )
    vramdump_parser = subparsers.add_parser("vramdump")
    vramdump_parser.add_argument("--build-dir", type=Path, required=True)
    flight_parser = subparsers.add_parser("flight")
    flight_parser.add_argument("--build-dir", type=Path, required=True)
    videorec_parser = subparsers.add_parser("videorec")
    videorec_parser.add_argument("--build-dir", type=Path, required=True)
    videorec_parser.add_argument("--in-place", action="store_true",
                                 help="check the recorder against accepted presentations of the one-buffer guest")
    videorec_parser.add_argument("--mapped", action="store_true",
                                 help="run the in-place control on a usable windowed presenter")
    videorec_parser.add_argument("--fake-ffmpeg", type=Path, required=True,
                                 help="the videorec selftest binary, run as a stalling FFmpeg")
    fsr1_parser = subparsers.add_parser("fsr1")
    fsr1_parser.add_argument("--build-dir", type=Path, required=True)
    anime4k_parser = subparsers.add_parser("anime4k")
    anime4k_parser.add_argument("--build-dir", type=Path, required=True)
    player_parser = subparsers.add_parser("run-player")
    player_parser.add_argument("--build-dir", type=Path, required=True)
    quit_parser = subparsers.add_parser("quit")
    quit_parser.add_argument("--build-dir", type=Path, required=True)
    cheats_base0_parser = subparsers.add_parser(
        "cheats-base0",
        help="run the guest built at base 0 with a CWCheat file, and again without cheats",
    )
    cheats_base0_parser.add_argument("--build-dir", type=Path, required=True)
    cheats_relocated_parser = subparsers.add_parser(
        "cheats-relocated",
        help="run the guest at its manifest's 0x08810000 with cheats on: every cheat is refused",
    )
    cheats_relocated_parser.add_argument("--build-dir", type=Path, required=True)
    generate_direct_parser = subparsers.add_parser(
        "generate-direct", help="write the direct save state guest (#2146)")
    generate_direct_parser.add_argument("--out-dir", type=Path, required=True)
    direct_state_parser = subparsers.add_parser(
        "direct-state",
        help="save the running direct-state guest, load it in a fresh run and compare both with an uninterrupted run",
    )
    direct_state_parser.add_argument("--build-dir", type=Path, required=True)
    direct_state_parser.add_argument("--plain-build-dir", type=Path,
                                     help="a display-smoke build, which has no resume points")
    savestate_parser = subparsers.add_parser(
        "savestate",
        help="save a state mid-run, load it in a fresh run, and compare both with an uninterrupted run",
    )
    savestate_parser.add_argument("--build-dir", type=Path, required=True)
    cheats_windowed_parser = subparsers.add_parser(
        "cheats-windowed",
        help="run the base-0 guest with cheats on in windows that cannot show the cheats marker",
    )
    cheats_windowed_parser.add_argument("--build-dir", type=Path, required=True)
    timing_package_parser = subparsers.add_parser(
        "timing-package",
        help="run the guest built with a timing package: on, it is refused the checkpoint and stamped",
    )
    timing_package_parser.add_argument("--build-dir", type=Path, required=True)
    twin_title_parser = subparsers.add_parser(
        "twin-refusal-title", help="write the C guest the twin-refusal title links in place of the recompiled one",
    )
    twin_title_parser.add_argument("--out", type=Path, required=True)
    twin_refusal_parser = subparsers.add_parser(
        "twin-refusal",
        help="run the twin-refusal title with the twin asked for and its allocation refused",
    )
    twin_refusal_parser.add_argument("--build-dir", type=Path, required=True)
    display_title_parser = subparsers.add_parser(
        "display-refusal-title",
        help="write the C guest the display-refusal title links in place of the recompiled one",
    )
    display_title_parser.add_argument("--out", type=Path, required=True)
    display_refusal_parser = subparsers.add_parser(
        "display-refusal",
        help="start the display-refusal title in a window whose surface format list never settles",
    )
    display_refusal_parser.add_argument("--build-dir", type=Path, required=True)
    scene_title_parser = subparsers.add_parser(
        "ge-scene-title", help="write the C guest the GE scene title links in place of the recompiled one",
    )
    scene_title_parser.add_argument("--out", type=Path, required=True)
    glyph_scene_parser = subparsers.add_parser(
        "glyph-scene",
        help="run the GE scene title's text with glyphs=on and without: only the picture may change",
    )
    glyph_scene_parser.add_argument("--build-dir", type=Path, required=True)
    movie_scene_parser = subparsers.add_parser(
        "movie-scene",
        help="run the GE scene title's movies with the movie upscaler off and on: only the shown picture may change",
    )
    movie_scene_parser.add_argument("--build-dir", type=Path, required=True)
    movie_mutant_parser = subparsers.add_parser(
        "movie-scene-mutant", help="run the movie scenes on a renderer that never matches a decoded picture: each must fail",
    )
    movie_mutant_parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args(argv)
    if args.command == "run" and args.offscreen and not args.gui:
        run_parser.error("--offscreen requires --gui")
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        if args.command == "generate":
            return generate(args.out_dir, frames=args.frames, double_buffer=args.double_buffer,
                            with_timing_package=args.timing_package)
        if args.command == "verify":
            return verify(args.build_dir)
        if args.command == "run":
            return run(args.build_dir, gui=args.gui, offscreen=args.offscreen,
                       texdump_refused=args.offscreen)
        if args.command == "vramdump":
            return run_vramdump(args.build_dir)
        if args.command == "flight":
            return flight_smoke(args.build_dir)
        if args.command == "videorec":
            return videorec_smoke(args.build_dir, args.fake_ffmpeg, in_place=args.in_place, mapped=args.mapped)
        if args.command == "fsr1":
            return fsr1_smoke(args.build_dir)
        if args.command == "anime4k":
            return anime4k_smoke(args.build_dir)
        if args.command == "run-player":
            return run_player(args.build_dir)
        if args.command == "quit":
            return run_quit(args.build_dir)
        if args.command == "cheats-base0":
            return cheats_base0(args.build_dir)
        if args.command == "cheats-relocated":
            return cheats_relocated(args.build_dir)
        if args.command == "savestate":
            return savestate_smoke(args.build_dir)
        if args.command == "generate-direct":
            return generate_direct(args.out_dir)
        if args.command == "direct-state":
            return direct_state_smoke(args.build_dir, args.plain_build_dir)
        if args.command == "cheats-windowed":
            return cheats_windowed(args.build_dir)
        if args.command == "timing-package":
            return timing_package_smoke(args.build_dir)
        if args.command == "twin-refusal-title":
            return twin_refusal_title(args.out)
        if args.command == "twin-refusal":
            return twin_refusal(args.build_dir)
        if args.command == "display-refusal-title":
            return display_refusal_title(args.out)
        if args.command == "display-refusal":
            return display_refusal(args.build_dir)
        if args.command == "ge-scene-title":
            return ge_scene_title(args.out)
        if args.command == "glyph-scene":
            return glyph_scene(args.build_dir)
        if args.command == "movie-scene":
            return movie_scene(args.build_dir)
        if args.command == "movie-scene-mutant":
            return movie_scene_mutant(args.build_dir)
        raise AssertionError(f"unhandled command {args.command}")
    except (OSError, RuntimeError, ValueError, KeyError, json.JSONDecodeError) as error:
        sys.stderr.write(f"DISPLAY_SMOKE_{args.command.upper()} status=FAIL: {error}\n")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
