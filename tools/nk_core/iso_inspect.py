# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Safe, bounded ISO9660 and PARAM.SFO inspector for PSP disc images."""

from __future__ import annotations

from collections import deque
import contextlib
import hashlib
import dataclasses
from dataclasses import dataclass
import functools
import io
import os
from pathlib import Path, PosixPath
import re
import stat
import struct
import sys
import threading
from typing import Any, Dict, Iterable, Iterator, NamedTuple, Optional, Sequence, overload

import psp_import_table
import title_manifest
from . import disc_expand_tool
from . import package_cache
from .synthetic_disc_ids import RETAIL_DISC_ID
from .title_registry import TitleRegistry, get_default_registry
from .types import IsoMetadata


SECTOR_SIZE = 2048
PVD_SECTOR = 16
PROJECT_ROOT = Path(__file__).resolve().parents[2]
ISO_MAGIC = b"\x01CD001\x01"
SFO_MAGIC = b"\x00PSF\x01\x01\x00\x00"
# Also bounds a directory's entry count: every record is at least 34 bytes.
MAX_DIRECTORY_BYTES = 512 * 1024
MAX_SFO_BYTES = 64 * 1024
MAX_EXECUTABLE_BYTES = 512 * 1024 * 1024
MAX_PRX_SEGMENT_BYTES = 64 * 1024 * 1024
MAX_CFW_EBOOT_SCAN_BYTES = 256 * 1024
# A PARAM.SFO DISC_ID is kept as data in at most 31 bytes, the native
# NkIsoMetadata.sfo_disc_id field (NK_MAX_DISC_ID_LEN in src/core/nk_types.h).
SFO_DISC_ID_MAX_BYTES = 31
# Library keys of non-retail discs (disc_id_library_key). Retail ids start with U
# or N and the project's synthetic ids with TEST, so no other key can start with
# this letter, and the label "Beta / unofficial" follows from it.
NON_RETAIL_KEY_PREFIX = "X"
# The SHA-256 input starts with this tag, so the digest names nothing else.
NON_RETAIL_KEY_DOMAIN = b"nakagawa-non-retail-disc-key-v1\0"
# The tag of a disc that boots BOOT.BIN beside an empty or zero-filled EBOOT.BIN
# (_non_retail_identity): its digest covers BOOT.BIN too.
NON_RETAIL_KEY_DOMAIN_BOOT = b"nakagawa-non-retail-disc-key-v2\0"
# Three letters and five digits follow the prefix: 26^3 * 10^5 distinct keys.
NON_RETAIL_KEY_SPACE = 26 ** 3 * 10 ** 5
NON_RETAIL_MAIN_EXECUTABLE = ("PSP_GAME", "SYSDIR", "EBOOT.BIN")
NON_RETAIL_BOOT_EXECUTABLE = ("PSP_GAME", "SYSDIR", "BOOT.BIN")
_SYNTHETIC_DISC_ID_KEY = re.compile(r"TEST[0-9]{5}")
EXPERIMENTAL_PROFILE_SCHEMA_VERSION = 1
_EXPERIMENTAL_PROFILE_WRITE_LOCK = threading.Lock()
PSP_DEFAULT_MAIN_LOAD_ADDRESS = 0x08804000
PSP_CONVENTIONAL_USER_MEMORY_TOP = 0x0A000000

# PPSSPP-derived, not PSP-measured. hrydgard/ppsspp 4f87cb7ac3a5a818ffbe026c3a9509a02e77e9bc,
# Core/HDRemaster.cpp g_HDRemasters. The PSP editions share these three IDs.
_HD_UMD = {
    "NPJB40001": (b"", 64),
    "NPJB40002": (b"", 64),
    "NPJB40003": (b"", 64),
    "ULJM05170": (b"ULJM-05170|55C069C631B22685|0001|G", 64),
    "ULJM05277": (b"ULJM-05277|0E8D71AFAA4F62D8|0001|G", 76),
    "ULJM05353": (b"ULJM-05353|0061DA67EBD6B9C6|0001|G", 76),
}
#: sceKernelLoadExec, the call that replaces the running program with another one.
LOAD_EXEC_NID = 0xBD2F1094
SFO_FMT_UTF8_SPECIAL = 0x0004
SFO_FMT_UTF8 = 0x0204
SFO_FMT_UINT32 = 0x0404
PBP_MAGIC = b"\x00PBP"
PBP_HEADER_SIZE = 40
PBP_SECTION_COUNT = 8
PBP_PARAM_SFO_SECTION = 0
PBP_TITLE_MAX_BYTES = 128  # same bound as the native title_name field
PBP_PACKAGE_UNSUPPORTED = "PBP_PACKAGE_UNSUPPORTED"
PBP_HEADER_TRUNCATED = "PBP_HEADER_TRUNCATED"
PBP_OFFSETS_INVALID = "PBP_OFFSETS_INVALID"
PBP_SFO_INVALID = "PBP_SFO_INVALID"
# The single registry of identify refusals this module emits. Every raise goes
# through _pbp_refusal, which accepts only these codes. The parity tests derive
# their expected sets from this tuple, so the C emitter, the bring-up schema enum,
# and the sweep vocabulary are all checked against the same source.
PBP_BOUNDARY_CODES: tuple[str, ...] = (
    PBP_PACKAGE_UNSUPPORTED,
    PBP_HEADER_TRUNCATED,
    PBP_OFFSETS_INVALID,
    PBP_SFO_INVALID,
)
# The command line keeps refusing packages; the player converts a PSN release
# of a UMD game into its disc image (#295 phase 2) and imports that instead.
PBP_UNSUPPORTED_SENTENCE = (
    "This is a PlayStation Store package (PBP), not a disc image. "
    "The player converts PSN UMD games."
)
PBP_HEADER_TRUNCATED_SENTENCE = (
    "This PlayStation Store package (PBP) is not complete. Use a complete copy of the file."
)
PBP_OFFSETS_INVALID_SENTENCE = (
    "This PlayStation Store package (PBP) has a section table that is not "
    "ascending or that points past the end of the file."
)
PBP_SFO_INVALID_SENTENCE = (
    "The title information (PARAM.SFO) inside this PlayStation Store "
    "package (PBP) is missing, oversized, or malformed."
)


class IsoInspectionError(ValueError):
    """Raised when an ISO image is unreadable or malformed.

    ``boundary_code`` names a format boundary the file was identified as
    (for example a PlayStation Store package Nakagawa cannot use). It is
    carried beside the message, never inside it: ``str(exc)`` stays the
    plain sentence shown to a person.
    """

    def __init__(self, message: str, *, boundary_code: str | None = None) -> None:
        super().__init__(message)
        self.boundary_code = boundary_code


def _has_cfw_or_kernel_only_imports(elf_bytes: bytes) -> bool | None:
    """Return CFW/kernel import status, or None when the analyzer cannot read it."""
    try:
        from analyze import Elf
        from imports import parse_imports

        elf = Elf(elf_bytes)
        if elf.sec(".rodata.sceModuleInfo") is None:
            return False
        imports = parse_imports(elf)
    except (ImportError, IndexError, OSError, TypeError, ValueError, struct.error):
        return None
    cfw_libraries = {"systemctrlforkernel", "kubridge"}
    return any(
        library.casefold() in cfw_libraries or library.casefold().endswith("forkernel")
        for library, _nid in imports.values()
    )


def _require_cfw_import_status(elf_bytes: bytes) -> bool:
    """Fail closed when CFW/kernel-import status cannot be established."""
    status = _has_cfw_or_kernel_only_imports(elf_bytes)
    if status is None:
        raise IsoInspectionError(
            "ANALYZER_IMPORT_TABLE_INVALID: CFW and kernel-only imports could not be checked",
            boundary_code="ANALYZER_IMPORT_TABLE_INVALID",
        )
    return status


class RuntimeRegistryUnavailableError(IsoInspectionError):
    """The runtime HLE registry (src/rt/hle.c) could not be read.

    Guest-module planning needs the exact set of NIDs the runtime registers to
    decide which disc modules the runtime itself provides; without it there is
    no correct decision, so planning stops with a named boundary instead of
    guessing that nothing (or everything) is served.
    """

    def __init__(self, message: str) -> None:
        super().__init__(message, boundary_code="RUNTIME_HLE_REGISTRY_UNAVAILABLE")


@functools.lru_cache(maxsize=1)
def runtime_registered_nids() -> frozenset[int]:
    """Every function NID the runtime registers, from its single source of truth.

    The set comes from tools/hle_manifest.registered_nids(), the fail-closed
    extraction of src/rt/hle.c that the HLE manifest and the import audit gate
    use. A failure raises RuntimeRegistryUnavailableError; only a successful
    read is cached.
    """
    try:
        import hle_manifest
    except ImportError as exc:
        raise RuntimeRegistryUnavailableError(
            f"the runtime HLE registry reader could not be loaded: {exc}"
        ) from exc
    try:
        returned: frozenset[int] = hle_manifest.registered_nids()
        return returned
    except (OSError, ValueError, hle_manifest.ManifestError) as exc:
        raise RuntimeRegistryUnavailableError(
            f"the runtime HLE registry (src/rt/hle.c) could not be read: {exc}"
        ) from exc


@dataclass(frozen=True)
class GuestModuleInterface:
    """What one disc module offers the title, read from its PSP module tables.

    ``callable_nids`` and ``callable_variables`` cover only the libraries a
    user-mode importer can link against (psp_import_table.ExportTable.
    user_callable_libraries). ``requires_kernel`` is true for a module whose
    SceModuleInfo carries the kernel-mode attribute or which imports
    CFW/kernel-only libraries; neither can run as translated user-mode code.
    """

    requires_kernel: bool
    callable_nids: frozenset[int]
    callable_variables: int


def read_guest_module_interface(name: str, module_bytes: bytes) -> GuestModuleInterface:
    """Read a plain disc module's export interface, failing closed by name.

    An encrypted container is GUEST_MODULE_DECRYPTION_REQUIRED and a malformed
    module or export table is GUEST_MODULE_FORMAT_UNSUPPORTED. An image that
    declares no SceModuleInfo at all (no module-info section and a zero
    phdr[0].p_paddr) exports nothing and carries no kernel-mode attribute, so
    it is a user-mode module with an empty interface. The CFW/kernel-only
    import check reads the import table with the analyzer's model; a table it
    cannot read names no such library here, and code generation refuses that
    module by its import-table boundary when it translates it.
    """
    if module_bytes[:4] in (b"~PSP", b"~SCE"):
        raise IsoInspectionError(
            f"guest module is an encrypted container (~PSP/~SCE) and needs decryption: {name}",
            boundary_code="GUEST_MODULE_DECRYPTION_REQUIRED",
        )
    try:
        table = psp_import_table.parse_export_table(module_bytes)
    except psp_import_table.ImportTableError as exc:
        raise IsoInspectionError(
            f"guest module has an invalid module or export table: {name}: {exc}",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        ) from exc
    if table is None:
        return GuestModuleInterface(False, frozenset(), 0)
    libraries = table.user_callable_libraries()
    cfw_imports = _require_cfw_import_status(module_bytes)
    return GuestModuleInterface(
        requires_kernel=table.kernel_mode or cfw_imports,
        callable_nids=frozenset(nid for library in libraries for nid in library.function_nids),
        callable_variables=sum(len(library.variable_nids) for library in libraries),
    )


def runtime_serves_module(interface: GuestModuleInterface, registered: frozenset[int]) -> bool:
    """Whether the runtime replaces this module completely.

    The threshold is every exported function a user-mode importer can call:
    the module is runtime-served when it exports at least one such function,
    the runtime registers every one of those NIDs, and it exports no variable
    to user mode (the runtime registers functions only). A module whose
    callable exports are partly registered keeps its own code for the rest,
    so it is not served; a module that exports nothing callable (for example
    one that only runs from module_start) is never served.
    """
    return (
        bool(interface.callable_nids)
        and interface.callable_variables == 0
        and interface.callable_nids <= registered
    )


def _main_executable_imported_nids(main_elf: Path | str) -> frozenset[int]:
    """Every function NID the main executable imports, as code generation reads it.

    Uses the analyzer's import model (tools/imports.parse_imports), so the set
    is exactly what the translated main executable calls. As in the analyzer,
    an executable without SceModuleInfo imports nothing; an import table the
    analyzer would refuse stops planning with the analyzer's own boundary.
    """
    from analyze import Elf
    from imports import ImportTableError, parse_imports

    try:
        elf = Elf(str(main_elf))
    except (OSError, ValueError, struct.error) as exc:
        raise IsoInspectionError(
            f"main executable could not be read for its import table: {exc}",
            boundary_code="ANALYZER_IMPORT_TABLE_INVALID",
        ) from exc
    if elf.sec(".rodata.sceModuleInfo") is None:
        return frozenset()
    try:
        return frozenset(nid for _library, nid in parse_imports(elf).values())
    except ImportTableError as exc:
        raise IsoInspectionError(
            f"main executable import table is not supported: {exc}",
            boundary_code=exc.code,
        ) from exc


@dataclass(frozen=True)
class IsoDirectoryEntry:
    """One bounded ISO9660 directory entry with its validated extent."""

    name: str
    lba: int
    size: int
    is_directory: bool
    multi_extent: bool


