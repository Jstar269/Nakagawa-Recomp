# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors, 2026-08-10.
# See NOTICE.md for upstream lineage and modification provenance.

# Function-boundary analyzer for PSP ELF/PRX modules (Phase 2).
#
# Discovers function entry points without using the symbol table, by combining:
#   - the ELF entry point and the module's start/stop exports,
#   - direct-call targets (jal) found while tracing reachable instructions,
#   - constructor/destructor pointer arrays (.ctors/.dtors),
#   - function-pointer tables in read-only/data sections (pointers into code),
#   - recursive descent from each entry to bound the function and find more calls.
#
# When the module has a symbol table (the homebrew does), it reports recall against the
# STT_FUNC symbols. It also emits a TOML function inventory.
#
# Usage: analyze.py <elf> [--toml out.toml] [--quiet]

import argparse
import bisect
import os
import struct
import sys

import tomllib

from elf_bounds import MAX_ELF_FILE_BYTES, validate_elf32_envelope
from analyze_cfg import (  # noqa: F401  (re-exported: codegen, tests and tools use analyze.<name>)
    CFG_SCHEMA_VERSION,
    CFG_SUCCESSOR_CLASSIFICATIONS,
    CanonicalCfgState,
    REGIMM_BRANCH_RT,
    STATIC_COVERAGE_SCHEMA_VERSION,
    UINT32_END_MAX,
    _CFG_DETAIL_IDS,
    _CFG_DETAIL_NAMES,
    _CFG_KIND_IDS,
    _CFG_KIND_NAMES,
    _CFG_NONE,
    _CFG_REASON_BITS,
    _CFG_REASON_NAMES,
    _cfg_address_comparable,
    _cfg_branch_likely,
    _cfg_control_transfer,
    _cfg_field,
    _cfg_is_eret,
    _cfg_normalize_ranges,
    _cfg_opcode_identity,
    _cfg_ranges_for,
    _cfg_section_blob,
    _cfg_successor_classifications,
    canonical_cfg_gate,
    canonical_cfg_json,
    canonical_cfg_report,
    canonical_cfg_state,
    canonical_cfg_summary,
    cfg_compatibility_findings,
    section_bytes,
    static_coverage,
    verify_canonical_cfg_report,
    verify_canonical_cfg_state,
)

# Input classes supported by the Prx rebase/relocate path. Only genuinely
# relocatable images are routed there: PSP PRX-format ELFs (ET_SCE_PRX),
# relocatable ELFs (ET_REL), and executables that still carry relocation
# sections (SHT_RELA/SHT_REL, or the PSP types SHT_PSP_RELA/SHT_PSP_REL --
# e.g. the -Wl,-q PSPDEV ET_EXEC form, whose link-time addresses are
# 0-based and must be rebased). Ordinary ET_EXEC/ET_DYN ELFs without
# relocation sections at a nonzero base are handled as-is: their sections
# already carry concrete addresses.
ET_REL = 1
ET_EXEC = 2
ET_SCE_PRX = 0xFFA0
SHT_RELA = 4
SHT_REL = 9
SHT_PSP_RELA = 0x700000A0
SHT_PSP_REL = 0x700000A1

# SceModuleInfo: u16 attribute, u16 version, char name[28], then gp, ent_top,
# ent_end, stub_top, stub_end (five u32 words).
MODULE_INFO_SIZE = 52
MODULE_INFO_NAME_BYTES = 28
# Bit 31 of the first loadable segment's p_paddr marks a kernel-mode module;
# the remaining bits are the SceModuleInfo file offset.
PSP_MODULE_INFO_KERNEL_BIT = 0x80000000
# PspModuleInfoAttr bits PSPSDK pspmoduleinfo.h documents: NO_STOP (0x0001),
# SINGLE_LOAD (0x0002), SINGLE_START (0x0004) and KERNEL (0x1000).
PSP_MODULE_INFO_ATTRIBUTES = 0x1007
# Shortest library records, in 32-bit words: a SceLibraryEntryTable carries a
# name, version/attribute, length/counts and its entry-table pointer; a
# SceLibraryStubTable adds the NID-table and stub-table pointers.
LIBRARY_ENTRY_MIN_WORDS = 4
LIBRARY_STUB_MIN_WORDS = 5


def _file_backed_guest_span(segments, start, end):
    """True when [start, end) is empty (0, 0) or inside one PT_LOAD's file bytes."""
    if start == 0 and end == 0:
        return True
    if end < start or end > 0x100000000:
        return False
    return any(
        segment["type"] == 1
        and segment["vaddr"] <= start
        and end <= segment["vaddr"] + segment["filesz"]
        and segment["vaddr"] + segment["filesz"] <= 0x100000000
        for segment in segments
    )


def _decode_module_info(segments, seg_data, o):
    """Decode a candidate SceModuleInfo at ``seg_data[o:]`` or return None.

    A record is structurally valid when its name is a non-empty, terminated,
    printable-ASCII string, and its export and import table spans are either
    empty or word-aligned and fully file-backed.
    """
    if o < 0 or o + MODULE_INFO_SIZE > len(seg_data):
        return None
    name_bytes = seg_data[o + 4:o + 4 + MODULE_INFO_NAME_BYTES]
    name_len = name_bytes.find(b"\x00")
    if name_len <= 0 or not all(32 <= c < 127 for c in name_bytes[:name_len]):
        return None
    attribute = struct.unpack_from("<H", seg_data, o)[0]
    gp, ent, entend, stub, stubend = struct.unpack("<5I", seg_data[o + 32:o + 52])
    if ent % 4 or stub % 4:
        return None
    if not (_file_backed_guest_span(segments, ent, entend)
            and _file_backed_guest_span(segments, stub, stubend)):
        return None
    return dict(name=name_bytes[:name_len].decode("ascii"),
                name_padded=not any(name_bytes[name_len:]), attribute=attribute, gp=gp,
                ent=ent, entend=entend, stub=stub, stubend=stubend)


def _file_bytes(segments, data, start, end):
    """File bytes backing guest span [start, end) inside one PT_LOAD, or None."""
    for segment in segments:
        if (segment["type"] == 1 and segment["vaddr"] <= start
                and end <= segment["vaddr"] + segment["filesz"]):
            off = segment["off"] + (start - segment["vaddr"])
            return data[off:off + (end - start)]
    return None


def _library_table_walks(segments, data, top, end, min_words):
    """True when [top, end) splits exactly into library records.

    Each record's length byte (offset 8, in words) must be at least
    ``min_words`` and the last record must end exactly at ``end``. An empty
    span is a table without records.
    """
    if top == end:
        return True
    blob = _file_bytes(segments, data, top, end)
    if blob is None:
        return False
    pos = 0
    while pos < len(blob):
        if pos + 12 > len(blob) or blob[pos + 8] < min_words:
            return False
        pos += blob[pos + 8] * 4
    return pos == len(blob)


def _module_info_is_consistent(segments, data, record):
    """True when a decoded SceModuleInfo proves its own internal consistency.

    The name is NUL-padded to the end of its field, the attribute uses only
    documented PspModuleInfoAttr bits, and the export and import spans split
    exactly into whole library records, at least one of them non-empty. gp is
    deliberately not a criterion: a module built without $gp-relative data
    carries gp == 0, and short module names are legal too.
    """
    if not record["name_padded"] or record["attribute"] & ~PSP_MODULE_INFO_ATTRIBUTES:
        return False
    ent, entend = record["ent"], record["entend"]
    stub, stubend = record["stub"], record["stubend"]
    if ent == entend and stub == stubend:
        return False
    return (_library_table_walks(segments, data, ent, entend, LIBRARY_ENTRY_MIN_WORDS)
            and _library_table_walks(segments, data, stub, stubend, LIBRARY_STUB_MIN_WORDS))


def _module_info_from_load_paddr(segments, code_seg, seg_data, load_paddr):
    """Locate SceModuleInfo through the PSP executable convention.

    The PSP loader finds a module's SceModuleInfo through the first loadable
    segment: its p_paddr, with the kernel-mode bit masked off, is the record's
    file offset (docs/cleanroom/PRX_LOADER_SPEC.md section 3.4). Return
    ``(offset in code_seg, ent, entend, stub, stubend)`` when that offset lies
    inside the code segment's file bytes and decodes to a structurally valid
    record; otherwise None (for example a toolchain ELF whose p_paddr simply
    repeats p_vaddr). This is the loader's own designation, so the record only
    has to decode; the internal-consistency proof is for the fallback scan.
    """
    if not load_paddr:
        return None
    file_off = load_paddr & ~PSP_MODULE_INFO_KERNEL_BIT & 0xFFFFFFFF
    o = file_off - code_seg["off"]
    record = _decode_module_info(segments, seg_data, o)
    if record is None:
        return None
    return o, record["ent"], record["entend"], record["stub"], record["stubend"]


def _scan_module_info(segments, data, seg_data):
    """Fallback: the first internally consistent SceModuleInfo in the code segment.

    Used only when p_paddr does not name a valid record. Without the loader's
    designation a candidate must prove itself (_module_info_is_consistent), so
    a printable string followed by plausible pointers is not taken for the
    record, while real records with gp == 0 or short names are still found.
    """
    for o in range(0, len(seg_data) - MODULE_INFO_SIZE + 1, 4):
        record = _decode_module_info(segments, seg_data, o)
        if record is None or not _module_info_is_consistent(segments, data, record):
            continue
        return o, record["ent"], record["entend"], record["stub"], record["stubend"]
    return None


# Metrowerks CodeWarrior code overlays ("MWo3"). The game reads one whole file to a fixed
# address itself, then announces the new code with an instruction-cache invalidate; it is
# not a module and the kernel never sees it. Layout, read from the 13 overlays of one title
# and consistent across all of them: a 0x40-byte header (magic, overlay id, load address,
# text size, data size, bss size, init-array start, init-array end, then the file name),
# the text right after the header, the data after the text (the file ends there), and the
# bss after the file. The init array lies in the data and lists the constructors the game's
# loader runs after it clears the bss.
CODE_OVERLAY_MAGIC = b"MWo3"
CODE_OVERLAY_HEADER_BYTES = 0x40


class CodeOverlayLayout:
    __slots__ = ("load", "text_size", "data_size", "bss_size", "init_lo", "init_hi")

    def __init__(self, load, text_size, data_size, bss_size, init_lo, init_hi):
        self.load = load
        self.text_size = text_size
        self.data_size = data_size
        self.bss_size = bss_size
        self.init_lo = init_lo
        self.init_hi = init_hi

    @property
    def text_lo(self):
        return self.load + CODE_OVERLAY_HEADER_BYTES

    @property
    def data_lo(self):
        return self.text_lo + self.text_size

    @property
    def file_end(self):
        return self.data_lo + self.data_size

    @property
    def check_bytes(self):
        """The bytes that identify the overlay in guest memory: its header and its text.

        The data is left out, because the game writes it once the overlay runs."""
        return CODE_OVERLAY_HEADER_BYTES + self.text_size


def data_section_words(elf):
    """Every aligned word in an image's file-backed data sections (not .text or stubs).

    These are the pointers it holds; codegen hands them to a code overlay's analysis as
    entry hints, because the executable keeps the table of its overlays' entry points."""
    words = set()
    for s in elf.sections:
        if s["typ"] != 1 or not s["size"] or s.get("nm") in (".text", ".sceStub.text"):
            continue
        blob = elf.data[s["off"]:s["off"] + s["size"]]
        words.update(int.from_bytes(blob[o:o + 4], "little") for o in range(0, len(blob) - 3, 4))
    return words


# Fixed-address ELF overlays: ELF type 0xFFA8, a single PT_LOAD at its link address, no
# entry point and no module information. The game copies the segment into place itself
# and calls into it through pointers the executable holds; the kernel never loads it. One
# section covers the whole segment, so its code and its data are not told apart by the
# file: the analysis finds the code by control flow from the executable's pointers.
FIXED_OVERLAY_ELF_TYPE = 0xFFA8
FIXED_OVERLAY_HEADER_BYTES = 52


def is_fixed_overlay(data):
    """Whether a file's header (at least its first 18 bytes) names a fixed-address ELF overlay."""
    head = bytes(data[:18])
    return (len(head) == 18 and head[:6] == b"\x7fELF\x01\x01"
            and struct.unpack_from("<H", head, 16)[0] == FIXED_OVERLAY_ELF_TYPE)


def fixed_overlay_segment(data):
    """Validate a fixed-address ELF overlay; return (load, file offset, filesz, memsz).

    ValueError if malformed."""
    if not is_fixed_overlay(data):
        raise ValueError("not an ELF type 0xFFA8 overlay")
    if len(data) < FIXED_OVERLAY_HEADER_BYTES:
        raise ValueError("ELF overlay is shorter than its header")
    machine, _version, entry, phoff = struct.unpack_from("<HIII", data, 18)
    phentsize, phnum = struct.unpack_from("<HH", data, 42)
    if machine != 8 or entry != 0:
        raise ValueError("ELF overlay is not MIPS, or names an entry point")
    if phentsize != 32 or phnum != 1 or phoff + 32 > len(data):
        raise ValueError("ELF overlay does not have exactly one program header")
    p_type, offset, load, _paddr, filesz, memsz = struct.unpack_from("<6I", data, phoff)
    if p_type != 1 or filesz == 0 or memsz < filesz:
        raise ValueError("ELF overlay's program header is not one non-empty PT_LOAD")
    if load & 3 or offset + filesz > len(data) or load + memsz > 0x100000000:
        raise ValueError("ELF overlay's segment is unaligned or lies outside the file "
                         "or the 32-bit address space")
    return load, offset, filesz, memsz


def is_code_overlay(data):
    """Whether a file is a code overlay of either form (MWo3, or ELF type 0xFFA8)."""
    return bytes(data[:4]) == CODE_OVERLAY_MAGIC or is_fixed_overlay(data)


def check_code_overlay(data):
    """Validate a code overlay of either form; ValueError if malformed."""
    if is_fixed_overlay(data):
        fixed_overlay_segment(data)
    else:
        code_overlay_layout(data)


def code_overlay_layout(data):
    """Validate an MWo3 code overlay and return its CodeOverlayLayout; ValueError if malformed."""
    if bytes(data[:4]) != CODE_OVERLAY_MAGIC:
        raise ValueError("not an MWo3 code overlay")
    if len(data) < CODE_OVERLAY_HEADER_BYTES:
        raise ValueError("MWo3 overlay is shorter than its header")
    load, text_size, data_size, bss_size, init_lo, init_hi = struct.unpack_from("<6I", data, 8)
    layout = CodeOverlayLayout(load, text_size, data_size, bss_size, init_lo, init_hi)
    if load & 3 or text_size & 3 or text_size == 0:
        raise ValueError("MWo3 load address or text size is not word aligned, or the text is empty")
    if CODE_OVERLAY_HEADER_BYTES + text_size + data_size != len(data):
        raise ValueError("MWo3 header sizes do not add up to the file size")
    if layout.file_end + bss_size > 0x100000000:
        raise ValueError("MWo3 image exceeds the 32-bit address space")
    if init_lo & 3 or init_hi & 3 or not layout.data_lo <= init_lo <= init_hi <= layout.file_end:
        raise ValueError("MWo3 init array lies outside the data")
    return layout


class InvalidCodeOverlayInitTarget(ValueError):
    """A valid MWo3 header whose init array names a target outside its code."""


def code_overlay_constructor_lo(data, layout):
    """Where an MWo3 overlay's code after the data starts: its init_lo when there is none.

    Some overlays keep the constructors their init array lists after the data, right
    before the array, so the code runs from the lowest such constructor to the array.
    Every entry must name a word in the text or that span; any other target is refused
    by name here, not left to miss at dispatch. ValueError if one is invalid."""
    ctor_lo = layout.init_lo
    for slot in range(layout.init_lo, layout.init_hi, 4):
        target, = struct.unpack_from("<I", data, slot - layout.load)
        if target & 3 or not layout.text_lo <= target < layout.init_lo:
            raise InvalidCodeOverlayInitTarget(
                f"MWo3 invalid init-array target 0x{target:08x} at 0x{slot:08x}"
            )
        if target >= layout.data_lo:
            ctor_lo = min(ctor_lo, target)
    return ctor_lo


def code_overlay_elf(data):
    """A fixed-address ELF32 image of an MWo3 overlay, for the analyzer and code generator.

    One PT_LOAD maps the whole file at its load address (bss included), and the sections
    name the text, data, init array and bss, so the analysis treats the overlay exactly as
    it treats a fixed-address module. When the init array names constructors beyond the
    declared text, a second .text section runs from the lowest such address to the init
    array. The init array and data pointer tables seed functions. Nothing is relocated.

    A fixed-address ELF overlay (ELF type 0xFFA8) becomes the same kind of image, with its
    one segment named .text: nothing in the file separates its code from its data, so the
    analysis finds the code by control flow from the pointers the executable holds, and
    codegen grants execution authority only over the code it found."""
    if is_fixed_overlay(data):
        load, offset, filesz, memsz = fixed_overlay_segment(data)
        segment = bytes(data[offset:offset + filesz])
        sections = [(b".text", 1, 0x6, load, 0, filesz)]
        if memsz > filesz:
            sections.append((b".bss", 8, 0x3, load + filesz, None, memsz - filesz))
        return _fixed_address_elf(load, segment, memsz, sections)
    layout = code_overlay_layout(data)
    ctor_lo = code_overlay_constructor_lo(data, layout)
    sections = [(b".text", 1, 0x6, layout.text_lo, CODE_OVERLAY_HEADER_BYTES, layout.text_size)]
    data_spans = [(layout.data_lo, layout.file_end)]
    if ctor_lo < layout.init_lo:
        sections.append((b".text", 1, 0x6, ctor_lo, ctor_lo - layout.load,
                         layout.init_lo - ctor_lo))
        data_spans = [(layout.data_lo, ctor_lo), (layout.init_lo, layout.file_end)]
    for lo, hi in data_spans:
        if lo < hi:
            sections.append((b".data", 1, 0x3, lo, lo - layout.load, hi - lo))
    if layout.init_hi > layout.init_lo:
        sections.append((b".init_array", 14, 0x3, layout.init_lo, layout.init_lo - layout.load,
                         layout.init_hi - layout.init_lo))
    if layout.bss_size:
        sections.append((b".bss", 8, 0x3, layout.file_end, None, layout.bss_size))
    return _fixed_address_elf(layout.load, data, len(data) + layout.bss_size, sections)


def _fixed_address_elf(load, image, memsz, sections):
    """An ELF32 executable that maps ``image`` at ``load`` (one PT_LOAD of ``memsz`` bytes).

    ``sections`` are (name, type, flags, address, offset in ``image`` or None, size); the
    names are among .text, .data, .init_array and .bss."""
    names = b"\0.text\0.data\0.init_array\0.bss\0.shstrtab\0"
    image_off = 0x60                                    # header (52) + one phdr (32), aligned
    names_off = image_off + len(image)
    shoff = (names_off + len(names) + 3) & ~3

    def name_at(text):
        return names.index(text + b"\0")

    table = [(0, 0, 0, 0, 0, 0)]
    for name, typ, flags, addr, offset, size in sections:
        table.append((name_at(name), typ, flags, addr,
                      names_off if offset is None else image_off + offset, size))
    table.append((name_at(b".shstrtab"), 3, 0, 0, names_off, len(names)))
    sections = table

    out = bytearray(shoff + 40 * len(sections))
    out[:16] = b"\x7fELF\x01\x01\x01" + bytes(9)
    struct.pack_into("<HHIIIIIHHHHHH", out, 16, 2, 8, 1, 0, 52, shoff, 0,
                     52, 32, 1, 40, len(sections), len(sections) - 1)
    struct.pack_into("<8I", out, 52, 1, image_off, load, 0, len(image), memsz, 7, 4)
    out[image_off:image_off + len(image)] = image
    out[names_off:names_off + len(names)] = names
    for index, (name, typ, flags, addr, off, size) in enumerate(sections):
        struct.pack_into("<10I", out, shoff + 40 * index, name, typ, flags, addr, off, size,
                         0, 0, 4 if typ else 0, 0)
    return bytes(out)


