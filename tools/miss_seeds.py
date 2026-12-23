#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Dispatch-miss seeds: close the loop from a run back into analysis (#1848).

When a run reaches guest code the analyzer did not attribute to a function, the dispatcher
reaches it only as a miss and the run falls to the interpreter floor (docs/DEBUGGING.md,
"Static coverage" and "Execution share"). The runtime writes the distinct miss targets of a run
to the file named by ``SR_MISS_SEEDS``; this tool merges those files into one per-title seed list;
``tools/analyze.py`` and ``tools/codegen.py`` take the list as extra function entries
(``--miss-seeds=FILE``) on the next build.

Seeding only adds analysis input. A miss stays a visible, fail-closed event at run time
(AGENTS.md Section 6), and a seed the analysis cannot use is reported and ignored, never forced.
A seed list is derived from a title's code and stays private (AGENTS.md Section 5): keep it with
the title's other private build inputs.

File format (ASCII, one record per line, ``#`` starts a comment)::

    # nakagawa-miss-seeds-v1
    0x08804068 run=smoke-1

The runtime writes the address alone; ``merge`` adds ``run=<label>``, the run that first found the
seed. Addresses are guest addresses of the image the run executed.

    miss_seeds.py merge --out SEEDS --run LABEL [--elf ELF [--base HEX]] MISS_FILE...

A second source of seeds is the symbol table a few discs leave in their executable (#3912)::

    miss_seeds.py symbols --out SEEDS --elf ELF [--base HEX]

It adds the function symbols that pass every check of ``symbol_evidence`` to the seed list
(``run=elf-symbols``), keeps the seeds the list already holds, and prints how many symbols it left
out, by reason. The build judges these seeds like any other.
"""

from __future__ import annotations

import argparse
import re
import struct
import sys
from dataclasses import dataclass, field
from pathlib import Path

HEADER = "# nakagawa-miss-seeds-v1"
_RECORD = re.compile(r"^(0x[0-9a-fA-F]{1,8})(?:[ \t]+run=([A-Za-z0-9_.-]+))?[ \t]*$")
_OVERFLOW = re.compile(r"\bentry_points_overflow=(\d+)")
UNKNOWN_RUN = "unknown"


class SeedFileError(ValueError):
    """A seed file that is not in the documented format."""


class SeedFile:
    """The seeds of one file: address to the run that found it, and any reported overflow."""

    def __init__(self, seeds=None, overflow=0):
        self.seeds = dict(seeds or {})
        self.overflow = overflow


def parse_seed_text(text: str, source: str = "<seed file>") -> SeedFile:
    parsed = SeedFile()
    for number, line in enumerate(text.splitlines(), start=1):
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("#"):
            found = _OVERFLOW.search(stripped)
            if found:
                parsed.overflow += int(found.group(1))
            continue
        match = _RECORD.match(stripped)
        if match is None:
            raise SeedFileError(f"{source}:{number}: not a seed record: {stripped!r}")
        address = int(match.group(1), 16)
        parsed.seeds.setdefault(address, match.group(2) or UNKNOWN_RUN)
    return parsed


def read_seed_file(path) -> SeedFile:
    try:
        text = Path(path).read_text(encoding="ascii")
    except (OSError, UnicodeDecodeError) as exc:
        raise SeedFileError(f"{path}: cannot read the seed file: {exc}") from exc
    return parse_seed_text(text, str(path))


def format_seed_file(seeds: dict[int, str], overflow: int = 0) -> str:
    """The seed list text. A nonzero ``overflow`` keeps the runtime's ``entry_points_overflow``
    note, so a list merged from an incomplete miss file still reads back as incomplete."""
    lines = [HEADER]
    if overflow:
        lines.append(f"# entry_points_overflow={overflow}")
    lines.extend(f"0x{address:08x} run={run}" for address, run in sorted(seeds.items()))
    return "\n".join(lines) + "\n"


def known_entries(elf, extra_spans=None):
    """The function entries the analysis finds without seeds. A target that is already an entry
    gains nothing from a seed, so ``merge`` drops it. A target inside a function's body is kept:
    a run entered the body mid-way (a computed jump into a switch arm, say) and the dispatcher has
    no body registered at that address. The build gives it one only if the frame walk proves it
    a function entry, and refuses it otherwise (``analyze.SEED_NOT_CALLABLE``)."""
    import analyze

    functions, _ranges = analyze.analyze(elf, extra_spans=extra_spans)
    return set(functions)


def report_outcome(outcome, prefix="MISS_SEEDS_APPLIED"):
    """Print what analysis did with the seeds: one summary line, then one line per ignored seed.

    ``outcome`` maps each seed address to its ``analyze`` status (``applied``, ``known`` or the
    reason it was ignored). The summary goes to stdout, the ignored seeds to stderr.
    """
    import analyze

    counts = {"applied": 0, "known": 0, "ignored": 0}
    for address, status in sorted(outcome.items()):
        if status in (analyze.SEED_APPLIED, analyze.SEED_KNOWN):
            counts[status] += 1
        else:
            counts["ignored"] += 1
            sys.stderr.write(f"{prefix}: ignored 0x{address:08x}: {status}\n")
    print(f"{prefix} seeds={len(outcome)} applied={counts['applied']} known={counts['known']} "
          f"ignored={counts['ignored']}")


def merge(existing: SeedFile, miss_files, run: str, known=frozenset()):
    """Merge the miss files into ``existing``; returns (seeds, added, dropped, overflow).

    A target in ``known`` is dropped wherever it comes from: a new miss file, or a seed the list
    already holds that the analysis now finds as a function entry. ``dropped`` names each address
    once, in ascending order.
    """
    seeds = {address: found_by for address, found_by in existing.seeds.items() if address not in known}
    dropped = {address for address in existing.seeds if address in known}
    overflow = existing.overflow
    added = []
    for miss in miss_files:
        overflow += miss.overflow
        for address in sorted(miss.seeds):
            if address in known:
                dropped.add(address)
            elif address not in seeds:
                seeds[address] = run
                added.append(address)
    return seeds, added, sorted(dropped), overflow


SYMBOL_RUN = "elf-symbols"

#: Why a symbol is no function evidence, in the order the checks run. Every symbol is accepted or
#: counted under exactly one of these.
NOT_A_FUNCTION = "not-a-function"
UNDEFINED = "undefined"
SPECIAL_SECTION = "special-section"        # absolute, common or an index the table does not have
UNALIGNED = "unaligned"
ZERO_SIZED = "zero-sized"
OUTSIDE_SECTION = "outside-executable-section"
OUTSIDE_SEGMENT = "outside-one-executable-segment"
DUPLICATE = "duplicate"                    # a second name for an extent already accepted
OVERLAPPING = "overlapping"                # two extents share a word, so neither is trusted


class SymbolEvidenceError(ValueError):
    """A symbol table or DWARF section that cannot be read as its format says."""


@dataclass
class SymbolEvidence:
    total: int                                                     # symbols in the table
    accepted: dict[int, int] = field(default_factory=dict)         # function start to its end
    rejected: dict[str, int] = field(default_factory=dict)         # reason to symbol count
    #: Code addresses the image's relocations name that no accepted function starts at. They are
    #: only listed: a relocated address can be a jump-table arm or a label. None when the image has
    #: relocations this reader cannot resolve, which is not the same as naming no such address.
    relocation_candidates: frozenset[int] | None = frozenset()
    relocations_unread: str = ""                                   # why, when that is None


def _table_bytes(elf, section, what):
    start, size = section["off"], section["size"]
    if start < 0 or size < 0 or start + size > len(elf.data):
        raise SymbolEvidenceError(f"{what} runs past the end of the file")
    return elf.data[start:start + size]


def symbol_evidence(elf):
    """The function extents ``.symtab`` proves for ``elf`` (an ``analyze.Elf``), or None without one.

    A symbol counts only when it is a function with an aligned start and a nonzero aligned size
    (never guessed), inside the one allocated executable section it names and inside the file bytes
    of exactly one executable segment. ``st_value`` is an offset into that section in an ET_REL file
    and a link address in any other; both are read in the image's own (rebased) address space.
    """
    symtab = elf.sec(".symtab")
    if not symtab:
        return None
    blob, entry_size = _table_bytes(elf, symtab, ".symtab"), symtab["entsz"]
    if entry_size < 16 or len(blob) % entry_size:
        raise SymbolEvidenceError(f".symtab has {len(blob)} bytes in entries of {entry_size}")
    section_relative = struct.unpack_from("<H", elf.data, 16)[0] == 1   # ET_REL
    bias = elf.base if elf.reloc is not None else 0
    segments = [(seg["vaddr"], seg["vaddr"] + seg["filesz"]) for seg in elf.segments
                if seg["type"] == 1 and seg["flags"] & 1]
    evidence = SymbolEvidence(total=len(blob) // entry_size)
    extents: dict[tuple[int, int], int] = {}

    def reject(reason, count=1):
        evidence.rejected[reason] = evidence.rejected.get(reason, 0) + count

    for offset in range(0, len(blob), entry_size):
        _name, value, size, info, _other, index = struct.unpack_from("<IIIBBH", blob, offset)
        if info & 0xF != 2:   # STT_FUNC
            reject(NOT_A_FUNCTION)
            continue
        if index == 0:
            reject(UNDEFINED)
            continue
        if index >= min(len(elf.sections), 0xFF00):
            reject(SPECIAL_SECTION)
            continue
        section = elf.sections[index]
        start = value + (section["addr"] if section_relative else bias)
        end = start + size
        if start & 3 or size & 3:
            reject(UNALIGNED)
        elif size == 0:
            reject(ZERO_SIZED)
        elif (section["typ"] != 1 or section["flags"] & 6 != 6    # PROGBITS, ALLOC and EXECINSTR
              or start < section["addr"] or end > section["addr"] + section["size"]):
            reject(OUTSIDE_SECTION)
        elif sum(lo <= start and end <= hi for lo, hi in segments) != 1:
            reject(OUTSIDE_SEGMENT)
        else:
            extents[start, end] = extents.get((start, end), 0) + 1

    ordered = sorted(extents)
    reached = 0
    for position, (start, end) in enumerate(ordered):
        following = ordered[position + 1][0] if position + 1 < len(ordered) else end
        if start < reached or following < end:
            reject(OVERLAPPING, extents[start, end])
        else:
            evidence.accepted[start] = end
            if extents[start, end] > 1:
                reject(DUPLICATE, extents[start, end] - 1)
        reached = max(reached, end)
    try:
        evidence.relocation_candidates = _relocation_candidates(elf, evidence.accepted)
    except SymbolEvidenceError as exc:   # the count is a report, so it costs no accepted symbol
        evidence.relocation_candidates, evidence.relocations_unread = None, str(exc)
    return evidence


#: The field each standard MIPS relocation type rewrites, for the types that can name an address.
_STANDARD_FIELDS = {2: "word32", 4: "jump26", 5: "hi16", 6: "lo16"}
_STANDARD_TABLES = {9: 8, 4: 12}                   # SHT_REL and SHT_RELA to their entry size
_PSP_TABLES = (0x700000A0, 0x700000A1)


def _standard_relocations(elf):
    """{word address: field} from the standard relocation tables a linker keeps (``-Wl,-q``).

    Only a table for an allocated section counts, so debug data is left out. A record of another
    type, or against an undefined symbol or none, names no address of this image; its field is None.
    """
    bias = elf.base if elf.reloc is not None else 0
    found = {}
    for table in elf.sections:
        entry_size = _STANDARD_TABLES.get(table["typ"])
        if entry_size is None or not table["size"]:
            continue
        if table["info"] >= len(elf.sections) or not elf.sections[table["info"]]["flags"] & 2:   # SHF_ALLOC
            continue
        if table["link"] >= len(elf.sections):
            raise SymbolEvidenceError("a relocation table names no symbol table")
        blob = _table_bytes(elf, table, "a relocation table")
        symbols = _table_bytes(elf, elf.sections[table["link"]], "a relocation table's symbol table")
        if len(blob) % entry_size:
            raise SymbolEvidenceError(f"a relocation table has {len(blob)} bytes in entries of {entry_size}")
        for position in range(0, len(blob), entry_size):
            offset, info = struct.unpack_from("<II", blob, position)
            symbol, kind = info >> 8, _STANDARD_FIELDS.get(info & 0xFF)
            if (symbol + 1) * 16 > len(symbols):
                raise SymbolEvidenceError("a relocation names a symbol its table does not have")
            defined = struct.unpack_from("<H", symbols, symbol * 16 + 14)[0]
            found[offset + bias] = kind if defined else None
    return found


def _relocation_candidates(elf, accepted):
    """The code addresses the relocated words name and ``accepted`` lacks.

    ``prxload`` applies the PSP tables, so those words hold guest addresses. The words of a standard
    table hold link addresses, which the linker already resolved, except in an ET_REL file. A LO16
    counts only as the record right after a run of HI16 records, the pairing both formats define, and
    only with the one that loads its base register. Any looser pairing invents addresses.
    """
    standard = any(s["typ"] in _STANDARD_TABLES and s["size"] for s in elf.sections)
    psp = (any(s["typ"] in _PSP_TABLES and s["size"] for s in elf.sections)
           or any(s["type"] in _PSP_TABLES and s["filesz"] for s in elf.segments))
    if psp and elf.reloc is None:
        raise SymbolEvidenceError("the PSP relocations are applied only at a load base (--base)")
    if standard and struct.unpack_from("<H", elf.data, 16)[0] == 1:
        raise SymbolEvidenceError("the relocations of an ET_REL file are not linked")
    code = [(section["addr"], section["addr"] + section["size"]) for section in elf.sections
            if section["typ"] == 1 and section["flags"] & 6 == 6]
    applied = getattr(elf.reloc, "relocated", None) or {}
    bias = elf.base if elf.reloc is not None else 0
    linked = {address: kind for address, kind in _standard_relocations(elf).items() if address not in applied}
    found = set()
    for fields, shift in ((applied, 0), (linked, bias)):
        found |= {target for target in _named_addresses(elf, fields, shift)
                  if target & 3 == 0 and target not in accepted and any(lo <= target < hi for lo, hi in code)}
    return frozenset(found)


def _named_addresses(elf, fields, shift):
    """Each address the words of ``fields`` name, moved up by ``shift``."""
    import analyze

    upper: dict[int, int] = {}                     # the HI16 run: register to the high half it loads
    for address, kind in fields.items():
        raw = elf.read_at_vaddr(address, 4)
        word = int.from_bytes(raw or b"", "little")
        run, upper = upper, (upper if kind == "hi16" else {})
        if kind is None or raw is None or len(raw) != 4:
            continue
        if kind == "word32":
            yield word + shift & 0xFFFFFFFF
        elif kind == "jump26":
            yield analyze.jump_target(address - shift, word) + shift & 0xFFFFFFFF
        elif kind == "hi16":
            upper[word >> 16 & 31] = (word & 0xFFFF) << 16
        elif word >> 21 & 31 in run:
            low = (word & 0xFFFF) - ((word & 0x8000) << 1)
            yield run[word >> 21 & 31] + low + shift & 0xFFFFFFFF


def dwarf_frame_ranges(elf):
    """The function extents of ``.debug_frame`` (DWARF call frame information), start to end, or
    None without that section. An entry of a form this reader does not know stops it by name."""
    section = elf.sec(".debug_frame")
    if not section:
        return None
    if struct.unpack_from("<H", elf.data, 16)[0] == 1:
        raise SymbolEvidenceError(".debug_frame of an ET_REL file needs its relocations applied")
    blob = _table_bytes(elf, section, ".debug_frame")
    bias = elf.base if elf.reloc is not None else 0
    entries, position = {}, 0
    while position < len(blob):
        if len(blob) - position < 8:
            raise SymbolEvidenceError(f".debug_frame entry at 0x{position:x} is truncated")
        length, identity = struct.unpack_from("<II", blob, position)
        if length >= 0xFFFFFFF0:
            raise SymbolEvidenceError(f".debug_frame entry at 0x{position:x} is not 32-bit DWARF")
        end = position + 4 + length
        if length < 4 or end > len(blob):
            raise SymbolEvidenceError(f".debug_frame entry at 0x{position:x} is truncated")
        entries[position] = (identity, blob[position + 8:end])
        position = end
    ranges = {}
    for position, (identity, body) in entries.items():
        if identity == 0xFFFFFFFF:
            version, tail = body[:1], body[1:]
            if version not in (b"\x01", b"\x03", b"\x04") or tail[:1] != b"\0":
                raise SymbolEvidenceError(f".debug_frame CIE at 0x{position:x} has an unknown version "
                                          "or augmentation")
            if version == b"\x04" and tail[1:3] != b"\x04\0":
                raise SymbolEvidenceError(f".debug_frame CIE at 0x{position:x} is not for 32-bit addresses")
            continue
        if entries.get(identity, (0,))[0] != 0xFFFFFFFF:
            raise SymbolEvidenceError(f".debug_frame FDE at 0x{position:x} names no CIE")
        if len(body) < 8:
            raise SymbolEvidenceError(f".debug_frame FDE at 0x{position:x} is truncated")
        start, size = struct.unpack_from("<II", body)
        if size:   # the linker leaves an empty range for a function it dropped
            ranges[start + bias] = start + bias + size
    return ranges


def compare_dwarf(accepted, ranges):
    """How the accepted symbols and the DWARF ranges agree, as counts by outcome."""
    counts = {"equal": 0, "different-end": 0, "symbol-only": 0,
              "dwarf-only": len(ranges.keys() - accepted.keys())}
    for start, end in accepted.items():
        counts["symbol-only" if start not in ranges else
               "equal" if ranges[start] == end else "different-end"] += 1
    return counts


def _build_parser():
    parser = argparse.ArgumentParser(prog="miss_seeds.py", description=__doc__.split("\n\n")[0])
    sub = parser.add_subparsers(dest="command", required=True)
    merge_parser = sub.add_parser("merge", help="merge run miss files into a per-title seed list")
    merge_parser.add_argument("miss_files", nargs="+", metavar="MISS_FILE",
                              help="a file written by a run with SR_MISS_SEEDS set")
    merge_parser.add_argument("--out", required=True, metavar="SEEDS",
                              help="the seed list to create or extend")
    merge_parser.add_argument("--run", required=True, metavar="LABEL",
                              help="a label for these runs, recorded with each new seed")
    merge_parser.add_argument("--elf", metavar="ELF", default=None,
                              help="the image the runs executed: drop targets that are already function entries")
    merge_parser.add_argument("--base", metavar="HEX", type=lambda text: int(text, 16),
                              default=None, help="load base of a relocatable image, in hex")
    symbols_parser = sub.add_parser("symbols", help="add an executable's checked function symbols "
                                                    "to a seed list")
    symbols_parser.add_argument("--out", required=True, metavar="SEEDS", help="the seed list to create or extend")
    symbols_parser.add_argument("--elf", required=True, metavar="ELF", help="the image to read")
    symbols_parser.add_argument("--base", metavar="HEX", type=lambda text: int(text, 16),
                                default=None, help="load base of a relocatable image, in hex")
    return parser


def _counts(counts):
    return " ".join(f"{name}={count}" for name, count in sorted(counts.items()))


def _write_list(out_path, seeds, overflow):
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(format_seed_file(seeds, overflow), encoding="ascii", newline="\n")


def symbols_command(args) -> int:
    import analyze

    out_path = Path(args.out)
    elf = analyze.Elf(args.elf, base=args.base)
    try:
        existing = read_seed_file(out_path) if out_path.exists() else SeedFile()
        evidence = symbol_evidence(elf)
    except (SeedFileError, SymbolEvidenceError) as exc:
        sys.stderr.write(f"miss_seeds: {exc}\n")
        return 1
    if evidence is None:
        sys.stderr.write("miss_seeds: the image has no .symtab section\n")
        return 1
    # The DWARF comparison is a report about the symbols, so a form it cannot read costs no seed.
    unread = None
    try:
        ranges = dwarf_frame_ranges(elf)
    except SymbolEvidenceError as exc:
        ranges, unread = None, exc
    seeds, added, _dropped, overflow = merge(existing, [SeedFile(evidence.accepted)], SYMBOL_RUN)
    _write_list(out_path, seeds, overflow)
    candidates = evidence.relocation_candidates
    print(f"SYMBOL_SEEDS total={evidence.total} accepted={len(evidence.accepted)} "
          f"rejected={sum(evidence.rejected.values())} "
          f"relocation_candidates={'not-read' if candidates is None else len(candidates)}")
    if candidates is None:
        sys.stderr.write(f"miss_seeds: the relocations were not read: {evidence.relocations_unread}\n")
    if evidence.rejected:
        print(f"SYMBOL_SEEDS rejected {_counts(evidence.rejected)}")
    if ranges is not None:
        print(f"SYMBOL_SEEDS debug_frame {_counts(compare_dwarf(evidence.accepted, ranges))}")
    elif unread is not None:
        print("SYMBOL_SEEDS debug_frame not-read")
        sys.stderr.write(f"miss_seeds: the DWARF ranges were not compared: {unread}\n")
    print(f"SYMBOL_SEEDS merged added={len(added)} total={len(seeds)} out={out_path.name}")
    return 0


def main(argv=None) -> int:
    args = _build_parser().parse_args(argv)
    if args.command == "symbols":
        return symbols_command(args)
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", args.run):
        sys.stderr.write("miss_seeds: --run takes letters, digits, '.', '_' and '-' only\n")
        return 2
    out_path = Path(args.out)
    try:
        existing = read_seed_file(out_path) if out_path.exists() else SeedFile()
        miss_files = [read_seed_file(path) for path in args.miss_files]
    except SeedFileError as exc:
        sys.stderr.write(f"miss_seeds: {exc}\n")
        return 1
    known: frozenset[int] = frozenset()
    if args.elf is not None:
        import analyze

        elf = analyze.Elf(args.elf, base=args.base)
        known = frozenset(known_entries(elf, analyze.resolve_extra_spans(None)))
    seeds, added, dropped, overflow = merge(existing, miss_files, args.run, known)
    _write_list(out_path, seeds, overflow)
    print(f"MISS_SEEDS merged added={len(added)} dropped_known={len(dropped)} "
          f"total={len(seeds)} out={out_path.name}")
    if overflow:
        sys.stderr.write(
            f"miss_seeds: a run reported {overflow} interpreter entries that did not fit its "
            "entry-point set; the miss list is incomplete, so run again after rebuilding\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