def _elf32_load_span_from_reader(read, file_size: int, psp_header: Path | None = None) -> tuple[int, int, int]:
    """Return (ELF type, lowest PT_LOAD address, highest PT_LOAD end)."""
    header = read(0, 52)
    if len(header) < 52:
        if header[:4] in (b"~PSP", b"~SCE"):
            raise IsoInspectionError(
                "Guest module is an encrypted container (~PSP/~SCE) requiring decryption",
                boundary_code="GUEST_MODULE_DECRYPTION_REQUIRED",
            )
        raise IsoInspectionError(
            "ELF32 image is truncated",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    if header[:7] != b"\x7fELF\x01\x01\x01":
        if header[:4] in (b"~PSP", b"~SCE"):
            raise IsoInspectionError(
                "Guest module is an encrypted container (~PSP/~SCE) requiring decryption",
                boundary_code="GUEST_MODULE_DECRYPTION_REQUIRED",
            )
        raise IsoInspectionError(
            "ELF32 load binding needs a little-endian ELF32 image",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    e_type, machine, version = struct.unpack_from("<HHI", header, 16)
    _entry, phoff = struct.unpack_from("<II", header, 24)
    ehsize, phentsize, phnum = struct.unpack_from("<HHH", header, 40)
    if machine != 8 or version != 1 or ehsize != 52 or phentsize != 32:
        raise IsoInspectionError(
            "ELF32 load binding needs a supported MIPS program-header table",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    # e_phnum is 16 bits; the table must also lie inside the image (checked next).
    if phnum == 0 or phoff < ehsize:
        raise IsoInspectionError(
            "ELF32 load binding has an unsupported program-header count",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    ph_end = phoff + phentsize * phnum
    if ph_end < phoff or ph_end > file_size:
        raise IsoInspectionError(
            "ELF32 program headers exceed the input image",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    table = read(phoff, phentsize * phnum)
    if len(table) != phentsize * phnum:
        raise IsoInspectionError(
            "ELF32 program headers are truncated",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )

    segments: list[tuple[int, int]] = []
    low: int | None = None
    high = 0
    for index in range(phnum):
        p_type, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, _flags, _align = \
            struct.unpack_from("<8I", table, index * phentsize)
        if p_offset + p_filesz < p_offset or p_offset + p_filesz > file_size:
            raise IsoInspectionError(
                "ELF32 segment file range exceeds the input image",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            )
        if p_type != 1:
            continue
        end = p_vaddr + p_memsz
        if p_memsz < p_filesz or end < p_vaddr or end > 0xFFFFFFFF:
            raise IsoInspectionError(
                "ELF32 segment memory range is invalid",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            )
        segments.append((p_vaddr, end))
        low = p_vaddr if low is None else min(low, p_vaddr)
        high = max(high, end)
    if low is None or high <= low:
        raise IsoInspectionError(
            "ELF32 image has no non-empty loadable segment",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        )
    if psp_header is not None:
        # A stripped ELF can leave the zero-filled tail to the disc header.
        from prxload import read_psp_segment_sizes

        sizes, _ = read_psp_segment_sizes(psp_header, len(segments))
        for (start, _end), size in zip(segments, sizes, strict=True):
            high = max(high, start + size)
    segments.sort(key=lambda seg: seg[0])
    for i in range(len(segments) - 1):
        if segments[i][1] > segments[i + 1][0]:
            raise IsoInspectionError(
                "ELF32 image has overlapping loadable segments",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            )
    return e_type, low, high


def _elf32_load_span(path: Path | str, psp_header: Path | None = None) -> tuple[int, int, int]:
    """Read a filesystem ELF and return its PT_LOAD span."""
    try:
        image_path = Path(path)
        file_size = image_path.stat().st_size
        with image_path.open("rb") as stream:
            def read(offset: int, count: int) -> bytes:
                stream.seek(offset)
                return stream.read(count)

            return _elf32_load_span_from_reader(read, file_size, psp_header)
    except OSError as exc:
        raise IsoInspectionError(
            "ELF32 image could not be read for guest-module placement",
            boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
        ) from exc


def _is_program_over_main(path: Path | str, main_start: int, main_end: int) -> bool:
    """Whether a disc file is a fixed-address executable on the main image: a program of its
    own, which can only run in the main program's place."""
    try:
        module_type, low, high = _elf32_load_span(path)
    except IsoInspectionError:
        return False
    return module_type == 2 and low < main_end and main_start < high


def _imports_load_exec(path: Path | str) -> bool:
    """Whether a declared module imports sceKernelLoadExec. An import table the analyzer
    can't read stops the build by its own name later, so it is no answer here."""
    from analyze import Elf
    from imports import parse_imports

    try:
        elf = Elf(str(path))
        return elf.sec(".rodata.sceModuleInfo") is not None and any(
            nid == LOAD_EXEC_NID for _library, nid in parse_imports(elf).values())
    except (IndexError, OSError, ValueError, struct.error):
        return False


def _names_its_module_info(path: Path | str) -> bool:
    """Whether the first loadable segment gives the module info's place, as a disc's programs do
    and as the runtime's loader finds it (src/rt/prx_loader.c). A toolchain's plain executable
    has its load address there instead."""
    data = Path(path).read_bytes()
    _gmap, record_vaddr, _paddr, _sections = psp_import_table._parse_elf_maps(data)
    phoff, count = struct.unpack_from("<I", data, 28)[0], struct.unpack_from("<H", data, 44)[0]
    for index in range(count):
        p_type, offset, vaddr, paddr, _filesz, memsz = struct.unpack_from("<6I", data, phoff + 32 * index)
        if p_type == 1:
            place = (paddr & 0x1FFFFFFF) - offset
            return (0 <= place <= memsz - psp_import_table.MODULE_INFO_SIZE
                    and record_vaddr in (None, vaddr + place))
    return False


def _program_refusal(name: str, path: Path | str) -> str | None:
    """Why the build could not translate a program over the main image, or None.

    A declared module must translate, or the whole build stops. So the program goes through the
    translator itself here, and one it refuses is left out by name. So is one whose start routine
    has no translation: the runtime would refuse it only after the first program's memory is gone.
    Only a title that starts programs, and has one linked so, pays for that second translation. It
    has no time limit, as the build's own has none, so the log says first what it is working on.
    """
    import codegen

    print(f"MODULE_TRIAL {name}: trying to translate a program linked over the main executable",
          file=sys.stderr, flush=True)
    said = io.StringIO()
    try:
        if not _names_its_module_info(path):
            return "its first segment does not name the module info"
        data = Path(path).read_bytes()
        exports = psp_import_table.parse_export_table(data)
        start = exports.start_routine() if exports is not None else None
        if start is None:
            start = struct.unpack_from("<I", data, 24)[0]
        with contextlib.redirect_stderr(said):
            translated = codegen.translate_runtime_module(0, str(path))
    except MemoryError:
        return "translating it took more memory than this device has"
    except (IndexError, OSError, RuntimeError, ValueError, struct.error) as exc:
        return str(exc) or type(exc).__name__
    if isinstance(translated, int):
        lines = [line for line in said.getvalue().splitlines() if line.strip()]
        return lines[-1] if lines else f"the translator refused {name}"
    if translated.unsupported_reason:
        return str(translated.unsupported_reason)
    if not translated.functions:
        return "no code was found in it"
    stubbed = dict(translated.stubbed)
    if start in stubbed:
        return f"its start routine at 0x{start:08x} cannot be translated: {stubbed[start]}"
    if not any(address == start and words for address, words in translated.functions):
        return f"no code was found at its start routine 0x{start:08x}"
    return None


def disc_ram_mib(path: Path) -> int:
    """The disc's minimum, before checking the selected program's PT_LOAD spans."""
    size = path.stat().st_size
    with path.open("rb") as stream:
        extent = _lookup_param_sfo(stream, size)
        if not extent:
            return 32
        _check_param_sfo_size(extent[1])
        sfo = parse_param_sfo(_read_iso_extent(stream, size, *extent, 0, extent[1]))
        disc = disc_id_library_key(sfo["DISC_ID"]) if sfo.get("DISC_ID") else None
        if disc and disc in _HD_UMD:
            signature, mib = _HD_UMD[disc]
            if not signature:
                return mib
            umd = _lookup_iso_file(stream, size, ("UMD_DATA.BIN",))
            if umd and len(signature) <= umd[1] <= 4096:
                if signature in _read_iso_extent(stream, size, *umd, 0, umd[1]):
                    return mib
        if sfo.get("MEMSIZE", "0") != "0":
            return 64
        return 32


def _game_ram_mib(minimum: int, end: int) -> int:
    mib = max(minimum, 64 if end > PSP_CONVENTIONAL_USER_MEMORY_TOP else 32)
    if end > 0x08000000 + (mib << 20):
        raise IsoInspectionError(
            "main executable exceeds the user-memory ceiling",
            boundary_code="GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE",
        )
    return mib


def package_ram_mib(path: Path, elf: Path, base: int, psp_header: Path | None = None) -> int:
    kind, low, high = _elf32_load_span(elf, psp_header)
    # Fixed PT_LOAD addresses already include their guest base.
    if kind in (3, 0xFFA0) or low == 0:
        high += base
    return _game_ram_mib(disc_ram_mib(path), high)


def plan_guest_module_bindings(
    main_elf: Path | str,
    module_inputs: Sequence[tuple[str, Path | str, str]],
) -> list[dict]:
    """The declared guest modules of plan_guest_module_layout (deferred items omitted)."""
    return plan_guest_module_layout(main_elf, module_inputs)[0]


def plan_guest_module_layout(
    main_elf: Path | str,
    module_inputs: Sequence[tuple[str, Path | str, str]],
    *, minimum_mib: int = 32,
) -> tuple[list[dict], list[dict]]:
    """Declare each translated guest module placed by the guest allocator at run time.
    Returns (declared modules, deferred items). A deferred item is named and carries its
    reason; it is not declared and not placed at boot: a byte-identical copy of the main
    executable is recorded as a duplicate, and a fixed-address ET_EXEC image that lies on
    the main image is a separate executable, which only a title that calls sceKernelLoadExec
    can start.

    The PSP kernel's loader takes a module's memory from the user partition when the
    game loads it, so the build reserves nothing: modules need not fit together, and a
    load that finds no room fails at run time with the status the kernel reports
    (#704). Each declared module is translated position-independently (``placement:
    runtime``). Only what is fixed before the game runs is checked here: the main image
    must lie inside user memory (GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE).

    Only modules that run as translated guest code are declared. Each module's export
    table is compared, NID by NID, with the NIDs the runtime registers
    (runtime_registered_nids):

    * a module the runtime replaces completely (runtime_serves_module) is not
      declared and not translated: the runtime answers every function it exports;
    * a kernel-mode module is never declared, because the runtime does not run PSP
      kernel-mode code. It stops planning with GUEST_MODULE_FORMAT_UNSUPPORTED only
      when the main executable imports one of its user-callable functions that
      neither the runtime registers nor a declared module exports: the title's own
      program then depends on kernel code nothing provides. Without such an import
      (for example a firmware driver that only another firmware library calls) the
      module is left out, and a call into it from a library that does run fails
      closed at the call as a named unimplemented NID;
    * every other module is declared. A relocatable module (ELF type 0xFFA0 or 3)
      goes wherever the allocator puts it. A fixed-address module (ELF type 2) can
      load only at its link address, so that range must lie inside user memory
      (GUEST_MODULE_LOAD_BINDING_REQUIRED otherwise). Two fixed-address modules may
      share addresses: only modules loaded at the same time compete for memory, and
      the allocator decides that when the game loads them;
    * a fixed-address executable on the main image is a program of its own (#5769). It
      can only take the main program's place, so it is declared when the main executable
      or a declared module imports sceKernelLoadExec, the call that starts it. It is
      left out by name when none does, when it does not fit in user memory, and when
      the translator refuses it or finds no code where it starts: the title still
      builds, and stops at the call. Its
      exports provide nothing to the main executable, which is gone when it runs.
    * a code overlay (an MWo3 or ELF type 0xFFA8 file the game reads into memory
      itself) is declared the same way and translated at its own load address; the
      runtime binds it when the game invalidates the instruction cache over it, not at sceKernelLoadModule.

    Modules are listed by case-insensitive filename.
    """
    main_type, main_low, main_high = _elf32_load_span(main_elf)
    if main_type in (3, 0xFFA0):
        main_start = PSP_DEFAULT_MAIN_LOAD_ADDRESS + main_low
        main_end = PSP_DEFAULT_MAIN_LOAD_ADDRESS + main_high
    elif main_type == 2:
        main_start, main_end = main_low, main_high
    else:
        raise IsoInspectionError(
            "main executable type has no supported guest-module layout",
            boundary_code="GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE",
        )
    memory_top = 0x08000000 + (_game_ram_mib(minimum_mib, main_end) << 20)

    modules: list[dict] = []
    deferred: list[dict] = []
    kernel_modules: list[tuple[str, GuestModuleInterface]] = []
    placed_exports: set[int] = set()
    folded_names: set[str] = set()
    programs: list[tuple[str, Path | str, str]] = []
    starts_programs = False
    try:
        main_bytes = Path(main_elf).read_bytes()
    except OSError as exc:
        raise IsoInspectionError(
            "main executable could not be read for guest-module planning",
            boundary_code="GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE",
        ) from exc
    for name, module_path, guest_path in module_inputs:
        folded = name.casefold()
        if folded in folded_names:
            raise IsoInspectionError(
                f"guest-module filenames collide under the placement policy: {name}",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            )
        folded_names.add(folded)
        try:
            mod_bytes = Path(module_path).read_bytes()
        except OSError as exc:
            raise IsoInspectionError(
                f"guest module could not be read: {name}",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            ) from exc
        if mod_bytes == main_bytes:
            deferred.append({
                "name": name,
                "reason": "duplicate of the main executable, not loaded as a module",
            })
            continue
        from analyze import check_code_overlay, is_code_overlay
        if is_code_overlay(mod_bytes):
            # A code overlay is not a module: the game reads it to its own load address
            # and announces it with an instruction-cache invalidate, where the runtime
            # binds its translation. It is translated like a runtime-placed module and
            # never loaded through sceKernelLoadModule.
            try:
                check_code_overlay(mod_bytes)
            except ValueError as exc:
                raise IsoInspectionError(
                    f"code overlay has a malformed header: {name}: {exc}",
                    boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
                ) from exc
            modules.append({
                "name": name,
                "required": True,
                "role": "guest-prx",
                "placement": "runtime",
                "guest_path": guest_path,
            })
            continue
        over_main = _is_program_over_main(module_path, main_start, main_end)
        try:
            interface = read_guest_module_interface(name, mod_bytes)
        except IsoInspectionError as exc:
            if not over_main:
                raise
            deferred.append({
                "name": name,
                "reason": f"separate executable on the main image base, not translated: {exc}",
            })
            continue
        if interface.callable_nids and runtime_serves_module(interface, runtime_registered_nids()):
            continue
        if interface.requires_kernel:
            kernel_modules.append((name, interface))
            continue
        if over_main:
            # Whether the title starts programs is known once every module was read.
            programs.append((name, module_path, guest_path))
            continue
        module_type, module_low, module_high = _elf32_load_span(module_path)
        placed_exports.update(interface.callable_nids)
        starts_programs = starts_programs or _imports_load_exec(module_path)
        if module_type == 2:
            if (
                module_low < title_manifest.GUEST_MODULE_RAM_LO
                or module_high > memory_top
            ):
                raise IsoInspectionError(
                    f"guest module has fixed load address 0x{module_low:08x} that collides "
                    f"with layout: {name}",
                    boundary_code="GUEST_MODULE_LOAD_BINDING_REQUIRED",
                )
        elif module_type not in (3, 0xFFA0):
            raise IsoInspectionError(
                f"guest module is not a supported ELF/PRX: {name}",
                boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
            )
        modules.append({
            "name": name,
            "required": True,
            "role": "guest-prx",
            "placement": "runtime",
            "guest_path": guest_path,
        })

    if programs:
        starts_programs = (starts_programs
                           or LOAD_EXEC_NID in _main_executable_imported_nids(main_elf))
    for name, module_path, guest_path in programs:
        _type, module_low, module_high = _elf32_load_span(module_path)
        if not starts_programs:
            reason: str | None = "separate executable on the main image base, not pre-placed"
        elif (module_low < title_manifest.GUEST_MODULE_RAM_LO
              or module_high > memory_top):
            reason = "separate executable on the main image base, outside user memory"
        else:
            refusal = _program_refusal(name, module_path)
            reason = refusal and (
                f"separate executable on the main image base, not translated: {refusal}")
        if reason:
            deferred.append({"name": name, "reason": reason})
            continue
        modules.append({
            "name": name,
            "required": True,
            "role": "guest-prx",
            "placement": "runtime",
            "guest_path": guest_path,
        })

    if any(interface.callable_nids for _name, interface in kernel_modules):
        main_imports = _main_executable_imported_nids(main_elf)
        for name, interface in sorted(kernel_modules, key=lambda item: item[0].casefold()):
            missing = sorted(
                (interface.callable_nids & main_imports) - runtime_registered_nids() - placed_exports
            )
            if missing:
                nid_list = ", ".join(f"0x{nid:08x}" for nid in missing)
                raise IsoInspectionError(
                    f"guest module requires PSP kernel mode: {name}: the main executable "
                    f"imports {len(missing)} of its functions that neither the runtime nor "
                    f"a translated module provides (NIDs {nid_list})",
                    boundary_code="GUEST_MODULE_FORMAT_UNSUPPORTED",
                )

    return (
        sorted(modules, key=lambda module: module["name"].casefold()),
        sorted(deferred, key=lambda item: item["name"].casefold()),
    )


_IDENTITY_KEYS = frozenset({"DISC_ID", "TITLE", "DISC_VERSION"})
# Identity strings that name the disc exactly. TITLE is shown to a person and is
# decoded tolerantly; these two are never repaired.
_EXACT_TEXT_KEYS = frozenset({"DISC_ID", "DISC_VERSION"})


def parse_param_sfo(data: bytes, *, warnings: list[str] | None = None) -> Dict[str, str]:
    """Parse a bounded PSP PARAM.SFO structure.

    The header, index table and key table must be sound, and so must the values of
    DISC_ID, TITLE and DISC_VERSION. Three departures that leave the disc's identity
    intact are tolerated, each with a note appended to ``warnings``: the value of
    another key that lies past the end of the file is skipped; a UTF-8 string
    (format 0x0204) ends at its first NUL, so bytes left after it are not part of
    the value; and a TITLE or other display string that is not UTF-8 is decoded
    with U+FFFD replacements, the note keeping its raw bytes. DISC_ID and
    DISC_VERSION are never repaired.
    Mirrors nk_iso_parse_sfo_buffer in src/core/nk_iso.c.
    """
    if len(data) < 20 or data[:8] != SFO_MAGIC:
        return {}

    try:
        key_table_start, data_table_start, entry_count = struct.unpack_from(
            "<III", data, 8
        )
    except struct.error as exc:
        raise IsoInspectionError("truncated PARAM.SFO header") from exc

    table_end = 20 + entry_count * 16
    if (
        entry_count > 256
        or key_table_start < table_end
        or key_table_start > data_table_start
        or data_table_start > len(data)
    ):
        raise IsoInspectionError("PARAM.SFO table bounds are invalid")

    result: Dict[str, str] = {}
    for index in range(entry_count):
        entry_offset = 20 + index * 16
        try:
            key_offset, param_fmt, data_len, max_len, data_offset = struct.unpack_from(
                "<HHIII", data, entry_offset
            )
        except struct.error as exc:
            raise IsoInspectionError("truncated PARAM.SFO entry table") from exc

        if key_offset > data_table_start - key_table_start:
            raise IsoInspectionError("PARAM.SFO key offset is outside the key table")
        key_start = key_table_start + key_offset
        key_end = data.find(b"\0", key_start, data_table_start)
        if key_end < 0:
            raise IsoInspectionError("PARAM.SFO key is not NUL-terminated")
        try:
            key_name = data[key_start:key_end].decode("ascii")
        except UnicodeDecodeError as exc:
            raise IsoInspectionError("PARAM.SFO key is not ASCII") from exc

        if data_offset > len(data) - data_table_start:
            bounds_problem = "PARAM.SFO data offset is outside the data table"
        elif data_len > len(data) - data_table_start - data_offset:
            bounds_problem = "PARAM.SFO data length exceeds the buffer"
        else:
            bounds_problem = None
        # PSPSDK build.mak writes a uint32. Validate before converting SFO values to text.
        if key_name == "MEMSIZE" and (
            bounds_problem or param_fmt != SFO_FMT_UINT32 or data_len != 4 or max_len < 4
        ):
            raise IsoInspectionError("Invalid PARAM.SFO MEMSIZE record")
        if bounds_problem is not None:
            if key_name in _IDENTITY_KEYS:
                raise IsoInspectionError(bounds_problem)
            if warnings is not None:
                warnings.append(
                    f"{bounds_problem} for key '{key_name}' (offset {data_offset}, "
                    f"length {data_len}, file {len(data)} bytes); the key was not read"
                )
            continue
        data_start = data_table_start + data_offset
        if max_len < data_len:
            raise IsoInspectionError("PARAM.SFO data length exceeds max length")
        raw_value = data[data_start : data_start + data_len]

        if key_name in _IDENTITY_KEYS and param_fmt not in (
            SFO_FMT_UTF8,
            SFO_FMT_UTF8_SPECIAL,
        ):
            raise IsoInspectionError(
                f"SFO key '{key_name}' declares parameter format 0x{param_fmt:04x}, "
                "which is not a UTF-8 string"
            )

        if param_fmt == SFO_FMT_UTF8:
            # A NUL-terminated string: the value ends at its first NUL.
            terminator = raw_value.find(b"\0")
            value_bytes = raw_value if terminator < 0 else raw_value[:terminator]
            leftover = raw_value[terminator + 1:] if terminator >= 0 else b""
            if any(leftover) and warnings is not None:
                warnings.append(
                    f"SFO key '{key_name}' has {len(leftover)} byte(s) after its "
                    f"terminating NUL (raw {leftover.hex()}); they are not part of the value"
                )
        elif param_fmt == SFO_FMT_UTF8_SPECIAL:
            value_bytes = raw_value
        else:
            value_bytes = b""

        if param_fmt in (SFO_FMT_UTF8, SFO_FMT_UTF8_SPECIAL):
            try:
                value = value_bytes.decode("utf-8")
            except UnicodeDecodeError as exc:
                if key_name in _EXACT_TEXT_KEYS:
                    raise IsoInspectionError(
                        f"SFO key '{key_name}' is not valid UTF-8"
                    ) from exc
                value = value_bytes.decode("utf-8", errors="replace")
                if warnings is not None:
                    warnings.append(
                        f"SFO key '{key_name}' is not valid UTF-8; it is shown with U+FFFD "
                        f"replacement characters (raw {value_bytes.hex()})"
                    )
        elif param_fmt == SFO_FMT_UINT32:
            if data_len < 4:
                raise IsoInspectionError(f"SFO key '{key_name}' has a short integer value")
            value = str(struct.unpack_from("<I", raw_value, 0)[0])
        else:
            value = ""

        if key_name in result:
            if result[key_name] != value:
                raise IsoInspectionError(
                    f"Conflicting duplicate SFO key '{key_name}' rejected as ambiguous: "
                    f"'{result[key_name]}' vs '{value}'"
                )
            continue
        result[key_name] = value

    return result


def _canonical_disc_id(value: str) -> str:
    """The nine-character disc id a PlayStation Store package must carry to be named."""
    normalized = "".join(
        char for char in value.strip().upper() if char not in "-_ "
    )
    if title_manifest.DISC_ID_RE.fullmatch(normalized) is None:
        raise IsoInspectionError(
            "PSP_GAME/PARAM.SFO does not contain a valid 9-character DISC_ID"
        )
    return normalized


def disc_id_library_key(value: str) -> str | None:
    """Return the library key a disc's PARAM.SFO DISC_ID gives, or None for a non-retail disc.

    The rule, mirrored by nk_iso_parse_sfo_buffer and nk_disc_id_keyed_as_is in
    src/core/nk_iso.c and described in docs/YOUR_OWN_GAMES.md:

    1. The DISC_ID must be 1 to 31 printable ASCII characters (0x20 to 0x7E);
       anything else refuses the disc.
    2. It is normalised: '-', '_' and ' ' are dropped and letters upper-cased. An
       id that normalises to nothing refuses the disc.
    3. A retail id (``U[CL]`` or ``NP`` plus two letters, then five digits: the
       formats of synthetic_disc_ids.RETAIL_DISC_ID) or one of the project's
       synthetic ``TEST`` ids is its own key, as before.
    4. Any other id (a beta's or prototype's, or an SDK placeholder such as a
       12-character id) is a non-retail disc: the caller keys it by its contents
       with non_retail_disc_key, and this returns None.
    """
    if not value or len(value.encode("utf-8")) > SFO_DISC_ID_MAX_BYTES or any(
        not 0x20 <= ord(char) <= 0x7E for char in value
    ):
        raise IsoInspectionError(
            "PSP_GAME/PARAM.SFO DISC_ID is not 1 to 31 printable ASCII characters"
        )
    normalized = "".join(char for char in value.upper() if char not in "-_ ")
    if not normalized:
        raise IsoInspectionError(
            "PSP_GAME/PARAM.SFO DISC_ID is not 1 to 31 printable ASCII characters"
        )
    if RETAIL_DISC_ID.fullmatch(normalized) or _SYNTHETIC_DISC_ID_KEY.fullmatch(normalized):
        return normalized
    return None


def non_retail_disc_key(digest: bytes) -> str:
    """The library key of a non-retail disc, from its identity digest.

    The first eight digest bytes, read as a big-endian integer, are reduced modulo
    NON_RETAIL_KEY_SPACE (26^3 * 10^5, about 2^30.7) and written as three letters
    and five digits after NON_RETAIL_KEY_PREFIX, so the key keeps the
    ``[A-Z]{4}[0-9]{5}`` shape every per-disc path uses. Two different discs share
    a key with probability about 1 / NON_RETAIL_KEY_SPACE; among n non-retail
    discs, at most n(n-1) / (2 * NON_RETAIL_KEY_SPACE). The reduction's bias is
    below 2^-33. Mirrored by nk_non_retail_disc_key in src/core/nk_iso.c.
    """
    if len(digest) != 32:
        raise ValueError("a non-retail disc key needs a SHA-256 digest")
    letters, digits = divmod(int.from_bytes(digest[:8], "big") % NON_RETAIL_KEY_SPACE, 10 ** 5)
    return (
        NON_RETAIL_KEY_PREFIX
        + chr(ord("A") + letters // 676)
        + chr(ord("A") + letters // 26 % 26)
        + chr(ord("A") + letters % 26)
        + f"{digits:05d}"
    )


def is_non_retail_key(disc_id: str) -> bool:
    """True for a library key non_retail_disc_key made (labelled "Beta / unofficial")."""
    return (
        disc_id.startswith(NON_RETAIL_KEY_PREFIX)
        and title_manifest.DISC_ID_RE.fullmatch(disc_id) is not None
    )


class NonRetailIdentity(NamedTuple):
    """A non-retail disc's content key (_non_retail_identity)."""
    key: str
    sha256: str
    # 1 for the v1 key (PARAM.SFO and EBOOT.BIN), 2 for the v2 key that covers BOOT.BIN.
    version: int
    # For a v2-keyed disc, its v1 key and digest: the key a library entry made before v2
    # holds, which that entry keeps (key_match_for_library_entry). Empty otherwise.
    legacy_key: str = ""
    legacy_sha256: str = ""


def _non_retail_identity(
    stream, file_size: int, raw_sfo: bytes, sfo_disc_id: str
) -> NonRetailIdentity:
    """Key a non-retail disc by its contents.

    The digest is SHA-256 over NON_RETAIL_KEY_DOMAIN, then the PARAM.SFO bytes and
    the bytes of the disc's main executable, PSP_GAME/SYSDIR/EBOOT.BIN (the file a
    PSP boots from a disc), each preceded by its length as a little-endian 64-bit
    integer. A disc whose EBOOT.BIN is empty or zero-filled and which has a BOOT.BIN
    file of 1 byte to MAX_EXECUTABLE_BYTES, whatever it holds, is keyed over
    NON_RETAIL_KEY_DOMAIN_BOOT, covering BOOT.BIN too, after EBOOT.BIN and in the
    same form; every other disc keeps its v1 key. Nothing on the disc is changed. A
    disc whose EBOOT.BIN is missing, over MAX_EXECUTABLE_BYTES or not fully inside
    the image, or empty without such a BOOT.BIN, cannot be told apart from other
    discs and is refused; so is one whose BOOT.BIN cannot be read, naming BOOT.BIN.
    """
    refusal = IsoInspectionError(
        f"PARAM.SFO names this disc '{sfo_disc_id}', which is not a retail disc ID, and "
        "PSP_GAME/SYSDIR/EBOOT.BIN is missing or unreadable, so the disc cannot be "
        "identified by its contents"
    )
    try:
        entry = _lookup_iso_file(
            stream, file_size, NON_RETAIL_MAIN_EXECUTABLE, skip_outside=True
        )
    except IsoInspectionError as exc:
        raise refusal from exc
    if entry is None or entry[1] > MAX_EXECUTABLE_BYTES:
        raise refusal
    boot_refusal = IsoInspectionError(
        f"PARAM.SFO names this disc '{sfo_disc_id}', which is not a retail disc ID, and its "
        "PSP_GAME/SYSDIR/EBOOT.BIN is empty or all zeros but PSP_GAME/SYSDIR/BOOT.BIN is "
        "unreadable, so the disc cannot be identified by its contents"
    )
    parts = [entry]
    try:
        eboot_kind = _classify_iso_executable(
            stream, file_size, "EBOOT.BIN", skip_outside=True
        )["classification"]
    except (IsoInspectionError, struct.error):
        eboot_kind = None
    # The v2 key is chosen by the disc's structure alone (nk_iso_non_retail_identity): an
    # empty or zero-filled EBOOT.BIN and a BOOT.BIN file of 1 byte to MAX_EXECUTABLE_BYTES,
    # whatever it holds, so no rule about what an executable may contain moves a disc
    # between keys. A BOOT.BIN that cannot be resolved is refused by name, and so is one
    # whose only records lie outside the image (a truncated dump), which must not quietly
    # get the v1 key (nk_iso_non_retail_identity reads both the same way).
    boot_keyed = False
    if eboot_kind == "EMPTY_OR_ZERO_FILLED":
        try:
            boot_entry, boot_outside = _lookup_iso_file_detail(
                stream, file_size, NON_RETAIL_BOOT_EXECUTABLE, skip_outside=True
            )
        except IsoInspectionError as exc:
            raise boot_refusal from exc
        if boot_entry is None and boot_outside:
            raise boot_refusal
        if boot_entry is not None and 0 < boot_entry[1] <= MAX_EXECUTABLE_BYTES:
            boot_keyed = True
            parts.append(boot_entry)
    if not boot_keyed and entry[1] == 0:
        raise refusal

    def content_digest(domain: bytes, extents: list[tuple[int, int]],
                       failure: IsoInspectionError) -> bytes:
        digest = hashlib.sha256(domain)
        digest.update(struct.pack("<Q", len(raw_sfo)))
        digest.update(raw_sfo)
        try:
            for lba, size in extents:
                digest.update(struct.pack("<Q", size))
                offset = 0
                while offset < size:
                    count = min(1024 * 1024, size - offset)
                    digest.update(_read_iso_extent(stream, file_size, lba, size, offset, count))
                    offset += count
        except IsoInspectionError as exc:
            raise failure from exc
        return digest.digest()

    if not boot_keyed:
        value = content_digest(NON_RETAIL_KEY_DOMAIN, parts, refusal)
        return NonRetailIdentity(non_retail_disc_key(value), value.hex(), 1)
    value = content_digest(NON_RETAIL_KEY_DOMAIN_BOOT, parts, boot_refusal)
    legacy = content_digest(NON_RETAIL_KEY_DOMAIN, parts[:1], boot_refusal)
    return NonRetailIdentity(
        non_retail_disc_key(value), value.hex(), 2, non_retail_disc_key(legacy), legacy.hex()
    )


# How a disc image's key relates to a library entry's (nk_iso_library_key_match in
# src/core/nk_iso.c).
KEY_NO_MATCH = 0
KEY_MATCH = 1
KEY_MATCH_LEGACY = 2


def key_match_for_library_entry(meta: IsoMetadata, entry_key: str, entry_key_version: int) -> int:
    """Whether a library entry is this image's (docs/YOUR_OWN_GAMES.md).

    An entry records the version of its key (disc_key_version; absent or 0 for an entry
    written before versions were recorded, read as 1). An entry of version 2 is this
    image's only under its v2 key; an entry of version 0 or 1 only under its v1 key,
    which for a v2-keyed image is legacy_disc_id (KEY_MATCH_LEGACY). The two kinds
    never stand for each other.
    """
    if not entry_key:
        return KEY_NO_MATCH
    if entry_key_version == 2:
        if meta.disc_key_version == 2 and meta.disc_id == entry_key:
            return KEY_MATCH
        return KEY_NO_MATCH
    if meta.disc_key_version == 2:
        if meta.legacy_disc_id and meta.legacy_disc_id == entry_key:
            return KEY_MATCH_LEGACY
        return KEY_NO_MATCH
    return KEY_MATCH if meta.disc_id == entry_key else KEY_NO_MATCH


def _match_and_qualify(
    reg: TitleRegistry,
    disc_id: str,
    identity_structured: bool,
    version: str,
    region: str,
    sfo_facts: Any,
    user_data_root: Path | str | None,
) -> tuple[Any, str]:
    """The title-list entry for disc_id and, when it asks for one, the local
    compatibility record's verdict (an empty string when qualified)."""
    matched = reg.lookup_by_disc_id(disc_id) if identity_structured else None
    qualification_error = ""
    if matched is not None and matched.require_local_compatibility_record:
        from . import package_cache

        recorded = (
            package_cache.read_local_title_input_identity(user_data_root, disc_id)
            if user_data_root is not None else None
        )
        current_region = region if region in {"JP", "NA", "EU", "KR", "ASIA", "OTHER"} else "OTHER"
        if recorded is None:
            qualification_error = (
                f"Unqualified revision (SFO DISC_VERSION {version}) for manifest/profile "
                f"'{matched.id}': an explicit local compatibility record is required. "
                "Register it with --register-local-compatibility-record after reviewing the local inputs."
            )
        else:
            prior = recorded["disc"]
            if (recorded["manifest"]["id"] != matched.id or
                prior["id"] != disc_id or prior["region"] != current_region or
                prior["disc_version"] != version or recorded["param_sfo"] != sfo_facts):
                if prior["disc_version"] != version:
                    changed = "SFO revision changed"
                elif recorded["manifest"]["id"] != matched.id:
                    changed = "manifest/profile changed"
                elif prior["id"] != disc_id or prior["region"] != current_region:
                    changed = "DISC_ID or region changed"
                else:
                    changed = "PARAM.SFO facts changed"
                qualification_error = (
                    f"Unqualified revision (SFO DISC_VERSION {version}): {changed}; "
                    "an explicit local compatibility record is required. "
                    "Register it with --register-local-compatibility-record after reviewing the local inputs."
                )
    return matched, qualification_error


def keyed_as_legacy(
    meta: IsoMetadata,
    registry: Optional[TitleRegistry] = None,
    *,
    user_data_root: Path | str | None = None,
) -> IsoMetadata:
    """The same image named by its v1 key, as the library entry made before v2 holds it.

    The title list is searched again under that key, and the qualification made again,
    as inspect_iso does for disc_id: a manifest the user keeps under the v1 key goes on
    matching the disc. Pass the registry and user_data_root inspect_iso was given."""
    matched, qualification_error = _match_and_qualify(
        registry or get_default_registry(), meta.legacy_disc_id, True, meta.version,
        meta.region, dict(meta.param_sfo_facts), user_data_root,
    )
    # A name inspect_iso made from the v2 key (PARAM.SFO has no TITLE) is made again from
    # the v1 key, as nk_iso_title_for_key does in the player.
    title = meta.title
    if title == f"PSP Title ({meta.disc_id})":
        title = f"PSP Title ({meta.legacy_disc_id})"
    return dataclasses.replace(
        meta, disc_id=meta.legacy_disc_id, identity_sha256=meta.legacy_identity_sha256,
        disc_key_version=1, legacy_disc_id="", legacy_identity_sha256="",
        matched_profile=matched, qualification_error=qualification_error, title=title,
    )


def metadata_for_library_entry(
    meta: IsoMetadata,
    entry_key: str,
    entry_key_version: int,
    registry: Optional[TitleRegistry] = None,
    *,
    user_data_root: Path | str | None = None,
) -> IsoMetadata | None:
    """The image keyed as the library entry holds it, or None when the entry is not its."""
    match = key_match_for_library_entry(meta, entry_key, entry_key_version)
    if match == KEY_MATCH_LEGACY:
        return keyed_as_legacy(meta, registry, user_data_root=user_data_root)
    return meta if match == KEY_MATCH else None


class LibraryRecordError(ValueError):
    """A library record this module cannot read (library_record_key_version)."""


def library_record_key_version(record: Any) -> int:
    """A library record's disc_key_version: 0 when absent; a value other than 0, 1 or 2
    is refused by name (LibraryRecordError), as the player's loader refuses it."""
    value = record.get("disc_key_version", 0) if isinstance(record, dict) else 0
    if type(value) is not int or value not in (0, 1, 2):
        disc_id = record.get("disc_id", "") if isinstance(record, dict) else ""
        raise LibraryRecordError(
            f"the library record {str(disc_id)[:16]!r} has disc_key_version {value!r:.32}; "
            "only 0, 1 or 2 is read"
        )
    return value


def metadata_for_new_library_record(
    meta: IsoMetadata,
    records: Iterable[Any],
    registry: Optional[TitleRegistry] = None,
    *,
    user_data_root: Path | str | None = None,
) -> IsoMetadata:
    """The key an image is added under (nk_iso_library_key_for_image): an entry that
    holds this image's own key first; else, for a v2-keyed image, an entry made before
    v2 under its v1 key, which keeps that key, so adding the same disc again finds its
    entry; else the image's own key. Nothing in the library is changed."""
    if meta.disc_key_version != 2 or not meta.legacy_disc_id:
        return meta
    listed = [(str(record.get("disc_id", "")).upper(), library_record_key_version(record))
              for record in records if isinstance(record, dict)]
    if any(key_match_for_library_entry(meta, key, version) == KEY_MATCH
           for key, version in listed):
        return meta
    if any(key_match_for_library_entry(meta, key, version) == KEY_MATCH_LEGACY
           for key, version in listed):
        return keyed_as_legacy(meta, registry, user_data_root=user_data_root)
    return meta


def _pbp_display_title(title: str) -> str:
    """Show a package title the way the native reader would.

    A C string stops at the first NUL, and ASCII control characters are
    replaced with '?' so the sentence stays one plain single line.
    """
    visible = title.split("\0", 1)[0]
    return "".join(
        char if ord(char) >= 0x20 and ord(char) != 0x7F else "?" for char in visible
    )


def _pbp_package_sentence(disc_id: str, title: str) -> str:
    if title:
        return f"{PBP_UNSUPPORTED_SENTENCE} Title: {title} (ID: {disc_id})"
    return f"{PBP_UNSUPPORTED_SENTENCE} ID: {disc_id}"


def _pbp_refusal(message: str, boundary_code: str) -> IsoInspectionError:
    """Build the identify refusal for one code from PBP_BOUNDARY_CODES."""
    if boundary_code not in PBP_BOUNDARY_CODES:
        raise RuntimeError(f"unregistered PBP boundary code: {boundary_code}")
    return IsoInspectionError(message, boundary_code=boundary_code)


def _reject_pbp_package(stream, size_bytes: int, header: bytes) -> None:
    """Refuse a file already identified as a PBP package at a named boundary.

    Always raises ``IsoInspectionError``: the ``\\0PBP`` magic was seen at
    offset 0, so any ISO9660 reading of this file is a misread rather than a
    format this function can fall back to. Only the PARAM.SFO section is
    parsed, with the shared parser, so the sentence can name the title and
    disc ID the package carries. No package section is extracted or executed.
    """
    if len(header) < PBP_HEADER_SIZE:
        raise _pbp_refusal(PBP_HEADER_TRUNCATED_SENTENCE, PBP_HEADER_TRUNCATED)
    offsets = struct.unpack_from("<8I", header, 8)
    ascending = all(
        offsets[index] <= offsets[index + 1]
        for index in range(PBP_SECTION_COUNT - 1)
    )
    if (
        offsets[0] < PBP_HEADER_SIZE
        or not ascending
        or offsets[PBP_SECTION_COUNT - 1] > size_bytes
    ):
        raise _pbp_refusal(PBP_OFFSETS_INVALID_SENTENCE, PBP_OFFSETS_INVALID)

    sfo_start = offsets[PBP_PARAM_SFO_SECTION]
    sfo_size = offsets[PBP_PARAM_SFO_SECTION + 1] - sfo_start
    if sfo_size < 20 or sfo_size > MAX_SFO_BYTES:
        raise _pbp_refusal(PBP_SFO_INVALID_SENTENCE, PBP_SFO_INVALID)
    stream.seek(sfo_start)
    raw_sfo = stream.read(sfo_size)
    try:
        if len(raw_sfo) != sfo_size:
            raise IsoInspectionError("PARAM.SFO section is truncated")
        sfo = parse_param_sfo(raw_sfo)
        disc_id = _canonical_disc_id(sfo.get("DISC_ID", ""))
        title = sfo.get("TITLE", "")
        if len(title.encode("utf-8")) >= PBP_TITLE_MAX_BYTES:
            raise IsoInspectionError("PARAM.SFO TITLE is too long to display")
    except IsoInspectionError as exc:
        raise _pbp_refusal(PBP_SFO_INVALID_SENTENCE, PBP_SFO_INVALID) from exc
    raise _pbp_refusal(
        _pbp_package_sentence(disc_id, _pbp_display_title(title)),
        PBP_PACKAGE_UNSUPPORTED,
    )


class _DiscStream(io.RawIOBase):
    """Each reader has its own position, even with nested reads of one provider descriptor."""

    def __init__(self, fd: int) -> None:
        self.fd = fd
        self.offset = 0

    def readable(self) -> bool:
        return True

    def seekable(self) -> bool:
        return True

    def seek(self, offset: int, whence: int = 0) -> int:
        if whence not in (0, 1, 2):
            raise ValueError("Invalid seek mode")
        base = os.fstat(self.fd).st_size if whence == 2 else self.offset if whence == 1 else 0
        if base + offset < 0:
            raise OSError("Invalid disc offset")
        self.offset = base + offset
        return self.offset

    def readinto(self, buffer: Any) -> int:
        data = os.pread(self.fd, len(buffer), self.offset)
        buffer[:len(data)] = data
        self.offset += len(data)
        return len(data)


class _AndroidDisc(PosixPath):
    fd: int

    def is_file(self, *, follow_symlinks: bool = True) -> bool:
        return stat.S_ISREG(self.stat().st_mode)

    def stat(self, *, follow_symlinks: bool = True) -> os.stat_result:
        return os.fstat(self.fd)

    def open(self, mode: str = "r", *args: Any, **kwargs: Any) -> Any:
        if mode != "rb":
            raise OSError("The disc is read-only")
        return io.BufferedReader(_DiscStream(self.fd))


def disc_path(image: Path | str) -> Path:
    """Only the exact library entry passed by the Android launcher has a descriptor."""
    path = Path(image)
    number, _, key = os.environ.get("NK_ANDROID_DISC", "").partition(":")
    if (os.name == "posix" and key.startswith("/nk-disc/") and str(path) == key
            and number.isdecimal() and int(number) >= 3):
        disc = _AndroidDisc(path)
        disc.fd = int(number)
        os.set_inheritable(disc.fd, False)
        return disc
    return path


def _plain_iso_path(
    iso_path: Path | str, user_data_root: Path | str | None = None
) -> Path:
    """Resolve a compressed image to the same bounded plain-ISO import used by inspection."""
    path = disc_path(iso_path)
    if disc_expand_tool.compressed_format(path) is None:
        return path
    from .prereq_fetcher import PrerequisiteFetchError, default_data_root

    try:
        if user_data_root is None:
            user_data_root = default_data_root()
        return disc_expand_tool.ensure_plain_iso(path, user_data_root)
    except disc_expand_tool.DiscImageRefused as exc:
        raise IsoInspectionError(str(exc), boundary_code=exc.code) from exc
    except PrerequisiteFetchError as exc:
        raise IsoInspectionError(
            str(exc), boundary_code="DATA_DIR_UNAVAILABLE"
        ) from exc
    except (RuntimeError, OSError) as exc:
        raise IsoInspectionError(
            f"The compressed disc image could not be expanded: {exc}"
        ) from exc


def inspect_iso(
    iso_path: Path | str,
    registry: Optional[TitleRegistry] = None,
    *,
    user_data_root: Path | str | None = None,
) -> IsoMetadata:
    """Inspect a PSP ISO image and match it against supported title profiles."""
    path = disc_path(iso_path)
    if not path.is_file():
        raise IsoInspectionError(f"ISO file does not exist: {path}")

    # A compressed disc image (.cso, .zso, .chd) is expanded once, by the
    # player's own C code through tools/nk_core/disc_expand_tool.py, into the
    # per-user data root, and the plain .iso it becomes is what is inspected.
    source_format = disc_expand_tool.compressed_format(path)
    if source_format is not None:
        expanded = _plain_iso_path(path, user_data_root)
        info = inspect_iso(expanded, registry, user_data_root=user_data_root)
        info.container_metadata["source_format"] = source_format
        return info

    size_bytes = path.stat().st_size

    # A PlayStation Store package carries "\0PBP" at offset 0 and is not a
    # disc image whatever its name or size says, so it is identified before
    # any ISO9660 reading rather than reported as a broken disc.
    with path.open("rb") as probe:
        header = probe.read(PBP_HEADER_SIZE)
        if header[: len(PBP_MAGIC)] == PBP_MAGIC:
            _reject_pbp_package(probe, size_bytes, header)

    # An image without a volume descriptor cannot be a disc. The floor is the descriptor's own
    # sector, as in nk_iso_inspect (src/core/nk_iso.c): the private disc image made from an
    # imported homebrew package (#2143) is a few hundred KiB, far under a UMD's size.
    if size_bytes < (PVD_SECTOR + 1) * SECTOR_SIZE:
        raise IsoInspectionError(f"File is too small to be a valid PSP ISO: {size_bytes} bytes")

    reg = registry or get_default_registry()

    with path.open("rb") as f:
        f.seek(PVD_SECTOR * SECTOR_SIZE)
        pvd_data = f.read(SECTOR_SIZE)
        if len(pvd_data) < SECTOR_SIZE or pvd_data[0:7] != ISO_MAGIC:
            raise IsoInspectionError("Not a valid ISO9660 image (missing PVD descriptor)")

        volume_id = pvd_data[40:72].decode("latin-1", errors="replace").rstrip("\x00 ")
        # What the disc carries outside the standard but a PSP still reads; each
        # note says what was tolerated, so nothing is silently repaired.
        format_warnings: list[str] = []
        root_note = _pvd_root_record_note(pvd_data)
        if root_note is not None:
            format_warnings.append(root_note)
        sfo_entry = _lookup_param_sfo(f, size_bytes)

        sfo_disc_id = ""
        identity_sha256 = ""
        content_identity: NonRetailIdentity | None = None
        if sfo_entry is None:
            disc_id = "UNKNOWN"
            title = "Unknown PSP Title"
            version = "1.00"
            identity_structured = False
            sfo_facts: dict[str, str] = {}
        else:
            sfo_lba, sfo_size = sfo_entry
            _check_param_sfo_size(sfo_size)
            raw_sfo = _read_iso_extent(f, size_bytes, sfo_lba, sfo_size, 0, sfo_size)
            sfo_dict = parse_param_sfo(raw_sfo, warnings=format_warnings)
            sfo_disc_id = sfo_dict.get("DISC_ID", "")
            key = disc_id_library_key(sfo_disc_id)
            if key is None:
                content_identity = _non_retail_identity(f, size_bytes, raw_sfo, sfo_disc_id)
                key = content_identity.key
                identity_sha256 = content_identity.sha256
            disc_id = key
            title = sfo_dict.get("TITLE", "")
            version = sfo_dict.get("DISC_VERSION", "1.00")
            sfo_facts = {
                key: sfo_dict[key]
                for key in ("DISC_ID", "TITLE", "DISC_VERSION", "APP_VER", "PSP_SYSTEM_VER", "CATEGORY")
                if key in sfo_dict
            }
            identity_structured = True
            if not title:
                title = f"PSP Title ({disc_id})"

        region = "UNKNOWN"
        upper_disc = disc_id.upper()
        if upper_disc.startswith("UCUS") or upper_disc.startswith("ULUS"):
            region = "NA"
        elif upper_disc.startswith("UCES") or upper_disc.startswith("ULES"):
            region = "EU"
        elif upper_disc.startswith("UCJS") or upper_disc.startswith("ULJS"):
            region = "JP"
        elif upper_disc.startswith("UCAS") or upper_disc.startswith("ULAS"):
            region = "ASIA"

        matched, qualification_error = _match_and_qualify(
            reg, disc_id, identity_structured, version, region, sfo_facts, user_data_root
        )

        container_metadata: dict[str, object] = {
            "format": "iso9660",
            "volume_id": volume_id,
            "size_bytes": size_bytes,
            "pvd_sector": PVD_SECTOR,
            "sector_size": SECTOR_SIZE,
        }
        if format_warnings:
            container_metadata["format_warnings"] = format_warnings
        return IsoMetadata(
            disc_id=disc_id,
            title=title,
            version=version,
            region=region,
            volume_id=volume_id,
            size_bytes=size_bytes,
            matched_profile=matched,
            param_sfo_facts=sfo_facts,
            container_metadata=container_metadata,
            qualification_error=qualification_error,
            sfo_disc_id=sfo_disc_id,
            non_retail=bool(identity_sha256),
            identity_sha256=identity_sha256,
            disc_key_version=content_identity.version if content_identity else 0,
            legacy_disc_id=content_identity.legacy_key if content_identity else "",
            legacy_identity_sha256=content_identity.legacy_sha256 if content_identity else "",
        )


def _experimental_profile_id(disc_id: str) -> str:
    return f"experimental-{disc_id.lower()}"


def write_experimental_profile(
    iso_path: Path | str,
    user_data_dir: Path | str,
    *,
    metadata: Optional[IsoMetadata] = None,
) -> Path:
    """Write a validated generic profile and local executable identity for an unknown PSP disc.

    The canonical manifest is validated by ``tools/title_manifest.py`` and
    contains no title bindings. Executable hashes and the selected ISO path are
    stored only below the caller's per-user data directory.
    """
    path = disc_path(iso_path)
    user_root = Path(user_data_dir).expanduser()
    try:
        user_root = user_root.resolve(strict=False)
        if not package_cache.cache_root_is_private(user_root, PROJECT_ROOT):
            raise IsoInspectionError("experimental profiles must be stored outside the repository")
    except OSError as exc:
        raise IsoInspectionError("user data directory could not be resolved") from exc

    info = metadata or inspect_iso(path, user_data_root=user_root)
    if info.matched_profile is not None:
        raise IsoInspectionError("catalogued titles do not need an experimental profile")

    path = _plain_iso_path(path, user_root)
    report = inspect_compatibility_preflight(path, metadata=info, runtime_root=user_root)
    disc_check = next(check for check in report["checks"] if check["code"] == "DISC_SFO")
    if disc_check["status"] != "OK":
        raise IsoInspectionError("experimental import requires PARAM.SFO reached through the disc directory tree")
    if not title_manifest.DISC_ID_RE.fullmatch(info.disc_id):
        raise IsoInspectionError("PARAM.SFO does not contain a valid PSP disc ID")

    disc_id = info.disc_id.upper()
    profile_id = _experimental_profile_id(disc_id)
    region = info.region if info.region in {"JP", "NA", "EU", "KR", "ASIA", "OTHER"} else "OTHER"
    display_name = info.title.strip() if info.title and info.title.strip() else f"PSP Title ({disc_id})"
    if any(ord(char) < 0x20 for char in display_name):
        display_name = f"PSP Title ({disc_id})"
    manifest = title_manifest.validate_manifest({
        "schema_version": 1,
        "id": profile_id,
        "game_name": profile_id,
        "display_name": display_name,
        "kind": "retail",
        "disc": {
            "id": disc_id,
            "region": region,
            "revision_policy": "exact-disc-id",
        },
        "executable": {
            "base": 0,
            "entry": 0,
            "bss_metadata_source": "none",
            "extra_executable_spans": [],
        },
        "modules": [],
        # A generic title reads its disc through PSP_ISO. The data root is the
        # extracted-archive folder only a reviewed title manifest declares, so
        # declaring one here made the player refuse every uncatalogued launch
        # for a missing folder nothing creates.
        "filesystem": {
            "data_root": "",
            "memory_stick_root": "savedata",
            "device_prefixes": ["disc0:", "ms0:"],
        },
        "hle_profile": "generic",
        "codegen_profile": "none",
        "feature_requirements": [],
        "verification_profile": "experimental-unverified",
    })

    selected = report["selected_executable"]
    selected_path = ""
    executable_sha256: str | None = None
    elf_sha256: str | None = None
    executable_entry = 0
    executable_load_address: int | None = None
    executable_entry_rebase = 0
    executable_load_evidence: str | None = None
    minimum_mib = disc_ram_mib(path)
    if selected is not None:
        uses_decrypted_eboot = selected == "EBOOT.elf"
        selected_path = (
            "PSP_GAME/SYSDIR/EBOOT.BIN"
            if uses_decrypted_eboot
            else f"PSP_GAME/SYSDIR/{selected}"
        )
        decrypted_path: Path | None = None
        if uses_decrypted_eboot:
            decrypted_value = report.get("decrypted_executable")
            if not isinstance(decrypted_value, str):
                raise IsoInspectionError("selected decrypted EBOOT.elf is unavailable")
            decrypted_path = Path(decrypted_value)
            if _classify_decrypted_elf_file(decrypted_path) != "PLAIN_MIPS_ELF32":
                raise IsoInspectionError("selected decrypted EBOOT.elf is not a usable MIPS ELF32")
            file_size = decrypted_path.stat().st_size
            if file_size <= 0 or file_size > MAX_EXECUTABLE_BYTES:
                raise IsoInspectionError("selected decrypted EBOOT.elf exceeds the supported size bound")
        else:
            file_size = path.stat().st_size
        with (decrypted_path if decrypted_path is not None else path).open("rb") as stream:
            if uses_decrypted_eboot:
                lba = 0
                size = file_size
                header = stream.read(min(size, 52))
            else:
                extent = _lookup_iso_file(
                    stream, file_size, ("PSP_GAME", "SYSDIR", selected)
                )
                if extent is None:
                    raise IsoInspectionError("selected executable disappeared from the ISO directory tree")
                lba, size = extent
                header = _read_iso_extent(stream, file_size, lba, size, 0, min(size, 52))
            if size <= 0 or size > MAX_EXECUTABLE_BYTES:
                raise IsoInspectionError("selected executable is outside the supported hashing bound")
            if len(header) < 52 or header[:7] != b"\x7fELF\x01\x01\x01":
                raise IsoInspectionError("selected executable has no supported little-endian ELF32 header")
            e_type, machine, version = struct.unpack_from("<HHI", header, 16)
            if machine != 8 or version != 1:
                raise IsoInspectionError("selected executable is not a supported MIPS ELF32 image")
            if e_type not in (2, 3, 0xFFA0):
                raise IsoInspectionError(
                    "experimental import needs a user-supplied load binding for unsupported relocatable ELF input"
                )
            def read_executable(offset: int, count: int) -> bytes:
                if uses_decrypted_eboot:
                    stream.seek(offset)
                    return stream.read(count)
                return _read_iso_extent(
                    stream, file_size, lba, size, offset, count
                )

            # The PSP starts the executable at its module_start export, not at e_entry.
            executable_entry, start_violation = _elf32_psp_start_entry(read_executable, size)
            if start_violation is not None:
                raise IsoInspectionError(
                    f"selected executable's start entry cannot be read ({start_violation})"
                )
            _, load_start, load_end = _elf32_load_span_from_reader(read_executable, size)
            if e_type in (3, 0xFFA0):
                load_end += PSP_DEFAULT_MAIN_LOAD_ADDRESS
                executable_load_address = PSP_DEFAULT_MAIN_LOAD_ADDRESS
                executable_entry_rebase = PSP_DEFAULT_MAIN_LOAD_ADDRESS
                executable_load_evidence = "documented-psp-default"
            elif e_type == 2:
                if load_start == 0:
                    # Unlike ET_REL/PRX, this format has no generic default
                    # rebasing rule for a zero-address main image.
                    raise IsoInspectionError(
                        "This ET_EXEC has no guest RAM load address. Generic rebinding "
                        "for this executable type is not supported yet.",
                        boundary_code="EXECUTABLE_LOAD_BINDING_REQUIRED",
                    )
                if (load_start < title_manifest.GUEST_MODULE_RAM_LO or
                        load_end > 0x08000000 + (max(64, minimum_mib) << 20)):
                    raise IsoInspectionError(
                            "This fixed-address executable loads outside guest user RAM. "
                            "Building it there is not supported yet.",
                        boundary_code="FIXED_ADDRESS_EXECUTABLE_OUTSIDE_GUEST_RAM",
                    )
                executable_load_address = load_start
            ram_mib = _game_ram_mib(minimum_mib, load_end)
            if ram_mib > 32:
                manifest["executable"]["ram_mib"] = ram_mib
        if uses_decrypted_eboot:
            assert decrypted_path is not None
            executable_sha256 = package_cache.sha256_file(decrypted_path)
        else:
            executable_sha256 = iso_executable_sha256(path, selected)
            if executable_sha256 is None:
                raise IsoInspectionError("selected executable could not be hashed completely")
        elf_sha256 = executable_sha256
    if executable_entry_rebase:
        if executable_entry > 0xFFFFFFFF - executable_entry_rebase:
            raise IsoInspectionError("relocatable executable entry exceeds the guest address space")
        executable_entry += executable_entry_rebase
    manifest["executable"]["entry"] = executable_entry
    if executable_load_address is not None:
        manifest["executable"]["base"] = executable_load_address
        if executable_load_evidence is not None:
            manifest["executable"].update({
                "load_address": executable_load_address,
                "load_address_evidence": executable_load_evidence,
            })
    manifest = title_manifest.validate_manifest(manifest)

    profile = {
        "schema_version": EXPERIMENTAL_PROFILE_SCHEMA_VERSION,
        "manifest": manifest,
        "input_identity": {
            "disc_id": disc_id,
            "selected_executable": selected_path,
            "executable_sha256": executable_sha256,
            "elf_sha256": elf_sha256,
        },
    }
    profile_dir = user_root / "experimental" / disc_id
    profile_dir.mkdir(parents=True, exist_ok=True)
    resolved_dir = profile_dir.resolve(strict=True)
    if user_root != resolved_dir and user_root not in resolved_dir.parents:
        raise IsoInspectionError("experimental profile path escaped the user data directory")
    profile_path = resolved_dir / "profile.json"
    with _EXPERIMENTAL_PROFILE_WRITE_LOCK:
        package_cache._atomic_write(
            profile_path, package_cache.canonical_json(profile).encode("utf-8")
        )
    return profile_path


@overload
def _iso_name_without_version(name: str) -> str: ...
@overload
def _iso_name_without_version(name: bytes) -> bytes: ...
def _iso_name_without_version(name: str | bytes) -> str | bytes:
    """Strip the ISO 9660 ';version' suffix: a trailing ';' and one or more ASCII digits.

    Any other ';' is part of the name, which Windows accepts. Mirrors
    nk_iso_name_without_version in src/core/nk_iso.c, which must agree with it.
    """
    if isinstance(name, str):
        text = name.rstrip("0123456789")
        if len(text) < len(name) and text.endswith(";"):
            return text[:-1]
        return name
    raw = name.rstrip(b"0123456789")
    if len(raw) < len(name) and raw.endswith(b";"):
        return raw[:-1]
    return name


# The longest file name NTFS, APFS and the Linux file systems hold.
_STAGE_HOST_NAME_LENGTH = 255


def _sjis_pair_at(name: bytes, index: int) -> bool:
    """Whether a two-byte Shift-JIS character starts there (sr_vfs_sjis_pair)."""
    if index + 1 >= len(name):
        return False
    lead, trail = name[index], name[index + 1]
    return (0x81 <= lead <= 0x9F or 0xE0 <= lead <= 0xFC) and (
        0x40 <= trail <= 0x7E or 0x80 <= trail <= 0xFC)


def _unescape_stage_name(name: bytes) -> bytes | None:
    """``name`` with every escape turned back once, or None for a '%' the rule never writes."""
    out = bytearray()
    index = 0
    after_lead = False
    while index < len(name):
        if name[index] != 0x25:
            out.append(name[index])
            index += 1
            after_lead = False
            continue
        digits = name[index + 1:index + 3]
        if len(digits) != 2 or any(digit not in b"0123456789ABCDEFabcdef" for digit in digits):
            return None
        value = int(digits, 16)
        trail = after_lead and 0x40 <= value <= 0xFC and value != 0x7F
        if value != 0x25 and value < 0x80 and not trail:
            return None
        after_lead = not trail and (0x81 <= value <= 0x9F or 0xE0 <= value <= 0xFC)
        out.append(value)
        index += 3
    return bytes(out)


def stage_host_name(name: bytes) -> str | None:
    """The host file name setup stores a disc file under, or None when no host can hold it.

    A plain ASCII name is stored as it is. A name with a byte outside ASCII, or one that reads
    as a stored form itself, has those bytes, a Shift-JIS character's second byte and each '%'
    written as '%' and two upper-case hex digits. Mirrors sr_vfs_host_name_from_disc in
    src/rt/asset_index.h, where the rule is described.
    """
    escape = False
    layer: bytes | None = name
    while layer is not None and not escape:
        escape = any(byte >= 0x80 for byte in layer)
        if b"%" not in layer:
            break
        layer = _unescape_stage_name(layer)
    out = []
    trail = False
    for index, byte in enumerate(name):
        if escape and (trail or byte >= 0x80 or byte == 0x25):
            trail = not trail and _sjis_pair_at(name, index)
            out.append(f"%{byte:02X}")
        else:
            out.append(chr(byte))
    stored = "".join(out)
    return stored if len(stored) <= _STAGE_HOST_NAME_LENGTH else None


def disc_name_from_stage(stored: str) -> bytes:
    """The disc's own name of a staged file: the inverse of :func:`stage_host_name`.

    A name the rule did not write is the file's own name. Mirrors sr_vfs_disc_name_from_host.
    """
    raw = stored.encode("utf-8", "surrogateescape")
    if b"%" in raw:
        name = _unescape_stage_name(raw)
        if name is not None and stage_host_name(name) == stored:
            return name
    return raw


def _extent_from_record(record: bytes, file_size: int) -> tuple[int, int, bool]:
    if len(record) < 34 or record[0] < 34 or record[0] > len(record):
        raise IsoInspectionError("malformed ISO directory record")
    name_size = record[32]
    if 33 + name_size > record[0]:
        raise IsoInspectionError("truncated ISO directory identifier")
    return _extent_fields(record, file_size)


def _pvd_root_extent(pvd: bytes, file_size: int) -> tuple[int, int, bool]:
    """Locate the root directory from the primary volume descriptor.

    ECMA-119 8.4.18 fixes the root directory record at BP 157-190 of the descriptor,
    so its length byte and identifier are fixed by the standard and say nothing a
    reader needs. Only the extent location, data length and file flags locate the
    root, which is all the native reader (nk_iso_reader_open) reads too; some
    rebuilt images copy a longer record's length byte there.
    """
    return _extent_fields(pvd[156:190], file_size)


def _pvd_root_record_note(pvd: bytes) -> str | None:
    """Describe a root directory record that is not the standard 34-byte form."""
    length, name_size = pvd[156], pvd[188]
    if length == 34 and name_size == 1 and pvd[189] == 0:
        return None
    return (
        "The primary volume descriptor's root directory record is not the standard "
        f"34-byte record (length byte {length}, identifier length {name_size}); "
        "its extent location and length were used."
    )


def _extent_fields(record: bytes, file_size: int) -> tuple[int, int, bool]:
    lba_le = int.from_bytes(record[2:6], "little")
    lba_be = int.from_bytes(record[6:10], "big")
    size_le = int.from_bytes(record[10:14], "little")
    size_be = int.from_bytes(record[14:18], "big")
    if lba_le != lba_be or size_le != size_be:
        raise IsoInspectionError("ISO directory extent has conflicting endian copies")
    offset = lba_le * SECTOR_SIZE
    if offset > file_size or size_le > file_size - offset:
        raise _ExtentOutsideImage("ISO directory extent exceeds the image bounds")
    return lba_le, size_le, bool(record[25] & 0x02)


class _ExtentOutsideImage(IsoInspectionError):
    """A directory record whose extent lies outside the image (_extent_fields).
    last_component: it is the record of the file a lookup was for, not of a folder on
    its way (set by _lookup_iso_file_detail)."""

    last_component: bool = False


def _read_iso_extent(
    stream, file_size: int, lba: int, size: int, offset: int, count: int
) -> bytes:
    base = lba * SECTOR_SIZE
    if base > file_size or size > file_size - base or offset > size or count > size - offset:
        raise IsoInspectionError("ISO file span exceeds the image bounds")
    stream.seek(base + offset)
    data = stream.read(count)
    if len(data) != count:
        raise IsoInspectionError("ISO file span is truncated")
    returned: bytes = data
    return returned


def _read_iso_directory_entries(
    stream, file_size: int, lba: int, size: int
) -> list[IsoDirectoryEntry]:
    if size <= 0 or size > MAX_DIRECTORY_BYTES:
        raise IsoInspectionError("ISO directory is empty or exceeds its supported bound")
    directory = _read_iso_extent(stream, file_size, lba, size, 0, size)
    entries: list[IsoDirectoryEntry] = []
    offset = 0
    while offset < len(directory):
        record_size = directory[offset]
        if record_size == 0:
            offset = ((offset // SECTOR_SIZE) + 1) * SECTOR_SIZE
            continue
        if record_size < 34 or record_size > len(directory) - offset or \
                (offset % SECTOR_SIZE) + record_size > SECTOR_SIZE:
            raise IsoInspectionError("malformed ISO directory record bounds")
        record = directory[offset : offset + record_size]
        name_size = record[32]
        if name_size == 0 or 33 + name_size > record_size:
            raise IsoInspectionError("malformed ISO directory identifier")
        raw_name = record[33 : 33 + name_size]
        offset += record_size
        if raw_name in (b"\0", b"\1"):
            continue
        # The PSP's file system takes identifier bytes as they are, and discs carry
        # Shift-JIS names. A byte outside ASCII is kept as a lone surrogate
        # (surrogateescape), so the name round-trips to its disc bytes, folds only in
        # ASCII, and can never pass the portable filename rule a host path needs.
        name = raw_name.decode("ascii", "surrogateescape")
        # ISO9660 file versions are metadata, not part of the guest filename.
        name = _iso_name_without_version(name)
        if not name or name in {".", ".."}:
            raise IsoInspectionError("ISO directory contains an invalid filename")
        entry_lba, entry_size, is_directory = _extent_from_record(record, file_size)
        entries.append(IsoDirectoryEntry(
            name=name,
            lba=entry_lba,
            size=entry_size,
            is_directory=is_directory,
            multi_extent=bool(record[25] & 0x80),
        ))
    return entries


def list_iso_directory(
    iso_path: Path | str, path: tuple[str, ...], *, require_final_directory: bool = False
) -> list[IsoDirectoryEntry] | None:
    """List one fixed ISO directory after validating every record and extent.

    ``None`` means the requested directory is absent or is not a directory, unless
    ``require_final_directory`` is set and the final component names a file. Caller
    supplied components are single names; traversal syntax and nested separators
    are refused.
    """
    if len(path) > 8 or any(
        not isinstance(component, str)
        or not component
        or component in {".", ".."}
        or "/" in component
        or "\\" in component
        for component in path
    ):
        raise IsoInspectionError("ISO directory path is invalid")
    image = disc_path(iso_path)
    try:
        file_size = image.stat().st_size
        with image.open("rb") as stream:
            stream.seek(PVD_SECTOR * SECTOR_SIZE)
            pvd = stream.read(SECTOR_SIZE)
            if len(pvd) != SECTOR_SIZE or pvd[:7] != ISO_MAGIC:
                raise IsoInspectionError("missing primary volume descriptor")
            lba, size, is_directory = _pvd_root_extent(pvd, file_size)
            if not is_directory or size == 0 or size > MAX_DIRECTORY_BYTES:
                raise IsoInspectionError("root directory is not a bounded directory extent")
            for index, component in enumerate(path):
                entries = _read_iso_directory_entries(stream, file_size, lba, size)
                found = next(
                    (entry for entry in entries
                     if entry.name.casefold() == component.casefold()),
                    None,
                )
                if found is None:
                    return None
                if not found.is_directory:
                    if require_final_directory and index == len(path) - 1:
                        raise IsoInspectionError(
                            "DISC_MODULE_TREE_INVALID: module root "
                            f"{'/'.join(path)} is not a directory."
                        )
                    return None
                lba, size = found.lba, found.size
            if not is_directory and not path:
                return None
            return _read_iso_directory_entries(stream, file_size, lba, size)
    except OSError as exc:
        raise IsoInspectionError("ISO directory could not be read") from exc


def _native_component_bytes(name: bytes) -> bytes:
    """An identifier without one trailing separator '.', as the native reader matches it."""
    return name[:-1] if len(name) > 1 and name.endswith(b".") else name


def _lookup_iso_file(
    stream, file_size: int, path: tuple[str, ...], *, skip_outside: bool = False
) -> tuple[int, int] | None:
    return _lookup_iso_file_detail(stream, file_size, path, skip_outside=skip_outside)[0]


def _lookup_iso_file_detail(
    stream, file_size: int, path: tuple[str, ...], *, skip_outside: bool = False
) -> tuple[tuple[int, int] | None, bool]:
    """The file at path and whether a record of its last component's name was passed over
    because its extent leaves the image.

    A directory whose bytes cannot be read, or that holds a record whose length or name
    runs past it, is refused. Records are read in their order; only a record with the
    wanted name has its location read, and when its both-endian copies disagree the
    lookup is refused. A record of the name whose extent leaves the image refuses the
    lookup (_ExtentOutsideImage, with last_component set when it is the file's own
    record), as every lookup did before content keys: such an image is never read as one
    without that file. With skip_outside, the rule nk_iso_find_in_dir in src/core/nk_iso.c
    follows (tests/test_iso_parity.py keeps the two in step), such a record is passed over
    for a later record of the name, and the first record of the name inside the image is
    the result. Only the non-retail identity reads EBOOT.BIN and BOOT.BIN that way, as
    nk_iso_non_retail_identity does."""
    stream.seek(PVD_SECTOR * SECTOR_SIZE)
    pvd = stream.read(SECTOR_SIZE)
    if len(pvd) != SECTOR_SIZE or pvd[:7] != ISO_MAGIC:
        raise IsoInspectionError("missing primary volume descriptor")
    lba, size, is_dir = _pvd_root_extent(pvd, file_size)
    if not is_dir or size == 0 or size > MAX_DIRECTORY_BYTES:
        raise IsoInspectionError("root directory is not a bounded directory extent")

    for index, component in enumerate(path):
        if not is_dir or size == 0 or size > MAX_DIRECTORY_BYTES:
            raise IsoInspectionError("ISO path crosses a non-directory or oversized extent")
        directory = _read_iso_extent(stream, file_size, lba, size, 0, size)
        try:
            wanted = component.encode("ascii", "surrogateescape").upper()
        except UnicodeEncodeError as exc:
            raise IsoInspectionError(
                "ISO path component is not representable as directory bytes"
            ) from exc
        found: tuple[int, int, bool] | None = None
        outside = False
        offset = 0
        while offset < len(directory):
            record_size = directory[offset]
            if record_size == 0:
                offset = ((offset // SECTOR_SIZE) + 1) * SECTOR_SIZE
                continue
            if record_size < 34 or record_size > len(directory) - offset or \
                    (offset % SECTOR_SIZE) + record_size > SECTOR_SIZE:
                raise IsoInspectionError("malformed ISO directory record bounds")
            record = directory[offset : offset + record_size]
            name_size = record[32]
            if name_size == 0 or 33 + name_size > record_size:
                raise IsoInspectionError("malformed ISO directory identifier")
            name = record[33 : 33 + name_size]
            # The reader's rule (nk_iso_name_matches in src/core/nk_iso.c): no case, no
            # ';' version, and one trailing separator '.' ("DATA.;1") dropped.
            if name not in (b"\0", b"\1") and \
                    _native_component_bytes(_iso_name_without_version(name)).upper() == wanted:
                try:
                    found = _extent_from_record(record, file_size)
                except _ExtentOutsideImage as exc:
                    if not skip_outside:
                        exc.last_component = index == len(path) - 1
                        raise
                    outside = True
                    offset += record_size
                    continue
                break
            offset += record_size
        last = index == len(path) - 1
        if found is None:
            return None, outside and last
        lba, size, is_dir = found
        if not last and not is_dir:
            return None, False
    return ((lba, size) if not is_dir else None), False


def _scan_directory_for(
    directory: bytes, label: str, name: str, file_size: int, outside_message: str
) -> tuple[int, int, bool] | None:
    """The first record of name in one directory extent, by the PARAM.SFO lookup rule
    (docs/ARCHITECTURE.md, "The PARAM.SFO lookup rule"); nk_iso_inspect_scan in
    src/core/nk_iso.c is its twin and tools/test_iso_parity.py holds the two to the same
    results and the same refusal texts.

    Records are read in order and every record before the match must be well formed, a
    non-matching one included: no sector crossing (ECMA-119 6.8.1.1), a length that holds
    its identifier, equal both-endian copies of its extent (7.3.3). The match ends the scan:
    its extent must lie inside the image, else the lookup is refused with outside_message and
    a later record of the name is never consulted. None: no record of the name. label names
    the directory in a refusal."""
    wanted = name.encode("ascii").upper()
    offset = 0
    while offset < len(directory):
        record_size = directory[offset]
        if record_size == 0:
            offset = ((offset // SECTOR_SIZE) + 1) * SECTOR_SIZE
            continue
        if (offset % SECTOR_SIZE) + record_size > SECTOR_SIZE:
            raise IsoInspectionError(
                f"Malformed ISO: {label} directory record length {record_size} at offset "
                f"{offset} crosses 2048-byte sector boundary (ECMA-119 6.8.1.1)"
            )
        if offset + record_size > len(directory):
            raise IsoInspectionError(
                f"Malformed ISO: {label} directory record truncated before sector end"
            )
        record = directory[offset : offset + record_size]
        name_size = record[32] if record_size > 32 else 0
        if record_size < 34 or name_size == 0 or 33 + name_size > record_size:
            raise IsoInspectionError(
                f"Malformed ISO: {label} directory record at offset {offset} is too short "
                "for its identifier"
            )
        lba_le = int.from_bytes(record[2:6], "little")
        size_le = int.from_bytes(record[10:14], "little")
        if lba_le != int.from_bytes(record[6:10], "big") or size_le != int.from_bytes(
            record[14:18], "big"
        ):
            raise IsoInspectionError(
                f"Malformed ISO: {label} directory record at offset {offset} has conflicting "
                "both-endian extent copies (ECMA-119 7.3.3)"
            )
        identifier = record[33 : 33 + name_size]
        if identifier not in (b"\0", b"\1") and _native_component_bytes(
            _iso_name_without_version(identifier)
        ).upper() == wanted:
            start = lba_le * SECTOR_SIZE
            if start > file_size or size_le > file_size - start:
                raise IsoInspectionError(outside_message)
            return lba_le, size_le, bool(record[25] & 0x02)
        offset += record_size
    return None


def _read_scanned_directory(stream, file_size: int, lba: int, size: int, label: str) -> bytes:
    """One directory extent that the scan above found inside the image, read whole."""
    try:
        return _read_iso_extent(stream, file_size, lba, size, 0, size)
    except IsoInspectionError as exc:
        raise IsoInspectionError(f"Could not read the {label} directory ({size} bytes)") from exc


def _lookup_param_sfo(stream, file_size: int) -> tuple[int, int] | None:
    """PSP_GAME/PARAM.SFO by the PARAM.SFO lookup rule (docs/ARCHITECTURE.md), the rule
    nk_iso_inspect follows in src/core/nk_iso.c: (lba, size), or None for a disc with no
    PSP_GAME or no PARAM.SFO in it. A record that is there but cannot be read as the file,
    whatever the reason, is refused with the text nk_iso_inspect gives and never read as a
    disc without it. The size of the file is the caller's to judge (_check_param_sfo_size)."""
    stream.seek(PVD_SECTOR * SECTOR_SIZE)
    pvd = stream.read(SECTOR_SIZE)
    if len(pvd) != SECTOR_SIZE or pvd[:7] != ISO_MAGIC:
        raise IsoInspectionError("missing primary volume descriptor")
    root_lba = int.from_bytes(pvd[158:162], "little")
    root_size = int.from_bytes(pvd[166:170], "little")
    root_start = root_lba * SECTOR_SIZE
    if (
        root_lba != int.from_bytes(pvd[162:166], "big")
        or root_size != int.from_bytes(pvd[170:174], "big")
        or root_size == 0
        or root_size > MAX_DIRECTORY_BYTES
        or root_start > file_size
        or root_size > file_size - root_start
        or not pvd[181] & 0x02
    ):
        raise IsoInspectionError(
            "Root directory extent is invalid (its both-endian copies differ, it is "
            "empty or too large, it is not marked as a directory, or it extends beyond "
            "the ISO file)"
        )
    root = _read_scanned_directory(stream, file_size, root_lba, root_size, "root")
    game = _scan_directory_for(
        root, "root", "PSP_GAME", file_size, "PSP_GAME directory extent is invalid"
    )
    if game is None:
        return None
    game_lba, game_size, game_is_dir = game
    if not game_is_dir:
        raise IsoInspectionError("PSP_GAME is not a directory")
    if game_size == 0:
        raise IsoInspectionError("PSP_GAME directory is empty")
    if game_size > MAX_DIRECTORY_BYTES:
        raise IsoInspectionError(
            f"PSP_GAME directory extent is larger than {MAX_DIRECTORY_BYTES} bytes"
        )
    game_dir = _read_scanned_directory(stream, file_size, game_lba, game_size, "PSP_GAME")
    sfo = _scan_directory_for(
        game_dir, "PSP_GAME", "PARAM.SFO", file_size, "PSP_GAME/PARAM.SFO extent is invalid"
    )
    if sfo is None:
        return None
    if sfo[2]:
        raise IsoInspectionError("PSP_GAME/PARAM.SFO is a directory")
    return sfo[0], sfo[1]


def _check_param_sfo_size(size: int) -> None:
    """The size rule for a PARAM.SFO that was found: empty, or not 20 to MAX_SFO_BYTES bytes
    (nk_iso_inspect gives the same texts)."""
    if size == 0:
        raise IsoInspectionError("PSP_GAME/PARAM.SFO is empty")
    if size < 20 or size > MAX_SFO_BYTES:
        raise IsoInspectionError("PSP_GAME/PARAM.SFO has an unsupported size")


def _image_read(read, offset: int, count: int) -> bytes | None:
    """Bytes of one image range, or None when the range is not fully readable."""
    try:
        data = read(offset, count)
    except (IsoInspectionError, OSError):
        return None
    if data is None or len(data) != count:
        return None
    returned: bytes | None = data
    return returned


PSP_NID_MODULE_START = 0xD632ACDB
PSP_NID_MODULE_BOOTSTART = 0xD3744BE0
_START_ENTRY_MAX_LIBRARIES = 256
_START_ENTRY_MAX_EXPORTS = 4096


def _elf32_psp_start_entry(read, image_size: int) -> tuple[int, str | None]:
    """Where the PSP starts an executable, in its own (link) address space.

    Python mirror of sr_prx_start_entry in src/rt/prx_loader.h (which documents the
    rule and its uofw reference); tools/test_iso_parity.py keeps the two in
    agreement. The module manager enters the syslib module_start export, else
    module_bootstart, else e_entry; a NID listed twice resolves to its last entry.
    Returns ``(entry, None)``, or ``(e_entry, rule)``
    naming the first rule the image breaks.
    """
    header = _image_read(read, 0, 52) if image_size >= 52 else None
    if header is None:
        return 0, "header-truncated"
    e_entry, phoff = struct.unpack_from("<II", header, 24)
    phentsize, phnum = struct.unpack_from("<HH", header, 42)
    # e_phnum is 16 bits and the table only has to lie inside the image, as in
    # _elf32_mips_layout_violation.
    if phentsize != 32 or phnum == 0 or phoff + 32 * phnum > image_size:
        return e_entry, "program-table-bounds"
    table = _image_read(read, phoff, 32 * phnum)
    if table is None:
        return e_entry, "image-read-failed"
    loads = [
        struct.unpack_from("<8I", table, 32 * index)
        for index in range(phnum)
        if struct.unpack_from("<I", table, 32 * index)[0] == 1
    ]
    if not loads:
        return e_entry, None
    p_vaddr, p_paddr = loads[0][2], loads[0][3]
    if p_paddr == p_vaddr:
        return e_entry, None  # no module info: the ELF entry

    def mapped(address: int, count: int) -> int | None:
        for _type, p_offset, vaddr, _paddr, p_filesz, *_rest in loads:
            if vaddr <= address and address - vaddr + count <= p_filesz:
                returned: int | None = p_offset + address - vaddr
                return returned
        return None

    info_offset = p_paddr & 0x1FFFFFFF
    info = _image_read(read, info_offset, 52) if info_offset + 52 <= image_size else None
    if info is None:
        return e_entry, "module-info-range"
    ent_top, ent_end = struct.unpack_from("<II", info, 36)
    if ent_end < ent_top:
        return e_entry, "module-exports-range"
    found: dict[int, int] = {}
    cursor = ent_top
    library = 0
    while cursor < ent_end:
        offset = mapped(cursor, 16)
        record = _image_read(read, offset, 16) if offset is not None else None
        if library >= _START_ENTRY_MAX_LIBRARIES or ent_end - cursor < 16 or record is None:
            return e_entry, "module-exports-range"
        library += 1
        name, _version, _attr, words, variables, functions, table_address = struct.unpack(
            "<IHHBBHI", record
        )
        if words < 4:
            return e_entry, "module-exports-range"
        if name == 0 and functions:
            # syslib: the module manager reads the first one it finds.
            total = functions + variables
            table_offset = mapped(table_address, 8 * total)
            if total > _START_ENTRY_MAX_EXPORTS or table_offset is None:
                return e_entry, "module-exports-range"
            exports = _image_read(read, table_offset, 8 * total)
            if exports is None:
                return e_entry, "image-read-failed"
            for index in range(functions):
                nid = struct.unpack_from("<I", exports, 4 * index)[0]
                if nid in (PSP_NID_MODULE_START, PSP_NID_MODULE_BOOTSTART):
                    # Every match overwrites the one before it: the last entry wins.
                    found[nid] = struct.unpack_from("<I", exports, 4 * (total + index))[0]
            break
        if cursor + 4 * words > ent_end:
            return e_entry, "module-exports-range"
        cursor += 4 * words
    for nid in (PSP_NID_MODULE_START, PSP_NID_MODULE_BOOTSTART):
        if nid in found:
            return found[nid], None
    return e_entry, None


def _elf32_mips_layout_violation(read, image_size: int, *, module: bool) -> str | None:
    """The PSP ELF32/MIPS image layout rule. Returns None when usable, else the name
    of the first rule the image breaks.

    Python mirror of nk_elf32_mips_layout_violation in src/core/nk_iso.c; the two
    must accept and refuse the same inputs (tools/test_iso_parity.py checks it). The
    rule copies segment bytes from their file offsets, so p_offset and p_vaddr need
    not be congruent modulo p_align. Every bounds check stays, and loadable segments
    must not overlap. ``read(offset, count)`` returns the image bytes at that range.
    ``module`` selects the guest-module entry rule: a PSP PRX (e_type 0xFFA0) needs a
    code segment, not an e_entry in an executable segment.
    """
    if image_size < 52:
        return "header-truncated"
    header = _image_read(read, 0, 52)
    if header is None:
        return "image-read-failed"
    if header[:4] != b"\x7fELF" or header[4:7] != b"\x01\x01\x01":
        return "header-magic"
    e_type, machine, version = struct.unpack_from("<HHI", header, 16)
    _e_entry, phoff, shoff = struct.unpack_from("<III", header, 24)
    ehsize, phentsize, phnum, shentsize, shnum = struct.unpack_from("<HHHHH", header, 40)
    # The analyzer takes relocatable (1), executable (2), shared (3) and PSP PRX (0xFFA0).
    if e_type not in (1, 2, 3, 0xFFA0) or machine != 8 or version != 1 or ehsize != 52:
        return "header-fields"
    # e_phnum is 16 bits and the table must lie inside the image: no smaller cap
    # (a separate executable on a disc can carry well over a hundred entries).
    if phentsize != 32 or phnum == 0 or phoff < ehsize:
        return "program-table-fields"
    if phoff + phentsize * phnum > image_size:
        return "program-table-bounds"
    if shnum:
        if shentsize != 40 or shoff < ehsize or shoff + shentsize * shnum > image_size:
            return "section-table-bounds"
    elif shoff:
        return "section-table-bounds"
    table = _image_read(read, phoff, phentsize * phnum)
    if table is None:
        return "image-read-failed"

    have_load = False
    code_segment = False
    spans: list[tuple[int, int]] = []
    for index in range(phnum):
        p_type, p_offset, p_vaddr, _paddr, p_filesz, p_memsz, p_flags, p_align = (
            struct.unpack_from("<8I", table, index * phentsize)
        )
        if p_offset + p_filesz > image_size:
            return "segment-file-range"
        if p_type != 1:
            continue
        if p_memsz < p_filesz:
            return "segment-memory-below-file"
        memory_end = p_vaddr + p_memsz
        if memory_end > 0x100000000:
            return "segment-memory-range"
        if p_align > 1 and p_align & (p_align - 1):
            return "segment-alignment"
        spans.append((p_vaddr, memory_end))
        have_load = True
        executable = bool(p_flags & 1)
        if executable and p_filesz > 0:
            code_segment = True
    if not have_load:
        return "no-load-segment"
    # Sorted by (start, end), any overlap shows between neighbours.
    spans.sort()
    for (_start, end), (next_start, _next_end) in zip(spans, spans[1:], strict=False):
        if end > next_start:
            return "segment-overlap"
    if module and e_type == 0xFFA0:
        return None if code_segment else "no-code-segment"
    # The PSP starts an executable at its module_start export, not at e_entry
    # (_elf32_psp_start_entry); that is the address that must be executable.
    entry, start_violation = _elf32_psp_start_entry(read, image_size)
    if start_violation is not None:
        return start_violation
    entry_executable = any(
        p_type == 1 and p_flags & 1 and p_vaddr <= entry < p_vaddr + p_memsz
        for p_type, _offset, p_vaddr, _paddr, _filesz, p_memsz, p_flags, _align in (
            struct.unpack_from("<8I", table, index * phentsize) for index in range(phnum)
        )
    )
    return None if entry_executable else "entry-not-executable"


def _elf32_mips_iso_violation(
    stream, file_size: int, lba: int, size: int, module: bool = False
) -> str | None:
    """The layout rule an ELF32/MIPS image in an ISO extent (or a plain file at lba 0)
    breaks, or None when it is usable."""
    return _elf32_mips_layout_violation(
        lambda offset, count: _read_iso_extent(stream, file_size, lba, size, offset, count),
        size,
        module=module,
    )


def _elf32_mips_usable(stream, file_size: int, lba: int, size: int, module: bool = False) -> bool:
    """Whether an ELF32/MIPS image is usable as a plain executable (``module=False``) or
    as a guest module (``module=True``)."""
    return _elf32_mips_iso_violation(stream, file_size, lba, size, module=module) is None


# ---------------------------------------------------------------------------
# Guest-module boundary (issue #308).  The disc's own PRX/ELF modules are
# resolved through the same per-title folder as the executable, one module at
# a time and fail closed per module.  This check decrypts nothing; the player's
# disc check does (#295).
# ---------------------------------------------------------------------------

MODULE_ROOTS = (
    ("PSP_GAME", "SYSDIR"),
    ("PSP_GAME", "USRDIR"),
)
# Depth is measured below SYSDIR/USRDIR: the issue's deepest observed layout,
# USRDIR/DATA/MODULE/MODULE, is depth 3. The extra level leaves room for common
# packaging variations while bounding traversal work.
MAX_MODULE_DIRECTORY_DEPTH = 4
MAX_MODULE_DIRECTORIES = 1024
# The largest surveyed folder contained 35+ PRXs; 256 exceeds the
# aggregate known folder counts without turning malformed images into an
# unbounded intake route.
MAX_MODULE_CANDIDATES = 256
_MODULE_SUFFIXES = {".prx", ".elf"}
_EXECUTABLE_FILENAMES = {"eboot.bin", "boot.bin", "eboot.old"}


def walk_disc_module_entries(
    iso_path: Path | str,
) -> Iterator[tuple[tuple[str, ...], IsoDirectoryEntry]]:
    """Yield files under SYSDIR/USRDIR with shared bounded module policy.

    The walk descends at most four directory levels below either root, visits
    at most 1024 directories, and excludes every subtree named ``KMODULE``.
    Returned paths are ISO member components; callers apply their own format
    and executable checks to the files.

    A queued directory holds only its extent and is listed when it is visited,
    so the walk keeps one listing at a time. A directory whose extent starts
    where one of its ancestors' does is a cycle and is refused as
    ``DISC_MODULE_TREE_INVALID`` (#3425).
    """
    # (path, depth, extent LBA, extent size, the LBAs of its ancestors' extents)
    directories: deque[
        tuple[tuple[str, ...], int, int, int, tuple[int, ...]]
    ] = deque()
    visited = 0
    discovered = 0
    path = _plain_iso_path(iso_path)
    file_size = path.stat().st_size

    def read_directory(
        stream, directory: tuple[str, ...], lba: int, size: int
    ) -> list[IsoDirectoryEntry]:
        try:
            return _read_iso_directory_entries(stream, file_size, lba, size)
        except IsoInspectionError as exc:
            if str(exc).startswith("DISC_MODULE_TREE_INVALID:"):
                raise
            raise IsoInspectionError(
                "DISC_MODULE_TREE_INVALID: module directory "
                f"{'/'.join(directory)} could not be listed safely: {exc}"
            ) from exc

    def refuse_cycle(directory: tuple[str, ...], lba: int, ancestors: tuple[int, ...]) -> None:
        if lba in ancestors:
            cause = IsoInspectionError("ISO directory extent is one of its ancestors' (a cycle)")
            raise IsoInspectionError(
                "DISC_MODULE_TREE_INVALID: module directory "
                f"{'/'.join(directory)} could not be listed safely: {cause}"
            ) from cause

    with path.open("rb") as stream:
        try:
            stream.seek(PVD_SECTOR * SECTOR_SIZE)
            pvd = stream.read(SECTOR_SIZE)
            if len(pvd) != SECTOR_SIZE or pvd[:7] != ISO_MAGIC:
                raise IsoInspectionError("missing primary volume descriptor")
            root_lba, root_size, root_is_directory = _pvd_root_extent(pvd, file_size)
            if not root_is_directory or root_size == 0 or root_size > MAX_DIRECTORY_BYTES:
                raise IsoInspectionError("root directory is not a bounded directory extent")
            root_entries = read_directory(
                stream, MODULE_ROOTS[0], root_lba, root_size
            )
        except IsoInspectionError as exc:
            if str(exc).startswith("DISC_MODULE_TREE_INVALID:"):
                raise
            raise IsoInspectionError(
                "DISC_MODULE_TREE_INVALID: module directory "
                f"{'/'.join(MODULE_ROOTS[0])} could not be listed safely: {exc}"
            ) from exc

        psp_game = next(
            (entry for entry in root_entries if entry.name.casefold() == "psp_game"), None
        )
        if psp_game is not None and psp_game.is_directory:
            psp_entries = read_directory(
                stream, MODULE_ROOTS[0], psp_game.lba, psp_game.size
            )
            for root in MODULE_ROOTS:
                root_entry = next(
                    (entry for entry in psp_entries if entry.name.casefold() == root[-1].casefold()),
                    None,
                )
                if root_entry is None:
                    continue
                if not root_entry.is_directory:
                    cause = IsoInspectionError("ISO path final directory component names a file")
                    raise IsoInspectionError(
                        "DISC_MODULE_TREE_INVALID: module directory "
                        f"{'/'.join(root)} could not be listed safely: {cause}"
                    ) from cause
                root_ancestors = (root_lba, psp_game.lba)
                refuse_cycle(root, root_entry.lba, root_ancestors)
                discovered += 1
                directories.append((root, 0, root_entry.lba, root_entry.size, root_ancestors))

        while directories:
            directory, depth, lba, size, ancestors = directories.popleft()
            visited += 1
            if visited > MAX_MODULE_DIRECTORIES:
                raise IsoInspectionError(
                    "DISC_MODULE_DIRECTORY_LIMIT: ISO module discovery exceeds "
                    f"{MAX_MODULE_DIRECTORIES} directories; more directories "
                    "aren't supported yet."
                )
            entries = read_directory(stream, directory, lba, size)
            lineage = ancestors + (lba,)
            for entry in entries:
                if entry.is_directory:
                    if entry.name.casefold() == "kmodule":
                        continue
                    if depth < MAX_MODULE_DIRECTORY_DEPTH:
                        if "/" in entry.name or "\\" in entry.name:
                            cause = IsoInspectionError("ISO directory path is invalid")
                            child = directory + (entry.name,)
                            raise IsoInspectionError(
                                "DISC_MODULE_TREE_INVALID: module directory "
                                f"{'/'.join(child)} could not be listed safely: {cause}"
                            ) from cause
                        child_directory = directory + (entry.name,)
                        refuse_cycle(child_directory, entry.lba, lineage)
                        discovered += 1
                        if discovered > MAX_MODULE_DIRECTORIES:
                            raise IsoInspectionError(
                                "DISC_MODULE_DIRECTORY_LIMIT: ISO module discovery "
                                f"exceeds {MAX_MODULE_DIRECTORIES} directories; "
                                "more directories aren't supported yet."
                            )
                        directories.append(
                            (child_directory, depth + 1, entry.lba, entry.size, lineage)
                        )
                    continue
                yield directory, entry


def _fnv1a32(data: bytes) -> int:
    value = 0x811C9DC5
    for byte in data:
        value = ((value ^ byte) * 0x01000193) & 0xFFFFFFFF
    return value


def _native_component(name: str) -> str:
    """A path component as the native lister spells it: one trailing dot dropped."""
    return name[:-1] if name.endswith(".") else name


def disc_module_qualified_name(member: Sequence[str]) -> str:
    """The path-qualified host name of the disc file at ``member``.

    ``<stem>.<8 hex digits><suffix>``: the digits are the 32-bit FNV-1a hash of the
    member path's bytes ('/'-joined, ASCII letters upper-cased, because the PSP's
    file system matches paths without regard to case), so the name stays readable,
    keeps its suffix and differs for every disc folder. Mirrored by
    player_module_qualified_name in src/player/player_state.c.
    """
    path_bytes = "/".join(_native_component(part) for part in member).encode(
        "ascii", "surrogateescape").upper()
    digest = f"{_fnv1a32(path_bytes):08x}"
    name = member[-1]
    stem, dot, suffix = name.rpartition(".")
    if not dot or not stem:
        return f"{name}.{digest}"
    return f"{stem}.{digest}.{suffix}"


def disc_module_host_names(
    walked: Sequence[tuple[tuple[str, ...], IsoDirectoryEntry]],
) -> dict[tuple[str, ...], str]:
    """The host file name of every file in a walked module tree, by member path.

    A module's identity is its disc path; the per-title folders key its host copy by
    file name. A file whose name (ASCII case-insensitively) no other file in the walked
    tree carries keeps that name, so a disc without such duplicates names every copy
    exactly as before. Every file sharing a name with another gets its path-qualified
    name (disc_module_qualified_name), so two disc folders holding one file name never meet
    in a host folder. The rule reads only the tree, never the files' contents, so the
    player's disc check, the decryption step and the import name each copy the same.
    """
    counts: dict[str, int] = {}
    for _directory, entry in walked:
        folded = _native_component(entry.name).casefold()
        counts[folded] = counts.get(folded, 0) + 1
    names: dict[tuple[str, ...], str] = {}
    for directory, entry in walked:
        member = directory + (entry.name,)
        unique = counts[_native_component(entry.name).casefold()] == 1
        names[member] = entry.name if unique else disc_module_qualified_name(member)
    return names


def _prx_container_header_supported(header: bytes) -> bool:
    """The bounded ``~PSP`` shape the container decoder can accept.

    One to four segments, each and all together within the executable bound, and
    at least one that is not empty. A segment may be empty: small user libraries
    declare a second (data) segment of size 0 when they have no data. Mirrored by
    player_prx_header_supported in src/player/player_state.c.
    """
    if len(header) < 0x64 or not 1 <= header[0x27] <= 4:
        return False
    sizes = struct.unpack_from("<4I", header, 0x54)[: header[0x27]]
    return all(value <= MAX_PRX_SEGMENT_BYTES for value in sizes) and \
        0 < sum(sizes) <= MAX_PRX_SEGMENT_BYTES


def list_disc_module_candidates(iso_path: Path | str) -> list[dict]:
    """The disc's own viable guest-module candidates.

    Bounded ``.prx``/``.elf`` files below the title's module roots, minus
    the executables, CFW patch modules, and any file the intake route refuses
    by name or extent (those keep their own named failure).  Each candidate
    records its member path and whether it is already plain or an encrypted
    container waiting on the boundary.
    """
    path = _plain_iso_path(iso_path)
    file_size = path.stat().st_size
    candidates: list[dict] = []
    seen_names: dict[str, str] = {}
    walked = list(walk_disc_module_entries(path))
    host_names = disc_module_host_names(walked)
    with path.open("rb") as stream:
        for directory, entry in walked:
            if Path(entry.name).suffix.casefold() not in _MODULE_SUFFIXES or \
                    entry.name.casefold() in _EXECUTABLE_FILENAMES:
                continue
            # The host name keys the module's copy in the per-title folders.
            name = host_names[directory + (entry.name,)]
            if not title_manifest.FILENAME_RE.fullmatch(name) or \
                    name.endswith(".") or \
                    name.split(".", 1)[0].upper() in title_manifest.WINDOWS_RESERVED:
                continue
            if entry.multi_extent or entry.size <= 0 or \
                    entry.size > MAX_EXECUTABLE_BYTES:
                continue
            header = _read_iso_extent(
                stream, file_size, entry.lba, entry.size, 0, min(entry.size, 0x64)
            )
            if header.startswith(b"\x7fELF"):
                if not _elf32_mips_usable(
                    stream, file_size, entry.lba, entry.size, module=True
                ):
                    continue
                blob = _read_iso_extent(
                    stream, file_size, entry.lba, entry.size, 0, entry.size
                )
                if len(blob) != entry.size or _require_cfw_import_status(blob):
                    continue  # patch modules are excluded from every route
                kind = "plain"
            elif header.startswith(b"~PSP"):
                if not _prx_container_header_supported(header):
                    continue
                kind = "encrypted"
            elif header.startswith(b"~SCE"):
                kind = "encrypted"
            else:
                continue
            member_path = "/".join(directory + (entry.name,))
            folded_name = name.casefold()
            prior_path = seen_names.get(folded_name)
            if prior_path is not None:
                # Only a path-qualified name that equals another file's own name (or
                # a 32-bit hash collision) gets here: the copies would share one file.
                raise IsoInspectionError(
                    "DUPLICATE_DISC_MODULE_BASENAME: module host name "
                    f"{name!r} stands for both {prior_path} and {member_path}; "
                    "their copies would share one file in the per-title folder."
                )
            seen_names[folded_name] = member_path
            candidates.append({
                "name": name,
                "names": (name,),
                "members": (directory + (entry.name,),),
                "directory": directory,
                "kind": kind,
            })
            if len(candidates) > MAX_MODULE_CANDIDATES:
                raise IsoInspectionError(
                    "DISC_MODULE_CANDIDATE_LIMIT: ISO contains more than "
                    f"{MAX_MODULE_CANDIDATES} guest-module candidates; larger "
                    "module sets aren't supported yet."
                )
    return candidates


def _module_failure(result: dict, reason: str, detail: str) -> dict:
    result.update(status="failed", reason=reason, detail=detail)
    return result


def check_needed_modules(
    iso_path: Path | str,
    *,
    user_data_root: Path | str,
    disc_id: str,
    modules: Sequence[dict] | None = None,
) -> dict:
    """Check that every module the title needs is available as a plain module.

    Each ``modules`` entry declares the spellings it can be supplied under
    (``names``, disc file name first) and the ISO members holding its disc copy
    (``members``); without ``modules`` the disc's own discovered candidates are
    used.  Per module:

    * a valid user-supplied plain copy in the per-title decrypted folder wins
      and is never overwritten (skipped / user-supplied);
    * an already plain disc copy is used as it is (skipped / plain);
    * an encrypted ``~PSP``/``~SCE`` container with no valid user copy fails
      closed as ENCRYPTED_MODULE (failed / encrypted): this check does not decrypt
      games and reads no key file;
    * anything else fails closed for that module alone (failed).

    Nothing is written: this only reads the disc and the per-title folder.
    """
    root = Path(user_data_root).expanduser()
    module_dir = decrypted_module_dir(root, disc_id)
    path = _plain_iso_path(iso_path, root)
    if modules is None:
        needs = list_disc_module_candidates(path)
    else:
        needs = list(modules)
    file_size = path.stat().st_size
    results: list[dict] = []
    ready = 0
    with path.open("rb") as stream:
        for need in needs:
            names = tuple(dict.fromkeys(str(spelling) for spelling in need["names"] if spelling))
            disc_name = names[0] if names else "(unnamed module)"
            result = {
                "name": disc_name,
                "names": list(names),
                "status": "failed",
                "reason": "",
                "detail": "",
            }

            # 1. A valid user-supplied plain copy wins and is never overwritten.
            invalid_spelling: str | None = None
            user_plain: Path | None = None
            if module_dir is not None:
                for spelling in names:
                    candidate = module_dir / spelling
                    if candidate.is_file():
                        if _classify_decrypted_elf_file(candidate, module=True) == "PLAIN_MIPS_ELF32":
                            user_plain = candidate
                            break
                        if invalid_spelling is None:
                            invalid_spelling = spelling
            if user_plain is not None:
                result.update(status="skipped", reason="user-supplied", detail="")
                ready += 1
                results.append(result)
                continue
            if invalid_spelling is not None:
                results.append(_module_failure(
                    result, "user-supplied-invalid",
                    f"user-supplied {invalid_spelling} is not a usable plain MIPS ELF32",
                ))
                continue

            # 2. The disc copy decides whether anything is needed at all.
            found = None
            for member in need.get("members") or ():
                hit = _lookup_iso_file(stream, file_size, tuple(member))
                if hit is not None:
                    found = hit
                    break
            if found is None:
                results.append(_module_failure(
                    result, "missing", "the disc carries no copy of this module",
                ))
                continue
            lba, extent_size = found
            if extent_size <= 0 or extent_size > MAX_EXECUTABLE_BYTES:
                results.append(_module_failure(
                    result, "unsupported",
                    "the disc copy exceeds the supported module size",
                ))
                continue
            header = _read_iso_extent(
                stream, file_size, lba, extent_size, 0, min(extent_size, 0x64)
            )
            if header.startswith(b"\x7fELF"):
                if _elf32_mips_usable(stream, file_size, lba, extent_size, module=True):
                    result.update(status="skipped", reason="plain", detail="")
                    ready += 1
                else:
                    _module_failure(
                        result, "unsupported",
                        "the disc copy is not a usable plain MIPS ELF32",
                    )
                results.append(result)
                continue
            if not (header.startswith(b"~PSP") or header.startswith(b"~SCE")):
                results.append(_module_failure(
                    result, "unsupported",
                    "the disc copy is not a plain module or an encrypted container",
                ))
                continue

            # 3. An encrypted container with no plain user copy fails closed.
            #    The player's disc check decrypts it (#295); this one does not.
            if module_dir is None:
                results.append(_module_failure(
                    result, "folder-unavailable",
                    "the per-title decrypted folder is unavailable",
                ))
                continue
            results.append(_module_failure(
                result, "encrypted", encrypted_module_message(disc_name, module_dir),
            ))
    return {
        "module_dir": str(module_dir) if module_dir is not None else None,
        "ready": ready,
        "total": len(results),
        "results": results,
    }


def encrypted_executable_message(folder: Path | str) -> str:
    """The fail-closed text for an encrypted EBOOT.BIN with no EBOOT.elf in its folder.

    The command-line check decrypts nothing; the player's disc check does (#295).
    """
    return (
        f"ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and no decrypted EBOOT.elf is in "
        f"{folder}. The player decrypts it from your own disc when it checks the disc; "
        "you can also place a decrypted EBOOT.elf from your own copy there."
    )


def encrypted_module_message(name: str, folder: Path | str, *, label: str | None = None,
                             alternative: str | None = None) -> str:
    """The fail-closed text for an encrypted guest module with no plain copy in its folder."""
    spelling = f"{name} (or {alternative})" if alternative else name
    return (
        f"ENCRYPTED_MODULE: {label or name} is encrypted and no decrypted copy is in "
        f"{folder}. The player decrypts it from your own disc when it checks the disc; "
        f"you can also place a decrypted {spelling} from your own copy there."
    )


def _guest_modules_check(report: dict) -> dict:
    """The compatibility check line for the module boundary (no tool names)."""
    discovery_error = report.get("error")
    if isinstance(discovery_error, str) and discovery_error:
        return {
            "code": "GUEST_MODULES", "status": "UNSUPPORTED",
            "message": f"Guest module discovery stopped: {discovery_error}",
            "issues": [],
        }
    ready = report["ready"]
    total = report["total"]
    module_dir = report.get("module_dir") or "the per-title decrypted folder"
    if ready == total:
        return {
            "code": "GUEST_MODULES", "status": "OK",
            "message": f"Guest modules: {ready} of {total} ready.",
            "issues": [],
        }
    failed = [result for result in report["results"] if result["status"] == "failed"]
    first = failed[0]
    more = f" ({len(failed) - 1} more not ready)" if len(failed) > 1 else ""
    label = first["name"]
    if first["reason"] == "encrypted":
        return {
            "code": "GUEST_MODULES", "status": "MISSING",
            "message": (
                f"Guest modules: {ready} of {total} ready; ENCRYPTED_MODULE: {label} "
                f"is encrypted{more}. The player decrypts it from your own disc when it "
                f"checks the disc; you can also place a decrypted {label} from your own "
                f"copy in {module_dir}."
            ),
            "issues": [],
        }
    return {
        "code": "GUEST_MODULES", "status": "UNSUPPORTED",
        "message": (
            f"Guest modules: {ready} of {total} ready; {label} is not ready "
            f"({first['detail']}){more}. Supply decrypted modules at {module_dir}."
        ),
        "issues": [],
    }


def decrypted_module_dir(user_data_root: Path | str, disc_id: str) -> Path | None:
    """Return the contained per-title folder for user-supplied decrypted inputs."""
    canonical_id = str(disc_id).upper()
    if not title_manifest.DISC_ID_RE.fullmatch(canonical_id):
        return None
    root = Path(user_data_root).expanduser().resolve(strict=False)
    candidate = root / "titles" / canonical_id / "decrypted"
    resolved = candidate.resolve(strict=False)
    try:
        resolved.relative_to(root)
    except ValueError:
        return None
    return resolved


def _classify_decrypted_elf_file(path: Path | str, *, module: bool = False) -> str:
    """Validate a user-supplied ELF32/MIPS analysis input and its guest spans.

    ``module=True`` applies the guest-module rule (see ``_elf32_mips_usable``).
    """
    candidate = Path(path)
    try:
        size = candidate.stat().st_size
        if size == 0:
            return "EMPTY_OR_ZERO_FILLED"
        if size > MAX_EXECUTABLE_BYTES:
            return "UNKNOWN"
        with candidate.open("rb") as stream:
            header = stream.read(min(size, 0x80))
            if header.startswith(b"\x7fELF"):
                # The original ELF is read by the static analyzer, not a host
                # ELF loader; its bounded guest spans remain required.
                usable = _elf32_mips_usable(stream, size, 0, size, module=module)
                return "PLAIN_MIPS_ELF32" if usable else "UNKNOWN"
    except (OSError, IsoInspectionError, struct.error):
        return "UNKNOWN"
    return "UNKNOWN"


def _classify_iso_executable(
    stream, file_size: int, path: str, *, skip_outside: bool = False
) -> dict[str, object]:
    entry = _lookup_iso_file(
        stream, file_size, ("PSP_GAME", "SYSDIR", path), skip_outside=skip_outside
    )
    if entry is None:
        return {"classification": "UNKNOWN", "present": False, "size_bytes": 0}
    lba, size = entry
    result: dict[str, object] = {
        "classification": "UNKNOWN", "present": True, "size_bytes": size,
    }
    if size == 0:
        result["classification"] = "EMPTY_OR_ZERO_FILLED"
        return result
    if size > MAX_EXECUTABLE_BYTES:
        return result
    header = _read_iso_extent(stream, file_size, lba, size, 0, min(size, 0x80))
    if header.startswith(b"\x7fELF"):
        if _elf32_mips_usable(stream, file_size, lba, size):
            result["classification"] = "PLAIN_MIPS_ELF32"
        return result
    if header.startswith(b"~SCE"):
        result["classification"] = "SCE_WRAPPER"
        return result
    if header.startswith(b"\0PBP"):
        result["classification"] = "PBP"
        return result
    if header.startswith(b"~PSP"):
        if len(header) < 0x64 or not 1 <= header[0x27] <= 4:
            return result
        sizes = struct.unpack_from("<4I", header, 0x54)[: header[0x27]]
        if any(value == 0 or value > MAX_EXECUTABLE_BYTES for value in sizes) or sum(sizes) > MAX_EXECUTABLE_BYTES:
            return result
        result["classification"] = "PSP_ENCRYPTED_CONTAINER"
        return result
    position = 0
    while position < size:
        count = min(8192, size - position)
        chunk = _read_iso_extent(stream, file_size, lba, size, position, count)
        if any(chunk):
            return result
        position += count
    result["classification"] = "EMPTY_OR_ZERO_FILLED"
    return result


# EBOOT.BIN kinds that leave a plain BOOT.BIN as the boot executable: an encrypted container, or
# the zero-filled placeholder that prototype and development discs carry (PPSSPP's ISO loader
# boots BOOT.BIN whenever EBOOT.BIN has neither a ~PSP nor an ELF header).
_BOOT_FALLBACK_EBOOT_KINDS = frozenset({"PSP_ENCRYPTED_CONTAINER", "EMPTY_OR_ZERO_FILLED"})


def iso_executable_sha256(iso_path: Path | str, name: str) -> str | None:
    """SHA-256 of ``PSP_GAME/SYSDIR/<name>`` as the disc image holds it, or None.

    The file is hashed exactly as stored (an encrypted executable stays
    encrypted), so the digest names the build on the disc and no key is
    involved (#2140). None means the image has no such file, it is empty, or it
    is beyond the supported size bound.
    """
    return _iso_member_sha256(iso_path, ("PSP_GAME", "SYSDIR", name))


def _iso_member_sha256(iso_path: Path | str, member: tuple[str, ...]) -> str | None:
    try:
        path = _plain_iso_path(iso_path)
        size_bytes = path.stat().st_size
        with path.open("rb") as stream:
            entry = _lookup_iso_file(stream, size_bytes, member)
            if entry is None:
                return None
            lba, size = entry
            if size <= 0 or size > MAX_EXECUTABLE_BYTES:
                return None
            digest = hashlib.sha256()
            offset = 0
            while offset < size:
                count = min(64 * 1024, size - offset)
                chunk = _read_iso_extent(stream, size_bytes, lba, size, offset, count)
                if len(chunk) != count:
                    return None
                digest.update(chunk)
                offset += count
            return digest.hexdigest()
    except (OSError, IsoInspectionError, struct.error):
        return None


def _boot_executable_facts(
    stream, size_bytes: int
) -> tuple[dict[str, dict[str, object]], tuple[int, int] | None, bool, str | None]:
    """Classify both boot files and apply the shared on-disc CFW/fallback rule."""
    executables = {
        "EBOOT.BIN": _classify_iso_executable(stream, size_bytes, "EBOOT.BIN"),
        "BOOT.BIN": _classify_iso_executable(stream, size_bytes, "BOOT.BIN"),
    }
    eboot_entry = _lookup_iso_file(
        stream, size_bytes, ("PSP_GAME", "SYSDIR", "EBOOT.BIN")
    )
    old_eboot_entry = _lookup_iso_file(
        stream, size_bytes, ("PSP_GAME", "SYSDIR", "EBOOT.OLD")
    )
    cfw_loader_detected = False
    if (
        eboot_entry is not None
        and old_eboot_entry is not None
        and eboot_entry[1] <= MAX_CFW_EBOOT_SCAN_BYTES
        and executables["EBOOT.BIN"]["classification"] == "PLAIN_MIPS_ELF32"
    ):
        loader = _read_iso_extent(stream, size_bytes, *eboot_entry, 0, eboot_entry[1])
        cfw_loader_detected = (
            len(loader) == eboot_entry[1]
            and _require_cfw_import_status(loader)
        )

    eboot_kind = executables["EBOOT.BIN"]["classification"]
    boot_kind = executables["BOOT.BIN"]["classification"]
    selected: str | None
    if cfw_loader_detected:
        selected = "EBOOT.OLD"
    elif eboot_kind in _BOOT_FALLBACK_EBOOT_KINDS and boot_kind == "PLAIN_MIPS_ELF32":
        selected = "BOOT.BIN"
    else:
        selected = "EBOOT.BIN" if eboot_entry is not None else None
    return executables, eboot_entry, cfw_loader_detected, selected


def select_boot_executable_source(iso_path: Path | str) -> str | None:
    """Select an on-disc boot filename without resolving keys or decrypting files."""
    try:
        path = _plain_iso_path(iso_path)
        size_bytes = path.stat().st_size
        with path.open("rb") as stream:
            _executables, _eboot_entry, _cfw, selected = _boot_executable_facts(
                stream, size_bytes
            )
            return selected
    except IsoInspectionError as exc:
        if exc.boundary_code == "ANALYZER_IMPORT_TABLE_INVALID":
            raise
        return None
    except (OSError, struct.error):
        return None


def _experimental_package_problem(
    package_dir: Path,
    user_root: Path,
    iso_path: Path,
    metadata: IsoMetadata,
    selected: str | None,
    decrypted_elf: Path | None,
) -> str | None:
    identity = package_cache.read_local_title_input_identity(user_root, metadata.disc_id)
    if identity is None:
        return "The saved title input identity is missing or unreadable."
    disc = identity["disc"]
    if disc["id"] != metadata.disc_id:
        return "The saved title input identity names a different disc."
    if identity["manifest"]["id"] != _experimental_profile_id(metadata.disc_id):
        return "The saved title input identity names a different experimental profile."
    revision = disc["disc_version"]
    sfo = identity["param_sfo"]
    if (revision is not None and revision != metadata.version) or (
        sfo is not None and sfo != metadata.param_sfo_facts
    ):
        return "The disc revision or PARAM.SFO differs from the saved title input identity."
    valid, reason = package_cache.validate_package_cache(
        package_dir, expected_title_identity=identity, require_authentic=True,
    )
    if not valid:
        return f"Package validation failed ({reason.rstrip('.')})."

    source = identity["source_media"]
    executable = identity["main_executable"]
    if source is None or selected is None:
        return "The package does not identify a usable source executable."
    if selected == "EBOOT.elf":
        try:
            actual_hash = package_cache.sha256_file(decrypted_elf) if decrypted_elf is not None else None
        except OSError:
            actual_hash = None
        if actual_hash != executable["sha256"]:
            return "The supplied decrypted executable differs from the package's input."
    elif selected != executable["name"] or source["executable"]["sha256"] != executable["sha256"]:
        return "The selected executable differs from the package's input."

    for member in (source["executable"], *source["modules"]):
        if _iso_member_sha256(iso_path, tuple(member["path"].split("/"))) != member["sha256"]:
            return "The selected disc's executable or module bytes differ from the package's input."
    return None


def inspect_compatibility_preflight(
    iso_path: Path | str,
    *,
    metadata: IsoMetadata,
    runtime_root: Path | str,
    project_root: Path | str | None = None,
) -> dict[str, Any]:
    """Return the player/CLI compatibility checks for a selected ISO."""
    path = _plain_iso_path(iso_path, runtime_root)
    size_bytes = path.stat().st_size
    directory_error: str | None = None
    sfo_entry: tuple[int, int] | None = None
    cfw_loader_detected = False
    eboot_entry: tuple[int, int] | None = None
    on_disc_selection: str | None = None
    directory_error_code: str | None = None
    try:
        with path.open("rb") as stream:
            sfo_entry = _lookup_param_sfo(stream, size_bytes)
            sfo_parsed = False
            if sfo_entry is not None and 20 <= sfo_entry[1] <= MAX_SFO_BYTES:
                raw_sfo = _read_iso_extent(stream, size_bytes, *sfo_entry, 0, sfo_entry[1])
                try:
                    values = parse_param_sfo(raw_sfo)
                    disc_id_library_key(values.get("DISC_ID", ""))
                    sfo_parsed = True
                except IsoInspectionError:
                    sfo_parsed = False
            (
                executables,
                eboot_entry,
                cfw_loader_detected,
                on_disc_selection,
            ) = _boot_executable_facts(stream, size_bytes)
    except (OSError, IsoInspectionError, struct.error) as exc:
        sfo_parsed = False
        directory_error = str(exc)
        if isinstance(exc, IsoInspectionError):
            directory_error_code = exc.boundary_code
        cfw_loader_detected = False
        executables = {
            name: {"classification": "UNKNOWN", "present": False, "size_bytes": 0}
            for name in ("EBOOT.BIN", "BOOT.BIN")
        }

    eboot_kind = executables["EBOOT.BIN"]["classification"]
    selected = (
        on_disc_selection
        if on_disc_selection is not None and on_disc_selection in executables
        and executables[on_disc_selection]["classification"] == "PLAIN_MIPS_ELF32"
        else None
    )
    fallback = on_disc_selection == "BOOT.BIN"
    root = Path(runtime_root)
    project = Path(project_root) if project_root is not None else PROJECT_ROOT
    module_dir = decrypted_module_dir(root, metadata.disc_id)
    decrypted_elf: Path | None = None
    decrypted_elf_kind = "MISSING"
    if module_dir is not None:
        candidate_elf = module_dir / "EBOOT.elf"
        try:
            candidate_elf.resolve(strict=False).relative_to(root.expanduser().resolve(strict=False))
        except ValueError:
            pass
        else:
            if candidate_elf.is_file():
                decrypted_elf = candidate_elf
                decrypted_elf_kind = _classify_decrypted_elf_file(candidate_elf)
    if cfw_loader_detected:
        selected = (
            "EBOOT.elf"
            if decrypted_elf is not None and decrypted_elf_kind == "PLAIN_MIPS_ELF32"
            else None
        )
    user_decryptable_kinds = {
        "PSP_ENCRYPTED_CONTAINER", "SCE_WRAPPER", "PBP",
    }
    # This check decrypts nothing and reads no key file (the player's disc check
    # decrypts, #295): an encrypted
    # executable is analyzed only through a user-supplied EBOOT.elf.
    if (
        not cfw_loader_detected
        and
        selected is None
        and eboot_kind in user_decryptable_kinds
        and decrypted_elf is not None
        and decrypted_elf_kind == "PLAIN_MIPS_ELF32"
    ):
        selected = "EBOOT.elf"
    # Guest-module readiness (issue #308): every module the disc carries is
    # resolved through the same per-title folder as the executable, one module
    # at a time and fail closed per module.
    module_report: dict[str, object] = {
        "module_dir": None, "ready": 0, "total": 0, "results": [],
    }
    if directory_error is None:
        try:
            module_report = check_needed_modules(
                path, user_data_root=root, disc_id=metadata.disc_id,
            )
        except (OSError, IsoInspectionError, struct.error) as exc:
            module_report = {
                "module_dir": None, "ready": 0, "total": 0, "results": [],
                "error": str(exc),
            }
    modules_check = (
        _guest_modules_check(module_report)
        if module_report["total"] or module_report.get("error")
        else None
    )
    disc_check: dict[str, object]
    if directory_error:
        disc_check = {
            "code": "DISC_SFO", "status": "UNSUPPORTED",
            "message": (
                "ANALYZER_IMPORT_TABLE_INVALID: CFW and kernel-only imports could not be checked; "
                "PARAM.SFO and executables were not trusted."
                if directory_error_code == "ANALYZER_IMPORT_TABLE_INVALID"
                else "Disc directories could not be read safely; PARAM.SFO and executables were not trusted."
            ),
            "issues": [],
        }
    elif sfo_parsed:
        disc_check = {
            "code": "DISC_SFO", "status": "OK",
            "message": "Disc image is readable and PARAM.SFO was parsed.", "issues": [],
        }
    elif sfo_entry is not None:
        disc_check = {
            "code": "DISC_SFO", "status": "UNSUPPORTED",
            "message": "PARAM.SFO is present but malformed; title identity was not trusted.",
            "issues": [],
        }
    else:
        disc_check = {
            "code": "DISC_SFO", "status": "MISSING",
            "message": "Disc image is readable, but PSP_GAME/PARAM.SFO is missing or could not be parsed.",
            "issues": [],
        }

    if cfw_loader_detected and selected is None:
        executable_check: dict[str, Any] = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": (
                "Custom-firmware-patched dump detected; EBOOT.OLD is the game executable "
                "but is still encrypted. Supply its decrypted form at "
                "titles/<DISC_ID>/decrypted/EBOOT.elf in user data. CFW dump intake is "
                "in the works."
            ),
            "issues": [],
        }
    elif selected == "BOOT.BIN":
        executable_check = {
            "code": "EXECUTABLE", "status": "OK",
            "message": "BOOT.BIN selected for analysis because EBOOT.BIN is "
                       + ("encrypted." if eboot_kind == "PSP_ENCRYPTED_CONTAINER" else "zero-filled."),
            "issues": [],
        }
    elif selected == "EBOOT.BIN":
        executable_check = {
            "code": "EXECUTABLE", "status": "OK",
            "message": "EBOOT.BIN is a plain MIPS ELF32 and selected for analysis.",
            "issues": [],
        }
    elif selected == "EBOOT.elf" and decrypted_elf is not None:
        executable_check = {
            "code": "EXECUTABLE", "status": "OK",
            "message": "User-supplied decrypted EBOOT.elf is a valid MIPS ELF32 and selected for analysis.",
            "issues": [],
        }
    elif eboot_kind in user_decryptable_kinds and decrypted_elf is not None:
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED", "invalid": True,
            "message": (
                f"Encrypted executable: {decrypted_elf} is invalid or not a usable MIPS ELF32; "
                f"replace it with a valid decrypted EBOOT.elf and required PRXs at {module_dir}."
            ),
            "issues": [],
        }
    elif eboot_kind in user_decryptable_kinds and module_dir is not None:
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": encrypted_executable_message(module_dir),
            "issues": [],
        }
    elif eboot_kind == "PSP_ENCRYPTED_CONTAINER":
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": "Encrypted executable format is not supported yet; broader ISO-to-Play support is in the works.",
            "issues": [],
        }
    elif eboot_kind == "EMPTY_OR_ZERO_FILLED":
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED", "invalid": True,
            "message": "EBOOT.BIN is empty or zero-filled and cannot be analyzed.", "issues": [],
        }
    elif eboot_kind == "SCE_WRAPPER":
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": "~SCE wrapper could not be analyzed; broader ISO-to-Play support is in the works.",
            "issues": [],
        }
    elif eboot_kind == "PBP":
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": "PBP executable unpacking is not supported yet; broader ISO-to-Play support is in the works.",
            "issues": [],
        }
    else:
        executable_check = {
            "code": "EXECUTABLE", "status": "UNSUPPORTED",
            "message": "Unknown or malformed executable; this game isn't supported yet.",
            "issues": [],
        }

    package_dir = root / "packages" / metadata.disc_id
    is_experimental = (
        metadata.matched_profile is None and disc_check["status"] == "OK" and
        title_manifest.DISC_ID_RE.fullmatch(metadata.disc_id.upper()) is not None
    )
    experimental_check = {
        "code": "EXPERIMENTAL",
        "status": "IN_PROGRESS",
        "message": "Experimental: this game has not been verified. Compatibility is unknown. Verifying other games and starting any disc image aren't supported yet.",
        "issues": [],
    } if is_experimental else None

    if is_experimental:
        if not (package_dir / "package.json").is_file():
            runtime_check = {
                "code": "RUNTIME_PACKAGE", "status": "MISSING",
                "message": "Experimental title runtime package is missing; build it from the library.",
                "issues": [],
            }
        else:
            problem = _experimental_package_problem(
                package_dir, root, path, metadata, selected, decrypted_elf,
            )
            runtime_check = {
                "code": "RUNTIME_PACKAGE",
                "status": "UNSUPPORTED" if problem else "OK",
                "message": (
                    f"Experimental title runtime package cannot be used. {problem} Rebuild it from the library."
                    if problem else "Experimental runtime package is present and matches the selected disc."
                ),
                "issues": [],
            }
    elif metadata.matched_profile is None:
        runtime_check = {
            "code": "RUNTIME_PACKAGE", "status": "UNSUPPORTED",
            "message": "This game isn't in Nakagawa's list of supported games yet.",
            "issues": [],
        }
    elif package_cache.validate_package_cache(package_dir)[0]:
        runtime_check = {
            "code": "RUNTIME_PACKAGE", "status": "OK",
            "message": "Generated runtime executable and image are present.", "issues": [],
        }
    else:
        runtime_check = {
            "code": "RUNTIME_PACKAGE", "status": "MISSING",
            "message": "Runtime package missing; build it from the library.",
            "issues": [],
        }

    data_root_check: dict[str, object] | None = None
    if metadata.matched_profile is not None:
        declared_data_root = metadata.matched_profile.archive_relpath
        if not declared_data_root:
            data_root_check = {
                "code": "DATA_ROOT", "status": "OK",
                "message": "This game does not need a separate data folder.",
                "issues": [],
            }
        else:
            staged_data_root = root / "games" / metadata.disc_id / declared_data_root
            runtime_data_root = project / declared_data_root
            extracted_data_root = (
                Path(iso_path).resolve(strict=False).parent
                / "EXTRACTED" / "PSP_GAME" / "USRDIR" / declared_data_root
            )
            if (
                staged_data_root.is_dir()
                or runtime_data_root.is_dir()
                or extracted_data_root.is_dir()
            ):
                data_root_check = {
                    "code": "DATA_ROOT", "status": "OK",
                    "message": "This game's data folder is available.", "issues": [],
                }
            else:
                data_root_check = {
                    "code": "DATA_ROOT", "status": "MISSING",
                    "message": (
                        f"This game needs its '{declared_data_root}' data folder, but it is missing. "
                        "Add the game's data files before playing; broader ISO-to-play support "
                        "is coming later."
                    ),
                    "issues": [],
                }

    from .fonts import inspect_font_cache, latin_index_states, own_font_count, slot_states

    font_status, font_message = inspect_font_cache(user_data_root=root)
    if font_status == "INVALID":
        fonts_check = {
            "code": "SYSTEM_FONTS", "status": "INVALID",
            "message": font_message, "issues": [],
        }
    else:
        # Per slot, as the player's preflight: an imported font, else the project font, else missing.
        states = slot_states(user_data_root=root, project_root=project)
        latin_states = latin_index_states(user_data_root=root, project_root=project)
        slot_message = " ".join(
            [states["japanese"]["detail"]]
            + [state["detail"] for state in latin_states]
            + [states["korean"]["detail"]]
        )
        # Every one the user's own import of exactly that font, none a replacement font.
        exact = own_font_count(states, latin_states) == len(latin_states) + 2
        if (states["japanese"]["source"] != "none" and
                states["korean"]["source"] != "none" and
                all(state["source"] != "none" for state in latin_states)):
            # Every font served; SYNTHETIC when one is a stand-in, not the user's own (#1300).
            fonts_check = {
                "code": "SYSTEM_FONTS", "status": "OK" if exact else "SYNTHETIC",
                "message": slot_message, "issues": [],
            }
        else:
            fonts_check = {
                "code": "SYSTEM_FONTS", "status": "MISSING",
                "message": slot_message, "issues": [],
            }
    audio_check = {
        "code": "AUDIO_OUTPUT", "status": "OK",
        "message": "Sound plays through your default audio device. "
                   "With no device, the game runs silently.",
        "issues": [],
    }
    checks: list[dict[str, Any]] = [disc_check]
    if cfw_loader_detected:
        checks.append({
            "code": "MODIFIED_DUMP_CFW_LOADER",
            "status": "IN_PROGRESS" if selected == "EBOOT.elf" else "UNSUPPORTED",
            "message": (
                "Custom-firmware-patched dump: using the original executable; EBOOT.OLD "
                "is the game executable selected through the supplied decrypted EBOOT.elf. "
                "The EBOOT.BIN loader and "
                "custom-firmware patch modules are excluded. Broader CFW dump support "
                "is in the works."
                if selected == "EBOOT.elf"
                else "Custom-firmware-patched dump detected; EBOOT.OLD is the game "
                     "executable but is still encrypted. Supply its decrypted form at "
                     "titles/<DISC_ID>/decrypted/EBOOT.elf in user data. CFW dump intake "
                     "is in the works."
            ),
            "issues": [],
        })
    checks.append(executable_check)
    if modules_check is not None:
        checks.append(modules_check)
    checks.append(runtime_check)
    if data_root_check is not None:
        checks.append(data_root_check)
    checks.extend((fonts_check, audio_check))
    if experimental_check is not None:
        checks.insert(0, experimental_check)
    return {
        "is_experimental": is_experimental,
        "selected_executable": selected,
        "selected_executable_source": "EBOOT.OLD" if cfw_loader_detected else selected,
        "decrypted_module_dir": str(module_dir) if module_dir is not None else None,
        "module_decryption": module_report,
        "decrypted_executable": (
            str(decrypted_elf.resolve(strict=False))
            if selected == "EBOOT.elf" and decrypted_elf is not None
            else None
        ),
        "modified_dump_cfw_loader": cfw_loader_detected,
        "boot_fallback": fallback,
        "executables": executables,
        "checks": checks,
    }