class Elf:
    def __init__(self, path, base=None, *, cheat_variant=False):
        self.cheat_variant = cheat_variant
        memory_input = isinstance(path, (bytes, bytearray, memoryview))
        input_label = "<ELF memory buffer>" if memory_input else path
        if memory_input:
            self.data = bytes(path)
        else:
            with open(path, "rb") as source:
                self.data = source.read(MAX_ELF_FILE_BYTES + 1)
        if len(self.data) > MAX_ELF_FILE_BYTES:
            raise ValueError(f"{input_label}: ELF file exceeds the 256 MiB input bound")
        if is_code_overlay(self.data):
            # A code overlay is read through its fixed-address image (code_overlay_elf).
            if base is not None:
                raise ValueError(f"{input_label}: a code overlay loads only at its own address")
            self.data = code_overlay_elf(self.data)
        self.base = base
        d = self.data
        self.reloc = None
        self.relocated_words = None  # _relocated_words
        envelope = validate_elf32_envelope(d, input_label)
        # Section-table defects the PSP loader never sees (tools/elf_bounds.py); the
        # package route reports them as analysis diagnostics.
        self.envelope_findings = list(envelope["findings"])
        self.entry = envelope["entry"]
        self.phoff = envelope["phoff"]
        self.shoff = envelope["shoff"]
        self.phentsize = envelope["phentsize"]
        self.phnum = envelope["phnum"]
        self.shentsize = envelope["shentsize"]
        self.shnum = envelope["shnum"]
        self.shstrndx = envelope["shstrndx"]
        self.segments = [
            dict(
                type=p["type"],
                off=p["off"],
                vaddr=p["vaddr"],
                filesz=p["filesz"],
                memsz=p["memsz"],
                flags=p["flags"],
                idx=p["idx"],
            )
            for p in envelope["phdrs"]
        ]

        self.sections = []
        named_sections_available = False
        if self.shnum > 0 and self.shentsize > 0 and self.shstrndx > 0:
            shstr = envelope["shdrs"][self.shstrndx]
            section_names = d[shstr["off"] : shstr["off"] + shstr["size"]]
            # A section table whose string table names no code section (e.g. a
            # decrypted executable with an emptied .shstrtab) carries no usable
            # layout; reconstruct from PT_LOAD instead.
            named_sections_available = (b".text\x00" in section_names
                                        or b".sceStub.text\x00" in section_names)
        if named_sections_available:
            for section in envelope["shdrs"]:
                name, typ, flags, addr, off, size, link, info, _align, entsz = (
                    section["name"], section["typ"], section["flags"], section["addr"],
                    section["off"], section["size"], section["link"], section["info"],
                    section["align"], section["entsz"],
                )
                self.sections.append(dict(name=name, typ=typ, flags=flags, addr=addr,
                                          off=off, size=size, link=link, info=info, entsz=entsz))
            shstr = self.sections[self.shstrndx]
            for s in self.sections:
                e = shstr["off"] + s["name"]
                s["nm"] = d[e:d.find(b"\x00", e)].decode("ascii", "replace")
        else:
            # Reconstruct sections for stripped PRX
            for seg in self.segments:
                if seg["type"] == 1 and seg["filesz"] > 0:  # PT_LOAD
                    if seg["flags"] & 1:  # Executable
                        self.sections.append(dict(name=0, typ=1, flags=seg["flags"], addr=seg["vaddr"],
                                                  off=seg["off"], size=seg["filesz"], link=0, info=0, entsz=0, nm=".text"))
                    else:  # Data
                        self.sections.append(dict(name=0, typ=1, flags=seg["flags"], addr=seg["vaddr"],
                                                  off=seg["off"], size=seg["filesz"], link=0, info=0, entsz=0, nm=".data"))
            # Locate SceModuleInfo in the first executable PT_LOAD segment.
            code_seg = next((s for s in self.segments if s["type"] == 1 and (s["flags"] & 1)), None)
            if code_seg:
                seg_data = d[code_seg["off"] : code_seg["off"] + code_seg["filesz"]]
                load_paddr = next(
                    (p["paddr"] for p in envelope["phdrs"] if p["type"] == 1), None)
                record = _module_info_from_load_paddr(self.segments, code_seg, seg_data, load_paddr)
                if record is None:
                    record = _scan_module_info(self.segments, d, seg_data)
                if record is not None:
                    self._add_module_metadata_sections(code_seg, *record)

        # PRX (ET_SCE_PRX = 0xFFA0), relocatable (ET_REL), and relocation-bearing
        # ELFs (e.g. the -Wl,-q PSPDEV ET_EXEC form): rebase to `base` and apply
        # the PSP relocations, so the code has concrete addresses. Non-PRX
        # classes are only rebased at a nonzero base (a zero base carries no
        # rebase work and matches the legacy HST-style input handling).
        # Ordinary ET_EXEC/ET_DYN ELFs without relocation sections keep their
        # as-is addressing. After this, read_at_vaddr serves the relocated
        # image and section/segment addresses are in the rebased space.
        e_type = struct.unpack("<H", d[16:18])[0]
        has_reloc_sections = any(
            s["typ"] in (SHT_RELA, SHT_REL, SHT_PSP_RELA, SHT_PSP_REL)
            for s in self.sections
        )
        # A fixed-address ET_EXEC whose base names its lowest PT_LOAD address is
        # already at its guest addresses, the rule prxload's flat image applies
        # (_image_address_bias). Retail executables keep empty .rel.* sections,
        # which made the analyzer rebase such an image a second time and read
        # its module info from an unmapped address.
        fixed_exec_at_base = e_type == 2 and base is not None and base != 0 and any(
            s["type"] == 1 for s in self.segments
        ) and min(s["vaddr"] for s in self.segments if s["type"] == 1) == base
        if base is not None and not fixed_exec_at_base and (
            e_type == ET_SCE_PRX or (base != 0 and (e_type == ET_REL or has_reloc_sections))
        ):
            from prxload import Prx
            prx = Prx(self.data if memory_input else path, base)
            prx.relocate()
            self.reloc = prx
            if e_type == ET_SCE_PRX and prx.relocated:
                self.relocated_words = prx.relocated
            self.entry = (self.entry + base) & 0xFFFFFFFF
            for s in self.sections:
                s["addr"] += base
            for s in self.segments:
                s["vaddr"] += base

    def _add_module_metadata_sections(self, code_seg, o, ent, entend, stub, stubend):
        """Expose a located SceModuleInfo and the tables it names as sections.

        ``o`` is the record's offset inside ``code_seg``. Everything before the
        first metadata table is code (.text and .sceStub.text); everything after
        the last one is read-only data.
        """
        module_info_offset = code_seg["vaddr"] + o
        self.sections.append(dict(name=0, typ=1, flags=2, addr=module_info_offset,
                                  off=code_seg["off"] + o, size=52, link=0, info=0, entsz=0, nm=".rodata.sceModuleInfo"))
        if stubend > stub:
            stub_off = -1
            for s in self.segments:
                if s["vaddr"] <= stub < s["vaddr"] + s["memsz"]:
                    stub_off = s["off"] + (stub - s["vaddr"])
                    break
            if stub_off != -1:
                self.sections.append(dict(name=0, typ=1, flags=6, addr=stub,
                                          off=stub_off, size=stubend - stub, link=0, info=0, entsz=0, nm=".lib.stub"))
        if entend > ent:
            ent_off = -1
            for s in self.segments:
                if s["vaddr"] <= ent < s["vaddr"] + s["memsz"]:
                    ent_off = s["off"] + (ent - s["vaddr"])
                    break
            if ent_off != -1:
                self.sections.append(dict(name=0, typ=1, flags=2, addr=ent,
                                          off=ent_off, size=entend - ent, link=0, info=0, entsz=0, nm=".lib.ent"))

        meta_start = module_info_offset
        if entend > ent and code_seg["vaddr"] <= ent < code_seg["vaddr"] + code_seg["memsz"]:
            meta_start = min(meta_start, ent)
        if stubend > stub and code_seg["vaddr"] <= stub < code_seg["vaddr"] + code_seg["memsz"]:
            meta_start = min(meta_start, stub)
        text_sec = next((s for s in self.sections if s.get("nm") == ".text"), None)
        if text_sec:
            text_sec["size"] = meta_start - text_sec["addr"]
        # Everything in the code segment after the module metadata is
        # read-only data (.rodata.sceResident/.sceNid/.rodata): switch
        # jump tables and function-pointer tables live there, so expose
        # it as .rodata for the data-pointer scan.
        meta_end = module_info_offset + 52
        if entend > ent and code_seg["vaddr"] <= ent < code_seg["vaddr"] + code_seg["memsz"]:
            meta_end = max(meta_end, entend)
        if stubend > stub and code_seg["vaddr"] <= stub < code_seg["vaddr"] + code_seg["memsz"]:
            meta_end = max(meta_end, stubend)
        seg_end = code_seg["vaddr"] + code_seg["filesz"]
        if meta_end < seg_end:
            self.sections.append(dict(name=0, typ=1, flags=2, addr=meta_end,
                                      off=code_seg["off"] + (meta_end - code_seg["vaddr"]),
                                      size=seg_end - meta_end, link=0, info=0, entsz=0,
                                      nm=".rodata"))

    def sec(self, name):
        return next((s for s in self.sections if s.get("nm") == name), None)

    def read_mapped_span(self, vaddr, n):
        """The ``n`` bytes at ``vaddr`` when one mapped span holds all of them, else None.

        read_at_vaddr only places the start: it serves file bytes from there on, which can
        run past the segment's file image. Table parsers that bound a guest-supplied span
        read through this instead (the relocated image for a PRX, else one PT_LOAD's file
        bytes).
        """
        if type(vaddr) is not int or type(n) is not int or vaddr < 0 or n < 0 or vaddr + n > 0x100000000:
            return None
        if self.reloc is not None:
            lo, hi = self.reloc.lo, self.reloc.lo + len(self.reloc.mem)
            spans = ((lo, hi),)
        else:
            spans = tuple((seg["vaddr"], seg["vaddr"] + seg["filesz"]) for seg in self.segments if seg["type"] == 1)
        for lo, hi in spans:
            if lo <= vaddr and vaddr + n <= hi:
                if n == 0:
                    return b""
                blob = self.read_at_vaddr(vaddr, n)
                return blob if blob is not None and len(blob) == n else None
        return None

    def read_at_vaddr(self, vaddr, n):
        if n < 0:
            return None
        # For a relocated PRX, serve the rebased+relocated image directly.
        if self.reloc is not None:
            image_end = self.reloc.lo + len(self.reloc.mem)
            if self.reloc.lo <= vaddr < image_end:
                o = vaddr - self.reloc.lo
                return bytes(self.reloc.mem[o:min(o + n, len(self.reloc.mem))])
            return None
        # Otherwise read from the loaded image via PT_LOAD program headers. Sections are not
        # used here because non-code allocated sections (.reginfo, .MIPS.abiflags) can share a
        # vaddr with .text and would otherwise shadow the real instruction bytes. The PT_LOAD
        # spans are taken once, in program-header order, so the first match is unchanged;
        # codegen reads millions of instruction words through here.
        loads = getattr(self, "_load_spans", None)
        if loads is None:
            loads = self._load_spans = tuple(
                (seg["vaddr"], seg["vaddr"] + seg["filesz"], seg["off"])
                for seg in self.segments if seg["type"] == 1
            )
        for lo, hi, off in loads:
            if lo <= vaddr < hi:
                start = off + (vaddr - lo)
                return self.data[start:start + min(n, hi - vaddr)]
        return None

    def func_symbols(self):
        symtab, strtab = self.sec(".symtab"), self.sec(".strtab")
        if not symtab or not strtab:
            return None
        d = self.data
        size, entry_size, offset = symtab["size"], symtab["entsz"], symtab["off"]
        if (entry_size < 16 or size < 0 or size % entry_size
                or offset < 0 or offset > len(d) - size):
            return None
        out = set()
        for i in range(size // entry_size):
            o = offset + i * entry_size
            st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", d, o)
            if (st_info & 0xF) == 2 and st_value != 0:  # STT_FUNC
                out.add(st_value)
        return out


EXTRA_SPAN_ENV = "TITLE_EXTRA_SPANS"


def parse_extra_spans(text, source=EXTRA_SPAN_ENV):
    """Parse colon-separated lo,hi pairs in guest address order.

    An empty/whitespace-only string means *no* extra span. `source` only names the
    origin in error messages (an environment variable or a command-line option), so
    a malformed value fails closed with an actionable message instead of silently
    analyzing the wrong address range.
    """
    if text is None:
        return None
    text = text.strip()
    if not text:
        return None
    spans = []
    for pair in text.split(":"):
        lo, hi = _extra_span(pair, source)
        if spans and lo < spans[-1][1]:
            raise RuntimeError(f"{source} spans must be ordered and disjoint")
        spans.append((lo, hi))
    return spans


def _extra_span(text, source):
    parts = [part.strip() for part in text.split(",")]
    if len(parts) != 2:
        raise RuntimeError("%s must look like 'lo,hi' (got %r)" % (source, text))
    try:
        lo, hi = (int(part, 0) for part in parts)
    except ValueError as exc:
        raise RuntimeError(
            "%s must contain numeric addresses (got %r)" % (source, text)
        ) from exc
    if lo < 0 or hi < 0:
        raise RuntimeError("%s must not contain negative addresses (got %r)" % (source, text))
    if hi <= lo:
        raise RuntimeError("%s requires hi > lo (got %r)" % (source, text))
    if hi > UINT32_END_MAX:
        raise RuntimeError("%s exceeds the 32-bit guest address space (got %r)" % (source, text))
    return lo, hi


def analyzer_span_from_env(environ=None):
    """Return the explicit extra executable span the caller put in the environment.

    This is the *only* place a span may enter from ambient process state, and it is
    called exclusively from CLI entry points for the primary image. Library callers
    (`exec_ranges`, `analyze`) never consult the environment, so an inherited value
    cannot leak into a rebased extra guest module analyzed in the same process.

    TITLE_EXTRA_SPANS is the sole authority. Retired environment aliases are ignored,
    so stale process state cannot affect a generic build whether TITLE is absent or
    explicitly empty.
    """
    if environ is None:
        environ = os.environ
    if EXTRA_SPAN_ENV in environ:
        return parse_extra_spans(environ.get(EXTRA_SPAN_ENV), EXTRA_SPAN_ENV)
    return None


def resolve_extra_spans(cli_text, environ=None, source="--extra-span"):
    """Resolve the effective span from an explicit option plus the environment.

    An explicit option wins, but a *conflicting* environment value fails closed
    rather than letting the two disagree silently about what was analyzed.
    """
    from_cli = parse_extra_spans(cli_text, source)
    from_env = analyzer_span_from_env(environ)
    if from_cli is None:
        return from_env
    if from_env is not None and from_env != from_cli:
        raise RuntimeError(
            "%s=%r conflicts with %s=%r" % (source, cli_text, EXTRA_SPAN_ENV, from_env)
        )
    return from_cli


def exec_ranges(elf, extra_spans=None):
    # Build the executable address ranges from the section table, restricted to actual code
    # sections. PSP PRX ELFs declare almost every section with SHF_EXECINSTR (the loader
    # maps the whole module flat with WAX), so a naive flag check still treats .data/.rodata
    # tables as code -- the analyzer then sees fake "functions" at every data word and the
    # codegen emits thousands of bogus stubs in .data. Use the section *name* as the source
    # of truth: only .text and its siblings are recompiled. .lib.ent / .lib.stub are linker
    # bookkeeping (import tables / module stubs), filled in by the loader at runtime -- never
    # to be recompiled. .rodata.* / .data are data sections; their word content merely looks
    # like MIPS to a naive decoder.
    spans = []
    for s in elf.sections:
        if s["typ"] != 1:  # only PROGBITS
            continue
        name = s.get("nm")
        if name is None:
            if elf.shnum > 0 and elf.shentsize > 0:
                shstr = elf.sections[elf.shstrndx]
                name = elf.data[shstr["off"] + s["name"]: elf.data.find(b"\x00", shstr["off"] + s["name"])].decode("ascii", "replace")
            else:
                continue
        # Real code is .text and PSP-specific .sceStub.text sections. Everything else
        # (.lib.*, .rodata.*, .data, etc.) is data/linker bookkeeping.
        if name != ".text" and name != ".sceStub.text":
            continue
        if s["addr"] is None or s["size"] is None or s["size"] <= 0:
            continue
        spans.append((s["addr"], s["addr"] + s["size"]))
    # Extra code spans that live outside the section table are *caller-supplied title
    # configuration*, never a built-in default. They are guest addresses. A base-zero
    # image and a fixed-address executable (one GAME_BASE does not move) are analyzed at
    # those addresses. Only a cheat build explicitly names caves in the loaded image.
    if extra_spans:
        if elf.cheat_variant:
            for lo, hi in extra_spans:
                if lo % 4 or hi % 4 or not any(
                    s["type"] == 1 and s["vaddr"] <= lo and hi <= s["vaddr"] + s["filesz"]
                    for s in elf.segments
                ):
                    raise RuntimeError(f"cheat span {lo:#x}..{hi:#x} needs aligned, file-backed words")
        elif elf.reloc is not None and elf.base:
            raise RuntimeError(
                "explicit extra executable spans cannot be applied to an image relocated "
                "to GAME_BASE=0x%x" % elf.base
            )
        spans.extend((lo, hi) for lo, hi in extra_spans)
    if not spans:
        return [(0, 0)]
    return merge_spans(spans, drop_empty=False)


def in_ranges(addr, ranges):
    if isinstance(ranges, _SpanIndex):
        return addr in ranges
    # A plain loop rather than any(<generator>): the same answer without building a
    # generator per call, and analysis plus codegen make millions of these calls.
    for lo, hi in ranges:
        if lo <= addr < hi:
            return True
    return False


def merge_spans(spans, *, drop_empty):
    """Merge half-open ``(lo, hi)`` spans into sorted, disjoint intervals.

    Touching spans (``lo == prev_hi``) are joined. When ``drop_empty`` is true,
    empty or inverted spans (``lo >= hi``) are dropped before merging; when
    false, they are kept unless an earlier span covers or touches ``lo``.
    """
    ordered = (
        [(lo, hi) for lo, hi in spans if lo < hi]
        if drop_empty
        else [(lo, hi) for lo, hi in spans]
    )
    if not ordered:
        return []
    ordered.sort()
    merged = []
    it = iter(ordered)
    cur_lo, cur_hi = next(it)
    for lo, hi in it:
        if lo <= cur_hi:
            if hi > cur_hi:
                cur_hi = hi
        else:
            merged.append((cur_lo, cur_hi))
            cur_lo, cur_hi = lo, hi
    merged.append((cur_lo, cur_hi))
    return merged


class _SpanIndex:
    """Membership over half-open ``(lo, hi)`` spans, answering exactly as ``in_ranges``.

    The spans are merged once into disjoint, sorted intervals, so a lookup is a
    binary search instead of a scan of every span. Empty spans (``lo >= hi``)
    can contain no address and are dropped; touching spans merge, which leaves
    the covered set of integers unchanged.
    """

    __slots__ = ("starts", "ends", "_key")

    def __init__(self, ranges):
        merged = merge_spans(ranges, drop_empty=True)
        self.starts = [lo for lo, _ in merged]
        self.ends = [hi for _, hi in merged]
        self._key = None

    def __contains__(self, addr):
        i = bisect.bisect_right(self.starts, addr) - 1
        return i >= 0 and addr < self.ends[i]

    def end_of(self, addr):
        """The end of the interval that holds ``addr``, or ``None``."""
        i = bisect.bisect_right(self.starts, addr) - 1
        return self.ends[i] if i >= 0 and addr < self.ends[i] else None


def span_index(ranges):
    """``ranges`` (a span list or a :class:`_SpanIndex`) as a :class:`_SpanIndex`.

    Membership in the index is a binary search with the same answer as
    :func:`in_ranges`. A walker that tests one address per instruction builds it
    once per walk: an image whose owned code is split into hundreds of spans (code
    reached outside the named sections becomes one span per run) otherwise pays a
    scan of every span on each test.
    """
    return ranges if isinstance(ranges, _SpanIndex) else _SpanIndex(ranges)


def span_key(ranges):
    """A hashable key for ``ranges`` (a span list or a :class:`_SpanIndex`).

    It is the merged, sorted, non-empty span tuple, so two range lists covering
    the same addresses have the same key, whichever form they arrive in. An index
    computes its key once.
    """
    index = span_index(ranges)
    if index._key is None:
        index._key = tuple(zip(index.starts, index.ends, strict=True))
    return index._key


#: Allocated sections whose name marks them as data, whatever their flags say: PSP PRX
#: images declare almost every section SHF_EXECINSTR (see exec_ranges).
DATA_SECTION_PREFIXES = (
    ".rodata", ".data", ".sdata", ".bss", ".sbss", ".lib.", ".eh_frame",
    ".gcc_except_table", ".ctors", ".dtors", ".init_array", ".fini_array",
    ".preinit_array", ".got", ".reginfo", ".MIPS.",
)
SHF_ALLOC = 0x2
SHF_EXECINSTR = 0x4


def _section_name(elf, section):
    """A section's name, read through the section-string table when the record has none."""
    name = section.get("nm")
    if name is not None:
        return name
    if elf.shnum <= 0 or elf.shentsize <= 0 or not elf.shstrndx:
        return ""
    shstr = elf.sections[elf.shstrndx]
    start = shstr["off"] + section["name"]
    end = elf.data.find(b"\x00", start, shstr["off"] + shstr["size"])
    return elf.data[start:end].decode("ascii", "replace") if end >= 0 else ""


def _data_section_spans(elf):
    """Guest spans of the allocated sections the section table names as data.

    A data section is allocated and either not SHF_EXECINSTR or named as data. Its
    bytes are data even when the PT_LOAD that maps it is executable: a fixed-address
    executable commonly maps .text, .rodata and .data with one R+X segment.
    """
    spans = []
    for section in getattr(elf, "sections", ()):
        flags = section.get("flags", 0)
        if not (flags & SHF_ALLOC) or not section.get("size") or section.get("addr") is None:
            continue
        name = _section_name(elf, section)
        if (flags & SHF_EXECINSTR) and not name.startswith(DATA_SECTION_PREFIXES):
            continue
        spans.append((section["addr"], section["addr"] + section["size"]))
    return sorted(spans)


def _file_backed_exec_ranges(elf):
    """Executable bytes that are file-backed, including bytes outside named code sections.

    The executable PT_LOAD segments, less the data sections they map. Bytes outside
    every named section (a module-start trampoline before .text, .init/.fini code)
    stay executable; a pointer into .rodata or .data is data, never a code pointer.
    """
    cached = getattr(elf, "_file_backed_exec_ranges", None)
    if cached is None:
        data_spans = _data_section_spans(elf)
        cached = []
        for segment in getattr(elf, "segments", ()):
            if segment["type"] != 1 or not (segment.get("flags", 0) & 1) or segment["filesz"] <= 0:
                continue
            pieces = [(segment["vaddr"], segment["vaddr"] + segment["filesz"])]
            for data_lo, data_hi in data_spans:
                # Keep what lies before and after this data section.
                pieces = [
                    piece
                    for lo, hi in pieces
                    for piece in ((lo, min(hi, data_lo)), (max(lo, data_hi), hi))
                    if piece[0] < piece[1]
                ]
            cached.extend(pieces)
        elf._file_backed_exec_ranges = cached
    return cached


def file_backed_exec_ranges(elf):
    """The file-backed executable PT_LOAD ranges of `elf`: the public entry other tools use.

    The list is computed once per Elf and cached on the elf object (see
    _file_backed_exec_ranges), so repeated calls return the same list without re-walking
    the segment table. Callers must not mutate it.
    """
    return _file_backed_exec_ranges(elf)


def is_padding_word(word):
    """Whether ``word`` is what fills the space after a function: a `nop`, a `break`, or the
    all-ones word of erased data."""
    return word in (0x00000000, 0xFFFFFFFF) or word & 0xFC00003F == 0x0000000D


def _padding_end(elf, address, ranges):
    """The first address from ``address`` that holds no padding word, or lies outside ``ranges``."""
    while in_ranges(address, ranges):
        raw = elf.read_at_vaddr(address, 4)
        if raw is None or len(raw) < 4 or not is_padding_word(int.from_bytes(raw, "little")):
            break
        address += 4
    return address


def ends_in_padding(elf, address, ranges):
    """Whether nothing but padding stands from ``address`` to the end of its span of ``ranges``."""
    end = span_index(ranges).end_of(address)
    if end is None:
        return False
    starts = getattr(elf, "_end_padding", None)
    if starts is None:
        starts = elf._end_padding = {}
    if end not in starts:  # read once per span: many entries may lie in one long tail
        start = end
        while (raw := elf.read_at_vaddr(start - 4, 4)) is not None and len(raw) == 4 \
                and is_padding_word(int.from_bytes(raw, "little")):
            start -= 4
        starts[end] = start
    return address >= starts[end]


def runs_on_into_code(elf, pc):
    """Whether straight-line code that runs off its section to ``pc`` runs on into code there.

    The bytes are executable (_file_backed_exec_ranges) and hold more than padding: what fills
    the space before a data section, or before the end of the segment, is no code."""
    executable = span_index(_file_backed_exec_ranges(elf))
    end = _padding_end(elf, pc, executable)
    word = elf.read_at_vaddr(end, 4) if in_ranges(end, executable) else None
    return word is not None and len(word) == 4


def leaves_named_code(elf, source, target):
    """Whether an edge from ``source`` to ``target`` leaves the named code sections (exec_ranges)."""
    named = getattr(elf, "_named_code", None)
    if named is None:  # once per image: the body walk asks for thousands of edges
        named = span_index(exec_ranges(elf) if getattr(elf, "sections", None) else ())
        elf._named_code = named
    return source in named and target not in named


def has_import_table(elf):
    """The analyzer's gate for parsing imports: a module-info section, or a stub section
    with relocations. Shared with the import-stub census so the two never disagree."""
    return elf.sec(".rodata.sceModuleInfo") is not None or (
        elf.sec(".sceStub.text") is not None and elf.reloc is not None)


def _import_stub_is_file_executable(addr, file_exec_ranges):
    """True when an import stub's two words are both file-backed executable bytes."""
    return ((addr & 3) == 0 and in_ranges(addr, file_exec_ranges)
            and in_ranges(addr + 4, file_exec_ranges))


def import_stub_placement(elf, stubs, ranges):
    """Where a guest module's import stubs lie, by its own import table (#6071).

    ``stubs`` are the stub addresses the table names and ``ranges`` the module's named code
    sections (exec_ranges). A linker may give each library its own section
    (.sceStub.text.<library>), so a section's name decides neither that a word is a stub nor
    that it is none. Returns ``(outside, spans, homeless)`` for the stubs outside ``ranges``:
    ``outside`` are those whose two words the file holds, which get a body; ``spans`` their
    words, merged, as far as they are executable (the rest keeps no interpreter authority);
    ``homeless`` is ``(address, reason)`` for each stub no body can stand for. All three are
    empty for a module whose stubs lie in its named code sections.
    """
    file_exec = _file_backed_exec_ranges(elf)
    loads = [(s["vaddr"], s["vaddr"] + s["filesz"]) for s in getattr(elf, "segments", ())
             if s["type"] == 1]
    outside, spans, homeless = [], [], []
    for a in sorted(stubs):
        if in_ranges(a, ranges):
            continue
        if a & 3:
            homeless.append((a, "its address is not a multiple of 4"))
        elif not any(lo <= a and a + 8 <= hi for lo, hi in loads):
            homeless.append((a, "it lies outside the module's file bytes"))
        else:
            outside.append(a)
            if _import_stub_is_file_executable(a, file_exec):
                spans.append((a, a + 8))
    return outside, merge_spans(spans, drop_empty=True), homeless


def _relocated_words(elf):
    """The words the PSP loader rewrites in a relocatable module, by field, or None.

    A relocatable module (ET_SCE_PRX with relocations) can load anywhere, so the loader
    writes every absolute address it holds: a code pointer in data carries a 32-bit
    relocation, a j/jal a 26-bit one and an `la` a HI16/LO16 pair. A word with no
    relocation is not an address at any load address. In such a module it is therefore
    no evidence of code: a small integer in .data that equals a .text offset of a
    zero-based module, or a j/jal word that a heuristic seed walked into, is data. None for
    every other image, whose absolute words are its addresses as they stand. The map is
    {word address: "word32" | "jump26" | "hi16" | "lo16"} (prxload.Prx.relocated).
    """
    return getattr(elf, "relocated_words", None)


def _relocated_jumps(elf):
    """The relocation map that decides j/jal evidence, or None when every jump counts.

    An unrelocated j/jal runs to its face value. A relocatable module placed at a load
    address (a nonzero base) whose own calls carry no relocation was linked for that
    address, so their face values are its addresses there. Without a load address (base
    0) such a face value cannot be told apart from an address in the executable that a
    module calls by link address, so only the relocated jumps are edges.
    """
    relocated = _relocated_words(elf)
    return None if relocated is None or getattr(elf, "base", None) else relocated


def _relocated_as(relocated, address, field):
    """True when `address` may serve as address evidence: the image is not relocatable, or
    the loader rewrites that word's `field` (see _relocated_words)."""
    return relocated is None or relocated.get(address) == field


_NAMED_POINTER_TABLE_SECTIONS = frozenset((".rodata", ".data", ".sdata", ".rodata.sceResident"))


def _data_section_code_pointers(elf, ranges, file_exec_ranges, relocated, *,
                                include_named_nonalloc=False):
    """Code pointers in allocated data sections, optionally keeping the legacy named set."""
    pointers = set()
    for section in getattr(elf, "sections", ()):
        if section.get("typ") != 1 or not section.get("size"):
            continue
        name = section.get("nm")
        allocated = bool(section.get("flags", 0) & 2)
        if name in (".text", ".sceStub.text"):
            continue
        if not allocated and not (include_named_nonalloc and name in _NAMED_POINTER_TABLE_SECTIONS):
            continue
        blob = section_bytes(elf, section)
        for offset in range(0, len(blob) - 3, 4):
            value = int.from_bytes(blob[offset:offset + 4], "little")
            target = (in_ranges(value, ranges) or
                      (allocated and in_ranges(value, file_exec_ranges)))
            if (target and (value & 3) == 0
                    and _relocated_as(relocated, section["addr"] + offset, "word32")):
                pointers.add(value)
    return pointers


#: The most words one called pointer array may hold (called_pointer_array_entries).
POINTER_ARRAY_MAX_ENTRIES = 0x10000
#: How many words of a candidate walker are read: the loop is a short leaf of its caller.
POINTER_ARRAY_WALKER_MAX_WORDS = 64
#: How many forwarding wrappers may stand between a call site and the walking loop.
POINTER_ARRAY_WALKER_MAX_DEPTH = 4
#: General registers a call may change: at, v0-v1, a0-a3, t0-t9 and ra.
_CALL_CLOBBERED_GPRS = frozenset((1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 31))
#: Opcodes that write no general register: branches (beq..bgtz and the likely forms) and
#: stores (sb..sw, swl/swr, swc1, the VFPU stores and sdc1). ``sc`` is excluded because it
#: writes its success flag to ``rt``.
_NO_GPR_WRITE_OPS = frozenset((
    0x04, 0x05, 0x06, 0x07, 0x14, 0x15, 0x16, 0x17,
    0x28, 0x29, 0x2A, 0x2B, 0x2E, 0x39, 0x3A, 0x3D, 0x3E, 0x3F,
))


def _executable_segment_spans(elf):
    """The file-backed bytes of every executable PT_LOAD: what the PSP loader maps runnable."""
    return sorted(
        (segment["vaddr"], segment["vaddr"] + segment["filesz"])
        for segment in getattr(elf, "segments", ())
        if segment["type"] == 1 and segment.get("flags", 0) & 1 and segment["filesz"] > 0
    )


def _containing_span(address, spans):
    return next((span for span in spans if span[0] <= address < span[1]), None)


def _is_pointer_array_walker(elf, entry, memo=None, depth=0):
    """True when the function at `entry` calls every word of the array [a0, a1).

    Start-up code runs C++ static constructors this way: it passes the bounds of a table
    of function pointers to a short loop that loads each word and calls it
    (`for (p = start; p < end; p++) (*p)();`). The loop is read from its own instructions,
    in address order up to the first `jr $ra`: a cursor that starts as a0 and moves by 4
    is dereferenced, and the word loaded is the target of a `jalr $ra`; the cursor steps
    by 4; it is compared with the end, a1; and a branch after the call goes back to or
    before it. The cursor and the end may sit in registers or in the function's stack
    slots, where an unoptimised build keeps them. A function that passes its own a0 and
    a1 on unchanged to a walker (`jal`) walks the array too. An instruction the reading
    does not model makes what it writes unknown, so an unfamiliar shape is not a walker.
    `memo` caches answers by entry across calls.
    """
    if memo is None:
        memo = {}
    if entry in memo:
        return memo[entry]
    if depth > POINTER_ARRAY_WALKER_MAX_DEPTH:
        return False
    memo[entry] = False  # until answered: a call cycle is not a walker
    cursor, end, element = "cursor", "end", "element"
    regs = {4: cursor, 5: end}
    slots = {}
    called_at = None
    stepped = compared = looped = forwards = False
    stop_at = entry + 4 * POINTER_ARRAY_WALKER_MAX_WORDS

    def value(reg):
        return None if reg == 0 else regs.get(reg)

    def write(reg, val):
        if reg == 0:
            return
        if val is None:
            regs.pop(reg, None)
        else:
            regs[reg] = val

    pc = entry
    pending = None  # (address after a transfer's delay slot, direct target or None, is a jump)
    while True:
        if pending is not None and pc == pending[0]:
            target, jump = pending[1], pending[2]
            pending = None
            if (target is not None and value(4) == cursor and value(5) == end
                    and _is_pointer_array_walker(elf, target, memo, depth + 1)):
                forwards = True
            if jump:
                break
            for reg in _CALL_CLOBBERED_GPRS:
                regs.pop(reg, None)
        if pc >= stop_at:
            break
        raw = elf.read_at_vaddr(pc, 4)
        if raw is None or len(raw) < 4:
            return False
        word = int.from_bytes(raw, "little")
        op, rs, rt, rd = word >> 26, (word >> 21) & 0x1F, (word >> 16) & 0x1F, (word >> 11) & 0x1F
        simm = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
        if op == 0:
            funct = word & 0x3F
            if funct == 0x08:  # jr: only `jr $ra` ends the walker, after its delay slot
                if rs != 31:
                    return False
                stop_at = pc + 8
            elif funct == 0x09:  # jalr rd, rs: the call through the loaded word
                if rd == 31 and value(rs) == element:
                    called_at = pc
                write(rd, None)
                pending = (pc + 8, None, False)
            elif funct in (0x21, 0x25) and 0 in (rs, rt):  # addu/or with $zero: a move
                write(rd, value(rs or rt))
            elif funct in (0x2A, 0x2B):  # slt/sltu
                if {value(rs), value(rt)} == {cursor, end}:
                    compared = True
                write(rd, None)
            else:
                write(rd, None)
        elif op == 0x09:  # addiu rt, rs, simm
            if rs == 29 and rt == 29:
                slots = {}  # a new frame: earlier slot offsets name other words
            elif value(rs) == cursor and simm == 4:
                stepped = True
                write(rt, cursor)
            else:
                write(rt, value(rs) if simm == 0 else None)
        elif op == 0x23:  # lw rt, simm(rs)
            if rs == 29:
                write(rt, slots.get(simm))
            else:
                write(rt, element if value(rs) == cursor and simm == 0 else None)
        elif op == 0x2B:  # sw rt, simm(rs)
            if rs == 29:
                if value(rt) is None:
                    slots.pop(simm, None)
                else:
                    slots[simm] = value(rt)
        elif op in (0x02, 0x03):  # j / jal: a call or one of the linked or tail continuations
            target = jump_target(pc, word)
            if op == 0x03:
                write(31, None)
                if is_jal_pc_read(pc, word) and _relocated_as(_relocated_jumps(elf), pc, "jump26"):
                    pc += 4
                    continue  # same body, including the slot and every subsequent word
            else:
                stop_at = pc + 8
            pending = (pc + 8, target, op == 0x02)
        elif op == 0x01 or op in _NO_GPR_WRITE_OPS:
            if op in (0x04, 0x05, 0x14, 0x15) and {value(rs), value(rt)} == {cursor, end}:
                compared = True
            if op == 0x01 and rt in REGIMM_LINK_RT:
                write(31, None)
            target = branch_target(pc, word)
            if called_at is not None and target is not None and target <= called_at < pc:
                looped = True
        elif op == 0x11 and rs in (0x00, 0x02):  # mfc1/cfc1 write rt
            write(rt, None)
        elif op != 0x11 and op not in (0x31, 0x35, 0x36):  # other GPR writers: rt or rd
            write(rt, None)
            write(rd, None)
        pc += 4
    memo[entry] = forwards or (called_at is not None and stepped and compared and looped)
    return memo[entry]


def _constant_arguments_at_calls(elf, covered, relocated):
    """Yield (target, a0, a1) for each traced direct `jal`/`j` with constant a0 and a1.

    A constant is materialised by `lui` and `addiu`/`ori` in the same straight-line run of
    traced words, the call's delay slot included. A run ends at a gap, after a control
    transfer's delay slot, and at any branch or jump target, where another path joins with
    other values. In a relocatable module each constant's low half must be a LO16 the
    loader relocates, and the call a jump that names the module (_relocated_jumps), as for
    every other address evidence.
    """
    addresses = sorted(covered)
    words = {}
    for address in addresses:
        raw = elf.read_at_vaddr(address, 4)
        if raw is not None and len(raw) == 4:
            words[address] = int.from_bytes(raw, "little")
    joins = set()
    for address, word in words.items():
        op = word >> 26
        if op == 2:
            joins.add(jump_target(address, word))
        elif op != 3:
            target = branch_target(address, word)
            if target is not None:
                joins.add(target)
    consts = {}  # reg -> (value, address of the instruction that completed it)
    pending = None  # (transfer address, call target or None)
    previous = None
    for address in addresses:
        word = words.get(address)
        if word is None or previous is None or address != previous + 4 or address in joins:
            consts = {}
            if pending is not None and address != pending[0] + 4:
                pending = None
        previous = address
        if word is None:
            continue
        op, rs, rt, rd = word >> 26, (word >> 21) & 0x1F, (word >> 16) & 0x1F, (word >> 11) & 0x1F
        if op == 0x0F:  # lui
            consts[rt] = ((word & 0xFFFF) << 16, None)
        elif op in (0x09, 0x0D) and rs in consts:  # addiu/ori on a constant
            base = consts[rs][0]
            low = (word & 0xFFFF) - (0x10000 if op == 0x09 and word & 0x8000 else 0)
            consts[rt] = (((base + low) if op == 0x09 else (base | low)) & 0xFFFFFFFF, address)
        elif op == 0 and (word & 0x3F) in (0x21, 0x25) and 0 in (rs, rt) and (rs or rt) in consts:
            consts[rd] = consts[rs or rt]
        elif op == 0:
            consts.pop(rd, None)
        elif op not in _NO_GPR_WRITE_OPS and op not in (0x01, 0x02, 0x03, 0x11, 0x31, 0x35, 0x36):
            consts.pop(rt, None)
            if op in (0x1C, 0x1F):  # SPECIAL2/SPECIAL3 forms that write rd (seb, wsbh, ...)
                consts.pop(rd, None)
        consts.pop(0, None)
        if pending is not None and address == pending[0] + 4:
            transfer, target = pending
            pending = None
            a0, a1 = consts.get(4), consts.get(5)
            if (target is not None and a0 is not None and a1 is not None
                    and _relocated_as(_relocated_jumps(elf), transfer, "jump26")
                    and all(lo is not None and _relocated_as(relocated, lo, "lo16")
                            for _, lo in (a0, a1) if relocated is not None)):
                yield target, a0[0], a1[0]
            consts = {}
            continue
        if op in (0x02, 0x03):
            if op == 0x03:
                consts.pop(31, None)  # JAL writes the link before its slot reads the arguments.
            target = None if is_jal_pc_read(address, word) else jump_target(address, word)
            pending = (address, target)
        elif (op == 0 and (word & 0x3F) in (0x08, 0x09)) or branch_target(address, word) is not None:
            pending = (address, None)


def called_pointer_array_entries(elf, covered, relocated=None):
    """Function entries in the pointer arrays that traced code passes to a walker.

    For every traced call or jump to a pointer-array walker (_is_pointer_array_walker)
    with a constant array [a0, a1), each nonzero word of the array is an entry: the
    walker calls it. An array whose words are not all aligned addresses in executable
    segment bytes (or, in a relocatable module, 32-bit relocations) is not understood
    and seeds nothing. The bytes need not be in a named code section: a section table
    that labels the constructors `.data` does not move them out of the executable
    segment the PSP runs them from.
    """
    executable = _executable_segment_spans(elf)
    walkers = {}
    entries = set()
    for target, start, end in _constant_arguments_at_calls(elf, covered, relocated):
        if (start >= end or (start | end) & 3
                or (end - start) // 4 > POINTER_ARRAY_MAX_ENTRIES):
            continue
        if not _is_pointer_array_walker(elf, target, walkers):
            continue
        blob = elf.read_at_vaddr(start, end - start)
        if blob is None or len(blob) != end - start:
            continue
        table = []
        for offset in range(0, len(blob), 4):
            word = int.from_bytes(blob[offset:offset + 4], "little")
            if word == 0:
                continue
            if ((word & 3) or not in_ranges(word, executable)
                    or not _relocated_as(relocated, start + offset, "word32")):
                table = None
                break
            table.append(word)
        if table:
            entries.update(table)
    return entries


def trace_function(elf, start, ranges, covered, calls, hc, walked=None, unrelocated=None,
                   stops=None, run_off=None):
    # Recursive descent over one function's intra-procedural control flow from `start`.
    # Adds every instruction address reached to `covered`, and every direct-call target (jal,
    # or a linking branch to a callable, #968) to `calls`. Returns newly found targets so
    # callers can extend their worklists without rescanning all prior calls. Calls return,
    # so execution continues after the delay slot; jr and j and an unconditional b end a
    # path (no fall-through), and so does a `bal` that is a jump, not a call (#3585).
    # Conditional branches fork: follow the target and continue past the delay slot.
    # A path that no transfer ends may run on past the last word of the ranges. Where code that
    # no section names follows (runs_on_into_code), the next word is a new target, as a jump's is.
    # The range membership tests below run once per traced instruction, so they use an
    # index built once per trace (same answers as in_ranges over the plain list).
    # `walked` is the set of instruction addresses that earlier traces over these same
    # ranges already expanded (analyze owns it). Expanding an address depends only on its
    # encoding and the ranges; the start exception and the `calls` stop test are the only
    # trace-dependent parts, and both can only stop an expansion that an earlier trace
    # already did or stopped. An address in `walked` therefore ends this path: the
    # covered addresses, call targets and successors it would add are already present.
    # Without the memo every start re-expands the whole shared tail it reaches: a profiled
    # run of one large executable expanded each word about 190 times. `walked=None` is the
    # uncached walk, kept so tests can pin the memoized walk against it.
    # In a relocatable module analysed without a load address (_relocated_jumps) a j/jal the
    # loader does not relocate names an address outside the module (a module linked against
    # its executable calls into it this way), so its target is no edge into this module's
    # code; the word is added to `unrelocated` when the caller passes a set.
    # `stops` are the addresses withdrawn as non-code (_non_code_entries). Each ends every
    # path, as the dispatch boundary code generation keeps there ends every body. No kept
    # body ran through one when it was withdrawn (a withdrawal spares an address a kept body
    # reaches), so this ends no path of code that stays.
    # `run_off`, when the caller passes a set, receives each end of the ranges that a path runs
    # off or comes to in the padding before it, and the end of the padding behind it. Such padding
    # may be an entry (a pointer names it, or it follows a return); a trace that starts there says
    # nothing about whether code comes to it.
    relocated = _relocated_jumps(elf)
    ranges = span_index(ranges)
    file_exec_ranges = span_index(_file_backed_exec_ranges(elf))
    stub = elf.sec(".sceStub.text")
    from_padding = ends_in_padding(elf, start, ranges)
    stack = [start]
    local = set()
    new_calls = []
    while stack:
        pc = stack.pop()
        # Stop the linear scan when it reaches a DIFFERENT high-confidence function entry
        # (a jal target / address-taken code pointer / export) -- but only when that entry
        # is a genuine function boundary. hc is built from jal targets, la-materialized
        # code pointers, and exports (internal block labels live in `noisy`), so it can
        # also contain internal switch-case/jump-table landing pads that happen to be
        # address-taken without ever being a *direct* call target. Those pads never carry
        # an o32 prologue (`addiu sp, sp, -X`) of their own; treating them as hard barriers
        # truncates the owning function's switch body. Signature-aware check: a foreign hc
        # hit only truncates when it looks like a real entry (has the sp-alloc prologue) or
        # is a known direct-call target (`calls`, populated by jal in this same pass and
        # prior functions). Anything else falls through and is traced as this function's
        # own code, exactly like the case that recovers f_0000d518 -> f_0000d530 (that
        # split target has neither trait working against it: it IS a real jal target).
        # Without this guard entirely, a function that ends by falling through into the
        # next function -- e.g. one whose last act is `jal <noreturn>` with no epilogue of
        # its own -- swallows that adjacent function and adopts ITS `jr $ra` as its own
        # terminator, dropping its real return path. The mis-split then makes every caller
        # reload s0-s7/ra from off-by-frame stack slots (callee-save corruption; see
        # docs/audit/F3E_CALLEESAVE.md, the f_0005a648 bug class). The recursive jr-ra-fold
        # below (for hoisted trailing epilogues) still runs for pc+8 addresses that are not
        # treated as boundaries here.
        while in_ranges(pc, ranges) and pc not in local:
            if walked is not None and pc in walked:
                break
            if pc != start and stops and pc in stops:
                break
            if pc != start and pc in hc:
                insn_bytes = elf.read_at_vaddr(pc, 4)
                stop = True
                if insn_bytes and len(insn_bytes) == 4:
                    insn = int.from_bytes(insn_bytes, 'little')
                    is_prologue = (insn >> 16) == 0x27BD and (insn & 0x8000)
                    if not is_prologue and pc not in calls:
                        # Internal jump-table/switch landing pad, not a real
                        # function entry: keep tracing it as part of this function.
                        stop = False
                if stop:
                    break
            local.add(pc)
            if walked is not None:
                walked.add(pc)
            covered.add(pc)
            wb = elf.read_at_vaddr(pc, 4)
            if wb is None or len(wb) < 4:
                break
            word = int.from_bytes(wb, 'little')
            op = word >> 26
            funct = word & 0x3F
            rd = (word >> 11) & 0x1F
            if word == 0x42000018:  # eret transfers through EPC and has no delay slot
                break
            if op in (2, 3) and not _relocated_as(relocated, pc, "jump26"):
                # Its target is not this module's code: a call (jal) continues past the delay
                # slot like any call, a jump (j) ends the path like a tail call.
                if unrelocated is not None:
                    unrelocated.add(pc)
                covered.add(pc + 4)
                if op == 2:
                    break
                pc += 8
                continue
            if op == 3:  # jal: direct call, returns -> continue past delay slot
                target = jump_target(pc, word)
                if not is_jal_pc_read(pc, word) and (
                    in_ranges(target, ranges) or in_ranges(target, file_exec_ranges)
                ):
                    if target not in calls:
                        calls.add(target)
                        new_calls.append(target)
                covered.add(pc + 4)
                pc += 8
                continue
            if op == 1:
                continuation = _linked_branch_continuation(elf, pc, word, ranges)
                if continuation is not None and continuation not in calls:
                    # The reached BAL and its straight-line veneer prove this computed
                    # target. It needs an entry for the veneer's ordinary TAIL dispatch.
                    calls.add(continuation)
                    new_calls.append(continuation)
            if (op == 1 and ((word >> 16) & 0x1F) in REGIMM_LINK_RT
                    and _linked_branch_is_call(elf, pc, word, ranges)):
                # bal/bgezal/bltzal (and the likely forms) to a callable: a call wearing
                # a branch encoding (#968). Its target is a function entry like a jal
                # target, never this function's interior, and both paths continue past
                # the delay slot. `bal .+8` and a frame-releasing continuation target
                # are not calls and branch below; an always-taken one of the latter
                # (`bal` over inline data) has no fall-through there (#3585).
                target = branch_target(pc, word)
                if target not in calls and (
                    in_ranges(target, ranges) or in_ranges(target, file_exec_ranges)
                ):
                    calls.add(target)
                    new_calls.append(target)
                covered.add(pc + 4)
                pc += 8
                continue
            if op == 2:  # j: tail call or local jump
                target = jump_target(pc, word)
                covered.add(pc + 4)
                if not in_ranges(target, ranges) and in_ranges(target, file_exec_ranges):
                    # A reached jump proves the same executable target as a reached jal.
                    # Trace it as a new root so only its reached words gain ownership.
                    if target not in calls:
                        calls.add(target)
                        new_calls.append(target)
                    break
                if in_ranges(target, ranges):
                    is_stub_target = stub and stub["addr"] <= target < stub["addr"] + stub["size"]
                    tb = elf.read_at_vaddr(target, 4)
                    is_prologue = False
                    if tb and len(tb) == 4:
                        tw = int.from_bytes(tb, 'little')
                        if (tw >> 16) == 0x27BD and (tw & 0x8000):
                            is_prologue = True
                    if target in hc or is_stub_target or is_prologue:
                        if target not in calls:
                            calls.add(target)
                            new_calls.append(target)
                        break
                    else:
                        stack.append(target)
                        break
                break
            if op == 0 and funct == 0x09:  # jalr: a call, or with $zero a computed tail transfer
                covered.add(pc + 4)
                if rd == 0:
                    break
                pc += 8
                continue
            if op == 0 and funct == 0x08:  # jr (return / computed): end this path
                covered.add(pc + 4)
                # If the instruction after the delay slot is also jr $ra, the
                # function has multiple return paths (e.g. a tiny comparator
                # stub merged into the same address range). Continue tracing
                # so those instructions are covered by this function rather
                # than detected as a standalone thin stub.
                nx = elf.read_at_vaddr(pc + 8, 4) if in_ranges(pc + 8, ranges) else None
                if nx and len(nx) == 4 and int.from_bytes(nx, 'little') == 0x03e00008:
                    pc += 8
                    continue
                break
            # Use the shared decoder so trace coverage follows the same VFPU/COP2
            # branch edges as the code generator and canonical CFG.
            target = branch_target(pc, word)
            if target is not None:
                if in_ranges(target, ranges):
                    stack.append(target)
                elif in_ranges(target, file_exec_ranges) and target not in calls:
                    # A reached branch proves the same executable target as a reached jump.
                    calls.add(target)
                    new_calls.append(target)
                covered.add(pc + 4)
                # Statically taken branches and a `bal` that is a jump, not a call,
                # have no fall-through after the delay slot.
                if branch_kind(word) == BRANCH_UNCOND or (
                    op == 1 and _linked_branch_is_jump(elf, pc, word, ranges)
                ):
                    break
                pc += 8
                continue
            pc += 4
        else:  # no transfer ended the path
            if not in_ranges(pc, ranges) and pc not in calls and runs_on_into_code(elf, pc):
                calls.add(pc)
                new_calls.append(pc)
        if run_off is not None and not from_padding:
            end = ranges.end_of(pc) if ends_in_padding(elf, pc, ranges) else pc
            if end not in run_off and not in_ranges(end, ranges):
                run_off.update((end, _padding_end(elf, end, file_exec_ranges)))
    return new_calls


def _is_hard_terminator(word):
    # True for instructions after which control never falls through to the next
    # slot-pair: `j`, any `jr`, unlinked `jalr $zero, $rs`, or a statically taken
    # non-linking branch. `jal`/linked `jalr`/`bal` return, so are not terminators here.
    op = word >> 26
    if op == 2:
        return True
    if op == 0:
        fn = word & 0x3F
        if fn == 0x08:  # jr rs
            return True
        if fn == 0x09 and ((word >> 11) & 0x1F) == 0:  # jalr $zero, rs
            return True
        return False
    return branch_kind(word) == BRANCH_UNCOND


#: Public alias. The entry-role audit needs exactly this fall-through rule to
#: decide whether an address can be entered by falling into it, and must not
#: carry a second, drifting copy of it.
is_hard_terminator = _is_hard_terminator


def _is_address_taken_entry(elf, x):
    # An address materialized in code (`lui` + `addiu`/`ori`) is a code pointer: a
    # callback, a thread entry, or a computed-goto base. It is a function entry when
    # its first word is a leaf return (`jr $ra`) or a stack-allocating prologue; a
    # computed-goto base is neither (bounded_computed_goto_targets resolves those),
    # so it stays a weak signal. A `jr $ra` sitting 8 bytes after another `jr $ra`
    # (the previous function's return and its delay slot) is unreachable by fall-
    # through, so taking its address is the only way in: it is a separate leaf
    # function (`return 0`, `return a0`), not a shared epilogue. Folding it into the
    # previous function left callbacks and thread entries with no dispatch entry.
    raw = elf.read_at_vaddr(x, 4)
    if raw is None or len(raw) < 4:
        return False
    word = int.from_bytes(raw, 'little')
    return word == 0x03e00008 or ((word >> 16) == 0x27BD and bool(word & 0x8000))


def direct_j_edges(elf, ranges, targets=None):
    """Return unconditional direct-``j`` edges in executable ranges.

    The analyzer already treats ``j`` as a weak boundary signal because the
    instruction is used for both tail transfers and intra-procedural control
    flow.  Keep the edge census separate from that boundary decision: callers
    need the actual source PCs to distinguish a one-way shared-tail transfer
    from a backwards loop edge.  ``targets`` optionally limits the result to a
    known entry set without changing the scan itself.

    The returned mapping is ``target -> tuple(sorted(source_pcs))``.  Only
    in-range targets are reported; data words outside executable ranges are
    never interpreted as edges.
    """
    wanted = None if targets is None else set(targets)
    edges = {}
    for lo, hi in ranges:
        blob = elf.read_at_vaddr(lo, hi - lo)
        if blob is None or len(blob) != hi - lo:
            # Small synthetic images expose only scalar reads. A short PT_LOAD read
            # also falls back so later segments are read at their own file offsets.
            words = (
                (source, elf.read_at_vaddr(source, 4))
                for source in range(lo, hi, 4)
            )
        else:
            words = (
                (lo + off, blob[off:off + 4])
                for off in range(0, len(blob) - 3, 4)
            )
        for source, raw in words:
            if raw is None or len(raw) < 4:
                continue
            word = int.from_bytes(raw, "little")
            if word >> 26 != 2:  # unconditional direct jump
                continue
            target = jump_target(source, word)
            if not in_ranges(target, ranges):
                continue
            if wanted is not None and target not in wanted:
                continue
            edges.setdefault(target, []).append(source)
    return {target: tuple(sorted(sources)) for target, sources in edges.items()}


#: The subset of :data:`REGIMM_BRANCH_RT` that writes ``$ra``.  ``bal`` is
#: ``bgezal $zero``; these are *calls* wearing a branch encoding, so their
#: target is a callable boundary and never continuation evidence.
REGIMM_LINK_RT = frozenset({0x10, 0x11, 0x12, 0x13})

#: Primary opcodes the Allegrex leaves undefined: the 64-bit and MIPS IV forms and the slots
#: the VFPU does not use. COP3 (0x13) and jalx (0x1d) are left out: the PSP toolchain's
#: disassembler still names them, so they are not judged here.
_RESERVED_OPCODES = frozenset({0x1A, 0x1E, 0x27, 0x2C, 0x2D, 0x33, 0x3B})
#: SPECIAL function codes the Allegrex defines (shifts and rotates, jr/jalr, the conditional
#: moves, syscall, break, sync, the HI/LO moves, clz/clo, the multiply-divide unit, the ALU
#: forms, max/min). The rest, the traps (0x30-0x36) included, are reserved.
_SPECIAL_FUNCTS = frozenset({
    0x00, 0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0F,
    0x10, 0x11, 0x12, 0x13, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x1B, 0x1C, 0x1D,
    0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F,
})
#: REGIMM rt values the Allegrex defines: the eight branches. Its trap-immediate forms are
#: reserved.
_REGIMM_RTS = frozenset({0x00, 0x01, 0x02, 0x03}) | REGIMM_LINK_RT
#: Branches whose encoding requires rt = 0: blez, bgtz, blezl, bgtzl.
_RT_ZERO_BRANCHES = frozenset({0x06, 0x07, 0x16, 0x17})


def reserved_encoding(word):
    """Why ``word`` is no instruction the tables above define, or None when it may be one.

    Only the opcode, SPECIAL function and REGIMM fields are judged, and the rt field of the
    four branches that require it to be zero; a word this passes can still be an encoding no
    instruction has (a reserved VFPU or FPU form). Code generation's emitter and the
    interpreter refuse every word with a reason, so a body that holds one cannot be translated
    or run there; None proves nothing. No PSP measurement stands behind the tables: what they
    claim is that agreement. tools/test_analyze_non_code.py pins every class, and the emitter's
    refusal of every judged word."""
    op = word >> 26
    if op in _RESERVED_OPCODES:
        return f"reserved opcode 0x{op:02x}"
    if op == 0 and (word & 0x3F) not in _SPECIAL_FUNCTS:
        return f"reserved SPECIAL function 0x{word & 0x3F:02x}"
    if op == 1 and ((word >> 16) & 0x1F) not in _REGIMM_RTS:
        return f"reserved REGIMM rt 0x{(word >> 16) & 0x1F:02x}"
    if op in _RT_ZERO_BRANCHES and (word >> 16) & 0x1F:
        return f"opcode 0x{op:02x} with rt {(word >> 16) & 0x1F}"
    return None


def linked_branch_target(source, word):
    """Target of a linking REGIMM branch that can be a call, or ``None``.

    ``None`` for every word that is not ``bltzal``/``bgezal``/``bltzall``/
    ``bgezall`` (``bal`` is ``bgezal $zero``), and for the read-the-PC idiom
    ``bal .+8``: a target equal to the link is the caller's own next pair, so
    that branch only materializes the PC and is never a call (#968).  Whether a
    returned target *is* a call also depends on the target's frame role; see
    :func:`entry_frame_balance.linked_branch_is_call`, which every walker uses.
    """
    if word >> 26 != 1 or ((word >> 16) & 0x1F) not in REGIMM_LINK_RT:
        return None
    target = branch_target(source, word)
    if target == (source + 8) & 0xFFFFFFFF:
        return None
    return target


def _linked_branch_is_call(elf, source, word, ranges):
    # entry_frame_balance imports this module, so it is imported where it is used.
    import entry_frame_balance
    return entry_frame_balance.linked_branch_is_call(elf, source, word, ranges)


def _linked_branch_continuation(elf, source, word, ranges):
    import entry_frame_balance
    return entry_frame_balance.linked_branch_continuation(elf, source, word, ranges)


def _linked_branch_is_jump(elf, source, word, ranges):
    # A `bal` that is no call has no fall-through (#3585); see
    # entry_frame_balance.linked_branch_is_jump, which every walker uses.
    import entry_frame_balance
    return entry_frame_balance.linked_branch_is_jump(elf, source, word, ranges)


#: Branch edge kinds reported by :func:`direct_branch_edges`.
BRANCH_COND = "cond"          # an ordinary two-way conditional branch
BRANCH_UNCOND = "uncond"      # a statically taken non-linking branch: no fall-through
BRANCH_LINK = "link"          # ``bal``/``bgezal``/...: a call, not a branch edge


def _iter_code_words(elf, ranges):
    """Yield ``(vaddr, word)`` over executable ranges.

    Bulk-read first, falling back to the scalar ``read_at_vaddr`` contract that
    the owned synthetic regressions expose, so the same census runs host-neutral
    without an ELF container.
    """
    for lo, hi in ranges:
        blob = elf.read_at_vaddr(lo, hi - lo)
        if blob is None or len(blob) != hi - lo:
            for addr in range(lo, hi, 4):
                raw = elf.read_at_vaddr(addr, 4)
                if raw is not None and len(raw) >= 4:
                    yield addr, int.from_bytes(raw[:4], "little")
        else:
            for off in range(0, len(blob) - 3, 4):
                yield lo + off, int.from_bytes(blob[off:off + 4], "little")


def jump_target(source, word):
    """Pseudo-direct j/jal target, using the region bits of the delay-slot PC (PC+4)."""
    return ((source + 4) & 0xF0000000) | ((word & 0x03FFFFFF) << 2)


def is_jal_pc_read(source, word):
    """Whether a pseudo-direct JAL targets the next instruction after its delay slot."""
    return word >> 26 == 3 and jump_target(source, word) == ((source + 8) & 0xFFFFFFFF)


def branch_target(source, word):
    """PC-relative branch target of ``word`` at ``source``, or ``None``.

    ``None`` means the word is not a direct branch at all.  The returned kind is
    supplied separately by :func:`direct_branch_edges`; this helper exists so the
    decode lives in exactly one place.
    """
    op = word >> 26
    if op == 1:
        if ((word >> 16) & 0x1F) not in REGIMM_BRANCH_RT:
            return None
    elif op in (4, 5, 20, 21):
        pass
    elif op in (6, 7, 22, 23):
        if ((word >> 16) & 0x1F) != 0:
            return None
    elif op in (0x11, 0x12) and ((word >> 21) & 0x1F) == 8:
        pass
    else:
        return None
    offset = word & 0xFFFF
    offset -= 0x10000 if offset & 0x8000 else 0
    return (source + 4 + (offset << 2)) & 0xFFFFFFFF


def is_cond_branch(w):
    """The conditional branches code generation translates as branches: codegen's body walk
    and emitter, and _BodyWalk, read this one definition."""
    op = w >> 26
    if op in (4, 5, 20, 21):
        return True
    if op in (6, 7, 22, 23):
        return (w >> 16) & 0x1F == 0
    if op == 1:
        return (w >> 16) & 0x1F in _REGIMM_RTS
    if op in (0x11, 0x12) and (w >> 21) & 0x1F == 8:
        return True
    return False


def branch_kind(word):
    """Classify a direct branch as conditional, unconditional, or linking."""
    op = word >> 26
    rs, rt = (word >> 21) & 0x1F, (word >> 16) & 0x1F
    if op == 1 and rt in REGIMM_LINK_RT:
        return BRANCH_LINK
    if (op in (4, 20) and rs == rt) or (
        op in (6, 22) and rs == 0 and rt == 0
    ) or (
        op == 1 and rs == 0 and rt in (1, 3)
    ):
        return BRANCH_UNCOND
    return BRANCH_COND


def direct_branch_edges(elf, ranges, targets=None):
    """Return direct PC-relative branch edges in executable ranges.

    The companion of :func:`direct_j_edges` for the conditional-branch slice of
    issue #51.  A conditional branch differs from ``j`` in ways the caller must
    see rather than infer, so the mapping is ``target -> ((source, kind), ...)``
    with the kind preserved:

    * an ordinary conditional branch leaves a **fall-through** predecessor
      behind it, so its target is not entered by that edge alone;
    * the ``b`` idiom has no fall-through, exactly like ``j``;
    * a **linking** REGIMM branch is a call and makes its target a callable
      boundary -- keeping it in the census, rather than dropping it, is what
      lets the audit veto instead of silently missing the evidence.

    ``targets`` optionally limits the result to a known entry set.  Only in-range
    targets are reported.
    """
    wanted = None if targets is None else set(targets)
    edges = {}
    for source, word in _iter_code_words(elf, ranges):
        target = branch_target(source, word)
        if target is None or not in_ranges(target, ranges):
            continue
        if wanted is not None and target not in wanted:
            continue
        edges.setdefault(target, []).append((source, branch_kind(word)))
    return {target: tuple(sorted(srcs)) for target, srcs in edges.items()}


#: How far back from a computed ``jr`` the bounded-goto match looks, and the
#: most landing pads one goto may name. A wider mask is left unresolved.
COMPUTED_GOTO_WINDOW = 16
COMPUTED_GOTO_MAX_TARGETS = 64


def _discard_transfer_link(tracked, word):
    """Drop the old link destination before decoding the transfer's delay slot."""
    op = word >> 26
    if op == 3 or (op == 1 and ((word >> 16) & 31) in REGIMM_LINK_RT):
        tracked.pop(31, None)
    elif op == 0 and (word & 63) == 9:
        tracked.pop((word >> 11) & 31, None)


_IN_RA = -1  # beside frame offsets, which are never negative: $ra holds the caller's address


def _moved_stack_places(word, reg, depth, places):
    """Where ``reg`` may point after ``word``, in bytes below the entry ``$sp``: a copy of a register that
    points into the stack, or one constant step away from it. Empty when that isn't known."""
    op, funct = word >> 26, word & 0x3F
    rs, rt = (word >> 21) & 0x1F, (word >> 16) & 0x1F

    def known(source):
        if source == 29:
            return frozenset() if depth is None else frozenset({depth})
        return places.get(source, frozenset())

    if op in (0x08, 0x09):  # addi, addiu
        step = (word & 0xFFFF) - ((word & 0x8000) << 1)
        return frozenset(at - step for at in known(rs))
    if op == 0 and funct in (0x20, 0x21, 0x25) and 0 in (rs, rt):  # add, addu, or: a copy
        return known(rs or rt)
    if op == 0 and funct in (0x0A, 0x0B):  # movz, movn: a copy or nothing
        return known(rs) | known(reg)
    return frozenset()


def _gpr_writes(word):
    """GPRs ``word`` writes: a frozenset, ``None`` for a control transfer, or
    ``"unknown"`` for an encoding this decoder does not classify."""
    op = word >> 26
    rs, rt, rd = (word >> 21) & 0x1F, (word >> 16) & 0x1F, (word >> 11) & 0x1F
    if op == 1:
        if rt in (0x00, 0x01, 0x02, 0x03, 0x10, 0x11, 0x12, 0x13):
            return None  # bltz/bgez(l), bltzal/bgezal(l)
        if rt in (0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0E):
            return frozenset()  # tgei/tgeiu/tlti/tltiu/teqi/tnei: a trap, not a transfer
        return "unknown"
    if op in (6, 7, 22, 23) and rt != 0:
        return "unknown"  # blez/bgtz(l) need rt == 0; anything else is not a branch
    if op in (2, 3, 4, 5, 6, 7, 20, 21, 22, 23):
        return None
    if op == 0:
        funct = word & 0x3F
        if funct in (0x08, 0x09):
            return None
        if funct in (0x0C, 0x0D, 0x0F, 0x11, 0x13) or 0x18 <= funct <= 0x1F:
            return frozenset()  # syscall/break/sync, mthi/mtlo, mult/div/madd/msub
        return frozenset({rd})
    if 0x08 <= op <= 0x0F or 0x20 <= op <= 0x26 or op in (0x30, 0x38):
        return frozenset({rt})  # ALU immediates, loads, ll/sc
    if 0x28 <= op <= 0x2F or op in (0x31, 0x32, 0x35, 0x36, 0x39, 0x3A, 0x3D, 0x3E):
        return frozenset()  # stores, cache, FPU/VFPU loads and stores
    if op == 0x11:
        if rs == 8:
            return None  # bc1
        return frozenset({rt}) if rs in (0, 2) else frozenset()  # mfc1/cfc1
    if op == 0x1F:
        funct = word & 0x3F
        if funct in (0x00, 0x04):
            return frozenset({rt})  # ext/ins
        if funct == 0x20:
            return frozenset({rd})  # seb/seh/wsbh/bitrev
    return "unknown"


def _defining_word(elf, start, use_addr, reg):
    """The last word in ``[start, use_addr)`` that writes ``reg``, as
    ``(addr, word)``, or ``None`` if none does or the straight-line run is
    broken by a control transfer, an unclassified encoding or any REGIMM word.

    A REGIMM trap writes no GPR, so reading through it would be sound, but it
    would change the answer for inputs that analyzed before; it stops the walk,
    as it always has, until a change that regenerates the library takes it."""
    if reg == 0:
        return None  # writes to $zero never define a value
    for addr in range(use_addr - 4, start - 4, -4):
        raw = elf.read_at_vaddr(addr, 4)
        if raw is None or len(raw) < 4:
            return None
        word = int.from_bytes(raw, "little")
        writes = _gpr_writes(word)
        if writes is None or writes == "unknown" or word >> 26 == 1:
            return None
        if reg in writes:
            return addr, word
    return None


def bounded_computed_goto_targets(elf, ranges):
    """Landing pads of computed ``jr`` whose target set the code bounds itself.

    The compiler's unrolled store/copy ladders enter at ``base -/+ (x & mask)``::

        andi  idx, n, mask       # optionally followed by sll idx, idx, k
        lui   at, %hi(base)
        addiu at, at, %lo(base)  # or ori
        subu  at, at, idx        # or addu at, at, idx / addu at, idx, at
        jr    at

    Every target is ``base`` minus (or plus) one value of ``x & mask``, then
    word-aligned as a PSP ``jr`` does, so the whole set is known statically.
    Each pad must be inside an analyzer-owned range; a pad outside one, a mask naming more than
    :data:`COMPUTED_GOTO_MAX_TARGETS` pads, or any other write to the index or
    base register between its definition and the ``jr`` leaves the goto
    unresolved (it still dispatches fail-closed at runtime). All matched words
    must be one straight-line run with no control transfer between them.
    """
    targets = set()
    for addr, word in _iter_code_words(elf, ranges):
        if word >> 26 != 0 or (word & 0x3F) != 0x08:
            continue
        reg = (word >> 21) & 0x1F
        if reg in (0, 31):
            continue
        window = max(addr - 4 * COMPUTED_GOTO_WINDOW, 0)
        combine = _defining_word(elf, window, addr, reg)
        if combine is None:
            continue
        c_addr, c_word = combine
        funct = c_word & 0x3F
        if c_word >> 26 != 0 or funct not in (0x21, 0x23):
            continue
        rs, rt = (c_word >> 21) & 0x1F, (c_word >> 16) & 0x1F
        operands = [(rs, rt)] if funct == 0x23 else [(rs, rt), (rt, rs)]
        for base_reg, idx_reg in operands:
            base = _materialized_address(elf, window, c_addr, base_reg)
            mask = _masked_index(elf, window, c_addr, idx_reg)
            if base is None or mask is None:
                continue
            pads = set()
            sign = -1 if funct == 0x23 else 1
            sub = mask
            while True:
                # Clear low bits after the arithmetic: subtraction can borrow into
                # the preceding instruction. Bound the distinct executed words.
                pads.add((base + sign * sub) & 0xFFFFFFFC)
                if len(pads) > COMPUTED_GOTO_MAX_TARGETS or sub == 0:
                    break
                sub = (sub - 1) & mask
            if len(pads) > COMPUTED_GOTO_MAX_TARGETS:
                break
            if all(in_ranges(pad, ranges) for pad in pads):
                targets.update(pads)
            break
    return frozenset(targets)


def _materialized_address(elf, window, use_addr, reg):
    # `lui reg', hi` followed by `addiu/ori reg, reg', lo`, the `la` idiom.
    low = _defining_word(elf, window, use_addr, reg)
    if low is None:
        return None
    l_addr, l_word = low
    op = l_word >> 26
    if op not in (0x09, 0x0D):
        return None
    src = (l_word >> 21) & 0x1F
    high = _defining_word(elf, window, l_addr, src)
    if high is None or high[1] >> 26 != 0x0F:
        return None
    upper = (high[1] & 0xFFFF) << 16
    if op == 0x09:
        lo = l_word & 0xFFFF
        return (upper + lo - (0x10000 if lo & 0x8000 else 0)) & 0xFFFFFFFF
    return upper | (l_word & 0xFFFF)


def _masked_index(elf, window, use_addr, reg):
    # `andi reg, src, mask`, optionally shifted by `sll reg, reg, k`.
    if reg == 0:
        return 0
    found = _defining_word(elf, window, use_addr, reg)
    if found is None:
        return None
    f_addr, f_word = found
    shift = 0
    if f_word >> 26 == 0 and (f_word & 0x3F) == 0x00 and ((f_word >> 16) & 0x1F) == reg:
        shift = (f_word >> 6) & 0x1F
        found = _defining_word(elf, window, f_addr, reg)
        if found is None:
            return None
        f_word = found[1]
    if f_word >> 26 != 0x0C:
        return None
    if (f_word >> 21) & 0x1F == 0:
        return 0  # andi from $zero remains zero through an optional shift
    return ((f_word & 0xFFFF) << shift) & 0xFFFFFFFF


def code_pointer_evidence(elf, ranges):
    """Census of every way an in-range address is reachable other than by falling into it.

    Returns ``{kind: frozenset(addresses)}`` over four independent kinds:

    ``jal``
        a direct call target.
    ``branch-link``
        a ``bal``/``bgezal``-family target -- also a call.
    ``immediate``
        an address materialized as a constant in code (``lui`` + ``addiu``/``ori``),
        i.e. taken for an indirect call, a callback, or a stored pointer.
    ``data``
        an aligned word found in an allocated non-code section that points
        into an analyzer-owned range or a file-backed executable segment.

    :func:`analyze` folds these signals into its start set and then discards
    *which* signal fired.  The entry-role audit needs them kept apart, because
    each one contradicts a continuation classification for a different reason:
    the first two prove a fresh-call contract outright, while the last two prove
    only that the address is independently dispatchable with an incoming
    contract this analysis cannot see.
    """
    evidence = {kind: set() for kind in ("jal", "branch-link", "immediate", "data")}
    file_exec_ranges = _file_backed_exec_ranges(elf)
    # A relocatable module's addresses are only the words its loader relocates (its jumps:
    # see _relocated_jumps).
    relocated = _relocated_words(elf)
    jumps = _relocated_jumps(elf)

    hireg = {}
    # A control transfer ends the straight-line run after its delay slot, which still
    # executes first: an `la` whose low half sits there (`lui a1, hi; jal f; addiu a1, a1,
    # lo`) is a pointer argument, and the analyzer's sweep makes its target an entry on it
    # (_seed_address_materializations). The slot therefore reads the state from before the
    # transfer, and only what the slot itself wrote outlives it. `slot_at` is the address of
    # the pending delay slot; a transfer with no such word (the end of a range) has none.
    slot_at = None
    for addr, word in _iter_code_words(elf, ranges):
        in_slot = slot_at == addr
        if slot_at is not None and not in_slot:
            hireg.clear()
        slot_at = None
        wrote = None  # the register this word left a tracked value in
        op = word >> 26
        rs, rt = (word >> 21) & 0x1F, (word >> 16) & 0x1F
        if op == 3 and not is_jal_pc_read(addr, word):
            target = jump_target(addr, word)
            if in_ranges(target, ranges) and _relocated_as(jumps, addr, "jump26"):
                evidence["jal"].add(target)
        elif op == 1 and ((word >> 16) & 0x1F) in REGIMM_LINK_RT:
            target = branch_target(addr, word)
            if target is not None and in_ranges(target, ranges):
                evidence["branch-link"].add(target)

        if op == 0x0F:  # lui rt, imm
            if rt:
                hireg[rt] = (word & 0xFFFF) << 16
                wrote = rt
        elif op in (0x09, 0x0D):  # addiu / ori: the low half of an `la`
            base = hireg.get(rs)
            if isinstance(base, int):
                if op == 0x09:
                    low = (word & 0xFFFF) - (0x10000 if word & 0x8000 else 0)
                    value = (base + low) & 0xFFFFFFFF
                else:
                    value = base | (word & 0xFFFF)
                if rt and (in_ranges(value, ranges) and (value & 3) == 0
                        and _relocated_as(relocated, addr, "lo16")):
                    evidence["immediate"].add(value)
                if rt:
                    hireg[rt] = value
                    wrote = rt
            elif rt:
                hireg.pop(rt, None)
        else:
            writes = _gpr_writes(word)
            if writes == "unknown":
                if (branch_target(addr, word) is None and op not in (2, 3)
                        and not (op == 0 and (word & 0x3F) in (0x08, 0x09))):
                    hireg.clear()
            elif writes is not None:
                for register in writes:
                    if register:
                        hireg.pop(register, None)
        if in_slot:
            hireg = {} if wrote is None else {wrote: hireg[wrote]}
        elif branch_target(addr, word) is not None or op in (2, 3) or (
            op == 0 and (word & 0x3F) in (0x08, 0x09)
        ):
            _discard_transfer_link(hireg, word)
            slot_at = addr + 4

    # `sections` is absent on the owned synthetic word images, which carry no data
    # segment; treat that as no data evidence.
    evidence["data"].update(
        _data_section_code_pointers(elf, ranges, file_exec_ranges, relocated))

    return {kind: frozenset(values) for kind, values in evidence.items()}


class _Discovery:
    """The state analyze() builds up: the executable ranges, the seeds and the traced functions.

    The passes below share it by reference and mutate its sets in place, in the order analyze()
    runs them. Each pass keeps the body it had inside analyze(); it only opens by naming the state
    it uses.
    """

    def __init__(self, elf, extra_spans, cfg_gate, trace_memo):
        self.elf = elf
        self.cfg_gate = cfg_gate
        self.ranges = exec_ranges(elf, extra_spans=extra_spans)
        self.file_exec_ranges = _file_backed_exec_ranges(elf)
        self.relocated = _relocated_words(elf)
        self.jumps = _relocated_jumps(elf)
        # Executable segment bytes that a called pointer array proves hold code although the
        # section table names them data (see called_pointer_array_entries). Filled after the
        # first discovery round; only control flow from those entries reaches into them.
        self.proven_spans = []
        # High-confidence function starts: addresses that are genuinely entered as a function,
        # not internal blocks. These seed the extent tracing below.
        self.hc = set()
        self.noisy = set()
        self.jtails = set()  # every in-range `j` target; candidates for tail-call promotion below
        # In-range materialized addresses (`lui` + `addiu`/`ori`) that are not entry-shaped:
        # {target: the low-half instruction addresses}. _seed_materialized_code reads it.
        self.materialized = {}
        # `covered` ends up holding every instruction that belongs to some known function, so the
        # weak signals that land inside a function body (internal blocks) can be discarded.
        self.covered = set()
        self.calls = set()
        self.functions = set()
        self.run_off = set()  # the ends of code that traced code runs off (trace_function)
        # Words expanded by earlier traces, one set per range list (see trace_function's
        # `walked`). Traces share a set only when their ranges are equal, so a word expanded
        # under one range list is never skipped under another.
        self.walked_by_ranges = {} if trace_memo else None
        # An image without relocation evidence (_non_code_entries): the addresses withdrawn
        # as non-code, never a seed or a call target, and the words a seed's evidence may not
        # come from. Both stay empty for every other image.
        self.non_code = frozenset()
        self.shadow = frozenset()

    def trace_ranges_for_entry(self, entry):
        ranges = self.ranges
        if in_ranges(entry, ranges):
            return ranges
        containing = next(
            (span for span in (*self.file_exec_ranges, *self.proven_spans) if span[0] <= entry < span[1]),
            None,
        )
        if containing is None:
            return ranges
        return merge_spans((*ranges, containing), drop_empty=False)

    def in_text(self, a):
        return in_ranges(a, self.ranges) and (a & 3) == 0

    def trace(self, entry, entry_ranges):
        walked = None
        if self.walked_by_ranges is not None:
            walked = self.walked_by_ranges.setdefault(tuple(entry_ranges), set())
        return trace_function(
            self.elf, entry, entry_ranges, self.covered, self.calls, self.hc, walked=walked,
            stops=self.non_code, run_off=self.run_off,
        )

    def callable_target(self, addr):
        # The worklist's rule for a direct-call or jump target, shared by the late passes:
        # named code, or file-backed executable bytes outside the named sections. The late
        # passes tested the named ranges alone, so a callee in those bytes that only a late
        # pass reached was dropped and got no body (the follow-up to the import-stub seed).
        # The two tests are deliberately asymmetric. `ranges` already carries the title's
        # extra executable spans (exec_ranges), which need not be file-backed, while
        # `file_exec_ranges` is only the file-backed PT_LOAD executable set. So a target in
        # an extra span that is not file-backed is accepted through `ranges` alone. A
        # proven span (a called pointer array's targets) is callable the same way; only a
        # trace that starts inside it can name a target there. An address withdrawn as
        # non-code is never one.
        if addr in self.non_code:
            return False
        return (in_ranges(addr, self.ranges) or in_ranges(addr, self.file_exec_ranges)
                or in_ranges(addr, self.proven_spans))

    def discover(self, work):
        # Trace from `work`, following discovered calls, then seed the pointer arrays the
        # traced code calls through, until neither finds anything new.
        elf, covered, relocated = self.elf, self.covered, self.relocated
        functions, hc, proven_spans = self.functions, self.hc, self.proven_spans
        callable_target, trace = self.callable_target, self.trace
        trace_ranges_for_entry = self.trace_ranges_for_entry
        while True:
            while work:
                s = work.pop()
                new_calls = []
                if callable_target(s):
                    new_calls = trace(s, trace_ranges_for_entry(s))
                for t in new_calls:
                    if t not in functions and callable_target(t):
                        functions.add(t)
                        work.append(t)
            # Start-up code calls every word of a function-pointer array (C++ static
            # constructors). Each word is a function entry even where the section table
            # names the bytes data: some retail section tables label everything after the
            # import tables `.data`, constructors included. The traced call sites are the
            # evidence, so this runs once the traced code is known.
            seeds = set()
            for entry in called_pointer_array_entries(elf, covered, relocated):
                if entry in functions or entry in self.non_code:
                    continue
                if not callable_target(entry):
                    span = _containing_span(entry, _executable_segment_spans(elf))
                    if span is None:
                        continue
                    if span not in proven_spans:
                        proven_spans.append(span)
                seeds.add(entry)
            if not seeds:
                return
            hc.update(seeds)
            functions.update(seeds)
            work.extend(sorted(seeds))


def _seed_entry_point(d):
    elf, ranges, file_exec_ranges, hc = d.elf, d.ranges, d.file_exec_ranges, d.hc
    if (elf.entry & 3) == 0 and (
        in_ranges(elf.entry, ranges) or in_ranges(elf.entry, file_exec_ranges)
    ):
        hc.add(elf.entry)
    # Some module-start trampolines begin at an executable PT_LOAD's first byte,
    # before the named .text section, and are reached through the loader rather
    # than a statically visible pointer. Seed only the segment boundary when it
    # has the usual negative stack-allocation prologue; CFG tracing below still
    # limits ownership to instructions reachable from that candidate.
    for start, _ in file_exec_ranges:
        if (start & 3) or in_ranges(start, ranges):
            continue
        first = elf.read_at_vaddr(start, 4)
        if first is None or len(first) < 4:
            continue
        word = int.from_bytes(first, "little")
        if (word >> 16) == 0x27BD and (word & 0x8000):
            hc.add(start)


def _seed_prologues_and_terminators(d):
    elf, ranges, noisy, shadow = d.elf, d.ranges, d.noisy, d.shadow
    # Build a file-offset -> vaddr lookup from PT_LOAD segments (needed because
    # the raw file's byte offset differs from the guest virtual address for PRX/rebased ELFs).
    # If no PT_LOAD segment covers a given file offset, the address is skipped.
    loads = [s for s in elf.segments if s["type"] == 1]
    def file_to_vaddr(fo):
        for s in loads:
            if s["off"] <= fo < s["off"] + s["filesz"]:
                return s["vaddr"] + (fo - s["off"])
        return None

    # NEW: Add all potential prologues and post-terminator addresses as seeds
    data = elf.data
    for i in range(0, len(data) - 3, 4):
        w = int.from_bytes(data[i:i+4], 'little')
        va = file_to_vaddr(i)
        if va is None or va in shadow:  # no evidence where only withdrawn code reaches (_non_code_entries)
            continue
        # addiu sp, sp, -X (0x27bdXXXX where XXXX is negative)
        if (w >> 16) == 0x27BD and (w & 0x8000) and (va & 3) == 0:
            noisy.add(va)
        # jr $ra / unconditional b terminators. The instruction after the delay slot
        # is very likely the start of a new function.
        # We explicitly omit 'j' (op == 2) because PSP pointers start with 0x08, making
        # every pointer look like a 'j' instruction, which pollutes the function list
        # with data/string addresses.
        is_uncond = (w == 0x03e00008) or ((w >> 16) == 0x1000)
        if is_uncond and in_ranges(va + 8, ranges) and ((va + 8) & 3) == 0:
            noisy.add(va + 8)


def _seed_module_exports(d):
    elf, ranges, relocated, hc = d.elf, d.ranges, d.relocated, d.hc
    # Module export pointers and constructor/destructor arrays point at real functions.
    # NOTE: .lib.ent is parsed separately below (structures with func_table), don't scan raw.
    for nm in (".rodata.sceModuleInfo", ".rodata.sceResident",
               ".ctors", ".dtors", ".init_array", ".fini_array"):
        s = elf.sec(nm)
        if not s or s["typ"] == 8:
            continue
        blob = section_bytes(elf, s)
        for o in range(0, len(blob) - 3, 4):
            val = int.from_bytes(blob[o:o + 4], 'little')
            if (in_ranges(val, ranges) and (val & 3) == 0
                    and _relocated_as(relocated, s["addr"] + o, "word32")):
                hc.add(val)
    # Exported functions from .lib.ent. Each export record is a 16-byte head --
    # library name, version, attribute, length in words (at least 4), variable
    # count, function count, entry table -- and the entry table holds the
    # (functions + variables) NIDs followed by as many addresses, functions
    # first. Every exported function address (module_start/module_stop and each
    # library function another module links to) is a real function start, even
    # when no call or prologue heuristic would find it. Variable exports are
    # data, never seeds.
    libent = elf.sec(".lib.ent")
    if libent:
        blob = section_bytes(elf, libent)
        idx = 0
        while idx + 16 <= len(blob):
            _name_ptr, _ver, _flags, size, num_vars, num_funcs, entry_table = struct.unpack(
                "<IHHBBHI", blob[idx:idx + 16])
            if size < 4:
                break  # malformed: a record shorter than its own head ends the table
            count = num_funcs + num_vars
            if num_funcs and entry_table:
                addresses = elf.read_at_vaddr(entry_table + 4 * count, 4 * num_funcs)
                if addresses is not None and len(addresses) == 4 * num_funcs:
                    for f_idx in range(num_funcs):
                        fptr = int.from_bytes(addresses[4 * f_idx:4 * f_idx + 4], 'little')
                        if in_ranges(fptr, ranges) and (fptr & 3) == 0:
                            hc.add(fptr)
            idx += size * 4


def _seed_import_stubs(d, hc=None):
    elf, ranges, file_exec_ranges = d.elf, d.ranges, d.file_exec_ranges
    if hc is None:
        hc = d.hc
    # Reconstruct stubs from .sceStub.text or imports
    stubs_sec = elf.sec(".sceStub.text")
    if has_import_table(elf):
        try:
            from imports import ImportTableError, parse_imports
            impmap = parse_imports(elf)
            for a in impmap.keys():
                if in_ranges(a, ranges) and (a & 3) == 0:
                    hc.add(a)
                elif _import_stub_is_file_executable(a, file_exec_ranges):
                    # A retail import stub lives in executable PT_LOAD bytes outside the
                    # named code sections (.text, .sceStub.text), so `ranges` never holds
                    # it. The late discovery passes (tail promotion and gap fill) keep a
                    # callee only when it is inside `ranges`, so a stub that was reached
                    # only through a direct call from an orphan function was dropped
                    # there. Codegen then emitted no body, and the call dispatched to the
                    # image's `jr $ra; nop` placeholder, which returns a stale $v0 with no
                    # HLE event. Seeding the stub as an entry here makes it a traced
                    # function that owns its two words before the gap-fill safety nets
                    # run. Stubs that are not file-backed executable bytes are not seeded.
                    hc.add(a)
        except Exception as e:
            from imports import ImportTableError
            if isinstance(e, ImportTableError):
                raise
            raise ImportTableError(
                "ANALYZER_IMPORT_TABLE_INVALID",
                f"failed to parse imports in analyzer: {e}",
            ) from e
    elif stubs_sec:
        for a in range(stubs_sec["addr"], stubs_sec["addr"] + stubs_sec["size"], 8):
            if in_ranges(a, ranges) and (a & 3) == 0:
                hc.add(a)


def _seed_function_pointer_tables(d, entry_hints):
    elf, ranges, relocated, hc, in_text = d.elf, d.ranges, d.relocated, d.hc, d.in_text
    # Share the allocated-data census with code_pointer_evidence without also
    # rescanning every code word on every discovery pass.
    hc.update(_data_section_code_pointers(
        elf, ranges, d.file_exec_ranges, relocated, include_named_nonalloc=True))

    # Code pointers another image holds into this one: the executable's table of a code
    # overlay's entry points. Several overlays share one address range, so a pointer seeds
    # this image only where its own word there is entry-shaped, as for an address
    # materialized in code.
    for val in entry_hints or ():
        if in_text(val) and _is_address_taken_entry(elf, val):
            hc.add(val)


def spans_without(ranges, words):
    """``ranges`` less the 4-byte words at ``words`` (the same list when there are none)."""
    if not words:
        return ranges
    out = []
    for lo, hi in ranges:
        start = lo
        for w in sorted(a for a in words if lo <= a < hi):
            if w > start:
                out.append((start, w))
            start = max(start, w + 4)
        if hi > start:
            out.append((start, hi))
    return out


def _seed_computed_goto_pads(d):
    # A computed `jr` whose target set the code bounds (an `andi` mask applied to a
    # materialized base) lands only on those pads; each one needs a dispatch entry. The
    # evidence is code in the text, so a withdrawn word takes no part (_non_code_entries).
    d.hc.update(bounded_computed_goto_targets(d.elf, spans_without(d.ranges, d.shadow)))


def _seed_address_materializations(d):
    elf, ranges, file_exec_ranges = d.elf, d.ranges, d.file_exec_ranges
    relocated, jumps, hc, noisy, jtails = d.relocated, d.jumps, d.hc, d.noisy, d.jtails
    cfg_gate, in_text, shadow = d.cfg_gate, d.in_text, d.shadow
    # Sweep executable sections for weaker "block boundary" signals and possible indirect
    # targets. Direct JAL targets are collected by trace_function only after their source
    # instruction is reached; a linear sweep can mistake data inside .text for a call.

    def note_address_taken(val, low_half_addr):
        if (val & 3) != 0 or not _relocated_as(relocated, low_half_addr, "lo16"):
            return
        if in_ranges(val, ranges):
            if _is_address_taken_entry(elf, val):
                hc.add(val)
            else:
                noisy.add(val)
                d.materialized.setdefault(val, set()).add(low_half_addr)
        elif in_ranges(val, file_exec_ranges) and _is_address_taken_entry(elf, val):
            # Executable PT_LOAD bytes outside the named code sections (.init, .fini)
            # are already callable when a `jal` names them; a materialized pointer to
            # an entry-shaped word there (e.g. a `.fini` routine registered for exit)
            # is the same evidence.
            hc.add(val)

    for lo, hi in ranges:
        hireg = {}
        # A control transfer ends the straight-line run after its delay slot, which
        # still executes first: an `la` whose low half sits in a `jal` delay slot
        # (`lui a1, hi; ...; jal f; addiu a1, a1, lo`) is a pointer argument. Drop
        # the state at the word after the delay slot, keeping what the slot wrote.
        clear_at = None
        before_slot = None
        previous = None
        for addr, word in _iter_code_words(elf, ((lo, hi),)):
            if previous is not None and addr != previous + 4:
                hireg, clear_at, before_slot = {}, None, None
            previous = addr
            if addr in shadow:
                # A word only withdrawn code reaches is no evidence and ends a straight-line run
                # (_non_code_entries: the shadow). The set is empty for every other image.
                hireg, clear_at, before_slot = {}, None, None
                continue
            if clear_at is not None and addr == clear_at - 4:
                before_slot = dict(hireg)
            elif clear_at is not None and addr == clear_at:
                hireg = {
                    reg: value for reg, value in hireg.items()
                    if before_slot is not None
                    and (reg not in before_slot or before_slot[reg] != value)
                }
                clear_at = before_slot = None
            op = word >> 26
            if op == 2:  # j: tail call or intra-function goto -> weak
                target = jump_target(addr, word)
                if in_ranges(target, ranges) and _relocated_as(jumps, addr, "jump26"):
                    noisy.add(target)
                    jtails.add(target)
            if (word >> 16) == 0x27BD and (word & 0x8000):  # addiu $sp,$sp,-N prologue
                noisy.add(addr)
            # The opt-in ownership gate does not treat a direct `j` as having
            # a sequential successor after its delay slot. Keep the legacy
            # discovery heuristic when the gate is off so default output stays
            # byte-identical.
            is_uncond = ((not cfg_gate and op == 2)
                         or (op == 0 and (word & 0x3F) == 0x08)
                         or (op == 4 and ((word >> 21) & 0x1F) == 0 and ((word >> 16) & 0x1F) == 0))
            if is_uncond and in_ranges(addr + 8, ranges):
                tb = elf.read_at_vaddr(addr + 8, 4)
                is_jr_ra = tb is not None and len(tb) == 4 and int.from_bytes(tb, 'little') == 0x03e00008
                if is_jr_ra:
                    if op == 0 and (word & 0x3F) == 0x08:
                        # Trailing return-epilogue: the function returns at `addr`, and the
                        # `jr $ra` immediately after its delay slot (addr+8) is a hoisted /
                        # outlined epilogue stub (e.g. `return a0`), not a separate function.
                        # trace_function already folds addr+8 into the preceding function's
                        # covered set, so keep it only as a weak signal; gap-fill skips it
                        # because it is already covered by that function.
                        noisy.add(addr + 8)
                    else:
                        hc.add(addr + 8)
                else:
                    noisy.add(addr + 8)

            is_branch = branch_target(addr, word) is not None
            is_jump_or_call = op in (2, 3) or (op == 0 and (word & 0x3F) in (0x08, 0x09))
            if op == 0x0F:  # lui rt, imm
                rt_reg = (word >> 16) & 0x1F
                if rt_reg:
                    hireg[rt_reg] = (word & 0xFFFF) << 16
            elif op == 0x09:  # addiu rt, rs, simm  (la low half)
                rs_reg, rt_reg = (word >> 21) & 0x1F, (word >> 16) & 0x1F
                base = hireg.get(rs_reg)
                if isinstance(base, int):
                    val = (base + ((word & 0xFFFF) - (0x10000 if word & 0x8000 else 0))) & 0xFFFFFFFF
                    if rt_reg:
                        note_address_taken(val, addr)
                        # rt now holds the completed address (`la`), which a following
                        # `sw` reads as a vtable pointer (code_pointer_evidence keeps it too).
                        hireg[rt_reg] = val
                elif rt_reg:
                    hireg.pop(rt_reg, None)
            elif op == 0x0D:  # ori rt, rs, imm  (la low half)
                rs_reg, rt_reg = (word >> 21) & 0x1F, (word >> 16) & 0x1F
                base = hireg.get(rs_reg)
                if isinstance(base, int):
                    val = base | (word & 0xFFFF)
                    if rt_reg:
                        note_address_taken(val, addr)
                        hireg[rt_reg] = val
                elif rt_reg:
                    hireg.pop(rt_reg, None)
            elif op == 0 and (word & 0x3F) == 0x21: # addu rd, rs, rt
                rs_reg, rt_reg, rd_reg = (word >> 21) & 0x1F, (word >> 16) & 0x1F, (word >> 11) & 0x1F
                rs_value = 0 if rs_reg == 0 else hireg.get(rs_reg)
                rt_value = 0 if rt_reg == 0 else hireg.get(rt_reg)
                if rd_reg:
                    if rs_reg == 0 and rt_reg in hireg:
                        hireg[rd_reg] = rt_value
                    elif rt_reg == 0 and rs_reg in hireg:
                        hireg[rd_reg] = rs_value
                    elif rs_reg and isinstance(rs_value, int) and rt_reg and rt_reg not in hireg:
                        # A table base plus an untracked index: the GAS `lw rt, sym(rs)`
                        # expansion (`lui at, %hi(T); addu at, at, idx; lw v0, %lo(T)(at)`).
                        # Only a following `lw` may use it, as the table address; it is
                        # not an exact pointer for `la` or the `sw` vtable path.
                        hireg[rd_reg] = ("indexed", rs_value)
                    elif rt_reg and isinstance(rt_value, int) and rs_reg and rs_reg not in hireg:
                        hireg[rd_reg] = ("indexed", rt_value)
                    else:
                        hireg.pop(rd_reg, None)
            elif op == 0x23:  # lw rt, simm(rs)
                rs_reg, rt_reg = (word >> 21) & 0x1F, (word >> 16) & 0x1F
                base = hireg.get(rs_reg)
                if isinstance(base, tuple) and base[0] == "indexed":
                    base = base[1]
                if rt_reg and isinstance(base, int):
                    table_addr = (base + ((word & 0xFFFF) - (0x10000 if word & 0x8000 else 0))) & 0xFFFFFFFF
                    hireg[rt_reg] = ("table", table_addr)
                elif rt_reg:
                    hireg.pop(rt_reg, None)
            elif op == 0x2B:  # sw rt, simm(rs)
                rt_reg = (word >> 16) & 0x1F
                if rt_reg in hireg and isinstance(hireg[rt_reg], int):
                    ptr = hireg[rt_reg]
                    # Heuristic: if we store a pointer that itself points to code, it's likely a vtable.
                    # This catches C++ constructors setting up the vtable pointer.
                    tb = elf.read_at_vaddr(ptr, 4)
                    if tb and len(tb) == 4:
                        val = int.from_bytes(tb, 'little')
                        if in_text(val):
                            for j in range(512):
                                tb = elf.read_at_vaddr(ptr + j*4, 4)
                                if not tb or len(tb) < 4: break
                                val = int.from_bytes(tb, 'little')
                                if in_text(val) and _relocated_as(relocated, ptr + j*4, "word32"):
                                    hc.add(val)
                                else: break
            elif op == 0 and (word & 0x3F) in (0x08, 0x09):  # jr rs / jalr rd, rs
                rs_reg = (word >> 21) & 0x1F
                if rs_reg in hireg and isinstance(hireg[rs_reg], tuple) and hireg[rs_reg][0] == "table":
                    table_addr = hireg[rs_reg][1]
                    for j in range(512): # Scan up to 512 entries
                        tb = elf.read_at_vaddr(table_addr + j*4, 4)
                        if not tb or len(tb) < 4: break
                        val = int.from_bytes(tb, 'little')
                        if in_text(val) and _relocated_as(relocated, table_addr + j*4, "word32"):
                            hc.add(val)
                        else: break
            elif not is_branch and not is_jump_or_call:
                writes = _gpr_writes(word)
                if writes == "unknown":
                    hireg.clear()
                elif writes is not None:
                    for register in writes:
                        if register:
                            hireg.pop(register, None)
            # Consume an indirect target before its link write changes the slot's input.
            if (is_branch or is_jump_or_call) and clear_at is None:
                _discard_transfer_link(hireg, word)
                clear_at = addr + 8



#: What became of a miss seed (`analyze`'s `report["miss_seeds"]`), decided by comparing the build
#: with and without seeds: `applied` is an entry the seeds added, with a translated body; `known`
#: was an entry without them. Anything else names why it was ignored.
SEED_APPLIED = "applied"
SEED_KNOWN = "known"
SEED_UNALIGNED = "unaligned"
SEED_OUTSIDE_CODE = "outside-executable-ranges"
SEED_NOT_CODE = "not-a-function-start"
#: `untranslatable: [brings 0x...: ]<why>`: with the seed the emitter stubs an entry it does not
#: stub without it, the seed's own or the named one. A stub registered for an address replaces
#: the interpreter floor a run reaches there today with an abort, so the seed stays out.
SEED_UNTRANSLATABLE = "untranslatable"
#: `not-callable: <role>[: where]`: the seed gets no body. A seed becomes a callable body that
#: restores the `$sp` it was entered with, and the interpreter floor hands off to any address with
#: a body. Inside a live frame that restore undoes the epilogue. A seed the frame walk shows
#: releasing a frame it never allocated is refused everywhere. An address the build would own
#: without that seed stays on the floor, which runs it on the guest's own `$sp`, unless the walk
#: proves it an entry. The floor cannot run any other address: the run stops there without a body,
#: so a seed the walk only cannot prove keeps its entry.
SEED_NOT_CALLABLE = "not-callable"
#: The seed is an analysis entry but the build emits no body for it (--omit-aot).
SEED_NOT_EMITTED = "not-emitted"


def _seed_not_callable(d, address):
    """None for a proven entry: every return nets `$sp` to zero, and any computed jump leaves a
    frame the seed allocated itself. Otherwise `(why, released)`: `released` when a path the walk
    follows exactly releases a frame the seed did not allocate, whatever the other paths do; false
    when the walk only cannot prove an entry. At net 0 from a seed with no frame, a computed jump says
    nothing: the frame the seed is inside can be released in the arm the walk cannot follow, and
    `_walk_frame` falls out of a noreturn call into the next function's return."""
    # entry_frame_balance imports this module, so it is imported where it is used.
    import entry_frame_balance
    ranges = [*d.ranges, *d.file_exec_ranges, *d.proven_spans]
    exact = entry_frame_balance.profile_exact_paths(d.elf, address, ranges)
    for where, deltas in (("a return", exact.return_deltas),
                          ("a computed jump", exact.tail_deltas)):
        released = sorted(delta for delta in deltas if delta > 0)
        if released:
            return (f"{SEED_NOT_CALLABLE}: {entry_frame_balance.CONTINUATION}: "
                    f"$sp net {released[0]:+d} at {where}", True)
    # The proof of an entry stays a whole-walk one: one `$sp` write the walk cannot follow, on any
    # path, leaves the seed unproven.
    profile = entry_frame_balance.profile_entry(d.elf, address, ranges)
    role = entry_frame_balance.classify(profile)
    if role != entry_frame_balance.CALLABLE:
        return f"{SEED_NOT_CALLABLE}: {role}", False
    if profile.tail_deltas and not profile.has_prologue:
        return (f"{SEED_NOT_CALLABLE}: {entry_frame_balance.INDETERMINATE}: "
                "computed jump with no frame of its own", False)
    return None


def _seed_miss_targets(d, seeds, floor, unproven):
    """Add each dispatch-miss target that can start a function to the entries, and return why
    each other one cannot. A seed that does not look like a function start, that releases a frame,
    or that is unproven on `floor` is reported and left out: seeding adds analysis input, it never
    forces a body (AGENTS.md Section 6). An unproven seed off `floor` is added, and `unproven`
    receives why it is unproven."""
    unusable = {}
    for address in sorted(set(seeds)):
        if address & 3:
            unusable[address] = SEED_UNALIGNED
        elif not d.callable_target(address):
            unusable[address] = SEED_OUTSIDE_CODE
        else:
            raw = d.elf.read_at_vaddr(address, 4)
            word = int.from_bytes(raw, "little") if raw is not None and len(raw) == 4 else None
            # An all-zero or all-ones word is padding or erased data, not the first instruction
            # of a function a run entered on purpose.
            if word is None or word in (0x00000000, 0xFFFFFFFF):
                unusable[address] = SEED_NOT_CODE
            else:
                verdict = _seed_not_callable(d, address)
                if verdict is None:
                    d.hc.add(address)
                    continue
                why, released = verdict
                if released or in_ranges(address, floor):
                    unusable[address] = why
                else:
                    unproven[address] = why
                    d.hc.add(address)
    return unusable


def _seed_behind(run, seed_check, candidates, stub):
    """A seed of `candidates` that makes `stub` a stub. The empty list leaves `stub` alone and the
    whole list does not, so a bisection of the list's prefixes ends on a seed that makes the
    difference, whichever others it needs."""
    low, high = 0, len(candidates)
    while high - low > 1:
        middle = (low + high) // 2
        entries, ranges = run(candidates[:middle])
        if seed_check(entries, ranges, only=stub).get(stub) is None:
            low = middle
        else:
            high = middle
    return candidates[low]


def _refuse_seeds_on_seeds_floor(run, candidates, refused):
    """The `candidates` left once each unproven seed a kept seed's trace owns is in `refused`.
    `_resolve_seeds` asks again whenever it drops a seed, so this judges the final set.

    A list grows by rounds: the build with a seed's body owns more words, the floor runs them, and
    the next list names them. The floor runs such a seed in the build without it, so it needs the
    proof an owned address needs. The spans with every seed cannot tell, since each seed's own
    trace owns it, so each is asked of the build with the others. A seed refused here leaves that
    build, so of two unproven seeds that own each other, the lower is refused and the higher kept."""
    unproven = {}
    run(candidates, None, None, unproven)
    kept = list(candidates)
    for address in sorted(unproven):
        others = [seed for seed in kept if seed != address]
        if in_ranges(address, run(others)[1]):
            refused[address] = unproven[address]
            kept = others
    return kept


def _resolve_seeds(unseeded, run, seeds, seed_check, report):
    """Analyze with the seeds that leave the emitter's result no worse, and report each seed from
    the two final results, with seeds and without, never from a state along the way.

    `unseeded` is the analysis without seeds, `run(seeds, report, unusable, unproven)` one with
    them. `seed_check(entries, ranges, only=None)` maps each entry the build would emit (`only`
    alone, when given) to None for a body or to why the emitter stubs it. Without a check every
    entry counts as a body. Any stub the seeds add refuses a seed, whatever entry it is on. Each
    refusal for a stub can take away the trace that owned an unproven seed, so the ownership test
    runs again over every seed not refused for a stub, until no stub refuses one more."""
    if seed_check is None:
        def seed_check(entries, ranges, only=None):
            return dict.fromkeys(entries)
    entries, ranges = unseeded
    baseline = set(entries)
    baseline_stubs = {a for a, why in seed_check(entries, ranges).items() if why is not None}
    stubbed = {}
    while True:
        refused = dict(stubbed)
        candidates = _refuse_seeds_on_seeds_floor(
            run, sorted(set(seeds) - baseline - stubbed.keys()), refused)
        unusable = {}
        result = run(candidates, report, unusable)
        emitted = seed_check(*result)
        new_stubs = {a: why for a, why in emitted.items()
                     if why is not None and a not in baseline_stubs}
        if not new_stubs:
            break
        own = new_stubs.keys() & set(candidates)
        for address in own:
            stubbed[address] = f"{SEED_UNTRANSLATABLE}: {new_stubs[address]}"
        if not own:
            stub = min(new_stubs)
            seed = _seed_behind(run, seed_check, candidates, stub)
            stubbed[seed] = f"{SEED_UNTRANSLATABLE}: brings 0x{stub:08x}: {new_stubs[stub]}"
    outcome = {}
    for address in set(seeds):
        if address in baseline:
            outcome[address] = SEED_KNOWN
        elif address in refused:
            outcome[address] = refused[address]
        elif address in unusable:
            outcome[address] = unusable[address]
        else:
            outcome[address] = SEED_APPLIED if address in emitted else SEED_NOT_EMITTED
    if report is not None:
        report["miss_seeds"] = outcome
    return result


def seeds_in_analysis(outcome):
    """The seeds of a `report["miss_seeds"]` the analysis kept: pass them to analyze the same image
    another way (`cfg_gate`) with the entries this build has, without resolving them again."""
    return {address for address, status in outcome.items()
            if status in (SEED_APPLIED, SEED_NOT_EMITTED)}


def _promote_tail_calls(d):
    """Return the calls of the last promoted tail-call body, for the gap fill to resolve."""
    elf, jtails, functions = d.elf, d.jtails, d.functions
    callable_target, trace, trace_ranges_for_entry = d.callable_target, d.trace, d.trace_ranges_for_entry
    # Tail-call promotion: a `j` target that no fallthrough can reach (the word 8
    # bytes before it -- the previous slot's terminator position -- is `jr`, `j`,
    # or an unconditional `b`) is a function entered only by jumps: the shared-
    # return / compiler-split cold-path / trampoline idiom. Left unpromoted,
    # whichever function linearly covers the target absorbs its body, and every
    # OTHER function's tail `j` has no entry to dispatch to at runtime -- a
    # silent NONPLT_MISS of the 0x000e1724 class (found on 2026-07-18 by
    # tools/ghidra_crosscheck.py, 16 live cases). Promotion is safe: codegen's
    # continuation machinery stops the covering function's extent at the new
    # entry and emits a continuation call, so both owners stay correct.
    pending_tail_calls = []
    for t in sorted(jtails):
        if t in functions or not callable_target(t):
            continue
        wb = elf.read_at_vaddr(t - 8, 4)
        if wb is None or len(wb) < 4:
            continue
        if not _is_hard_terminator(int.from_bytes(wb, 'little')):
            continue
        functions.add(t)
        pending_tail_calls.extend(trace(t, trace_ranges_for_entry(t)))
        tail_call_batch = pending_tail_calls
        pending_tail_calls = []
        for c in tail_call_batch:
            if c not in functions and callable_target(c):
                functions.add(c)
                pending_tail_calls.extend(trace(c, trace_ranges_for_entry(c)))
    return pending_tail_calls


def _padded_instruction(d, gap):
    """The address of the first word past the `nop` padding at ``gap``, the word after a return's
    delay slot. ``None`` when no `jr $ra` stands before that slot, when ``gap`` is no `nop`, or
    when the padding ends the image's code."""
    def word_at(address):
        raw = d.elf.read_at_vaddr(address, 4)
        return None if raw is None or len(raw) < 4 else int.from_bytes(raw, "little")
    if word_at(gap) != 0 or word_at(gap - 8) != 0x03E00008:
        return None
    entry = gap
    while in_ranges(entry, d.ranges) and word_at(entry) == 0:
        entry += 4
    return entry if in_ranges(entry, d.ranges) and word_at(entry) is not None else None


def _entry_after_padding(d, gap):
    """The first instruction after the `nop` padding a gap function begins with, or ``None``.

    ``gap`` is the word after a return's delay slot. A compiler or a hand-written block pads
    there to align what follows, so the code starts at the first word that is no `nop`, and a
    pointer to it (a hash loop that jumps to a leaf's address plus its padded size, #5708)
    names that word, not the padding. ``None`` when there is no padding, when known code or
    another entry already has the word, when the padding ends the image's code, or when the word
    is a bare `jr $ra`: as beside known code (_fill_gaps), a thin return stub is an entry only
    when a pointer names it."""
    entry = _padded_instruction(d, gap)
    if (entry is None or entry in d.functions or entry in d.covered or entry in d.non_code
            or int.from_bytes(d.elf.read_at_vaddr(entry, 4), "little") == 0x03E00008):
        return None
    return entry


def _fill_gaps(d, pending_tail_calls):
    elf, ranges, noisy, covered, functions = d.elf, d.ranges, d.noisy, d.covered, d.functions
    callable_target, trace, trace_ranges_for_entry = d.callable_target, d.trace, d.trace_ranges_for_entry
    # Gap fill: a weak-signal address that no known function covers is an indirect-only
    # function (reached through a register the call graph could not resolve). Add it and trace
    # it, which may reveal further calls. Iterate until stable.
    def drain_calls(work):
        while work:
            target = work.pop()
            if target not in functions and callable_target(target):
                functions.add(target)
                work.extend(trace(target, trace_ranges_for_entry(target)))

    # The final tail or weak seed can discover several generations of callees.
    # Drain every frontier even when there is no later weak seed to flush it.
    drain_calls(pending_tail_calls)
    changed = True
    while changed:
        changed = False
        for c in sorted(noisy):
            if in_ranges(c, ranges) and c not in covered and c not in functions:
                # Safety net: if a candidate address immediately follows a
                # covered instruction AND starts with jr $ra, it is a thin
                # return stub that belongs to the preceding function (e.g. a
                # comparator callback embedded in a function's address range).
                # Skip it rather than creating a spurious standalone function.
                if (c - 4) in covered or (c - 8) in covered:
                    wb = elf.read_at_vaddr(c, 4)
                    if wb and len(wb) == 4 and int.from_bytes(wb, 'little') == 0x03e00008:
                        covered.add(c)
                        covered.add(c + 4)
                        continue
                # Reverse safety net: if a candidate address is immediately
                # BEFORE a covered instruction AND starts with jr $ra, it is
                # a tail stub that belongs to the preceding function. Skip it
                # rather than creating a spurious standalone function.
                if (c + 4) in covered or (c + 8) in covered:
                    wb = elf.read_at_vaddr(c, 4)
                    if wb and len(wb) == 4 and int.from_bytes(wb, 'little') == 0x03e00008:
                        covered.add(c)
                        covered.add(c + 4)
                        continue
                after_padding = _entry_after_padding(d, c)
                functions.add(c)
                if after_padding is not None:
                    functions.add(after_padding)
                if ends_in_padding(elf, c, ranges):
                    # Nothing reaches the padding that ends a section, so it is not traced: it
                    # would run on (trace_function) and name what follows as code.
                    covered.update(range(c, span_index(ranges).end_of(c), 4))
                else:
                    drain_calls(trace(c, ranges))
                changed = True


def _owned_spans(d):
    """The executable ranges plus the instructions the traces reached outside them, merged."""
    elf, ranges, file_exec_ranges = d.elf, d.ranges, d.file_exec_ranges
    covered, proven_spans = d.covered, d.proven_spans
    # A direct call, or a called pointer array, can prove that code exists outside named
    # .text sections. Grant the interpreter floor only the instructions reached from those
    # roots, never the surrounding executable PT_LOAD's unowned gaps.
    extra_addresses = sorted({
        address for address in covered
        if not in_ranges(address, ranges)
        and (in_ranges(address, file_exec_ranges) or in_ranges(address, proven_spans))
        and elf.read_at_vaddr(address, 4) is not None
    })
    owned_spans = list(ranges)
    if extra_addresses:
        span_start = extra_addresses[0]
        span_end = span_start + 4
        for address in extra_addresses[1:]:
            if address == span_end:
                span_end += 4
            else:
                owned_spans.append((span_start, span_end))
                span_start, span_end = address, address + 4
        owned_spans.append((span_start, span_end))
    owned_spans.sort()
    merged_ranges = []
    for lo, hi in owned_spans:
        if merged_ranges and lo <= merged_ranges[-1][1]:
            merged_ranges[-1] = (merged_ranges[-1][0], max(merged_ranges[-1][1], hi))
        else:
            merged_ranges.append((lo, hi))
    return merged_ranges


def _run_off_ends(d, owned):
    """The ends of the image's code, named or owned, that traced code runs off, by a line, or by a
    call, a jump, a code pointer or the image's own start in the padding before one."""
    ends = set(d.run_off)
    # A computed jump can reach a pointer's entry without adding it to calls (#6200).
    # A materialized address counts only where it already has a body.
    targets = d.calls | {d.elf.entry} | (d.functions & (d.pointers | d.materialized.keys()))
    for spans in (span_index(d.ranges), span_index(owned)):
        ends.update(spans.end_of(a) for a in targets if ends_in_padding(d.elf, a, spans))
    return ends


def _keep_prologue_seeds(d):
    """Drop every weak seed but a stack-frame prologue (`addiu sp, sp, -n`).

    In an image whose code section also holds its data (a fixed-address ELF overlay), the
    word after a return or a jump is as likely data as a function, and a trace started
    there runs through the data and can swallow the next real function's prologue. A
    prologue word is rare in data, so it stays a seed. Code no seed reaches is outside the
    module's spans (codegen gives such an image only its analysed code), so a jump there
    is a named dispatch miss."""
    def is_prologue(address):
        word = d.elf.read_at_vaddr(address, 4)
        return (word is not None and len(word) == 4
                and (int.from_bytes(word, "little") >> 16) == 0x27BD
                and int.from_bytes(word, "little") & 0x8000)
    d.noisy = {a for a in d.noisy if is_prologue(a)}
    d.jtails = {a for a in d.jtails if is_prologue(a)}


def _seed_capture_entries(d, calls, word_at, method_size, code_candidates, translates):
    """A slot is shared. Prove each extra entry against this piece alone (#6296)."""
    import entry_frame_balance

    if translates is None:
        from codegen import capture_instruction as translates

    def valid_words(addr, profile, body_words=None):
        if profile.unknown_sp or (profile.frame is not None and profile.frame % 8):
            return False
        # A save in the straight-line prologue precedes every path out of it.
        # A conditional save or an ambiguous stack depth proves nothing.
        saved = {}
        pc = addr + 4
        while pc in profile.depths:
            word = word_at(pc)
            if word is None or _cfg_control_transfer(word):
                break
            if word >> 16 == 0xAFBF:
                offset = word & 0xFFFF
                if (profile.frame is None or profile.depth_at(pc) != profile.frame
                        or offset % 4 or offset + 4 > profile.frame):
                    return False
                saved.setdefault(offset, pc)
            pc += 4

        # ``live``: the frame slots that hold the caller's address on every path, and _IN_RA while $ra does.
        # ``places``: where each other register may point, in bytes below the entry $sp.
        def valid(pc, live, places, branch=None):
            word = word_at(pc)
            if word is None or not translates(pc, word, branch):
                return False
            depth = profile.depth_at(pc if branch is None else branch)
            if word >> 16 == 0x8FBF:
                live.add(_IN_RA)
                return depth == profile.frame and (word & 0xFFFF) in live
            writes = _gpr_writes(word)
            if writes == "unknown" or (writes is not None and 31 in writes):
                return False
            base = (word >> 21) & 31
            below = {depth} if base == 29 else places.get(base, ())
            for offset in live - {_IN_RA}:
                if any(entry_frame_balance.store_overlaps_slot(word, at, offset - profile.frame, base) for at in below):
                    live.remove(offset)
            if saved.get(word & 0xFFFF) == pc and _IN_RA in live:
                live.add(word & 0xFFFF)
            for reg in writes or ():
                moved = _moved_stack_places(word, reg, depth, places)
                places.pop(reg, None)
                if moved and reg != 29:
                    places[reg] = moved
            return True

        # A reload needs the save on every path, including back edges and delay slots, and a return needs
        # the caller's address in $ra.
        incoming: dict[int, set[int]] = {}
        pointing: dict[int, dict[int, frozenset[int]]] = {}
        work: list[tuple[int, set[int], dict[int, frozenset[int]], bool]] = [(addr, {_IN_RA}, {}, False)]
        while work:
            pc, live, places, back = work.pop()
            if pc not in profile.depths:
                # An extra body must include every successor, even at the capture edge.
                if body_words is not None:
                    return False
                continue
            if pc in incoming:
                live = live & incoming[pc]
                before = pointing[pc]
                # A pointer that a loop moves counts as elsewhere, like any other whose place is unknown.
                places = {reg: before[reg] if back and reg in before
                          else before.get(reg, frozenset()) | places.get(reg, frozenset())
                          for reg in before.keys() | places.keys()}
                if live == incoming[pc] and places == before:
                    continue
            incoming[pc], pointing[pc] = live.copy(), places.copy()
            word = word_at(pc)
            if word == 0x03E00008 and _IN_RA not in live:
                return False
            if not valid(pc, live, places):
                return False
            if _cfg_control_transfer(word):
                if body_words is not None:
                    body_words.add(pc + 4)
                # The link is written before the delay slot runs, and whether or not the branch is taken.
                link = {31: ()}
                _discard_transfer_link(link, word)
                if not link:
                    live.discard(_IN_RA)
                if word >> 26 == 0 and word & 63 == 9:
                    places.pop((word >> 11) & 31, None)
                likely = entry_frame_balance.branch_likely(word)
                fallthrough = (live.copy(), places.copy()) if likely else (live, places)
                if not valid(pc + 4, live, places, pc):
                    return False
                if not link and _IN_RA in live:
                    return False  # the slot reloaded $ra, and the called routine would return past this one
                target = jump_target(pc, word) if word >> 26 == 2 else branch_target(pc, word)
                if target is not None:
                    work.append((target, live.copy(), places.copy(), target <= pc))
                if _is_hard_terminator(word):
                    continue
                live, places = fallthrough
                pc += 4
            work.append((pc + 4, live, places, False))
        return len(incoming) == len(profile.depths)

    def body(addr):
        if addr in d.functions or addr & 3 or _in_traced_delay_slot(d, addr):
            return None
        # trace_function folds consecutive returns, but a return inside
        # a known body is its epilogue, not another entry.
        if addr in d.covered and _traced_word(d, addr - 8) != 0x03E00008:
            return None
        size = method_size(addr)
        if size:
            return range(addr, addr + size, 4)
        if word_at(addr) is None or not entry_frame_balance.frame_size(d.elf, addr):
            return None
        profile = entry_frame_balance.profile_entry(d.elf, addr, d.ranges)
        words = set(profile.depths)
        if not profile.balanced or profile.tail_deltas or not valid_words(addr, profile, words):
            return None
        if words.isdisjoint(d.covered) and words.isdisjoint(code_candidates):
            return words
        return None

    pending = sorted(calls, reverse=True)

    def admit(addr):
        words = body(addr)
        if words:
            d.functions.add(addr)
            d.covered.update(words)
            for pc in words:
                word = word_at(pc)
                if word >> 26 == 3 and not is_jal_pc_read(pc, word):
                    pending.append(jump_target(pc, word))
            return True
        return False

    while pending:
        admit(pending.pop())

    # A table needs a known entry, and one whose code is all instructions: a
    # captured target may be data. Follow its neighbours in either direction,
    # stopping at data, a missing body or the end of a {pointer, zero} run.
    anchors = {}

    def is_anchor(addr):
        if addr not in anchors:
            profile = entry_frame_balance.profile_entry(d.elf, addr, d.ranges)
            anchors[addr] = bool(profile.depths) and not profile.truncated and valid_words(addr, profile)
        return anchors[addr]

    known = set(d.functions)
    for site, target in _iter_code_words(d.elf, d.ranges):
        if target not in known or site in d.covered or word_at(site) is None or not is_anchor(target):
            continue
        for stride in (4, 8):
            if stride == 8 and word_at(site + 4) != 0:
                continue
            for step in (-stride, stride):
                pos = site + step
                while pos not in d.covered and (stride == 4 or word_at(pos + 4) == 0):
                    addr = word_at(pos)
                    if addr is None or not admit(addr):
                        break
                    pos += step
    while pending:
        admit(pending.pop())


def _seed_overlay_methods(d, shadow, code_candidates, capture_calls=None, capture_check=None):
    """Find short return methods in a fixed overlay's own tables (#6318).

    Look between and after the traced functions for consecutive pointers or {pointer, zero} pairs.
    Two distinct known frame entries must identify the run in a program file.
    A capture has its own evidence from the run and the main program (#6296).
    Only use the final discovery, so withdrawn entries cannot vouch for a table.
    """
    frames = d.noisy & d.functions  # _keep_prologue_seeds
    if capture_calls is None and len(frames) < 2:
        return
    lo, hi = d.ranges[0]
    blocked = shadow | d.non_code

    def word_at(addr):
        if lo <= addr <= hi - 4 and addr not in blocked:
            raw = d.elf.read_at_vaddr(addr, 4)
            if raw and len(raw) == 4:
                return int.from_bytes(raw, "little")
        return None

    def result(w):
        # Set v0 with a move (addu, or), a constant (addiu, ori) or a field load (lw).
        return w is not None and (w in (0x00001021, 0x00001025, 0x00801021, 0x00801025)
                                  or w >> 16 in (0x2402, 0x3402, 0x8C82))

    def method_size(addr):
        # Any word addressed elsewhere may be data, even if subtracting an offset would call the method.
        if addr in code_candidates or addr + 4 in code_candidates or addr + 4 in d.functions:
            return 0
        first, second = word_at(addr), word_at(addr + 4)
        if first == 0x03E00008 and (second == 0 or result(second)):
            return 8
        if (result(first) and second == 0x03E00008 and word_at(addr + 8) == 0
                and addr + 8 not in code_candidates and addr + 8 not in d.functions):
            return 12
        return 0

    if capture_calls is not None:
        _seed_capture_entries(d, capture_calls, word_at, method_size, code_candidates, capture_check)
        return

    pointers = {}
    sizes = {}
    for site, target in _iter_code_words(d.elf, [(lo, hi)]):
        if site in d.covered or site in blocked or target & 3 or not lo <= target < site:
            continue
        if target in d.functions:
            pointers[site] = target
        elif (size := method_size(target)) and target + size <= site:
            pointers[site] = target
            sizes[target] = size

    def foreign(site, stride):
        # An inherited method in another program file, or an empty {0, 0} pair. A lone zero
        # is no entry: it is the second half of a pair, or data.
        target = word_at(site)
        if target is None or site in d.covered or (stride == 8 and word_at(site + 4) != 0):
            return False
        if target == 0:
            return stride == 8
        return target & 3 == 0 and 0x08800000 <= target < 0x0C000000 and not lo <= target < hi

    # Visit each run once per layout. Newly named methods never count as frames.
    # Up to two empty or foreign entries in a row do not end a run.
    named, adjacent = set(), set()
    for stride in (4, 8):
        records = pointers if stride == 4 else {
            site: target for site, target in pointers.items() if word_at(site + 4) == 0}
        seen = set()
        for site in sorted(records):
            if site in seen:
                continue
            run = set()
            while site in records or (foreign(site, stride) and any(
                    site + stride * k in records for k in (1, 2))):
                if site in records:
                    run.add(records[site])
                    seen.add(site)
                site += stride
            if len(run & frames) >= 2:
                methods = run - d.functions
                named.update(methods)
                adjacent.update(a for a in methods if a + sizes[a] in methods
                                and a + sizes[a] not in d.covered)

    # A method ends where a known frame begins, or it follows a traced return and its slot, possibly
    # after an alignment nop. Work in code order so consecutive methods can follow one another.
    # Inside a gap between frames, two consecutive bodies named by the same
    # table can start a sequence even if the preceding code was never traced.
    # trace_function folds adjacent returns, so even a covered one needs an entry.
    first_frame, last_frame = min(frames), max(frames)
    for addr in sorted(named):
        prev = addr - 8
        if word_at(addr - 4) == 0 and addr - 4 not in d.covered:
            prev -= 4
        after_return = (prev in d.covered and prev + 4 in d.covered
                        and word_at(prev) == 0x03E00008 and not _in_traced_delay_slot(d, prev))
        if after_return or addr + sizes[addr] in frames or (addr in adjacent and first_frame < addr < last_frame
                            and addr not in d.covered):
            d.functions.add(addr)
            d.covered.update(range(addr, addr + sizes[addr], 4))


def _seed_only_entries(d, entries):
    """Make ``entries`` the image's only seeds.

    An image of bytes a run captured from guest memory (tools/code_capture.py, #1933) is a
    window around code the game installed at run time: nothing in it says where that code
    ends, and the rest of the window is whatever the game kept there. No word is a seed by its
    shape. Only a known slot can supply further evidence (_seed_capture_entries)."""
    d.hc.clear()
    d.hc.update(a for a in entries if (a & 3) == 0 and d.in_text(a))
    d.noisy.clear()
    d.jtails.clear()


def _traced_word(d, addr):
    """The word at ``addr`` when it is traced code, else ``None``."""
    if addr not in d.covered:
        return None
    raw = d.elf.read_at_vaddr(addr, 4)
    return None if raw is None or len(raw) < 4 else int.from_bytes(raw, "little")


def _in_traced_delay_slot(d, addr):
    """Whether ``addr`` is the delay slot of a traced control transfer, likely or not."""
    word = _traced_word(d, addr - 4)
    return word is not None and _cfg_control_transfer(word)


class _BlockLeaderCensus:
    """The basic-block leaders of an image's traced code (_seed_materialized_code), as a
    container: ``addr in census``.

    A leader is an address another path can enter at: a function start or call target,
    every seed and materialized address (callbacks and exception entries the code names),
    every code pointer another image holds into this one, every word of the image (a jump
    table, or a pad an in-image word names: in a mixed image the code section holds the
    tables), the target of a traced direct branch or jump, and the word after each traced
    control transfer's delay slot (and after an `eret`). The image's words and its branch
    and jump edges are read once. The leaders the traced code makes are a set that only
    grows: trace() adds those of the words newly traced, so no traced word is read twice.
    The function starts, call targets and seeds are the discovery's own sets, read live."""

    def __init__(self, d, entry_hints=()):
        self.d = d
        image_words = {word for _addr, word in _iter_code_words(d.elf, d.ranges)}
        self.fixed = frozenset(image_words | data_section_words(d.elf)
                               | set(entry_hints or ()) | {d.elf.entry})
        self.edge_targets = {}  # source -> the targets of its direct branch or jump
        for edges in (direct_branch_edges(d.elf, d.ranges), direct_j_edges(d.elf, d.ranges)):
            for target, sources in edges.items():
                for source in sources:
                    source = source[0] if isinstance(source, tuple) else source
                    self.edge_targets.setdefault(source, []).append(target)
        self.traced = set()

    def __contains__(self, addr):
        d = self.d
        return (addr in self.traced or addr in self.fixed or addr in d.functions
                or addr in d.calls or addr in d.hc or addr in d.noisy or addr in d.jtails
                or addr in d.materialized)

    def restart(self):
        """Forget the traced code's leaders and take those of the traced code as it is now."""
        self.traced = set()
        self.trace(self.d.covered)

    def trace(self, addrs):
        """Add the leaders the newly traced words ``addrs`` make; return the new ones."""
        d, traced, new = self.d, self.traced, []
        for addr in addrs:
            found = list(self.edge_targets.get(addr, ()))
            word = _traced_word(d, addr)
            if word is not None:
                if _cfg_control_transfer(word):
                    found.append(addr + 8)
                elif _cfg_is_eret(word):
                    found.append(addr + 4)
            for leader in found:
                if leader not in traced:
                    traced.add(leader)
                    new.append(leader)
        return new


def _register_jump(d, site):
    """The register a traced `jr`/`jalr` at ``site`` jumps through, or ``None`` (not traced,
    not such a jump, or `$zero`/`$ra`)."""
    word = _traced_word(d, site)
    if word is None or word >> 26 != 0 or (word & 0x3F) not in (0x08, 0x09):
        return None
    reg = (word >> 21) & 0x1F
    return None if reg in (0, 31) else reg


def _discovery_state(d):
    """A copy of what d.discover() changes, for _restore_discovery."""
    walked = d.walked_by_ranges
    return (set(d.covered), set(d.calls), set(d.hc), set(d.functions), set(d.run_off),
            list(d.proven_spans),
            None if walked is None else {key: set(words) for key, words in walked.items()})


def _restore_discovery(d, state):
    """Return the discovery, in place, to a _discovery_state copy."""
    covered, calls, hc, functions, run_off, proven_spans, walked = state
    for live, saved in ((d.covered, covered), (d.calls, calls), (d.hc, hc),
                        (d.functions, functions), (d.run_off, run_off)):
        live.clear()
        live.update(saved)
    d.proven_spans[:] = proven_spans
    if walked is not None:
        d.walked_by_ranges.clear()
        d.walked_by_ranges.update({key: set(words) for key, words in walked.items()})


def _traced_block_start(d, site, leaders):
    """The first address of the basic block of traced code that ends at ``site``: the walk
    back stops at a leader, at untraced bytes, and after a control transfer."""
    start = site
    while start not in leaders:
        word = _traced_word(d, start - 4)
        if word is None or _cfg_control_transfer(word):
            break
        start -= 4
    return start


def _traced_call_target(d, site, reg, leaders, start=None):
    """The address a `lui reg` / `addiu reg, reg` (or `ori`) pair builds in ``reg`` for the
    `jr`/`jalr` at ``site``, or ``None``. ``start``, when given, is the block's first word
    (_traced_block_start of the same leaders).

    The rule, in basic-block terms: the `lui`, the low half and the jump lie in one basic
    block of traced code (no leader after the block's first word, so no other path enters
    between them); none of the three sits in a delay slot, likely or not (the jump's own
    delay slot follows it and does not matter); the low half is the last write of ``reg``
    before the jump and the `lui` the last write before the low half. Any other definition
    (a load, an `addu`, an incoming argument, an encoding _gpr_writes does not classify)
    gives ``None``."""
    if start is None:
        start = _traced_block_start(d, site, leaders)
    low = _defining_word(d.elf, start, site, reg)
    if low is None:
        return None
    l_addr, l_word = low
    op = l_word >> 26
    if op not in (0x09, 0x0D) or (l_word >> 21) & 0x1F != reg:
        return None
    high = _defining_word(d.elf, start, l_addr, reg)
    if high is None or high[1] >> 26 != 0x0F:
        return None
    if any(_in_traced_delay_slot(d, a) for a in (high[0], l_addr, site)):
        return None
    upper = (high[1] & 0xFFFF) << 16
    if op == 0x09:
        lo = l_word & 0xFFFF
        target = (upper + lo - (0x10000 if lo & 0x8000 else 0)) & 0xFFFFFFFF
    else:
        target = upper | (l_word & 0xFFFF)
    if (target & 3) or not in_ranges(target, d.ranges) \
            or not _relocated_as(d.relocated, l_addr, "lo16"):
        return None
    return target


def _seed_materialized_code(d, entry_hints=(), work=None):
    """Make functions of the addresses traced code materializes and then calls or jumps to.

    In an image whose code section also holds its data, a materialized address that is
    neither a prologue nor `jr $ra` (a callback such as `lw v0, 0(a1); jr ra`) is no seed
    of its own (_keep_prologue_seeds). `la a1, table` forms the same `lui`/`addiu` pair
    as `la a0, cb`, and a table of zeros, small integers or floats decodes as well as code
    does, so neither the pair nor the bytes say which is code. The evidence is the flow:
    the address becomes a function when traced code builds it with a `lui`/`addiu` (or
    `ori`) pair in one register and that register is the target of a traced `jr`/`jalr`
    (_traced_call_target), all three in one basic block (_BlockLeaderCensus).

    The evidence must hold against the final traced code, not the code traced when a
    target was accepted: a function found later can branch into the block of a pair
    accepted before it (to its `addiu`), and then the pair is no evidence. So the pass
    runs to a fixpoint. Each round checks the call sites whose block the last round
    changed (a new leader or newly traced word in it, or just before it), accepts the
    targets they name and traces them all at once; each new function may call further
    addresses. Once a round accepts nothing, every accepted target is checked against the
    final leaders. A target no traced site names any more is withdrawn and refused from
    then on: the discovery returns to its state before the pass, which drops the code
    traced only through that target, and the pass runs again. Every target that fails
    the same final check is withdrawn together, in one rerun. Each rerun refuses at least
    one more target for good, so the pass ends.

    A withdrawn target stays refused even when the final traced code would give it valid
    evidence (the code that invalidated it may itself be withdrawn in a later rerun).
    That is deliberate and fail-closed: the target never gets executable authority, and
    it stays in the returned candidates and on stderr, so a later call into it is a named,
    terminating dispatch miss. Re-admitting it could cycle, because the leaders come from
    code that is reachable only through targets.

    Worst case: the reruns are bounded by the cascade depth (withdrawing one target
    enables evidence that withdraws the next), at most the number of targets, and each
    rerun repeats the whole pass, so a cascade of n links costs O(n^2) site checks. A
    test pins 200 links at 201 attempts and 140900 site checks. Without a cascade the
    pass is one attempt. A round costs one trace of the new targets
    and one check of each changed site: the leaders the traced code makes are added as it
    is traced (_BlockLeaderCensus.trace), never recounted.

    Returns the materialized addresses with no such evidence whose `la` low half is
    traced, and the withdrawn targets: they stay outside the spans, with no executable
    authority, for the caller to name. ``work``, when a dict, receives the pass's
    operation counts: attempts (runs from the pre-pass state), rounds, traces (calls to
    d.discover), site_checks (call sites checked) and block_words (words their block
    walks read)."""
    census = _BlockLeaderCensus(d, entry_hints)
    counts = {"attempts": 0, "rounds": 0, "traces": 0, "site_checks": 0, "block_words": 0}
    before = _discovery_state(d)
    withdrawn = set()
    while True:
        counts["attempts"] += 1
        census.restart()
        named, starts = {}, {}  # call site -> the target it names now / its block's start
        sites = [a for a in sorted(d.covered) if _register_jump(d, a) is not None]
        pending, accepted = sites, set()
        while pending:
            counts["rounds"] += 1
            batch = set()
            for site in pending:
                start = _traced_block_start(d, site, census)
                target = _traced_call_target(d, site, _register_jump(d, site), census, start)
                counts["site_checks"] += 1
                counts["block_words"] += (site - start) // 4 + 1
                named[site], starts[site] = target, start
                if (target is not None and target not in withdrawn and target not in d.non_code
                        and target not in d.functions and target not in d.covered):
                    batch.add(target)
            if not batch:
                break
            accepted |= batch
            covered, functions, calls, hc = (
                set(d.covered), set(d.functions), set(d.calls), set(d.hc))
            d.functions.update(batch)
            d.discover(sorted(batch))
            counts["traces"] += 1
            traced = d.covered - covered
            new_sites = {a for a in traced if _register_jump(d, a) is not None}
            if new_sites:
                sites = sorted(set(sites) | new_sites)
            # A site's result reads its block and the word before it, so only an event in
            # [start - 4, site] can change it: blocks end at their jump, so the first site
            # at or after an event is the only one whose block can hold it.
            pending = set(new_sites)
            for addr in (traced.union(census.trace(traced), d.functions - functions,
                                      d.calls - calls, d.hc - hc)):
                i = bisect.bisect_left(sites, addr)
                if i < len(sites) and sites[i] in starts and addr >= starts[sites[i]] - 4:
                    pending.add(sites[i])
            pending = sorted(pending)
        lost = accepted - set(named.values())
        if not lost:
            break
        withdrawn |= lost
        _restore_discovery(d, before)
    if work is not None:
        work.update(counts)
    return frozenset(
        target for target, sites in d.materialized.items()
        if target not in d.functions and target not in d.covered
        and any(site in d.covered for site in sites)) | (withdrawn - d.functions - d.covered)


def analyze(elf, extra_spans=None, cfg_gate=False, trace_memo=True, report=None,
            entry_hints=None, mixed_code_data=False, seeds=None, seed_check=None,
            entries=None, capture_check=None):
    # `seeds` are guest addresses a run reached as dispatch misses (tools/miss_seeds.py, #1848):
    # extra function entries for this build. `report["miss_seeds"]` maps each to its status (see
    # `_resolve_seeds`, which takes `seed_check`). None changes nothing.
    # `entries`, when not None, are the image's only seeds (_seed_only_entries): the targets a
    # run called in code it captured from guest memory (tools/code_capture.py, #1933).
    if seeds is None:
        return _analyze(elf, extra_spans, cfg_gate, trace_memo, report, entry_hints,
                        mixed_code_data, entries=entries, capture_check=capture_check)

    unseeded = _analyze(elf, extra_spans, cfg_gate, trace_memo, None, entry_hints,
                        mixed_code_data, entries=entries, capture_check=capture_check)

    def run(with_seeds, run_report=None, unusable=None, unproven=None):
        return _analyze(elf, extra_spans, cfg_gate, trace_memo, run_report, entry_hints,
                        mixed_code_data, with_seeds, {} if unusable is None else unusable,
                        unseeded[1], {} if unproven is None else unproven, entries=entries, capture_check=capture_check)
    return _resolve_seeds(unseeded, run, seeds, seed_check, report)


def _analyze(elf, extra_spans, cfg_gate, trace_memo, report, entry_hints,
             mixed_code_data=False, seeds=(), unusable=None, floor=(), unproven=None,
             entries=None, capture_check=None):
    # trace_memo=False runs the uncached per-start walks; the output is the same either way
    # (tests pin the two against each other).
    # `entry_hints` are code pointers another image holds into this one (data_section_words).
    # `mixed_code_data` names an image whose code section also holds its data
    # (_keep_prologue_seeds); the addresses its traced code materializes are code only when
    # that code calls or jumps to them (_seed_materialized_code).
    # `report`, when a dict, receives the discovery state the import-stub census reads:
    # covered (every traced instruction address), calls (every direct-call target seen),
    # and hc (the high-confidence seeds), and code_candidates: the materialized addresses
    # of a mixed image left outside its code for want of evidence, with
    # materialized_code_work, the operation counts of that pass (empty for other images).
    # The return value is unchanged.
    # `seeds` are extra entries; `unusable`, a dict, receives why any of them cannot be one.
    # `floor` is the owned spans of the same analysis without seeds; `unproven`, a dict, receives
    # why a seed added off that floor is not proven an entry.
    # `report` also receives non_code ({withdrawn address: (first reserved word, why)}) and
    # non_code_words, the words proven non-code (the void): both empty unless the image has
    # no relocation evidence (_non_code_entries). And it receives run_off, by which code
    # generation tells the padding that something runs from the rest (_run_off_ends).
    non_code, void, shadow, kept, evidence_cache = {}, frozenset(), frozenset(), frozenset(), {}
    proven_spans = ()
    while True:
        d, structural, code_candidates, materialized_code_work = _discover(
            elf, extra_spans, cfg_gate, trace_memo, entry_hints, mixed_code_data, seeds,
            unusable, floor, unproven, entries, non_code, shadow, kept, proven_spans)
        if d.relocated is not None:
            break
        # Termination: every pass that continues adds at least one address to `non_code`,
        # which only grows and holds addresses of this image's code ranges, a finite set.
        # No pass limit is needed or applied.
        found, void, shadow = _non_code_entries(d, structural, evidence_cache)
        if not found:
            break
        non_code.update(found)
        # Every entry that is not withdrawn stays one in the next pass, so a pass only adds
        # boundaries: no body that stays runs on into words it did not own before. It stays with
        # its code: the spans a called pointer array proved go along, because discover() proves
        # them only for entries it does not know yet (#6294).
        kept = frozenset(d.functions) - frozenset(non_code)
        proven_spans = tuple(d.proven_spans)

    if mixed_code_data and d.relocated is None and len(d.ranges) == 1:
        if entries is None:
            _seed_overlay_methods(d, shadow, code_candidates)
        elif entry_hints is not None:
            _seed_overlay_methods(d, shadow, code_candidates, entry_hints, capture_check)
    merged_ranges = _owned_spans(d)
    if report is not None:
        report.update(covered=d.covered, calls=d.calls, hc=d.hc,
                      run_off=_run_off_ends(d, merged_ranges),
                      code_candidates=code_candidates - d.covered - d.functions,
                      materialized_code_work=materialized_code_work,
                      non_code=dict(non_code), non_code_words=frozenset(void))
    return d.functions, merged_ranges


def _discover(elf, extra_spans, cfg_gate, trace_memo, entry_hints, mixed_code_data, seeds,
              unusable, floor, unproven, entries, non_code, shadow, kept=frozenset(),
              proven_spans=()):
    """One discovery of the image with the given withdrawals: (state, structural seeds,
    code_candidates, materialized_code_work). The structural seeds are the ones the image's
    format names (entry point, exports and the init array, import stubs) and the ones a run
    reached (entries, miss seeds): no withdrawal touches them. A data-section pointer or an
    executable's pointer into the image is not one: without relocation evidence a data word that
    equals a text address may be a coincidence. `kept` are the previous pass's entries that were
    not withdrawn: they stay entries, but not structural ones. `proven_spans` are the spans that
    pass proved to hold the code of some of them (_Discovery.proven_spans)."""
    d = _Discovery(elf, extra_spans, cfg_gate, trace_memo)
    d.non_code = frozenset(non_code)
    d.shadow = frozenset(shadow)
    _seed_entry_point(d)
    _seed_prologues_and_terminators(d)
    _seed_module_exports(d)
    structural = set(d.hc)
    _seed_import_stubs(d, structural)
    _seed_function_pointer_tables(d, entry_hints)
    _seed_computed_goto_pads(d)
    _seed_address_materializations(d)
    # Neither the eight-byte stub sweep nor a gap kept across a withdrawal is a pointer.
    d.pointers = d.hc
    d.hc = structural | d.pointers
    if mixed_code_data:
        _keep_prologue_seeds(d)
    if entries is not None:
        _seed_only_entries(d, entries)
        structural = set(d.hc)
    if seeds:
        hc = set(d.hc)
        unusable.update(_seed_miss_targets(d, seeds, floor, unproven))
        # A seed a run reached is structural whether this added it or a sweep already had.
        structural |= (d.hc - hc) | (set(seeds) & d.hc)
    d.hc |= kept - d.non_code
    d.proven_spans.extend(proven_spans)
    if d.non_code:
        d.hc -= d.non_code
        d.noisy -= d.non_code
        d.jtails -= d.non_code

    # Trace each function's extent from the high-confidence seeds, following discovered calls.
    d.functions = set(d.hc)
    d.discover(list(d.hc))
    pending_tail_calls = _promote_tail_calls(d)
    _fill_gaps(d, pending_tail_calls)
    code_candidates = frozenset()
    materialized_code_work = {}
    if mixed_code_data:
        code_candidates = _seed_materialized_code(d, entry_hints, materialized_code_work)

    # The late passes can reach start-up code that calls a pointer array (a function
    # entered only through a pointer or the gap fill); seed those arrays too.
    d.discover([])
    return d, structural, code_candidates, materialized_code_work


# ---- Non-code in an image without relocation evidence ------------------------------------
#
# Every relocation gate of the seed sweeps reads "no relocation map" as "every word is an
# address" (_relocated_as). In an image whose code section also holds data, a data word that
# looks like a `j`, an `la` pair, a table of pointers or a frame prologue then seeds a function,
# and its body runs through the data. The analysis therefore judges, in such an image, every
# seed the image's structure does not name by the body code generation would emit for it, and
# withdraws the ones whose body holds a word reserved_encoding judges no instruction: code
# generation could not translate that body either.


def _non_code_evidence(elf, ranges, cache):
    """{word address: why} for the words of ``ranges`` reserved_encoding judges no instruction.

    Each range is read once (``cache``, keyed by range, keeps the answer across passes), so
    the scan costs one read per range, not one per word."""
    found = {}
    for lo, hi in ranges:
        key = (lo, hi)
        if key not in cache:
            cache[key] = {
                address: why for address, word in _iter_code_words(elf, (key,))
                if (why := reserved_encoding(word))
            }
        found.update(cache[key])
    return found


# The edges of a generated body walk: a fall-through, a call's return or a `j` (no body runs
# on into another entry along one); a conditional branch's taken or not-taken edge (the unsplit
# walk follows one into another entry); the word after the delay slot of the `b` idiom or of a
# `bal` that is a jump, not a call (#3585) (only a guest patch makes a body run on there).
_BODY_SEQ, _BODY_BRANCH, _BODY_AFTER_B = 0, 1, 2


class _BodyWalk:
    """The body code generation's walk (codegen.function_flow) gives an entry, over one range
    list, every address of ``boundaries`` being an entry of its own.

    The generated walk ends a body at another entry on a fall-through, a call's return and a
    `j`. On a conditional edge its unsplit form runs on into another entry, its split form
    (a body over the region-split threshold) does not. A word's step depends only on the word,
    its address and the ranges, never on the entry walked from, so each answer below is one
    walk over all its starts: a word is stepped once whatever number of bodies own it."""

    def __init__(self, elf, ranges, boundaries, jumps):
        self.elf, self.ranges = elf, span_index(list(ranges))
        self.boundaries, self.jumps = boundaries, jumps
        self.steps, self.words = {}, {}

    def word(self, pc):
        """The word at ``pc``, or None where the image has no four bytes."""
        if pc not in self.words:
            raw = self.elf.read_at_vaddr(pc, 4)
            self.words[pc] = (None if raw is None or len(raw) < 4
                              else int.from_bytes(raw[:4], "little"))
        return self.words[pc]

    def step(self, pc):
        """(delay slot or None, ((successor, edge), ...)) of the word at ``pc``, by
        codegen._walk_body's rules for that word."""
        known = self.steps.get(pc)
        if known is None:
            word = self.word(pc)
            known = (None, ()) if word is None else self._step(pc, word)
            self.steps[pc] = known
        return known

    def _may_go_elsewhere(self, pc):
        """Whether a path through the word at ``pc`` may go where the walk does not follow,
        so the word's followed successors prove nothing about it: a call (the callee may
        never return), a `break`, or a conditional branch whose target lies outside the
        ranges."""
        word = self.word(pc)
        if word is None:
            return True
        op, funct = word >> 26, word & 0x3F
        if op == 3:
            return not (_relocated_as(self.jumps, pc, "jump26") and is_jal_pc_read(pc, word))
        if op == 0 and funct == 0x09 and (word >> 11) & 0x1F:             # linked jalr
            return True
        if op == 0 and funct == 0x0D:                                       # break
            return True
        if op == 1 and _linked_branch_is_call(self.elf, pc, word, self.ranges):
            return True
        return is_cond_branch(word) and not in_ranges(branch_target(pc, word), self.ranges)

    def _step(self, pc, word):
        op, funct = word >> 26, word & 0x3F
        if op == 3 or (op == 0 and funct == 0x09 and (word >> 11) & 0x1F):  # jal, linked jalr
            return pc + 4, ((pc + 8, _BODY_SEQ),)
        if op == 0 and funct in (0x08, 0x09):                               # jr, jalr $zero
            return pc + 4, ()
        if op == 2:                                                         # j
            target = jump_target(pc, word)
            if (target != pc and _relocated_as(self.jumps, pc, "jump26")
                    and in_ranges(target, self.ranges)):
                return pc + 4, ((target, _BODY_SEQ),)
            return pc + 4, ()
        if (op == 0 and funct == 0x0C) or word == 0x42000018:              # syscall, eret
            return None, ()
        if op == 1 and _linked_branch_is_call(self.elf, pc, word, self.ranges):
            return pc + 4, ((pc + 8, _BODY_SEQ),)
        if is_cond_branch(word):
            target = branch_target(pc, word)
            edges = [(target, _BODY_BRANCH)] if in_ranges(target, self.ranges) else []
            after = (_BODY_AFTER_B if branch_kind(word) == BRANCH_UNCOND
                     or (op == 1 and _linked_branch_is_jump(self.elf, pc, word, self.ranges))
                     else _BODY_BRANCH)
            edges.append((pc + 8, after))
            return pc + 4, tuple(edges)
        return None, ((pc + 4, _BODY_SEQ),)

    def _follows(self, successor, edge, unsplit):
        if edge == _BODY_SEQ:
            return successor not in self.boundaries
        if unsplit:
            return True
        return edge == _BODY_BRANCH and successor not in self.boundaries

    def reach(self, starts, *, patched_fallthrough=True):
        """Every word a body of one of ``starts`` may own: the unsplit walk's, and past the
        `b` idiom too. No form of the generated walk owns a word outside it. With
        ``patched_fallthrough=False``, omit edges that only a guest patch can expose: those
        possible paths protect bytes, but cannot prove that another seed is an entry."""
        seen, words, stack = set(), set(), list(starts)
        while stack:
            pc = stack.pop()
            if pc in seen or not in_ranges(pc, self.ranges):
                continue
            seen.add(pc)
            words.add(pc)
            slot, edges = self.step(pc)
            if slot is not None:
                words.add(slot)
            stack.extend(s for s, edge in edges
                         if s not in seen and self._follows(s, edge, True)
                         and (patched_fallthrough or edge != _BODY_AFTER_B))
        return words

    def doomed(self, starts, evidence):
        """The words of the reach of ``starts`` from which every path runs into a word of
        ``evidence``: no path returns, calls (the callee may never return), leaves the ranges
        (a jump or a branch out of them), stops at a `jr`, syscall, `break` or `eret`, enters
        another entry along a fall-through or `j`, or loops for ever without one. Such a word
        can never run as part of working code. A transfer whose delay slot is evidence is
        doomed, except a branch-likely, whose slot runs only when it is taken: its path not
        taken must be doomed too. The delay slot of a doomed transfer is a word of its own as
        well (a call or jump may land on it): it is doomed only when it is evidence, or an
        ordinary word that runs on into a doomed word."""
        seen, stack, nodes = set(), list(starts), {}
        while stack:
            pc = stack.pop()
            if pc in seen or not in_ranges(pc, self.ranges):
                continue
            seen.add(pc)
            slot, edges = self.step(pc)
            followed = [s for s, edge in edges if self._follows(s, edge, True)]
            leaves = (len(followed) < len(edges) or self._may_go_elsewhere(pc)
                      or any(not in_ranges(s, self.ranges) for s in followed))
            nodes[pc] = (slot, followed, leaves)
            stack.extend(s for s in followed if s not in seen)
        doomed, pending, back = set(), {}, {}
        wave = []
        for pc, (slot, followed, leaves) in nodes.items():
            if slot is not None and slot in evidence and pc not in evidence \
                    and _cfg_branch_likely(self.word(pc)):
                if pc + 8 in followed and not leaves:      # not taken: the slot is skipped
                    pending[pc] = 1
                    back.setdefault(pc + 8, []).append(pc)
            elif pc in evidence or (slot is not None and slot in evidence):
                doomed.add(pc)
                wave.append(pc)
            elif followed and not leaves:
                pending[pc] = len(set(followed))
                for s in set(followed):
                    back.setdefault(s, []).append(pc)
        while wave:
            for previous in back.get(wave.pop(), ()):
                if previous in doomed:
                    continue
                pending[previous] -= 1
                if pending[previous] == 0:
                    doomed.add(previous)
                    wave.append(previous)
        words = set(doomed)
        for pc in doomed:
            slot = nodes[pc][0]
            if slot is None or slot in nodes:
                continue
            after = slot + 4
            if slot in evidence or (
                    self.step(slot) == (None, ((after, _BODY_SEQ),))
                    and not self._may_go_elsewhere(slot)
                    and self._follows(after, _BODY_SEQ, True)
                    and (after in doomed or after in evidence)):
                words.add(slot)
        return words

    def without_live_slots(self, void):
        """``void`` less every word that is the delay slot of a transfer outside it: that
        word runs as the slot whenever the transfer runs, so it stays executable."""
        void = set(void)
        for word in sorted(void):            # ascending: a slot kept keeps its own slot
            if word - 4 not in void and self.step(word - 4)[0] == word:
                void.discard(word)
        return void

    def reserved(self, starts, evidence):
        """{start: (address, why)} for each of ``starts`` whose body holds a word of
        ``evidence``, naming the lowest such word. The body is the split walk's (no edge
        enters another entry, nothing runs past the `b` idiom), which every form of the
        generated walk owns: a body judged here to hold such a word holds it in every form.

        One walk records each word's predecessors; a walk back from each word of evidence,
        the lowest first, then marks every word whose body reaches it."""
        seen, back, stack, marked = set(), {}, list(starts), []
        while stack:
            pc = stack.pop()
            if pc in seen or not in_ranges(pc, self.ranges):
                continue
            seen.add(pc)
            slot, edges = self.step(pc)
            hits = [a for a in (pc, slot) if a is not None and a in evidence]
            if hits:
                marked.append((min(hits), pc))
            for successor, edge in edges:
                if self._follows(successor, edge, False):
                    back.setdefault(successor, []).append(pc)
                    if successor not in seen:
                        stack.append(successor)
        lowest = {}
        for hit, pc in sorted(marked):
            if pc in lowest:
                continue
            lowest[pc] = hit
            wave = [pc]
            while wave:
                for previous in back.get(wave.pop(), ()):
                    if previous not in lowest:
                        lowest[previous] = hit
                        wave.append(previous)
        return {a: (lowest[a], evidence[lowest[a]]) for a in starts if a in lowest}


def _non_code_entries(d, structural, evidence_cache=None):
    """({candidate to withdraw: (lowest reserved word its body holds, why)}, the void, the
    shadow).

    The candidates are every seed and call target of this discovery that its structure does
    not name, whether or not it became an entry: a weak seed that a withdrawn body covered
    would otherwise become an entry only in the next pass, one layer of data at a time. Each
    candidate and each entry is judged by its body (_BodyWalk), every entry and every address
    already withdrawn ending it, as code generation's walk ends it:

    - a candidate whose body holds a reserved word is withdrawn, unless a body that stays
      reaches it without a guest patch: code generation could not have translated its body,
      so the withdrawal takes no translation away;
    - a candidate that is the padding after a return (_padded_instruction) is judged by the code
      it pads: an entry there ends the candidate's own body before any reserved word;
    - an entry the structure names, and every candidate or entry whose body holds no reserved
      word, stays, and its possible reach, including guest patches, is owned.

    No verdict depends on another, nor on the order of the walks (_entry_order). The shadow is
    what withdrawn bodies reach and no body that stays may own: the next discovery takes no
    evidence and seeds no gap there. The void is the part of the shadow from which every path runs
    into a reserved word (_BodyWalk.doomed): proven never to run as working code, it leaves the
    executable spans. The rest of the shadow stays executable, as it was before the withdrawal.
    An image whose code holds no reserved word has nothing to withdraw and is not walked."""
    spans = sorted({*d.ranges, *d.file_exec_ranges, *d.proven_spans})
    evidence = _non_code_evidence(d.elf, spans, {} if evidence_cache is None else evidence_cache)
    if not evidence:
        return {}, frozenset(), frozenset()
    candidates = {a for a in d.functions | d.hc | d.noisy | d.jtails | d.calls
                  if (a & 3) == 0 and a not in structural and d.callable_target(a)}
    boundaries = frozenset(d.functions) | d.non_code
    groups = {}
    for a in _entry_order(candidates | d.functions | d.non_code):
        groups.setdefault(tuple(d.trace_ranges_for_entry(a)), []).append(a)
    walks = {ranges: _BodyWalk(d.elf, ranges, boundaries, d.jumps) for ranges in groups}
    hits, reached, owned = {}, set(), set()
    for ranges, starts in groups.items():
        hits.update(walks[ranges].reserved(starts, evidence))
    for gap in sorted(candidates - hits.keys()):
        padded = _padded_instruction(d, gap)
        if padded in hits and padded not in structural:
            hits[gap] = hits[padded]
    for ranges, starts in groups.items():
        # Every clean body stays, an entry's or not: a clean seed that a data body's trace ran
        # over first is not an entry yet, and becomes one once that body is withdrawn.
        clean = [a for a in starts
                 if a not in d.non_code and (a in structural or a not in hits)]
        # A possible patch past a taken branch keeps those bytes executable, but is not
        # evidence that a reserved data seed on that path is itself a callable entry.
        reached |= walks[ranges].reach(clean, patched_fallthrough=False)
        owned |= walks[ranges].reach(clean)
    found = {a: hits[a] for a in sorted(candidates) if a in hits and a not in reached}
    # The void excludes the reach of every body that stays: every clean one (above), and every
    # entry not withdrawn, hits included: an entry kept because another body holds its word (as
    # a delay slot, say) still has a generated body, a stub's walk included, and that body may
    # run on into a withdrawn word.
    void, shadow = set(), set()
    for ranges, starts in groups.items():
        withdrawn = [a for a in starts if a in found or a in d.non_code]
        shadow |= walks[ranges].reach(withdrawn)
        void |= walks[ranges].doomed(withdrawn, evidence)
        owned |= walks[ranges].reach([a for a in starts if a in d.functions and a not in found])
    # Withdrawn padding only runs on into the code it pads, so it is void when that code is.
    for gap in sorted(found.keys() | d.non_code):
        padded = _padded_instruction(d, gap)
        if padded in void:
            void.update(range(gap, padded, 4))
    # A word a body that stays runs, or the delay slot of a transfer that stays, is not void.
    void = next(iter(walks.values())).without_live_slots(void - owned) if walks else set()
    return found, frozenset(void), frozenset(shadow - owned)


def _entry_order(entries):
    """The order _non_code_entries walks entries in; tests replace it to show the result does
    not depend on it."""
    return sorted(entries)


# ---- TOML model: a function inventory the codegen reads and a human can correct ----------

def build_model(elf, starts):
    stub = elf.sec(".sceStub.text")

    def kind(a):
        if stub and stub["addr"] <= a < stub["addr"] + stub["size"]:
            return "import_stub"
        return "function"

    return {
        "module": (elf.sec(".rodata.sceModuleInfo") is not None) and "prx" or "elf",
        "entry": int(elf.entry) & 0xFFFFFFFF,
        "functions": [{"addr": int(a) & 0xFFFFFFFF, "kind": kind(a)} for a in sorted(starts)],
    }


# Per-function fields are emitted in this order; unknown extra fields are appended so a
# hand-corrected TOML round-trips without loss.
_FUNC_ORDER = ["addr", "kind", "name", "skip", "note"]


def _fmt_value(key, val):
    if key == "addr" or (key == "entry"):
        # Mask to a guest 32-bit address before formatting. Unrelocated PRX entries
        # come in as 0x1..XXXXXXXX (the kernel module base bit, 0x100000000, leaks
        # through); without the mask the TOML prints >32-bit hex and the loader/roundtrip
        # comparisons treat the value as 0x1XXXXXXXX on the next pass.
        return f"0x{int(val) & 0xFFFFFFFF:08x}"
    if isinstance(val, bool):
        return "true" if val else "false"
    if isinstance(val, int):
        return str(val)
    text = str(val)
    if any(ord(c) < 0x20 or ord(c) == 0x7F for c in text):
        raise ValueError(f"cannot emit control characters into TOML: {key!r}")
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"') + '"'


def emit_toml(model, path):
    lines = [
        "# Function inventory emitted by tools/analyze.py. Machine-generated, human-editable.",
        "# Edit names/skip/note or add functions; the loader round-trips edits without loss.",
        f'module = {_fmt_value("module", model["module"])}',
        f'entry = {_fmt_value("entry", model["entry"])}',
        "",
    ]
    functions = sorted(
        model["functions"],
        key=lambda fn: (
            isinstance(fn.get("addr"), (int, float)),
            int(fn.get("addr")) if isinstance(fn.get("addr"), (int, float)) else 0,
            str(fn.get("addr", "")),
        ),
    )
    for fn in functions:
        lines.append("[[function]]")
        extra_keys = sorted(k for k in fn if k not in _FUNC_ORDER)
        keys = [k for k in _FUNC_ORDER if k in fn] + extra_keys
        for k in keys:
            lines.append(f"{k} = {_fmt_value(k, fn[k])}")
        lines.append("")
    import os
    parent = os.path.dirname(path)
    if parent:
        os.makedirs(parent, exist_ok=True)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))


def load_toml(path):
    with open(path, "rb") as f:
        doc = tomllib.load(f)
    return {
        "module": doc.get("module", "elf"),
        "entry": doc.get("entry", 0),
        "functions": doc.get("function", []),
    }


def roundtrip_check(model, workdir):
    # Emit the model, simulate a hand correction (rename one function, skip another, add a
    # note), then load -> re-emit -> load and require the corrections and the full function
    # set to survive byte-for-byte.
    import os
    os.makedirs(workdir, exist_ok=True)
    t1 = os.path.join(workdir, "functions.toml")
    emit_toml(model, t1)

    corrected = load_toml(t1)
    if len(corrected["functions"]) >= 2:
        corrected["functions"][0]["name"] = "module_entry"
        corrected["functions"][1]["skip"] = True
        corrected["functions"][1]["note"] = "hand-corrected: handled by HLE"
    tc = os.path.join(workdir, "functions.corrected.toml")
    emit_toml(corrected, tc)

    # Idempotence: loading and re-emitting the corrected TOML must be byte-identical.
    reloaded = load_toml(tc)
    tc2 = os.path.join(workdir, "functions.corrected.2.toml")
    emit_toml(reloaded, tc2)
    a = open(tc, "rb").read()
    b = open(tc2, "rb").read()
    ok = a == b
    # And the corrections must still be present after the round-trip.
    if len(reloaded["functions"]) >= 2:
        fn0, fn1 = reloaded["functions"][0], reloaded["functions"][1]
        preserved = fn0.get("name") == "module_entry" and fn1.get("skip") is True and "note" in fn1
    else:
        # With fewer than two records no simulated corrections were applied; the
        # byte-identical re-emission and count check below are the whole contract.
        preserved = True
    same_count = len(reloaded["functions"]) == len(model["functions"])
    return ok and preserved and same_count, t1


class _OrderedStep(argparse.Action):
    """Record an output step in command-line order, so --toml and --check run as typed."""

    def __call__(self, parser, namespace, values, option_string=None):
        steps = getattr(namespace, "steps", None) or []
        steps.append((self.dest, values))
        namespace.steps = steps


def _build_arg_parser():
    parser = argparse.ArgumentParser(
        prog="analyze.py",
        allow_abbrev=False,
        description="Discover function entry points in a PSP ELF and report them.",
    )
    parser.add_argument("elf", metavar="ELF", help="the ELF or PRX image to analyze")
    parser.add_argument("--base", metavar="HEX", type=lambda text: int(text, 16), default=None,
                        help="load base of a relocatable image, in hex")
    parser.add_argument("--extra-span", metavar="LO,HI", default=None,
                        help="an extra executable span of the image")
    parser.add_argument("--toml", metavar="OUT.TOML", action=_OrderedStep,
                        help="write the function model as TOML")
    parser.add_argument("--check", metavar="WORKDIR", action=_OrderedStep,
                        help="round-trip the TOML model in WORKDIR and report whether it is lossless")
    parser.add_argument("--cfg-report", metavar="OUT.JSON", default=None,
                        help="write the canonical CFG report")
    parser.add_argument("--cfg-gate", action="store_true",
                        help="fail when the canonical CFG report has findings")
    parser.add_argument("--miss-seeds", metavar="SEEDS", default=None,
                        help="a seed list from tools/miss_seeds.py: extra function entries")
    parser.add_argument("--quiet", action="store_true", help="skip the ground-truth recall listing")
    parser.set_defaults(steps=None)
    return parser


def _emitter_seed_check(elf):
    """The seed check of the standalone command: the code emitter decides what it can translate."""
    import codegen  # codegen imports this module, so import it only when a seed list is given
    return codegen.emitter_seed_check(elf)


def main(argv):
    # An unknown option or an extra positional is an error (exit status 2), never ignored.
    try:
        ns = _build_arg_parser().parse_args(argv[1:])
    except SystemExit as exc:
        return exc.code
    base = ns.base
    extra_span_arg = ns.extra_span
    cfg_report_path = ns.cfg_report
    cfg_gate = ns.cfg_gate
    if cfg_report_path is not None and not cfg_report_path:
        sys.stderr.write("--cfg-report requires a path\n")
        return 2
    elf = Elf(ns.elf, base=base)
    extra_spans = resolve_extra_spans(extra_span_arg)
    seeds = None
    if ns.miss_seeds is not None:
        import miss_seeds
        try:
            seeds = set(miss_seeds.read_seed_file(ns.miss_seeds).seeds)
        except miss_seeds.SeedFileError as exc:
            sys.stderr.write(f"analyze: {exc}\n")
            return 2
    seed_report = {}
    try:
        starts, ranges = analyze(elf, extra_spans=extra_spans, cfg_gate=cfg_gate,
                                 seeds=seeds, report=seed_report,
                                 seed_check=_emitter_seed_check(elf) if seeds else None)
    except Exception as exc:
        boundary_code = getattr(exc, "code", None)
        if not isinstance(boundary_code, str) or not boundary_code.startswith("ANALYZER_"):
            raise
        message = "This PSP import-table layout is not supported yet."
        sys.stderr.write(f"{boundary_code}: {exc}. {message}\n")
        return 1
    if seeds is not None:
        import miss_seeds
        miss_seeds.report_outcome(seed_report["miss_seeds"])
    model = build_model(elf, starts)

    quiet = ns.quiet
    rc = 0
    if cfg_report_path is not None or cfg_gate:
        report_entries, report_ranges = starts, ranges
        if not cfg_gate:
            # A report-only run describes gate-mode analysis but must not change
            # the entry set used for the model and recall output below.
            report_entries, report_ranges = analyze(
                elf, extra_spans=extra_spans, cfg_gate=True,
                seeds=seeds_in_analysis(seed_report["miss_seeds"]) if seeds else None)
        cfg_report = canonical_cfg_report(elf, ranges=report_ranges, entries=report_entries)
        if cfg_report_path is not None:
            parent = os.path.dirname(cfg_report_path)
            if parent:
                os.makedirs(parent, exist_ok=True)
            with open(cfg_report_path, "w", encoding="ascii", newline="\n") as output:
                output.write(canonical_cfg_json(cfg_report))
            print("wrote CFG report:", cfg_report_path)
        if cfg_gate:
            cfg_findings = canonical_cfg_gate(cfg_report)
            if cfg_findings:
                for finding in cfg_findings:
                    sys.stderr.write(
                        f"CFG_GATE {finding['code']}: {finding['message']}\n"
                    )
                rc = 1
            else:
                print(
                    "CFG_GATE PASS: "
                    f"{len(cfg_report['instructions'])} executable words, "
                    f"{len(cfg_report['entries'])} entries"
                )
    truth = elf.func_symbols()
    if truth is not None:
        truth_in = set(a for a in truth if in_ranges(a, ranges))
        found = truth_in & starts
        recall = len(found) / len(truth_in) if truth_in else 1.0
        missed = sorted(truth_in - starts)
        if not quiet:
            print(f"ground-truth functions (in exec ranges): {len(truth_in)}")
            print(f"discovered entry points: {len(starts)}")
            print(f"recovered: {len(found)}  recall: {recall*100:.2f}%")
            if missed:
                print(f"missed {len(missed)} (first 20): " + ", ".join("0x%08x" % a for a in missed[:20]))
        print(f"RECALL {recall*100:.2f}% ({len(found)}/{len(truth_in)})")
        if recall < 0.95:
            rc = 1

    for step, value in ns.steps or ():
        if step == "toml":
            emit_toml(model, value)
            print("wrote TOML:", value)
        elif step == "check":
            ok, t1 = roundtrip_check(model, value)
            print(f"TOML round-trip (hand-corrected, lossless): {'OK' if ok else 'FAIL'}")
            if not ok:
                rc = 1
    return rc


if __name__ == "__main__":
    # Run as a script this file is `__main__`, and helpers it imports lazily (entry_frame_balance
    # for linked branches) import it again as `analyze`, which would load a second copy with its
    # own _SpanIndex class: a span index built by one copy then fails the other's isinstance test.
    # One module object serves both names.
    sys.modules.setdefault("analyze", sys.modules[__name__])
    sys.exit(main(sys.argv))
