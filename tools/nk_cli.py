#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Headless CLI interface for Nakagawa Recomp title inspection, preparation, and launch."""

from __future__ import annotations

import argparse
from collections import Counter
from collections.abc import Mapping
from dataclasses import dataclass
import codecs
import contextlib
import copy
import errno
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import traceback
import time
from typing import TYPE_CHECKING, Any, BinaryIO, NoReturn, Protocol, TextIO, cast
import zipfile
import zlib


def _ensure_cli_module_path() -> None:
    """Expose sibling modules when running under Python's embeddable distribution."""
    tools_directory = str(Path(__file__).resolve().parent)
    if tools_directory not in sys.path:
        sys.path.insert(0, tools_directory)


_ensure_cli_module_path()


def _disable_working_directory_executable_search() -> None:
    """Resolve tools by name only through PATH, never from the working directory.

    On Windows, ``shutil.which`` and ``CreateProcess`` both look in the current
    directory before PATH unless ``NoDefaultCurrentDirectoryInExePath`` is set.
    The player starts this CLI in its own working directory, which is wherever
    the user launched it from, so a file named like a build tool there must not
    be resolved or run. The setting is inherited by every child the build starts.
    """
    if os.name == "nt":
        os.environ["NoDefaultCurrentDirectoryInExePath"] = "1"


_disable_working_directory_executable_search()

from nk_core import (  # noqa: E402
    PreparationEngine,
    ProgressEvent,
    RuntimeLauncher,
    inspect_iso,
)
if TYPE_CHECKING:
    from .nk_core import package_cache
else:
    from nk_core import package_cache  # noqa: E402
from nk_core.prep_engine import (  # noqa: E402
    NativeTitleStager,
    SUPPORTED_ARCHIVE_FORMATS,
    identify_build_in,
    known_bad_build_message,
    unlisted_build_message,
)
from nk_core.iso_inspect import iso_executable_sha256  # noqa: E402
from nk_core.title_registry import get_default_registry  # noqa: E402
from nk_core.launcher import psp_boot_path as _psp_boot_path  # noqa: E402
from nk_core import decrypt_tool  # noqa: E402
from nk_core import disc_expand_tool  # noqa: E402
from nk_core import disc_verify  # noqa: E402
from nk_core.library import (  # noqa: E402
    MAX_LIBRARY_GAMES,
    MAX_LIBRARY_JSON_BYTES,
    MAX_LIBRARY_JSON_DEPTH,
    MAX_LIBRARY_JSON_ITEMS,
    MAX_LIBRARY_JSON_MEMBERS,
    MAX_LIBRARY_JSON_NODES,
)
from nk_core.prereq_fetcher import PrerequisiteFetchError, default_data_root  # noqa: E402
from nk_core.iso_inspect import (  # noqa: E402
    LibraryRecordError,
    library_record_key_version,
    metadata_for_library_entry,
    metadata_for_new_library_record,
    MAX_EXECUTABLE_BYTES,
    MAX_MODULE_CANDIDATES,
    IsoInspectionError,
    IsoDirectoryEntry,
    _elf32_mips_iso_violation,
    _EXECUTABLE_FILENAMES,
    _MODULE_SUFFIXES,
    _elf32_mips_usable,
    _lookup_iso_file,
    _read_iso_extent,
    _classify_decrypted_elf_file,
    _has_cfw_or_kernel_only_imports,
    _prx_container_header_supported,
    decrypted_module_dir,
    encrypted_executable_message,
    inspect_compatibility_preflight,
    plan_guest_module_layout,
    read_guest_module_interface,
    disc_module_host_names,
    walk_disc_module_entries,
    write_experimental_profile,
)
import json_schema_subset  # noqa: E402
import nk_powershell  # noqa: E402
import title_manifest  # noqa: E402
from psp_import_table import MODULE_ATTR_KERNEL as PSP_MODULE_ATTR_KERNEL  # noqa: E402
from analyze import check_code_overlay, is_code_overlay  # noqa: E402


class _WindowsMsvcrt(Protocol):
    LK_NBLCK: int
    LK_UNLCK: int

    def locking(self, fd: int, mode: int, nbytes: int) -> None: ...


ROOT = Path(__file__).resolve().parent.parent
# Published per-title packages (docs/ENHANCEMENT_CONTRACT.md section 5.1) this source tree ships.
SHIPPED_ENHANCEMENTS = ROOT / "assets" / "enhancements"
PACKAGE_CACHE_MARKER = ".nk-aot-package-cache-v1"
MAX_GUEST_MODULES = MAX_MODULE_CANDIDATES
MAX_GUEST_MODULE_BYTES = 256 * 1024 * 1024
MAX_GUEST_MODULE_SET_BYTES = 512 * 1024 * 1024
_VRAM_BASE = 0x04000000
_VRAM_SIZE = 2 * 1024 * 1024
_VRAM_FORMATS = {
    "5650": 0, "5551": 1, "4444": 2, "8888": 3,
    "CLUT4": 4, "CLUT8": 5, "CLUT16": 6, "CLUT32": 7,
    "DXT1": 8, "DXT3": 9, "DXT5": 10, "DEPTH16": 11,
}


def _vram_address(value: str) -> int:
    try:
        address = int(value, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("address must be a decimal or 0x-prefixed integer") from exc
    if not 0 <= address <= 0xFFFFFFFF:
        raise argparse.ArgumentTypeError("address must fit in 32 bits")
    return address


def _clut_format(value: str) -> int:
    named = {"5650": 0, "5551": 1, "4444": 2, "8888": 3}
    if value.upper() in named:
        return named[value.upper()]
    try:
        result = int(value, 0)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("CLUT format must be 5650, 5551, 4444, 8888, or a format word") from exc
    if not 0 <= result <= 0xFFFFFF:
        raise argparse.ArgumentTypeError("CLUT format word must fit in 24 bits")
    return result


def _png_chunk(kind: bytes, payload: bytes) -> bytes:
    return (struct.pack(">I", len(payload)) + kind + payload +
            struct.pack(">I", zlib.crc32(kind + payload) & 0xFFFFFFFF))


def _write_rgba_png(path: Path, width: int, height: int, rgba: bytes) -> None:
    if width <= 0 or height <= 0 or len(rgba) != width * height * 4:
        raise ValueError("decoded RGBA dimensions do not match the pixel buffer")
    row_bytes = width * 4
    scanlines = b"".join(b"\0" + rgba[y * row_bytes:(y + 1) * row_bytes]
                         for y in range(height))
    payload = (b"\x89PNG\r\n\x1a\n" +
               _png_chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)) +
               _png_chunk(b"IDAT", zlib.compress(scanlines)) +
               _png_chunk(b"IEND", b""))
    path.write_bytes(payload)


def _build_vram_decoder(temp_dir: Path) -> Path:
    compiler = shutil.which("gcc")
    if compiler is None:
        raise ValueError("vram decoder requires GCC on PATH (UCRT64 GCC on Windows)")
    sources = [ROOT / "src" / "rt" / "ge.c", ROOT / "src" / "rt" / "ge_vram_cli.c"]
    executable = temp_dir / ("ge-vram-decoder.exe" if os.name == "nt" else "ge-vram-decoder")
    command = [
        compiler, "-std=c99", "-O2", "-flto", "-ffunction-sections", "-fdata-sections",
        "-DSR_GE_VRAM_DECODER_CLI", "-Isrc/rt", "-Isrc/core", "-Isrc/core/generated",
        "-Isrc/player", *map(str, sources),
        "-Wl,-dead_strip" if sys.platform == "darwin" else "-Wl,--gc-sections",
        "-lm", "-o", str(executable),
    ]
    built = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, check=False)
    if built.returncode:
        detail = (built.stderr or built.stdout).strip()
        raise ValueError(f"could not build the existing GE texture decoder: {detail}")
    return executable


def _decode_vram_surface(
    decoder: Path, image: Path, output: Path, *, addr: int, width: int,
    height: int, stride: int, format_code: int, swizzled: bool,
    clut_addr: int = 0, clut_format: int = 0, clut_file: Path | None = None,
) -> None:
    raw_output = output.with_suffix(".rgba")
    command = [
        str(decoder), str(image), hex(addr), str(width), str(height), str(stride),
        str(format_code), "1" if swizzled else "0", hex(clut_addr), str(clut_format),
        str(clut_file) if clut_file else "-", str(raw_output),
    ]
    decoded = subprocess.run(command, cwd=ROOT, capture_output=True, text=True, check=False)
    if decoded.returncode:
        raw_output.unlink(missing_ok=True)
        raise ValueError((decoded.stderr or decoded.stdout).strip() or
                         f"GE texture decoder exited {decoded.returncode}")
    try:
        rgba = raw_output.read_bytes()
        _write_rgba_png(output, width, height, rgba)
    finally:
        raw_output.unlink(missing_ok=True)


def cmd_vram(args: argparse.Namespace) -> int:
    try:
        if args.from_sidecar:
            if args.out_dir is None:
                raise ValueError("--from-sidecar requires --out-dir")
            _cmd_vram_sidecar(args.from_sidecar, args.out_dir)
        else:
            if not args.image or args.addr is None or not args.width or not args.height:
                raise ValueError("direct vram export requires IMAGE, --addr, --width, --height, and --output")
            if args.output is None:
                raise ValueError("direct vram export requires --output")
            if not args.stride:
                args.stride = args.width
            if args.format in ("CLUT4", "CLUT8", "CLUT16", "CLUT32") and args.clut_addr is None:
                raise ValueError("CLUT formats require --clut-addr")
            image = args.image.resolve(strict=True)
            if image.stat().st_size != _VRAM_SIZE:
                raise ValueError("input VRAM image must be exactly 2 MiB")
            if args.clut_addr is not None and args.clut_addr < _VRAM_BASE:
                raise ValueError("--clut-addr must be in the captured 2 MiB VRAM address range")
            args.output.parent.mkdir(parents=True, exist_ok=True)
            with tempfile.TemporaryDirectory(prefix="nk-vram-decoder-") as temporary:
                decoder = _build_vram_decoder(Path(temporary))
                _decode_vram_surface(
                    decoder, image, args.output, addr=args.addr, width=args.width,
                    height=args.height, stride=args.stride,
                    format_code=_VRAM_FORMATS[args.format], swizzled=args.swizzled,
                    clut_addr=args.clut_addr or 0, clut_format=args.clut_format,
                )
            print(f"VRAM_PNG status=PASS output={args.output}")
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"VRAM_PNG status=FAIL reason={exc}", file=sys.stderr)
        return 1
    return 0


def _sidecar_integer(value: object, label: str) -> int:
    """A sidecar integer field: an integer, or a string int() reads with its prefix (0x...).
    Anything else is a malformed sidecar (ValueError), never a TypeError traceback."""
    if isinstance(value, int) and not isinstance(value, bool):
        return value
    if isinstance(value, str):
        return int(value, 0)
    raise ValueError(f"sidecar {label} must be an integer or a numeric string")


def _cmd_vram_sidecar(sidecar_path: Path, output_dir: Path) -> None:
    sidecar_path = sidecar_path.resolve(strict=True)
    sidecar = json.loads(sidecar_path.read_text(encoding="utf-8"))
    if sidecar.get("schema") != "nakagawa-vram-dump-v1":
        raise ValueError("unsupported VRAM sidecar schema")
    vram_info = sidecar.get("vram", {})
    if vram_info.get("size_bytes") != _VRAM_SIZE:
        raise ValueError("sidecar does not describe an exact 2 MiB VRAM image")
    image_name = vram_info.get("image_file")
    if not isinstance(image_name, str) or Path(image_name).name != image_name:
        raise ValueError("sidecar image_file must be a basename next to the JSON file")
    image = (sidecar_path.parent / image_name).resolve(strict=True)
    if image.stat().st_size != _VRAM_SIZE:
        raise ValueError("sidecar VRAM image must be exactly 2 MiB")
    surfaces = sidecar.get("surfaces")
    if not isinstance(surfaces, list):
        raise ValueError("sidecar surfaces must be an array")
    output_dir.mkdir(parents=True, exist_ok=True)
    unavailable = [
        item for item in sidecar.get("texture_levels", [])
        if isinstance(item, dict) and item.get("in_vram") is False
    ]
    for item in unavailable:
        print(f"VRAM_SURFACE_UNAVAILABLE name=texture_level_{item.get('level')} "
              "reason=outside_snapshot", file=sys.stderr)
    clut = sidecar.get("clut", {})
    clut_data = clut.get("loaded_data_hex", "")
    clut_path = None
    with tempfile.TemporaryDirectory(prefix="nk-vram-decoder-") as temporary:
        temporary_path = Path(temporary)
        decoder = _build_vram_decoder(temporary_path)
        if clut_data:
            if not isinstance(clut_data, str) or len(clut_data) % 2 or len(clut_data) > 4096:
                raise ValueError("sidecar CLUT byte data is malformed or exceeds 2048 bytes")
            clut_path = temporary_path / "clut.bin"
            clut_path.write_bytes(bytes.fromhex(clut_data))
        exported = 0
        failed: list[str] = []
        for surface in surfaces:
            if not isinstance(surface, dict):
                raise ValueError("sidecar surface entry must be an object")
            name = surface.get("name")
            if not isinstance(name, str) or not re.fullmatch(r"[A-Za-z0-9_.-]{1,80}", name):
                raise ValueError("sidecar surface name is not a safe output basename")
            try:
                width = int(surface["width"])
                height = int(surface["height"])
                stride = int(surface["stride"])
                addr = int(surface["addr"], 0)
                format_code = int(surface["format_code"])
            except (KeyError, TypeError, ValueError) as exc:
                raise ValueError(f"sidecar surface {name!r} has invalid dimensions or format") from exc
            if format_code not in range(12) or not width or not height or width > 4096 or height > 4096:
                # The runtime lists texture levels from live GE state (a stale TEXSIZE
                # nibble gives a width up to 32768), so one such level is unavailable, like
                # a surface the decoder rejects; it does not abandon the surfaces after it.
                print(f"VRAM_SURFACE_UNAVAILABLE name={name} reason=unsupported_dimensions "
                      f"format_code={format_code} width={width} height={height}",
                      file=sys.stderr)
                failed.append(name)
                continue
            output = output_dir / f"{name}.png"
            if surface.get("kind") == "palette" and surface.get("data_hex"):
                if not isinstance(surface["data_hex"], str):
                    raise ValueError(f"sidecar palette {name!r} data_hex must be a hex string")
                palette_bytes = bytes.fromhex(surface["data_hex"])
                if len(palette_bytes) > _VRAM_SIZE:
                    raise ValueError("sidecar palette exceeds the captured VRAM size")
                palette_image = temporary_path / f"{name}-palette.bin"
                palette_image.write_bytes(palette_bytes + bytes(_VRAM_SIZE - len(palette_bytes)))
                image_for_surface = palette_image
                addr = _VRAM_BASE
            else:
                image_for_surface = image
            try:
                _decode_vram_surface(
                    decoder, image_for_surface, output, addr=addr, width=width,
                    height=height, stride=stride, format_code=format_code,
                    swizzled=bool(surface.get("swizzled", False)),
                    clut_addr=(_sidecar_integer(clut.get("addr", "0"), "clut.addr")
                               if clut_path is None else 0),
                    clut_format=_sidecar_integer(
                        clut.get("format_word", clut.get("format_code", 0)), "clut.format_word"
                    ),
                    clut_file=clut_path if format_code in (4, 5, 6, 7) else None,
                )
            except ValueError as exc:
                # One surface the decoder rejects (an extent that leaves the captured
                # span, say) must not abandon the surfaces after it -- the display
                # framebuffer is the one these diagnostics exist for.
                detail = " ".join(str(exc).split())[:160]
                print(f"VRAM_SURFACE_UNAVAILABLE name={name} reason=decoder_rejected "
                      f"detail={detail!r}", file=sys.stderr)
                failed.append(name)
                continue
            exported += 1
            print(f"VRAM_PNG status=PASS surface={name} output={output}")
        if failed:
            print(f"VRAM_EXPORT_PARTIAL exported={exported} unavailable={len(failed)}",
                  file=sys.stderr)
        if surfaces and not exported:
            raise ValueError("no sidecar surface could be decoded")


class PackageBuildError(ValueError):
    """A named, fail-closed package build refusal.

    ``status`` is the exit status the command keeps for the refusal: 1 for the
    CLI's own refusals, and the planner's status when the planner refused first.
    """

    def __init__(self, message: str, *, status: int = 1):
        super().__init__(message)
        self.status = status


class ExperimentalProfileBuildError(PackageBuildError):
    """A package-build refusal with a player-safe sentence and local detail."""

    def __init__(self, code: str, issue: int, message: str, detail: str):
        self.user_message = message
        self.detail = f"{code} (#{issue}, in the works): {detail}"
        super().__init__(self.detail)


def default_user_data_root() -> Path:
    try:
        returned: Path = default_data_root()
        return returned
    except PrerequisiteFetchError as exc:
        raise PackageBuildError(str(exc)) from exc


def _user_data_root(value: Path | None, what: str = "Package outputs") -> Path:
    root = (value or default_user_data_root()).expanduser().resolve(strict=False)
    if ROOT == root or ROOT in root.parents:
        raise PackageBuildError(f"{what} must stay in per-user data, outside the repository.")
    return root


def _require_child(root: Path, child: Path, label: str) -> Path:
    # The child resolves to its long spelling; resolve the root the same way, or a root given as a
    # short (8.3) or linked path is never a parent of the child it holds.
    resolved = child.resolve(strict=False)
    try:
        resolved.relative_to(root.resolve(strict=False))
    except ValueError as exc:
        raise PackageBuildError(f"{label} escaped the per-user data directory.") from exc
    return resolved


def _run_codegen_step(command, *, cwd, env, log_path: Path) -> int:
    """Run one codegen step and keep its output in a private log, so a failure always
    has its cause on disk. Returns the exit code."""
    completed = subprocess.run(
        command, cwd=cwd, env=env, capture_output=True,
        encoding="utf-8", errors="replace", check=False,
    )
    text = (
        f"exit {completed.returncode}\n"
        f"--- stdout ---\n{completed.stdout}"
        f"\n--- stderr ---\n{completed.stderr}\n"
    )
    _write_private_file(log_path, text.encode("utf-8", errors="replace"))
    return completed.returncode


def _write_private_file(path: Path, data: bytes) -> None:
    path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    temporary_path: Path | None = None
    try:
        with tempfile.NamedTemporaryFile(
            mode="wb", prefix=f".{path.name}.", suffix=".tmp", dir=path.parent, delete=False
        ) as stream:
            temporary_path = Path(stream.name)
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        if os.name != "nt":
            temporary_path.chmod(0o600)
        os.replace(temporary_path, path)
        temporary_path = None
    finally:
        if temporary_path is not None:
            try:
                temporary_path.unlink()
            except FileNotFoundError:
                pass


def _iso_extent_blocks(stream, file_size: int, lba: int, size: int):
    """Yield one ISO file extent in 64 KiB blocks.

    _read_iso_extent refuses a span outside the image and a short read
    (IsoInspectionError), so every block is complete.
    """
    offset = 0
    while offset < size:
        count = min(64 * 1024, size - offset)
        yield _read_iso_extent(stream, file_size, lba, size, offset, count)
        offset += count


def _extract_iso_executable(iso_path: Path, selected: str, destination: Path) -> str:
    if selected not in {"EBOOT.BIN", "BOOT.BIN"}:
        raise PackageBuildError(f"Unsupported selected executable {selected!r}; broader ISO-to-Play support is in the works.")
    member = ("PSP_GAME", "SYSDIR", selected)
    # A failed extraction (a short or out-of-bounds read, a full disk) must not leave a
    # partial copy of the game executable behind in the package cache.
    temporary = destination.with_name(destination.name + ".tmp")
    try:
        file_size = iso_path.stat().st_size
        with iso_path.open("rb") as source:
            extent = _lookup_iso_file(source, file_size, member)
            if extent is None:
                raise PackageBuildError(f"Selected executable {selected} is not reachable in the ISO directory tree.")
            lba, size = extent
            if size <= 0 or size > MAX_EXECUTABLE_BYTES:
                raise PackageBuildError("Selected executable exceeds the supported extraction bound.")
            destination.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
            digest = hashlib.sha256()
            with temporary.open("wb") as output:
                for block in _iso_extent_blocks(source, file_size, lba, size):
                    output.write(block)
                    digest.update(block)
                output.flush()
                os.fsync(output.fileno())
            if os.name != "nt":
                temporary.chmod(0o600)
            os.replace(temporary, destination)
            return digest.hexdigest()
    except IsoInspectionError as exc:
        raise PackageBuildError(f"Selected executable could not be read as a supported plaintext ELF; broader ISO-to-Play support is in the works: {exc}") from exc
    except OSError as exc:
        raise PackageBuildError(f"Could not extract the selected executable to the private cache: {exc}") from exc
    finally:
        # Already moved into place on success; any other exit removes the partial copy.
        with contextlib.suppress(OSError):
            temporary.unlink(missing_ok=True)


def _hash_iso_member(iso_path: Path, member: tuple[str, ...]) -> str | None:
    """Hash one bounded ISO member without copying its contents into memory."""
    try:
        file_size = iso_path.stat().st_size
        with iso_path.open("rb") as source:
            extent = _lookup_iso_file(source, file_size, member)
            if extent is None:
                return None
            lba, size = extent
            if size <= 0 or size > MAX_EXECUTABLE_BYTES:
                raise PackageBuildError("A source-media identity member exceeds the supported size bound.")
            digest = hashlib.sha256()
            for block in _iso_extent_blocks(source, file_size, lba, size):
                digest.update(block)
            return digest.hexdigest()
    except IsoInspectionError as exc:
        raise PackageBuildError(f"Source-media identity member could not be read: {exc}") from exc
    except OSError as exc:
        raise PackageBuildError(f"Could not read the source media for title identity: {exc}") from exc


def _source_iso_guest_components(guest_path: object) -> tuple[str, ...] | None:
    if not isinstance(guest_path, str) or ":" not in guest_path:
        return None
    device, relative = guest_path.split(":", 1)
    if relative.startswith("/"):
        relative = relative[1:]
    components = relative.split("/")
    if not relative or any(not component for component in components):
        raise PackageBuildError(
            "Guest module path contains an empty component."
        )
    if device.casefold() not in {"disc0", "umd0"} or \
            components[0].casefold() != "psp_game":
        return None
    return tuple(components)


def _source_media_identity(iso_path: Path, selected: str,
                           manifest: dict) -> dict:
    executable_path = f"PSP_GAME/SYSDIR/{selected}"
    executable_hash = _hash_iso_member(
        iso_path, ("PSP_GAME", "SYSDIR", selected)
    )
    if executable_hash is None:
        raise PackageBuildError(
            f"Selected executable {selected} is not reachable in the source ISO."
        )

    source_modules = []
    required_modules = []
    for module in manifest.get("modules", []):
        if not isinstance(module, dict):
            raise PackageBuildError("A guest-prx manifest record is invalid.")
        if module.get("role") != "guest-prx" or not module.get("required", False):
            continue
        name = module.get("name")
        if not isinstance(name, str) or not name:
            raise PackageBuildError(
                "A required guest-prx manifest record is missing its name."
            )
        required_modules.append((name, module))

    for name, module in sorted(required_modules, key=lambda item: item[0]):
        members = []
        guest_components = _source_iso_guest_components(module.get("guest_path"))
        if guest_components:
            members.append(guest_components)
        members.extend((
            ("PSP_GAME", "SYSDIR", name),
            ("PSP_GAME", "SYSDIR", "PRX", name),
            ("PSP_GAME", "USRDIR", name),
            ("PSP_GAME", "USRDIR", "PRX", name),
        ))
        for member in dict.fromkeys(members):
            digest = _hash_iso_member(iso_path, member)
            if digest is None:
                continue
            source_modules.append({
                "name": name,
                "path": "/".join(member),
                "sha256": digest,
            })
            break

    return {
        "executable": {"path": executable_path, "sha256": executable_hash},
        "modules": source_modules,
    }


def _unusable_elf_module_reason(stream, file_size: int, entry: IsoDirectoryEntry) -> str:
    """Name the shared PSP layout rule an ELF32/MIPS module candidate breaks.

    (An ELF type 0xFFA8 overlay never gets here: discovery takes it as a code overlay.)"""
    rule = _elf32_mips_iso_violation(
        stream, file_size, entry.lba, entry.size, module=True
    )
    return f"its ELF32/MIPS image breaks the PSP layout rule {rule or 'unknown'}"


def _pbp_container_sections(header: bytes, size: int) -> bool:
    """Whether a file starts with a well-formed PBP header: magic, then eight section
    offsets from the 40-byte header to the file end, in order."""
    if len(header) < 40 or header[:4] != b"\0PBP":
        return False
    offsets = struct.unpack_from("<8I", header, 8)
    return offsets[0] == 40 and all(
        low <= high for low, high in zip(offsets, offsets[1:] + (size,), strict=False)
    )


def _unready_module_lines(candidates: list[dict]) -> list[str]:
    """One named line per candidate that prevents the import from starting."""
    return [
        f"MODULE {candidate['name']}: not ready "
        f"({candidate.get('reason') or candidate['kind']})"
        for candidate in candidates
    ]


def _discover_iso_module_candidates(iso_path: Path, selected: str) -> list[dict]:
    """Find bounded ELF/PRX candidates below the title's module roots."""
    file_size = iso_path.stat().st_size
    candidates: list[dict] = []
    selected_name = Path(selected).name.casefold()
    walked = list(walk_disc_module_entries(iso_path))
    # A module is identified by its disc path; its host name keys its copies in the
    # per-title folders and stays unique however many disc folders share a file name.
    host_names = disc_module_host_names(walked)
    for directory, entry in walked:
        host_name = host_names[directory + (entry.name,)]
        # A code overlay is found by its header whatever its name: the MWo3 magic, or an
        # ELF type 0xFFA8 image (analyze.check_code_overlay). Any other file that is not a
        # .prx or .elf is no candidate.
        overlay = _iso_code_overlay_candidate(
            iso_path, file_size, directory, entry, host_name
        )
        if overlay is not None:
            candidates.append(overlay)
            continue
        if Path(entry.name).suffix.casefold() not in {".prx", ".elf"}:
            # Any other file is a candidate when it is a plain PRX by its header: the
            # loader reads a module's header, never its name.
            if _disc_file_may_hold_modules(directory, entry, selected_name):
                renamed = _iso_renamed_module_candidate(
                    iso_path, file_size, directory, entry, host_name
                )
                if renamed is not None:
                    candidates.append(renamed)
            continue
        if entry.name.casefold() in {selected_name, "boot.bin", "eboot.old"}:
            continue
        reason: str | None = None
        if not _disc_module_name_ok(host_name):
            kind = "unsupported"
            reason = "its file name is not a supported module name"
        elif not _disc_member_is_ascii(directory):
            kind = "unsupported"
            reason = "its disc folder name is not ASCII, so its disc path has no manifest spelling"
        elif entry.multi_extent or entry.size <= 0 or entry.size > MAX_GUEST_MODULE_BYTES:
            kind = "unsupported"
            reason = "it is multi-extent, empty, or larger than the module size limit"
        else:
            header_size = min(entry.size, 0x64)
            with iso_path.open("rb") as stream:
                header = _read_iso_extent(
                    stream, file_size, entry.lba, entry.size, 0, header_size
                )
                if header.startswith(b"\x7fELF"):
                    if not _elf32_mips_usable(
                        stream, file_size, entry.lba, entry.size, module=True
                    ):
                        kind = "unsupported"
                        reason = _unusable_elf_module_reason(stream, file_size, entry)
                    else:
                        module_bytes = _read_iso_extent(
                            stream, file_size, entry.lba, entry.size, 0, entry.size
                        )
                        if len(module_bytes) != entry.size:
                            kind = "unsupported"
                            reason = "its image could not be read in full"
                        elif _has_cfw_or_kernel_only_imports(module_bytes):
                            continue
                        else:
                            kind = "plain-elf"
                elif header.startswith(b"~SCE"):
                    kind = "encrypted-prx"
                elif header.startswith(b"~PSP"):
                    if _encrypted_prx_header_supported(header):
                        kind = "encrypted-prx"
                    elif _psp_container_kernel_mode(header):
                        kind = "kernel-container"
                        reason = ("a kernel-mode module in an encrypted container the "
                                  "boundary does not open")
                    else:
                        kind = "unsupported"
                        reason = "its encrypted-container header is not one the boundary supports"
                elif _pbp_container_sections(header, entry.size):
                    # A PBP holds an executable image for LoadExec or the game-sharing
                    # utility, which reads the file itself; the kernel's module loader
                    # does not take a PBP, so it is never a module this title loads.
                    kind = "pbp-container"
                    reason = ("a PBP executable container (an EBOOT image for LoadExec or "
                              "game sharing), not a module the kernel's module loader takes")
                else:
                    kind = "unsupported"
                    reason = "its header is neither ELF32/MIPS, ~SCE nor ~PSP"
        candidates.append({
            "name": host_name,
            "directory": directory,
            "entry": entry,
            "kind": kind,
            "reason": reason,
        })
        if len(candidates) > MAX_GUEST_MODULES:
            raise PackageBuildError(
                f"DISC_MODULE_CANDIDATE_LIMIT: ISO contains more than "
                f"{MAX_GUEST_MODULES} guest-module candidates; larger "
                "module sets aren't supported yet."
            )

    candidates.extend(_iso_embedded_module_candidates(iso_path, file_size, walked, selected_name))
    if len(candidates) > MAX_GUEST_MODULES:
        raise PackageBuildError(
            f"DISC_MODULE_CANDIDATE_LIMIT: ISO contains more than "
            f"{MAX_GUEST_MODULES} guest-module candidates; larger "
            "module sets aren't supported yet."
        )

    names: dict[str, str] = {}
    for candidate in candidates:
        folded = candidate["name"].casefold()
        member_path = _candidate_member_path(candidate)
        if folded in names:
            # Only a path-qualified name equal to another file's own name (or a
            # 32-bit hash collision) gets here: the copies would share one file.
            raise PackageBuildError(
                "DUPLICATE_DISC_MODULE_BASENAME: module host name "
                f"{candidate['name']!r} stands for both {names[folded]} and "
                f"{member_path}; their copies would share one file in the per-title folder."
            )
        names[folded] = member_path
    staged_size = sum(
        candidate["entry"].size for candidate in candidates
        if candidate["kind"] in _PLAIN_CANDIDATE_KINDS
    )
    if staged_size > MAX_GUEST_MODULE_SET_BYTES:
        raise PackageBuildError("Guest-module inputs exceed the supported aggregate size.")
    return candidates


#: The ELF type of a relocatable PSP module.
_PSP_PRX_ELF_TYPE = 0xFFA0
_ISO_SECTOR_BYTES = 2048
#: How much of a disc file one read of the sector scan takes.
_SECTOR_SCAN_BYTES = 8 * 1024 * 1024
#: How many times a disc file's own size the PRX images found inside it may total. Images
#: that do not overlap total less than the file; twice its size leaves room for a module
#: that carries another one inside it.
_EMBEDDED_CLAIM_FACTOR = 2
_SECTOR_EXTENT_RE = re.compile(r"(?:disc0|umd0):/sce_lbn0x([0-9a-f]+)_size0x([0-9a-f]+)")

#: Candidate kinds whose disc bytes are used as they are: a plain module or a code overlay.
_PLAIN_CANDIDATE_KINDS = frozenset({"plain-elf", "code-overlay"})


def _candidate_member_path(candidate: dict) -> str:
    """A discovered candidate's disc path (its identity), '/'-joined."""
    return "/".join(candidate["directory"] + (candidate["entry"].name,))


def _disc_member_is_ascii(components: tuple[str, ...]) -> bool:
    """Whether every component of a disc path is ASCII (the manifest spells it as text)."""
    return all(component.isascii() for component in components)


def _iso_code_overlay_candidate(iso_path: Path, file_size: int, directory: tuple[str, ...],
                                entry: IsoDirectoryEntry,
                                host_name: str | None = None) -> dict | None:
    """The candidate for a code overlay among a title's other disc files, else None.

    A game reads a code overlay into memory itself and announces it with an
    instruction-cache invalidate, where the runtime binds its translation; the build
    translates it like a runtime-placed module. A file that carries the magic but whose
    header is malformed is a named unsupported candidate."""
    if entry.multi_extent or entry.size < 4 or entry.size > MAX_GUEST_MODULE_BYTES:
        return None
    with iso_path.open("rb") as stream:
        head = _read_iso_extent(stream, file_size, entry.lba, entry.size, 0, min(entry.size, 18))
        if not is_code_overlay(head):
            return None
        data = _read_iso_extent(stream, file_size, entry.lba, entry.size, 0, entry.size)
    name = host_name or entry.name
    kind, reason = "code-overlay", None
    if not _disc_module_name_ok(name):
        kind, reason = "unsupported", "its file name is not a supported module name"
    elif not _disc_member_is_ascii(directory):
        kind, reason = ("unsupported", "its disc folder name is not ASCII, so its disc path "
                        "has no manifest spelling")
    else:
        try:
            check_code_overlay(data)
        except ValueError as exc:
            kind, reason = "unsupported", f"its code-overlay header is malformed ({exc})"
    return {"name": name, "directory": directory, "entry": entry,
            "kind": kind, "reason": reason}


def _disc_file_may_hold_modules(directory: tuple[str, ...], entry: IsoDirectoryEntry,
                                selected_name: str) -> bool:
    """Whether a file with no module suffix can hold a game module: not an executable,
    and not part of the firmware updater a disc carries, which is never opened."""
    return entry.name.casefold() not in _EXECUTABLE_FILENAMES | {selected_name} and \
        tuple(part.casefold() for part in directory[:3]) != ("psp_game", "sysdir", "update")


def _found_prx_is_translatable(module_bytes: bytes) -> bool:
    """Whether a PRX found by its bytes alone can be declared: anything else stays file
    data, since nothing says the game loads it and a declared module's refusal stops
    the build."""
    try:
        return not _has_cfw_or_kernel_only_imports(module_bytes) and \
            not read_guest_module_interface("found module", module_bytes).requires_kernel
    except IsoInspectionError:
        return False


def _iso_renamed_module_candidate(iso_path: Path, file_size: int, directory: tuple[str, ...],
                                  entry: IsoDirectoryEntry, host_name: str) -> dict | None:
    """The candidate for a plain PRX under any other file name, else None.

    The kernel's module loader reads a file's header and never its name, so a game may
    keep its code in plain PRXs named like data (a menu in ``menu.bin``). Only a usable
    relocatable MIPS module counts: every other file was never a candidate, so it stays
    unnamed here instead of stopping the build."""
    if entry.multi_extent or entry.size <= 0 or entry.size > MAX_GUEST_MODULE_BYTES or \
            not _disc_module_name_ok(host_name) or not _disc_member_is_ascii(directory):
        return None
    with iso_path.open("rb") as stream:
        header = _read_iso_extent(stream, file_size, entry.lba, entry.size, 0,
                                  min(entry.size, 0x14))
        if len(header) < 0x14 or not header.startswith(b"\x7fELF") or \
                struct.unpack_from("<H", header, 0x10)[0] != _PSP_PRX_ELF_TYPE or \
                not _elf32_mips_usable(stream, file_size, entry.lba, entry.size, module=True):
            return None
        module_bytes = _read_iso_extent(stream, file_size, entry.lba, entry.size, 0, entry.size)
    if not _found_prx_is_translatable(module_bytes):
        return None
    return {"name": host_name, "directory": directory, "entry": entry,
            "kind": "plain-elf", "reason": None}


def _sector_extent_guest_path(lba: int, size: int) -> str:
    """The raw-extent spelling a game loads a sector range by (src/rt/iso_public.c)."""
    return f"disc0:/sce_lbn0x{lba:x}_size0x{size:x}"


def _guest_sector_extent(guest_path: object) -> tuple[int, int] | None:
    """The (LBA, size) a raw-extent guest path names, else None."""
    match = _SECTOR_EXTENT_RE.fullmatch(guest_path) if isinstance(guest_path, str) else None
    return (int(match[1], 16), int(match[2], 16)) if match else None


def _embedded_prx_claim(stream, file_size: int, lba: int, room: int) -> int | None:
    """The image size the PRX header at sector ``lba`` claims, else None.

    An ELF's section table is its last part, so where it ends is where the module ends;
    that is the size a game passes when it loads the module by its extent."""
    if room < 0x34:
        return None
    header = _read_iso_extent(stream, file_size, lba, room, 0, 0x34)
    if struct.unpack_from("<H", header, 0x10)[0] != _PSP_PRX_ELF_TYPE:
        return None
    section_table = struct.unpack_from("<I", header, 0x20)[0]
    entry_size, count = struct.unpack_from("<HH", header, 0x2E)
    size: int = section_table + entry_size * count
    if not count or size > min(room, MAX_GUEST_MODULE_BYTES):
        return None
    return size


def _embedded_prx_is_module(stream, file_size: int, lba: int, size: int) -> bool:
    """Whether the ``size`` bytes at sector ``lba`` are a plain PRX the build can declare.

    A range that only looks like a PRX fails one of these checks and stays what it was:
    file data. Both checks read the image, so the caller bounds how much is claimed."""
    if not _elf32_mips_usable(stream, file_size, lba, size, module=True):
        return False
    module_bytes = _read_iso_extent(stream, file_size, lba, size, 0, size)
    return _found_prx_is_translatable(module_bytes)


def _iso_embedded_module_candidates(
    iso_path: Path, file_size: int,
    walked: list[tuple[tuple[str, ...], IsoDirectoryEntry]], selected_name: str,
) -> list[dict]:
    """Plain PRXs packed inside a larger disc file, found by scanning its sectors.

    A game can keep its code in one archive and load each module by the disc sectors it
    occupies (``disc0:/sce_lbn0x<LBN>_size0x<SIZE>``), so no file name leads to it. The
    runtime has only what the build translated, and such a load is by extent, which is
    what a module is declared under here. A file's first sector is left out: there it
    is the file itself, which _iso_renamed_module_candidate decides.

    Each claimed image is read in full, and a header can claim everything up to the end
    of its file, so the images one file's headers claim are added up: past
    _EMBEDDED_CLAIM_FACTOR times the file's size the file is refused by name, before the
    next image is read."""
    candidates: list[dict] = []
    seen: set[int] = set()
    with iso_path.open("rb") as stream:
        for directory, entry in walked:
            if Path(entry.name).suffix.casefold() in _MODULE_SUFFIXES or entry.multi_extent or \
                    entry.size < 2 * _ISO_SECTOR_BYTES or \
                    not _disc_file_may_hold_modules(directory, entry, selected_name):
                continue
            claimed = 0
            for offset in range(0, entry.size, _SECTOR_SCAN_BYTES):
                # Each read overlaps the next by the magic, so none is cut in two.
                block = _read_iso_extent(
                    stream, file_size, entry.lba, entry.size, offset,
                    min(_SECTOR_SCAN_BYTES + 4, entry.size - offset),
                )
                position = block.find(b"\x7fELF")
                while 0 <= position < _SECTOR_SCAN_BYTES:
                    start = offset + position
                    lba = entry.lba + start // _ISO_SECTOR_BYTES
                    if start and not start % _ISO_SECTOR_BYTES and lba not in seen:
                        seen.add(lba)
                        size = _embedded_prx_claim(stream, file_size, lba, entry.size - start)
                        claimed += size or 0
                        if claimed > _EMBEDDED_CLAIM_FACTOR * entry.size:
                            raise PackageBuildError(
                                "DISC_MODULE_EMBEDDED_OVERLAP: PRX headers inside disc file "
                                f"{'/'.join(directory + (entry.name,))} claim images that total "
                                f"more than {_EMBEDDED_CLAIM_FACTOR} times its {entry.size} "
                                "bytes, so they overlap; such a file isn't supported yet."
                            )
                        if size is not None and \
                                _embedded_prx_is_module(stream, file_size, lba, size):
                            extent = _sector_extent_guest_path(lba, size).split("/", 1)[1]
                            candidates.append({
                                "name": f"{extent}.prx", "directory": (),
                                "entry": IsoDirectoryEntry(extent, lba, size, False, False),
                                "kind": "plain-elf", "reason": None,
                            })
                    position = block.find(b"\x7fELF", position + 1)
    return candidates


def _encrypted_prx_header_supported(header: bytes) -> bool:
    """The ``~PSP`` shape the decryption step takes (iso_inspect, shared rule)."""
    returned: bool = _prx_container_header_supported(header)
    return returned


def _psp_container_kernel_mode(header: bytes) -> bool:
    """Whether a ~PSP container's plaintext header declares a kernel-mode module.

    The container header repeats SceModuleInfo's attribute (offset 4) in the clear,
    so the kernel-mode bit is known without opening the container.
    """
    return len(header) >= 6 and bool(
        struct.unpack_from("<H", header, 4)[0] & PSP_MODULE_ATTR_KERNEL
    )


def _stage_iso_modules(
    iso_path: Path, user_root: Path, disc_id: str, candidates: list[dict]
) -> Path:
    profile_dir = _require_child(
        user_root, user_root / "experimental" / disc_id, "Experimental profile directory"
    )
    profile_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    module_dir = Path(tempfile.mkdtemp(prefix="module-stage-", dir=profile_dir))
    try:
        _copy_plain_iso_modules(iso_path, user_root, module_dir, candidates)
    except BaseException:
        # A partial copy of the title's modules is not left in the profile folder.
        _remove_module_stage(module_dir)
        raise
    return module_dir


def _remove_module_stage(module_dir: Path) -> None:
    """Remove a folder _stage_iso_modules made, and say so when it stays."""
    try:
        shutil.rmtree(module_dir)
    except FileNotFoundError:
        pass
    except OSError as exc:
        print(f"warning: the staged copies of the game's modules could not be removed: {exc}",
              file=sys.stderr)


def _copy_plain_iso_modules(
    iso_path: Path, user_root: Path, module_dir: Path, candidates: list[dict]
) -> None:
    file_size = iso_path.stat().st_size
    with iso_path.open("rb") as source:
        for candidate in candidates:
            if candidate["kind"] not in _PLAIN_CANDIDATE_KINDS:
                continue
            entry: IsoDirectoryEntry = candidate["entry"]
            destination = _require_child(
                user_root, module_dir / candidate["name"], "Guest module output"
            )
            temporary = destination.with_name(destination.name + ".tmp")
            try:
                with temporary.open("wb") as output:
                    for block in _iso_extent_blocks(source, file_size, entry.lba, entry.size):
                        output.write(block)
                    output.flush()
                    os.fsync(output.fileno())
                if os.name != "nt":
                    temporary.chmod(0o600)
                os.replace(temporary, destination)
            except (OSError, IsoInspectionError):
                temporary.unlink(missing_ok=True)
                raise


class ExperimentalModuleIntakeError(PackageBuildError):
    """A named refusal while declaring an experimental title's own disc modules.

    ``lines`` are the per-module lines a caller prints; ``log_lines`` the lines it
    keeps in its private module-layout log.
    """

    def __init__(self, boundary_code: str, detail: str, *,
                 lines: tuple[str, ...] = (), log_lines: tuple[str, ...] = ()):
        self.boundary_code = boundary_code
        self.lines = lines
        self.log_lines = log_lines
        super().__init__(f"{boundary_code}: {detail}")


def _disc_module_name_ok(name: str) -> bool:
    """Whether a disc file name may name a file in the per-title folder.

    Checked as a string before any path is formed: an ISO 9660 name may be an
    absolute or UNC path, and joining one replaces the folder it was joined to.
    """
    return (title_manifest.FILENAME_RE.fullmatch(name) is not None
            and not name.endswith(".")
            and name.split(".", 1)[0].upper() not in title_manifest.WINDOWS_RESERVED)


def _declare_experimental_disc_modules(
    iso_path: Path, user_root: Path, disc_id: str, candidates: list[dict],
    selected_elf: Path, module_report: dict,
) -> tuple[list[dict], list[dict], Path | None]:
    """Plan the guest modules an experimental title loads from its own disc (#308).

    Every candidate must resolve to a plain module: a valid plain copy in the
    per-title decrypted folder wins (the player's disc check decrypts the disc's
    own there, #295); otherwise an already plain disc copy is used. A kernel-mode
    module in a container the boundary cannot open is left out by name (deferred),
    because the runtime never runs kernel-mode code, and so is a PBP container named
    like a module, which the kernel's module loader never takes. Anything else stops
    by name. The plain copies are staged in a private folder under
    ``experimental/<DISC_ID>`` and planned by plan_guest_module_layout, which
    declares each module that runs as translated guest code as runtime-placed and
    leaves out the ones the runtime serves completely.

    Returns (declared modules, deferred items, staged folder); the folder is None
    when no candidate needed staging.
    """
    title_folder = decrypted_module_dir(user_root, disc_id)
    module_sources: list[tuple[dict, str, Path | None]] = []
    unready: list[dict] = []
    kernel_left_out: list[dict] = []
    for candidate in candidates:
        folder_copy = None
        if title_folder is not None and _disc_module_name_ok(candidate["name"]):
            candidate_file = title_folder / candidate["name"]
            if candidate_file.is_file() and \
                    _classify_decrypted_elf_file(candidate_file, module=True) == "PLAIN_MIPS_ELF32":
                folder_copy = candidate_file
        if folder_copy is not None:
            module_sources.append((candidate, "folder", folder_copy))
        elif candidate["kind"] in _PLAIN_CANDIDATE_KINDS:
            module_sources.append((candidate, "iso", None))
        elif candidate["kind"] == "pbp-container":
            # Left out by name like the kernel container below: the title never loads
            # it through sceKernelLoadModule, so nothing is translated for it.
            kernel_left_out.append({"name": candidate["name"], "reason": candidate["reason"]})
        elif candidate["kind"] == "kernel-container":
            # The runtime never runs PSP kernel-mode code (plan_guest_module_layout
            # leaves a decrypted kernel-mode module out too), so a container that
            # cannot be opened is left out by name rather than stopping the build.
            # The game's load of it gets the record the host serves, and a call into
            # one of its functions fails closed at the call as a named NID.
            kernel_left_out.append({
                "name": candidate["name"],
                "reason": "kernel-mode module in an encrypted container the boundary "
                          "does not open; the runtime does not run kernel-mode code",
            })
        else:
            unready.append(candidate)
    # CFW patch modules stay excluded, whichever copy supplies them.
    module_sources = [
        (candidate, source, folder_copy)
        for candidate, source, folder_copy in module_sources
        if source != "folder" or not _has_cfw_or_kernel_only_imports(
            folder_copy.read_bytes() if folder_copy is not None else b""
        )
    ]
    encrypted = [candidate for candidate in unready if candidate["kind"] == "encrypted-prx"]
    if encrypted:
        lines = []
        for candidate in encrypted:
            detail = next(
                (result["detail"] for result in module_report.get("results", [])
                 if result["name"] == candidate["name"] and result.get("detail")),
                "the module is still encrypted",
            )
            lines.append(f"MODULE {candidate['name']}: not ready ({detail})")
        raise ExperimentalModuleIntakeError(
            "GUEST_MODULE_DECRYPTION_REQUIRED",
            "; ".join(lines), lines=tuple(lines),
        )
    if unready:
        unready_lines = tuple(_unready_module_lines(unready))
        raise ExperimentalModuleIntakeError(
            "GUEST_MODULE_FORMAT_UNSUPPORTED", "; ".join(unready_lines),
            lines=unready_lines, log_lines=unready_lines,
        )
    if not module_sources:
        return [], kernel_left_out, None
    try:
        module_dir = _stage_iso_modules(
            iso_path, user_root, disc_id,
            [candidate for candidate, source, _copy in module_sources if source == "iso"],
        )
    except (OSError, IsoInspectionError, PackageBuildError) as exc:
        raise ExperimentalModuleIntakeError("GUEST_MODULE_STAGE_FAILED", str(exc)) from exc
    # From here every failure removes the staged folder before it stops by name.
    try:
        for candidate, source, folder_copy in module_sources:
            if source == "folder" and folder_copy is not None:
                _write_private_file(module_dir / candidate["name"], folder_copy.read_bytes())
    except BaseException as exc:
        _remove_module_stage(module_dir)
        if isinstance(exc, (OSError, PackageBuildError)):
            raise ExperimentalModuleIntakeError("GUEST_MODULE_STAGE_FAILED", str(exc)) from exc
        raise
    try:
        module_inputs = [
            (
                candidate["name"],
                module_dir / candidate["name"],
                "disc0:/" + _candidate_member_path(candidate),
            )
            for candidate, _source, _folder_copy in module_sources
        ]
        bindings, deferred = plan_guest_module_layout(selected_elf, module_inputs)
        deferred = kernel_left_out + deferred
    except BaseException as exc:
        _remove_module_stage(module_dir)
        if not isinstance(exc, (IsoInspectionError, OSError)):
            raise
        boundary_code = (
            getattr(exc, "boundary_code", None)
            or "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE"
        )
        raise ExperimentalModuleIntakeError(
            boundary_code, str(exc), log_lines=(f"{boundary_code}: {exc}",),
        ) from exc
    return bindings, deferred, module_dir


#: The player-safe sentence for each named stop of the experimental module intake.
_EXPERIMENTAL_MODULE_SENTENCES = {
    "GUEST_MODULE_DISCOVERY_FAILED":
        "Nakagawa couldn't list the game's own program files on this disc; this disc "
        "layout isn't supported yet.",
    "GUEST_MODULE_DECRYPTION_REQUIRED":
        "One of the game's own program files on the disc is still encrypted. Check the "
        "disc again so Nakagawa can decrypt it from your copy, then build again.",
    "GUEST_MODULE_STAGE_FAILED":
        "The game's own program files couldn't be copied for the build. Check the free "
        "space in your user data folder, then build again.",
}
_EXPERIMENTAL_MODULE_UNSUPPORTED_SENTENCE = (
    "One of the game's own program files on the disc isn't in a form this version of "
    "Nakagawa can build yet."
)


def _experimental_build_modules(
    iso_path: Path, user_root: Path, disc_id: str, selected: str,
    selected_elf: Path, profile_path: Path, preflight: dict,
) -> dict:
    """Declare an experimental title's own disc modules for the player's build.

    The player's build route takes the same module intake as ``bringup``: the disc's
    modules become runtime-placed guest modules in the experimental profile, so the
    build translates them and the runtime runs their module_start when the game
    loads them (a disc libfont included, #299). Returns the profile's manifest.
    """
    try:
        candidates = _discover_iso_module_candidates(iso_path, selected)
        bindings, deferred, staged = _declare_experimental_disc_modules(
            iso_path, user_root, disc_id, candidates, selected_elf,
            preflight.get("module_decryption") or {},
        )
    except ExperimentalModuleIntakeError as exc:
        raise ExperimentalProfileBuildError(
            exc.boundary_code, 308,
            _EXPERIMENTAL_MODULE_SENTENCES.get(
                exc.boundary_code, _EXPERIMENTAL_MODULE_UNSUPPORTED_SENTENCE),
            str(exc),
        ) from exc
    except (OSError, IsoInspectionError, PackageBuildError) as exc:
        raise ExperimentalProfileBuildError(
            "GUEST_MODULE_DISCOVERY_FAILED", 308,
            _EXPERIMENTAL_MODULE_SENTENCES["GUEST_MODULE_DISCOVERY_FAILED"], str(exc),
        ) from exc
    if staged is not None:
        # The plain copies were staged only to plan them; the package cache takes
        # its own copies from the same sources (_copy_optional_modules).
        _remove_module_stage(staged)
    for item in deferred:
        print(f"DEFERRED_MODULE {item['name']}: {item['reason']}", file=sys.stderr)
    try:
        profile = package_cache.read_bounded_json(profile_path, max_bytes=256 * 1024)
        if not isinstance(profile, dict):
            raise ValueError("the experimental profile is not an object")
        if not bindings:
            returned: dict[str, Any] = title_manifest.validate_manifest(profile["manifest"])
            return returned
        return _write_experimental_module_bindings(profile_path, profile, bindings)
    except (OSError, KeyError, ValueError) as exc:
        raise ExperimentalProfileBuildError(
            "GUEST_MODULE_STAGE_FAILED", 308,
            _EXPERIMENTAL_MODULE_SENTENCES["GUEST_MODULE_STAGE_FAILED"], str(exc),
        ) from exc


def _copy_decrypted_elf(source: Path, destination: Path) -> str:
    """Copy one bounded user ELF into the private package cache after validation."""
    # A failed copy (the source changing underneath, a write or fsync error, a refused
    # ELF) must not leave a partial copy of the user's executable in the package cache.
    temporary = destination.with_name(destination.name + ".tmp")
    try:
        size = source.stat().st_size
        if size <= 0 or size > MAX_EXECUTABLE_BYTES:
            raise PackageBuildError("User-supplied decrypted EBOOT.elf exceeds the supported size bound.")
        destination.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        digest = hashlib.sha256()
        copied = 0
        with source.open("rb") as input_stream, temporary.open("wb") as output:
            while copied < size:
                block = input_stream.read(min(64 * 1024, size - copied))
                if not block:
                    raise PackageBuildError("User-supplied decrypted EBOOT.elf changed while being copied.")
                output.write(block)
                digest.update(block)
                copied += len(block)
            if input_stream.read(1):
                raise PackageBuildError("User-supplied decrypted EBOOT.elf changed while being copied.")
            output.flush()
            os.fsync(output.fileno())
        if _classify_decrypted_elf_file(temporary) != "PLAIN_MIPS_ELF32":
            raise PackageBuildError(
                "Decrypted EBOOT.elf is not a usable MIPS ELF32; replace it with a "
                "valid decrypted EBOOT.elf from your own copy, or remove it so the "
                "player decrypts the disc's own when it checks the disc."
            )
        if os.name != "nt":
            temporary.chmod(0o600)
        os.replace(temporary, destination)
        return digest.hexdigest()
    except OSError as exc:
        raise PackageBuildError(f"Could not copy user-supplied decrypted EBOOT.elf: {exc}") from exc
    finally:
        # Already moved into place on success; any other exit removes the partial copy.
        with contextlib.suppress(OSError):
            temporary.unlink(missing_ok=True)


def _find_public_manifest(title_id: str, user_root: Path | None = None) -> tuple[Path, dict]:
    """The manifest for title_id: the repository's titles first, then the user's.

    The player loads every manifest in <user data>/manifests at start-up, so a
    title it recognizes from there must resolve to the same manifest here.
    """
    roots = [ROOT / "assets" / "titles"]
    if user_root is not None:
        roots.append(user_root / "manifests")
    for manifest_root in roots:
        if not manifest_root.is_dir():
            continue
        for path in sorted(manifest_root.glob("*.json")):
            try:
                manifest = title_manifest.load_manifest(path)
            except (OSError, ValueError):
                if manifest_root == roots[0]:
                    raise
                continue
            if manifest["id"] == title_id:
                return path, manifest
    raise PackageBuildError(f"No title manifest matches library identity {title_id!r}.")


def _read_library_json(path: Path):
    """Apply library resource ceilings while retaining the CLI record schema."""
    return package_cache.read_bounded_json(
        path, max_bytes=MAX_LIBRARY_JSON_BYTES, max_depth=MAX_LIBRARY_JSON_DEPTH,
        max_members=MAX_LIBRARY_JSON_MEMBERS, max_items=MAX_LIBRARY_JSON_ITEMS,
        max_nodes=MAX_LIBRARY_JSON_NODES,
    )


def _load_library_entry(user_root: Path, disc_id: str, iso_path: Path | None = None) -> dict:
    """The library record to build for ``disc_id``.

    Two images can share a disc ID (a retail disc and a fan translation of it, told apart by
    their content hash). ``iso_path`` picks the record of that image; without it, or when no
    record names it, the first record with the disc ID is used, as the player's
    ``nk_library_find_by_disc_id`` does.
    """
    library_path = user_root / "library.json"
    # The per-user library is externally supplied: enforce the byte/depth/count
    # ceilings through the shared bounded-JSON helper before any field access.
    try:
        payload = _read_library_json(library_path)
    except OSError as exc:
        raise PackageBuildError(f"Could not read the per-user library at {library_path}: {exc}") from exc
    except ValueError as exc:
        raise PackageBuildError(
            f"The per-user library is not valid bounded JSON ({library_path}): {exc}"
        ) from exc
    if not isinstance(payload, dict) or type(payload.get("schema_version")) is not int or payload["schema_version"] != 1:
        raise PackageBuildError("The per-user library has an unsupported schema_version.")
    games = payload.get("games")
    if not isinstance(games, list):
        raise PackageBuildError("The per-user library games field must be an array.")
    if len(games) > MAX_LIBRARY_GAMES:
        raise PackageBuildError(
            f"The per-user library holds {len(games)} games, over the {MAX_LIBRARY_GAMES}-record limit."
        )
    matches = [game for game in games if isinstance(game, dict) and str(game.get("disc_id", "")).upper() == disc_id]
    if not matches:
        raise PackageBuildError(f"Library entry {disc_id} was not found.")
    entry = matches[0]
    if len(matches) > 1:
        # Two images share the disc ID (a retail disc and a modified copy): build the one
        # named, never whichever comes first.
        named = [game for game in matches if iso_path is not None
                 and _library_same_path(game, Path(iso_path).expanduser())]
        if len(named) != 1:
            raise PackageBuildError(
                f"Library entry {disc_id} names {len(matches)} disc images (a retail disc and a "
                "modified copy can share a disc ID); build with --iso-path naming the image."
            )
        entry = named[0]
    for field in ("title_id", "iso_path"):
        if not isinstance(entry.get(field), str) or not entry[field]:
            raise PackageBuildError(f"Library entry {disc_id} is missing {field}; re-import the ISO before building.")
    if not isinstance(entry.get("selected_executable", ""), str):
        raise PackageBuildError(f"Library entry {disc_id} has an invalid selected_executable.")
    boot_executable = entry.get("boot_executable", "")
    if not isinstance(boot_executable, str) or (
        boot_executable and _psp_boot_path(boot_executable) is None
    ):
        raise PackageBuildError(f"Library entry {disc_id} has an invalid boot_executable.")
    if type(entry.get("is_experimental", False)) is not bool:
        raise PackageBuildError(f"Library entry {disc_id} has an invalid experimental marker.")
    return entry


def _apply_executable_build(iso_path: Path, executable_name: str, manifest: dict, reporter) -> dict:
    """Act on the executable build the disc holds against the manifest's ``disc.builds`` (#2140).

    A title's ``runtime_bindings`` are addresses inside one exact executable. A build the
    manifest marks ``known-bad`` stops the build with its reason. A build it does not list
    is built without the title's bindings (``runtime_bindings`` and
    ``required_runtime_bindings``), so another build's addresses are never applied to it,
    and the reporter says so. A manifest with no ``builds`` list is not questioned.
    """
    builds = (manifest.get("disc") or {}).get("builds")
    if not builds:
        return manifest
    build = identify_build_in(
        builds, executable_name, iso_executable_sha256(iso_path, executable_name)
    )
    name = manifest.get("display_name", manifest.get("id", "this title"))
    if build["status"] == "known-bad":
        raise PackageBuildError(known_bad_build_message(name, build))
    if build["bindings_applied"]:
        return manifest
    reporter.report("preflight", "WARN", unlisted_build_message(name, build))
    unbound = {
        key: value for key, value in manifest.items()
        if key not in ("runtime_bindings", "required_runtime_bindings")
    }
    return dict(title_manifest.validate_manifest(unbound))


def _load_entry_manifest(user_root: Path, entry: dict, disc_id: str, selected: str,
                         uses_decrypted_eboot: bool = False) -> tuple[Path, dict, str | None]:
    title_id = entry["title_id"]
    profile_path = user_root / "experimental" / disc_id / "profile.json"
    if entry.get("is_experimental"):
        if not profile_path.is_file():
            raise PackageBuildError(f"Experimental profile for {disc_id} is missing; re-import the ISO before building.")
        try:
            # Bounded read (never a whole-file read) with duplicate-key and
            # depth/count ceilings; the stat pre-check stays as a fast path.
            if profile_path.stat().st_size > 256 * 1024:
                raise PackageBuildError(f"Experimental profile for {disc_id} exceeds the supported size limit.")
            profile = package_cache.read_bounded_json(profile_path, max_bytes=256 * 1024)
        except (OSError, ValueError) as exc:
            raise PackageBuildError(f"Experimental profile for {disc_id} is unreadable: {exc}") from exc
        identity = profile.get("input_identity") if isinstance(profile, dict) else None
        if not isinstance(identity, dict) or identity.get("disc_id") != disc_id:
            raise PackageBuildError(f"Experimental profile identity is stale for {disc_id}.")
        profile_selected = str(identity.get("selected_executable", "")).rsplit("/", 1)[-1]
        if uses_decrypted_eboot and profile_selected == "" and identity.get("executable_sha256") is None:
            # The profile was written while the disc's executable was still
            # encrypted, so it binds no executable. The user has since supplied
            # EBOOT.elf in the per-title decrypted folder; that file is the
            # executable, validated as a plain MIPS ELF32 when it is copied.
            manifest = title_manifest.validate_manifest(profile.get("manifest"))
            if manifest["id"] != title_id or manifest["disc"]["id"] != disc_id:
                raise PackageBuildError(f"Experimental profile title identity does not match {disc_id}.")
            return profile_path, manifest, None
        if profile_selected != selected:
            raise PackageBuildError(f"Experimental profile selected executable is stale for {disc_id}.")
        digest = identity.get("executable_sha256")
        if not isinstance(digest, str) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise PackageBuildError(f"Experimental profile has no plaintext executable SHA-256 for {disc_id}.")
        manifest = title_manifest.validate_manifest(profile.get("manifest"))
        if manifest["id"] != title_id or manifest["disc"]["id"] != disc_id:
            raise PackageBuildError(f"Experimental profile title identity does not match {disc_id}.")
        return profile_path, manifest, digest
    manifest_path, manifest = _find_public_manifest(title_id, user_root)
    if manifest.get("disc", {}).get("id") != disc_id and disc_id not in manifest.get("disc", {}).get("compatible_revisions", []):
        raise PackageBuildError(f"Public manifest identity does not match library disc {disc_id}.")
    return manifest_path, manifest, None


def _is_native_legacy_experimental_manifest(
    manifest: dict,
    disc_id: str,
    title_id: str,
    expected_display_name: str | None = None,
    expected_region: str | None = None,
) -> bool:
    """Match only the generic zero-layout profile emitted by older native imports."""
    expected_id = f"experimental-{disc_id.lower()}"
    expected_keys = {
        "schema_version", "id", "game_name", "display_name", "kind", "disc",
        "executable", "modules", "filesystem", "hle_profile",
        "feature_requirements", "verification_profile",
    }
    disc = manifest.get("disc")
    return (
        set(manifest) == expected_keys
        and manifest.get("schema_version") == 1
        and title_id == expected_id
        and manifest.get("id") == expected_id
        and manifest.get("game_name") == expected_id
        and (expected_display_name is None or
             manifest.get("display_name") == expected_display_name)
        and manifest.get("kind") == "retail"
        and isinstance(disc, dict)
        and set(disc) == {"id", "region", "revision_policy"}
        and disc.get("id") == disc_id
        and (expected_region is None or disc.get("region") == expected_region)
        and disc.get("revision_policy") == "exact-disc-id"
        and manifest.get("codegen_profile") is None
        and manifest.get("hle_profile") == "generic"
        and manifest.get("feature_requirements") == []
        and manifest.get("verification_profile") == "experimental-unverified"
        and manifest.get("executable") == {
            "base": 0,
            "entry": 0,
            "bss_metadata_source": "none",
            "extra_executable_spans": [],
        }
        and manifest.get("modules") == []
        and manifest.get("filesystem") == {
            "data_root": "data",
            "memory_stick_root": "savedata",
            "device_prefixes": ["disc0:", "ms0:"],
            "loose_content_roots": [],
        }
    )


def _require_plain_guest_module(path: Path, name: str, disc_name: str | None) -> None:
    """Refuse a staged guest module the module checklist would not accept (#729).

    Extraction and the checklist share one rule (``module=True``), so a module
    the checklist reports as not ready is never packaged.  The rejected file is
    removed so no half-usable copy stays in the package cache.
    """
    if _classify_decrypted_elf_file(path, module=True) == "PLAIN_MIPS_ELF32":
        return
    data = path.read_bytes()
    if is_code_overlay(data):
        try:
            check_code_overlay(data)
            return
        except ValueError:
            pass
    path.unlink(missing_ok=True)
    raise PackageBuildError(
        f"Required guest PRX {_module_label(name, disc_name)} is not a usable plain MIPS ELF32; "
        "supply a valid decrypted module."
    )


def _disc_psp_header(iso_path: Path, manifest: dict, executable: str,
                     destination: Path) -> Path | None:
    """The disc's own ~PSP executable header, when the manifest reads BSS from it.

    Its metadata carries the true BSS size, so it is read from the ISO instead
    of asking the user for a file they already have inside the disc image. Both
    build-package and bring-up's code generation use it.
    """
    if manifest["executable"].get("bss_metadata_source") != "psp-header":
        return None
    _extract_iso_executable(iso_path, executable, destination)
    with destination.open("rb") as header_file:
        magic = header_file.read(4)
    if magic != b"~PSP":
        destination.unlink(missing_ok=True)
        raise PackageBuildError(
            "This manifest reads BSS metadata from the disc's ~PSP executable header, "
            f"but {executable} on this disc has no such header; provide --psp-header."
        )
    return destination


def _copy_optional_modules(iso_path: Path, manifest: dict, cache_dir: Path,
                           module_dir_arg: Path | None,
                           default_module_dir: Path | None = None) -> Path | None:
    """Copy every required guest PRX into the package cache as a plain module.

    A plain copy in the per-title decrypted folder wins; otherwise the disc copy
    is used when it is already plain. This route decrypts nothing (the player's disc
    check does, #295) and reads
    no key file: an encrypted module without a plain copy fails closed as
    ENCRYPTED_MODULE, naming both spellings the folder accepts.
    """
    modules = [module for module in manifest.get("modules", [])
               if module.get("role") == "guest-prx" and module.get("required", False)]
    if not modules:
        return None
    output = cache_dir / "modules"
    output.mkdir(parents=True, exist_ok=True, mode=0o700)
    # This folder persists between builds, and the package ships every file in it: a
    # module an earlier manifest required, or a copy an interrupted build left, would
    # otherwise ship too. Only the modules this manifest requires stay.
    required_names = {module["name"] for module in modules}
    for leftover in output.iterdir():
        if leftover.name not in required_names and (leftover.is_file() or leftover.is_symlink()):
            leftover.unlink()
    for module in modules:
        name = module["name"]
        # Users name a decrypted module after the file on the disc (psp_game/usrdir/
        # module/psmf.prx), while the manifest names it by its module name
        # (scePsmf_library.prx). Accept either spelling in the decrypted folder.
        disc_name = _module_disc_file_name(module)
        module_dir = module_dir_arg or default_module_dir
        names = [name] + ([disc_name] if disc_name and disc_name != name else [])
        candidates = tuple(module_dir / candidate for candidate in names) if module_dir else ()
        source_path = next((path for path in candidates if path.is_file()), None)
        if source_path is not None and module_dir_arg is None and default_module_dir is not None:
            try:
                source_path.resolve(strict=True).relative_to(
                    default_module_dir.resolve(strict=False)
                )
            except (OSError, ValueError) as exc:
                raise PackageBuildError(
                    f"Required guest PRX {name} escapes the per-title decrypted-module folder."
                ) from exc
        destination = output / name
        if source_path is not None:
            if source_path.stat().st_size <= 0 or source_path.stat().st_size > MAX_EXECUTABLE_BYTES:
                raise PackageBuildError(
                    f"Required guest PRX {name} exceeds the supported input size; "
                    "broader module intake is in the works."
                )
            try:
                with source_path.open("rb") as module_stream:
                    magic = module_stream.read(4)
            except OSError as exc:
                raise PackageBuildError(f"Could not read required guest PRX {name}: {exc}") from exc
            if magic != b"\x7fELF" and not is_code_overlay(magic):
                suggested = module_dir_arg or default_module_dir
                token ="ENCRYPTED_MODULE: " if magic in (b"~PSP", b"~SCE") else ""
                raise PackageBuildError(
                    f"{token}Required guest PRX {_module_label(name, disc_name)} at "
                    f"{source_path} is not a decrypted ELF. Place a decrypted "
                    f"{_module_spellings(name, disc_name)} from your own copy in "
                    f"{suggested}, or let the player decrypt the disc's own when it "
                    "checks the disc."
                )
            _write_private_file(destination, source_path.read_bytes())
            _require_plain_guest_module(destination, name, disc_name)
            continue
        extracted = False
        members: list[tuple[str, ...]] = []
        sector_extent = _guest_sector_extent(module.get("guest_path"))
        guest_components = _source_iso_guest_components(module.get("guest_path"))
        if sector_extent is not None:
            members.append((module["guest_path"],))
        elif guest_components:
            members.append(guest_components)
        if members and sector_extent is None:
            file_size = iso_path.stat().st_size
            with iso_path.open("rb") as stream:
                if _lookup_iso_file(stream, file_size, members[0]) is None:
                    members.clear()
        if not members:
            disc_spellings = {name.casefold()}
            if disc_name:
                disc_spellings.add(disc_name.casefold())
            matches = [
                (directory + (entry.name,))
                for directory, entry in walk_disc_module_entries(iso_path)
                if entry.name.casefold() in disc_spellings
            ]
            if len(matches) > 1:
                first, second = ("/".join(member) for member in matches[:2])
                raise PackageBuildError(
                    "DUPLICATE_DISC_MODULE_BASENAME: required guest module "
                    f"{disc_name or name!r} occurs at {first} and {second}; "
                    "automatic intake is in the works."
                )
            members.extend(matches)
        temporary = destination.with_name(destination.name + ".tmp")
        for member in dict.fromkeys(members):
            try:
                file_size = iso_path.stat().st_size
                with iso_path.open("rb") as stream:
                    extent = sector_extent or _lookup_iso_file(stream, file_size, member)
                    if extent is None:
                        continue
                    lba, size = extent
                    if size <= 0 or size > MAX_EXECUTABLE_BYTES:
                        break
                    with temporary.open("wb") as output_stream:
                        for block in _iso_extent_blocks(stream, file_size, lba, size):
                            output_stream.write(block)
                    with temporary.open("rb") as module_stream:
                        magic = module_stream.read(4)
                    if magic != b"\x7fELF" and not is_code_overlay(magic):
                        temporary.unlink(missing_ok=True)
                        suggested = module_dir_arg or default_module_dir
                        if magic in (b"~PSP", b"~SCE"):
                            raise PackageBuildError(
                                f"ENCRYPTED_MODULE: Required guest PRX "
                                f"{_module_label(name, disc_name)} is encrypted. The player "
                                "decrypts it from your own disc when it checks the disc; "
                                "you can also place a decrypted "
                                f"{_module_spellings(name, disc_name)} from your own copy "
                                f"in {suggested}."
                            )
                        raise PackageBuildError(
                            f"Required guest PRX {_module_label(name, disc_name)} is not a "
                            f"plain ELF on the disc. Place a decrypted "
                            f"{_module_spellings(name, disc_name)} from your own copy in "
                            f"{suggested}."
                        )
                    _require_plain_guest_module(temporary, name, disc_name)
                    os.replace(temporary, destination)
                    extracted = True
                    break
            except OSError:
                continue
            finally:
                # Moved into place on success; a refused, short or failed copy of the
                # module is removed before the next member or the refusal.
                with contextlib.suppress(OSError):
                    temporary.unlink(missing_ok=True)
        if not extracted and source_path is None:
            suggested = module_dir_arg or default_module_dir
            raise PackageBuildError(
                f"Required guest PRX {_module_label(name, disc_name)} is unavailable. Place a "
                f"decrypted {_module_spellings(name, disc_name)} from your own copy in "
                f"{suggested}."
            )
    return output


def _module_disc_file_name(module: dict) -> str | None:
    """The module's file name on the disc, from its declared guest path."""
    guest_path = module.get("guest_path")
    if not isinstance(guest_path, str) or not guest_path:
        return None
    leaf = guest_path.replace("\\", "/").rsplit("/", 1)[-1].split(":")[-1]
    return leaf or None


def _module_label(name: str, disc_name: str | None) -> str:
    """Name a module for the user: its disc file first, since that is what they can find."""
    if disc_name and disc_name.lower() != name.lower():
        return f"{disc_name} ({name})"
    return name


def _module_spellings(name: str, disc_name: str | None) -> str:
    """Both file names the per-title folder accepts for a module, disc name first."""
    if disc_name and disc_name.lower() != name.lower():
        return f"{disc_name} (or {name})"
    return name


def _runtime_build_environment(*, instruction_trace: bool = False) -> dict[str, str]:
    env = os.environ.copy()
    if os.name == "nt":
        ucrt_bin = Path(env.get("MSYS_PATH") or "C:/msys64/ucrt64/bin")
        if not shutil.which("gcc", path=env.get("PATH", "")) and ucrt_bin.is_dir():
            env["PATH"] = str(ucrt_bin) + os.pathsep + env.get("PATH", "")
        python_bin = str(Path(sys.executable).resolve().parent)
        path_parts = [part for part in env.get("PATH", "").split(os.pathsep) if part]
        normalized_python_bin = os.path.normcase(os.path.abspath(python_bin))
        path_parts = [
            part for part in path_parts
            if os.path.normcase(os.path.abspath(part)) != normalized_python_bin
        ]
        python_index = (
            1 if path_parts and shutil.which("gcc", path=path_parts[0]) else 0
        )
        path_parts.insert(python_index, python_bin)
        env["PATH"] = os.pathsep.join(path_parts)
        env = nk_powershell.powershell_env(env)
    if instruction_trace:
        env["TRACE"] = "1"
        runtime_opt = env.get("RUNTIME_OPT", "-O0")
        if not any(flag.split("=", 1)[0] == "-DSR_INSTRUCTION_TRACE" for flag in runtime_opt.split()):
            env["RUNTIME_OPT"] = f"{runtime_opt} -DSR_INSTRUCTION_TRACE".strip()
    return env


def _bringup_child_environment(user_root: Path) -> dict[str, str]:
    """The environment of the bring-up's own runtime launch.

    The child names the per-user root its package was built under as SR_USER_DATA_ROOT, the same
    root the player names, so an inherited value cannot point its fonts at another root. The
    launcher-owned data variables are cleared before the stage adds its own.
    """
    env = os.environ.copy()
    env.pop("SR_DATAROOT", None)
    env.pop("SR_LOOSE_CONTENT_ROOTS", None)
    env["SR_USER_DATA_ROOT"] = str(user_root)
    return env


def _windows_host() -> bool:
    """True when packages must carry the Windows runtime DLLs (a test seam:
    patching os.name itself would make pathlib build WindowsPath objects)."""
    return os.name == "nt"


# Building a package for the Android app on a PC (#3956, Experimental). The package is the
# shared library lib<disc>.so the app's TitleActivity loads; it is written to an export folder
# laid out as the app's package inbox (docs/ANDROID_DEVELOPMENT.md, "Import a PC package"),
# never over the PC's own package for the disc.
ANDROID_NDK_VERSION = "30.0.16248370"  # android/app/build.gradle.kts ndkVersion
ANDROID_TITLE_API = 29  # the app's minSdk, the API level the title library links for
ANDROID_APK_SDL3_MEMBER = "lib/arm64-v8a/libSDL3.so"
ANDROID_SDL3_MAX_BYTES = 64 * 1024 * 1024
ANDROID_ARCHIVE_SUFFIX = ".nkandroid"
ANDROID_ARCHIVE_MAX_ENTRY_BYTES = 512 * 1024 * 1024
ANDROID_ARCHIVE_MAX_TOTAL_BYTES = 2 * 1024 * 1024 * 1024
_ANDROID_ARCHIVE_TIMESTAMP = (1980, 1, 1, 0, 0, 0)
_ELF_MACHINE_AARCH64 = 183
_ELF_TYPE_SHARED = 3


def _package_target(args: argparse.Namespace) -> str:
    """The system a build-package run builds for: --target, else the planner's default."""
    from title_codegen_plan import default_package_target

    target: str | None = getattr(args, "target", None)
    return target or default_package_target()


def _android_export_build(args: argparse.Namespace) -> bool:
    """True when this run builds for Android on another host: its package is an export."""
    from title_codegen_plan import default_package_target

    return _package_target(args) == "android" and default_package_target() != "android"


def android_export_root(user_root: Path, disc_id: str) -> Path:
    """The folder an Android export of `disc_id` is written to, laid out as the app's inbox.

    It holds packages/<disc>/ and title-input-identities/<disc>/, the two folders the app
    imports from its files/package-import/ folder.
    """
    return user_root / "exports" / "android" / disc_id


def android_export_archive_path(export_root: Path, disc_id: str) -> Path:
    """The single file an Android export writes beside its two folders."""
    return export_root / f"{disc_id}{ANDROID_ARCHIVE_SUFFIX}"


class AndroidArchiveError(ValueError):
    """An Android export archive was refused; its message gives the reason in plain words."""


def _android_archive_limit_text(limit: int) -> str:
    if limit >= 1024 ** 3 and limit % (1024 ** 3) == 0:
        return f"{limit // (1024 ** 3)} GiB"
    if limit >= 1024 * 1024 and limit % (1024 * 1024) == 0:
        return f"{limit // (1024 * 1024)} MiB"
    if limit >= 1024 and limit % 1024 == 0:
        return f"{limit // 1024} KiB"
    return f"{limit} bytes"


def _android_archive_limits(max_entry_bytes: int | None,
                            max_total_bytes: int | None) -> tuple[int, int]:
    entry_limit = ANDROID_ARCHIVE_MAX_ENTRY_BYTES if max_entry_bytes is None else max_entry_bytes
    total_limit = ANDROID_ARCHIVE_MAX_TOTAL_BYTES if max_total_bytes is None else max_total_bytes
    if entry_limit < 0 or total_limit < 0:
        raise AndroidArchiveError("archive size limits must be zero or more")
    return entry_limit, total_limit


def _android_archive_name_refusal(name: str, disc_id: str) -> str | None:
    """Why an archive entry name is not a regular file under the two export roots."""
    if not name:
        return "archive has an entry with an empty name"
    if "\x00" in name:
        return f"archive entry {name!r} has a null byte in its name"
    if (name.startswith("/") or name.startswith("\\\\")
            or re.match(r"^[A-Za-z]:[\\/]", name)):
        return f"archive entry {name!r} is an absolute path"
    if "\\" in name:
        return f"archive entry {name!r} uses a backslash; paths must use forward slashes"
    if name.endswith("/"):
        return f"archive entry {name!r} is a folder, not a regular file"
    parts = name.split("/")
    if ".." in parts:
        return f"archive entry {name!r} contains '..' and leaves the export folder"
    if "" in parts or "." in parts:
        return f"archive entry {name!r} has an empty or '.' part in its path"
    roots = (f"packages/{disc_id}/", f"title-input-identities/{disc_id}/")
    if not any(name.startswith(root) for root in roots):
        return (f"archive entry {name!r} is outside the two expected folders "
                f"packages/{disc_id}/ and title-input-identities/{disc_id}/")
    return None


def _android_archive_entry_refusal(info: zipfile.ZipInfo) -> str | None:
    """Why an archive entry is not a plain regular file."""
    name = info.filename
    if info.is_dir() or name.endswith("/"):
        return f"archive entry {name!r} is a folder, not a regular file"
    mode = info.external_attr >> 16
    kind = stat.S_IFMT(mode)
    if kind == stat.S_IFLNK:
        return f"archive entry {name!r} is a link, not a regular file"
    if kind == stat.S_IFDIR:
        return f"archive entry {name!r} is a folder, not a regular file"
    if kind not in (0, stat.S_IFREG):
        return f"archive entry {name!r} is not a regular file"
    if info.create_system == 0 and (info.external_attr & 0x10):
        return f"archive entry {name!r} is a folder, not a regular file"
    if info.flag_bits & 0x1:
        return f"archive entry {name!r} is encrypted; only regular files are accepted"
    return None


_ANDROID_ARCHIVE_METADATA_NAMES = frozenset({
    "package.json", "build-report.json", "completion-manifest.json",
    "title-manifest.json", "title-input-identity.json",
})
_ANDROID_ARCHIVE_METADATA_SUFFIXES = frozenset({
    ".json", ".jsonl", ".txt", ".md", ".log", ".yaml", ".yml", ".toml", ".ini", ".cfg",
})
_ANDROID_ARCHIVE_READ_CHUNK = 256 * 1024
_ANDROID_ARCHIVE_BUFFERED_WRITE_BYTES = 1024 * 1024
# A JSON metadata file is parsed whole, so it is read only up to the build report's own ceiling;
# other text metadata is read in chunks, word by word, and one word may not exceed this length.
_ANDROID_ARCHIVE_METADATA_JSON_MAX_BYTES = package_cache.MAX_BUILD_REPORT_JSON_BYTES
_ANDROID_ARCHIVE_METADATA_WORD_MAX_CHARS = 1024 * 1024
_ANDROID_ARCHIVE_FILE_ATTRIBUTE_REPARSE_POINT = 0x400

# Which metadata words name the PC (#4212). Text is split into words at white space, quotes
# and the list separator `|` of the cache key's flag strings, and brackets around a word are
# dropped. No option is known by name: inside each word an absolute path is looked for at every
# place one can begin, whatever option, list or prefix it rides on. The literal examples are
# kept out of this comment on purpose: tools/publish_audit.py refuses them in source files.
#
# - Anywhere in the word: a drive path (C:/, C:\, also joined to an option, as in -RC:/x), any
#   backslash before another character (\\server, \x, a relative Windows path too) and a
#   URL-encoded slash or backslash (%2F, %5C), each outside a network URL.
# - Where a path can begin: at the start of the word, after any of = , ; : @ ( [ { <, and
#   after an option-shaped lead (one dash or two, then one letter, two or three capitals, or a
#   lowercase name, as in -I, -R, -MF, -isystem, -include-pch). There a home-relative path
#   (~, ~/x, ~user/x) names the PC, and so does a POSIX absolute path: one segment is enough
#   for a value (-I/opt, --sysroot=/opt, @/opt, -Wl,-R/opt; the next word after an option-
#   shaped word, -I /opt, which carries from word to word and from item to item of a JSON
#   list), while a free-standing word needs two segments, a home folder root (/home, /Users,
#   /root) or two leading slashes, so the "and /or" of a licence is not one.
# - Not a place where a path begins: inside an ordinary relative path (assets/x, even with a
#   folder named like a home folder; $(BUILD_DIR)/x.o; -Iassets/x, whose lead is not option-
#   shaped), a network URL up to the next , or ; (https://host/x?next=/x; a file: URL is local
#   and is judged as a path), and a PSP device path (disc0:/x, ms0:/x).
_ANDROID_ARCHIVE_WORD_SEPARATORS_RE = re.compile(r"[\s|\"'`]+")
_ANDROID_ARCHIVE_WORD_OPENERS = "<([{"
_ANDROID_ARCHIVE_WORD_CLOSERS = ">)]},.;:"
_ANDROID_ARCHIVE_URL_RE = re.compile(
    r"(?:^|(?<=[=,;:@(\[{<]))([A-Za-z][A-Za-z0-9+.-]+)://[^,;]*")
_ANDROID_ARCHIVE_ANYWHERE_RE = re.compile(r"[A-Za-z]:[\\/]|\\(?=\S)|%(?:2[Ff]|5[Cc])")
_ANDROID_ARCHIVE_BOUNDARY_RE = re.compile(r"[=,;:@(\[{<]")
_ANDROID_ARCHIVE_OPTION_LEAD_RE = re.compile(
    r"-{1,2}(?:[A-Za-z]|[A-Z]{2,3}|[a-z][a-z0-9_-]*)(?=[/~])")
_ANDROID_ARCHIVE_OPTION_WORD_RE = re.compile(r"-{1,2}[A-Za-z][A-Za-z0-9_+.-]*")
_ANDROID_ARCHIVE_PSP_DEVICE_RE = re.compile(r"[A-Za-z]+[0-9]+")
_ANDROID_ARCHIVE_HOME_PATH_RE = re.compile(r"~(?:[A-Za-z0-9._-]*[\\/]|$)")
_ANDROID_ARCHIVE_POSIX_VALUE_RE = re.compile(r"/+[^/\\*\s]")
_ANDROID_ARCHIVE_POSIX_WORD_RE = re.compile(
    r"/+[^/\\*\s]+/|//+[^/\\*\s]|/(?:home|Users|root)(?:/|$)")


def _android_archive_is_metadata_path(rel: str) -> bool:
    name = rel.rsplit("/", 1)[-1]
    if name in _ANDROID_ARCHIVE_METADATA_NAMES:
        return True
    if "." not in name:
        return False
    return ("." + name.rsplit(".", 1)[1].lower()) in _ANDROID_ARCHIVE_METADATA_SUFFIXES


def _android_archive_bare_word(word: str) -> str:
    return word.lstrip(_ANDROID_ARCHIVE_WORD_OPENERS).rstrip(_ANDROID_ARCHIVE_WORD_CLOSERS)


def _android_archive_path_begins(text: str, *, value: bool) -> bool:
    """True when an absolute path naming the PC begins at the start of `text`."""
    if _ANDROID_ARCHIVE_HOME_PATH_RE.match(text) is not None:
        return True
    posix = _ANDROID_ARCHIVE_POSIX_VALUE_RE if value else _ANDROID_ARCHIVE_POSIX_WORD_RE
    return posix.match(text) is not None


def _android_archive_url_mask(url: re.Match[str]) -> str:
    # A network URL names a host, never this PC; a file: URL is judged as the path it is.
    return url.group(0) if url.group(1).lower() == "file" else "_" * len(url.group(0))


def _android_archive_pc_path_in_word(word: str, *, path_argument: bool = False) -> str | None:
    """The word, when an absolute path naming the PC begins anywhere in it, or None.

    ``path_argument``: the word is the value of the option-shaped word before it (-I /opt)."""
    word = _android_archive_bare_word(word)
    if not word:
        return None
    text = _ANDROID_ARCHIVE_URL_RE.sub(_android_archive_url_mask, word)
    if _ANDROID_ARCHIVE_ANYWHERE_RE.search(text) is not None:
        return word
    # The word in segments, each with the boundary before it ("" for the first).
    segments: list[tuple[str, str]] = []
    boundary, start = "", 0
    for found in _ANDROID_ARCHIVE_BOUNDARY_RE.finditer(text):
        segments.append((boundary, text[start:found.start()]))
        boundary, start = found.group(0), found.end()
    segments.append((boundary, text[start:]))
    previous = ""
    for boundary, segment in segments:
        guest_device = (boundary == ":"
                        and _ANDROID_ARCHIVE_PSP_DEVICE_RE.fullmatch(previous) is not None)
        if not guest_device:
            if _android_archive_path_begins(segment, value=path_argument or bool(boundary)):
                return word
            lead = _ANDROID_ARCHIVE_OPTION_LEAD_RE.match(segment)
            if lead is not None and _android_archive_path_begins(
                    segment[lead.end():], value=True):
                return word
        previous = segment
    return None


def _android_archive_pc_path_in_words(
    words: Any, expects_value: bool = False,
) -> tuple[str | None, bool]:
    """The first word naming the PC, and whether the word after the last one is an option's
    value (an option-shaped word, -I, then /opt), to carry on to the words that follow."""
    for word in words:
        if not word:
            continue
        found = _android_archive_pc_path_in_word(word, path_argument=expects_value)
        if found is not None:
            return found, expects_value
        expects_value = _ANDROID_ARCHIVE_OPTION_WORD_RE.fullmatch(
            _android_archive_bare_word(word)) is not None
    return None, expects_value


def _android_archive_pc_path_in_text(text: str, expects_value: bool = False) -> str | None:
    return _android_archive_pc_path_in_words(
        _ANDROID_ARCHIVE_WORD_SEPARATORS_RE.split(text), expects_value)[0]


def _android_archive_json_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
    """A JSON object that refuses a repeated key, so no value is hidden from the checks."""
    document: dict[str, Any] = {}
    for key, value in pairs:
        if key in document:
            raise ValueError(f"the key {key!r} appears more than once")
        document[key] = value
    return document


def _android_archive_pc_path_in_json(document: Any) -> str | None:
    """The first string, key or value, anywhere in a parsed JSON document that names the PC."""
    pending = [document]
    while pending:
        value = pending.pop()
        if isinstance(value, str):
            found = _android_archive_pc_path_in_text(value)
            if found is not None:
                return found
        elif isinstance(value, dict):
            pending.extend(value.keys())
            pending.extend(value.values())
        elif isinstance(value, list):
            # An argument list (["-I", "/opt"]): an option's value may be the next item.
            expects_value = False
            for item in value:
                if isinstance(item, str):
                    found, expects_value = _android_archive_pc_path_in_words(
                        _ANDROID_ARCHIVE_WORD_SEPARATORS_RE.split(item), expects_value)
                    if found is not None:
                        return found
                else:
                    expects_value = False
                    pending.append(item)
    return None


# The name the runtime gives a recorded code capture (src/rt/recomp.c; title_code_captures).
_ANDROID_ARCHIVE_CODE_CAPTURE_NAME_RE = re.compile(
    r"code_capture_[0-9a-f]{8}_[0-9a-f]{16}\.nkcap(?![A-Za-z0-9])")


def _android_archive_local_path_error(rel: str, found: str) -> AndroidArchiveError:
    capture = _ANDROID_ARCHIVE_CODE_CAPTURE_NAME_RE.search(found) is not None
    if len(found) > 400:  # the word that names the PC may be long; the message shows its start
        found = found[:400] + "..."
    if capture:
        return AndroidArchiveError(
            f"cannot make the archive: {rel} names a recorded code capture by its path on this "
            f"PC ({found}); a package built with recorded code captures cannot be archived yet. "
            "Copy the two folders packages/ and title-input-identities/ instead")
    return AndroidArchiveError(
        f"cannot make the archive: {rel} contains a local path or user name "
        f"({found}); rebuild without local filesystem paths in package metadata")


def _android_archive_check_metadata(rel: str, data: bytes) -> Any:
    """Refuse metadata bytes that name the PC; return the parsed document of a .json file."""
    if rel.lower().endswith(".json"):
        try:
            document = json.loads(data.decode("utf-8"),
                                  object_pairs_hook=_android_archive_json_object)
        except (UnicodeDecodeError, ValueError, RecursionError) as exc:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} is not readable as JSON: {exc}") from exc
        found = _android_archive_pc_path_in_json(document)
    else:
        document = None
        found = _android_archive_pc_path_in_text(data.decode("utf-8", "replace"))
    if found is not None:
        raise _android_archive_local_path_error(rel, found)
    return document


def _android_export_redirect_refusal(user_root: Path, path: Path) -> str | None:
    """Why `path` as spelled, or a folder between `user_root` and it, is not a plain folder.

    Each existing component below `user_root` is examined without resolving it, so a link,
    a junction or another reparse point is seen where it is, not where it leads.
    """
    try:
        relative = Path(path).relative_to(Path(user_root))
    except ValueError:
        return f"{path} is not inside the Nakagawa data folder"
    current = Path(user_root)
    for part in relative.parts:
        current = current / part
        if not os.path.lexists(current):
            break  # nothing below a folder that does not exist yet can be a redirect
        if _android_archive_path_is_redirect(current, current):
            return f"{current} is a link or junction, not a plain folder"
    return None


def _archive_plain_path_check(user_root: Path, spelled: Path) -> tuple[Path | None, str | None]:
    """The one redirect rule of an archive build (#4212), for the package's source and its
    destination alike: the package cache, a cache entry, a copy's source and target, and the
    export folder. Returns (the resolved path every later check, validation and copy uses,
    None), or (None, why the path is refused).

    `spelled` is the path as the build names it below the data folder `user_root`, never an
    already resolved spelling, in which a junction above it would have vanished. Every
    existing component from the data folder down to it must be a plain folder or file (no
    link, junction or other reparse point), judged unfollowed; the path is then resolved once,
    and that resolution must be the spelled path itself, so nothing on the way stands in for
    another folder."""
    spelled = Path(spelled)
    try:
        reason = _android_export_redirect_refusal(Path(user_root), spelled)
    except AndroidArchiveError as exc:  # a component that cannot be examined
        return None, str(exc).removeprefix("cannot make the archive: ")
    if reason is not None:
        return None, reason
    try:
        # The data folder itself may be reached any way the user likes (a short 8.3 name,
        # a link to another drive): only what is below it is judged.
        expected = Path(user_root).resolve(strict=False) / spelled.relative_to(user_root)
        resolved = spelled.resolve(strict=False)
    except OSError as exc:
        return None, f"{spelled} cannot be read: {exc}"
    if os.path.normcase(str(resolved)) != os.path.normcase(str(expected)):
        return None, f"{spelled} leads to {resolved}, another folder"
    return resolved, None


def _archive_plain_path(user_root: Path, spelled: Path, what: str) -> Path:
    """_archive_plain_path_check, raising AndroidArchiveError naming the component and what
    to do."""
    resolved, reason = _archive_plain_path_check(user_root, spelled)
    if resolved is not None:
        return resolved
    raise AndroidArchiveError(
        f"cannot make the archive: {reason}; {what} must be a plain folder in the Nakagawa "
        "data folder. Put the folder itself there in place of the link, or build without "
        "--android-archive and copy the two folders packages/ and title-input-identities/")


_IO_REPARSE_TAG_NAME_SURROGATE = 0x20000000


def _is_redirect(item: Path | os.DirEntry[str], *, any_reparse_point: bool = True) -> bool:
    """True for a symlink, a junction or another reparse point, judged where it is, unfollowed.

    With ``any_reparse_point`` False, a reparse point counts only when its tag marks it as
    standing for another file system entry (a name surrogate, as a symlink or junction is), so
    a cloud-sync placeholder or a compressed file in place is a plain file; this is the test a
    check that applies to every build uses. An archive's checks keep the stricter default.
    Raises OSError when the entry cannot be examined."""
    if item.is_symlink():
        return True
    is_junction = getattr(item, "is_junction", None)
    if callable(is_junction) and is_junction():
        return True
    status = item.lstat() if isinstance(item, Path) else item.stat(follow_symlinks=False)
    attributes = getattr(status, "st_file_attributes", 0)
    if not attributes & _ANDROID_ARCHIVE_FILE_ATTRIBUTE_REPARSE_POINT:
        return False
    if any_reparse_point:
        return True
    tag = getattr(status, "st_reparse_tag", None)
    return tag is None or bool(tag & _IO_REPARSE_TAG_NAME_SURROGATE)


def _android_archive_path_is_redirect(path: Path, rel_label: Path | str) -> bool:
    """True for a symlink, junction, or other redirecting directory entry."""
    try:
        return _is_redirect(path)
    except OSError as exc:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel_label} cannot be read: {exc}") from exc


def _android_archive_entry_is_redirect(entry: os.DirEntry[str], rel: str) -> bool:
    """True when one directory entry redirects out of the export tree."""
    try:
        return _is_redirect(entry)
    except OSError as exc:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} cannot be read: {exc}") from exc


def _android_archive_path_within(root_resolved: Path, candidate: Path) -> bool:
    """True when `candidate` resolves inside `root_resolved`, case-insensitively on Windows."""
    try:
        root_text = os.path.normcase(str(root_resolved.resolve(strict=True)))
        candidate_text = os.path.normcase(str(candidate.resolve(strict=True)))
    except OSError:
        return False
    try:
        return os.path.commonpath([root_text, candidate_text]) == root_text
    except ValueError:
        return False


def _android_archive_collect_tree(
    root: Path, export_root: Path, root_resolved: Path, folder: str, disc_id: str,
    collected: list[tuple[str, Path, int]],
) -> None:
    """Enumerate one export root with propagated read errors and redirect refusals."""
    root_label = f"{folder}/{disc_id}/"

    def visit(directory: Path, relative_directory: str) -> None:
        try:
            with os.scandir(directory) as iterator:
                children = sorted(((item.name, item) for item in iterator),
                                  key=lambda item: item[0])
        except OSError as exc:
            label = relative_directory or root_label
            raise AndroidArchiveError(
                f"cannot make the archive: {label} cannot be read: {exc}") from exc
        for name, entry in children:
            path = Path(entry.path)
            try:
                rel = path.relative_to(export_root).as_posix()
            except ValueError as exc:
                raise AndroidArchiveError(
                    f"cannot make the archive: {name} is outside the export folder") from exc
            if _android_archive_entry_is_redirect(entry, rel):
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} is a link or junction, not a regular file")
            if not _android_archive_path_within(root_resolved, path):
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} resolves outside {root_label}")
            try:
                status = entry.stat(follow_symlinks=False)
            except OSError as exc:
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} cannot be read: {exc}") from exc
            if stat.S_ISDIR(status.st_mode):
                visit(path, rel)
            elif stat.S_ISREG(status.st_mode):
                collected.append((rel, path, status.st_size))
            else:
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} is not a regular file")

    visit(root, "")


def _android_archive_open_source(
    source: Path, rel: str, expected_size: int, max_entry_bytes: int,
    remaining_total: int | None = None, *, root_resolved: Path | None = None,
) -> BinaryIO:
    """Open one regular source file and verify size, containment and type on its handle."""
    if root_resolved is not None and not _android_archive_path_within(root_resolved, source):
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} resolves outside its export folder")
    if _android_archive_path_is_redirect(source, rel):
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} is a link or junction, not a regular file")
    try:
        stream = source.open("rb")
    except OSError as exc:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} cannot be read: {exc}") from exc
    try:
        try:
            status = os.fstat(stream.fileno())
        except OSError as exc:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} cannot be read: {exc}") from exc
        if not stat.S_ISREG(status.st_mode):
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} is not a regular file")
        if status.st_size != expected_size:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} changed while the archive was being made")
        if status.st_size > max_entry_bytes:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} is larger than the "
                f"{_android_archive_limit_text(max_entry_bytes)} limit")
        if remaining_total is not None and status.st_size > remaining_total:
            raise AndroidArchiveError(
                "cannot make the archive: the export holds more than the allowed total limit")
        return stream
    except BaseException:
        stream.close()
        raise


def _android_archive_read_chunks(
    stream: BinaryIO, rel: str, expected_size: int, *, collect: bool,
) -> tuple[str, bytes]:
    """Read exactly `expected_size` bytes in bounded chunks, refusing growth or shrinkage."""
    digest = hashlib.sha256()
    chunks: list[bytes] = []
    remaining = expected_size
    try:
        while remaining > 0:
            chunk = stream.read(min(_ANDROID_ARCHIVE_READ_CHUNK, remaining))
            if not chunk:
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} changed while the archive was being made")
            digest.update(chunk)
            remaining -= len(chunk)
            if collect:
                chunks.append(chunk)
        if stream.read(1):
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} changed while the archive was being made")
    except AndroidArchiveError:
        raise
    except OSError as exc:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} cannot be read: {exc}") from exc
    return digest.hexdigest(), b"".join(chunks)


def _android_archive_read_metadata(
    source: Path, rel: str, size: int, max_entry_bytes: int, max_metadata_bytes: int,
    root_resolved: Path,
) -> tuple[bytes, str]:
    if size > max_metadata_bytes:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} is larger than the metadata limit")
    stream = _android_archive_open_source(
        source, rel, size, max_entry_bytes, root_resolved=root_resolved)
    with stream:
        digest, data = _android_archive_read_chunks(stream, rel, size, collect=True)
    return data, digest


def _android_archive_scan_metadata_source(
    source: Path, rel: str, size: int, max_entry_bytes: int, root_resolved: Path,
) -> str:
    """Refuse a metadata file that names the PC; return the digest of the bytes checked.

    A .json file is read whole (up to the build report's ceiling) and parsed; any other text
    is read in chunks and checked word by word, a word cut by a chunk boundary carried over.
    """
    if rel.lower().endswith(".json"):
        data, observed = _android_archive_read_metadata(
            source, rel, size, max_entry_bytes, _ANDROID_ARCHIVE_METADATA_JSON_MAX_BYTES,
            root_resolved)
        _android_archive_check_metadata(rel, data)
        return observed
    stream = _android_archive_open_source(
        source, rel, size, max_entry_bytes, root_resolved=root_resolved)
    digest = hashlib.sha256()
    decoder = codecs.getincrementaldecoder("utf-8")("replace")
    carried = ""
    expects_value = False  # the word before was an option whose value is the next word
    remaining = size
    with stream:
        try:
            while remaining > 0:
                chunk = stream.read(min(_ANDROID_ARCHIVE_READ_CHUNK, remaining))
                if not chunk:
                    raise AndroidArchiveError(
                        f"cannot make the archive: {rel} changed while the archive was being made")
                digest.update(chunk)
                remaining -= len(chunk)
                words = _ANDROID_ARCHIVE_WORD_SEPARATORS_RE.split(
                    carried + decoder.decode(chunk, final=False))
                carried = words.pop()  # the last word may go on in the next chunk
                found, expects_value = _android_archive_pc_path_in_words(words, expects_value)
                if found is not None:
                    raise _android_archive_local_path_error(rel, found)
                if len(carried) > _ANDROID_ARCHIVE_METADATA_WORD_MAX_CHARS:
                    raise AndroidArchiveError(
                        f"cannot make the archive: {rel} has a word too long to check for "
                        "local paths")
            found = _android_archive_pc_path_in_text(
                carried + decoder.decode(b"", final=True), expects_value)
            if found is not None:
                raise _android_archive_local_path_error(rel, found)
            if stream.read(1):
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} changed while the archive was being made")
        except AndroidArchiveError:
            raise
        except OSError as exc:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} cannot be read: {exc}") from exc
    return digest.hexdigest()


def _android_archive_completion_identity(
    manifest_rel: str, document: Any, expected_key: Mapping[str, Any] | None,
) -> dict[str, Any]:
    """Check the completion manifest marks a complete, self-consistent build; return its identity.

    These are the checks package_cache's completion validation makes, applied to the bytes this
    writer read and archives, so the record cannot change between validation and archiving.
    """
    def refused(reason: str) -> AndroidArchiveError:
        return AndroidArchiveError(
            f"cannot make the archive: {manifest_rel} {reason}; build the package again")

    if not isinstance(document, dict):
        raise refused("is not a completion record")
    required = {"format", "schema_version", "status", "cache_key", "title_input_identity",
                "artifacts"}
    if not required <= set(document) or not set(document) <= required | {"backends", "limits"}:
        raise refused("does not have the fields of a completion record")
    if (document["format"] != package_cache.COMPLETION_FORMAT
            or document["schema_version"] != package_cache.COMPLETION_SCHEMA_VERSION):
        raise refused("has an unsupported format or schema")
    if document["status"] != "complete":
        raise refused("does not mark a complete build")
    key = document["cache_key"]
    try:
        aot_components, _ = package_cache._key_components(key, "aot")
        package_cache._key_components(key, "native")
        identity = package_cache.validate_title_input_identity(document["title_input_identity"])
    except package_cache.PackageCacheError as exc:
        raise refused(f"is invalid ({exc})") from exc
    if aot_components.get("title_input_identity_sha256") != \
            package_cache.title_input_identity_digest(identity):
        raise refused("names a title identity its cache key does not")
    if expected_key is not None and package_cache.canonical_json(key) != \
            package_cache.canonical_json(expected_key):
        raise refused("belongs to another build of this title, not the one just checked")
    return identity


def _android_archive_check_identity_record(
    rel: str, data: bytes, manifest_identity: Mapping[str, Any],
    expected_identity: Mapping[str, Any] | None,
) -> None:
    """The identity record must be the build's own record, byte for byte as the build writes it."""
    try:
        identity = package_cache.validate_title_input_identity(json.loads(
            data.decode("utf-8"), object_pairs_hook=_android_archive_json_object))
    except (UnicodeDecodeError, ValueError, RecursionError,
            package_cache.PackageCacheError) as exc:
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} is not a valid title identity record: {exc}") from exc
    if data != package_cache.canonical_json(identity).encode("utf-8"):
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} is not written as the build writes it")
    if package_cache.canonical_json(identity) != package_cache.canonical_json(manifest_identity):
        raise AndroidArchiveError(
            f"cannot make the archive: {rel} does not match the package's completion manifest")
    if expected_identity is not None:
        try:
            expected = package_cache.validate_title_input_identity(dict(expected_identity))
        except package_cache.PackageCacheError as exc:
            raise AndroidArchiveError(
                f"cannot make the archive: the expected title identity is invalid: {exc}") from exc
        if package_cache.canonical_json(identity) != package_cache.canonical_json(expected):
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} is not the identity of the title this build "
                "is for")


def _android_archive_manifest_inventory(
    manifest_rel: str, document: Any, package_entries: list[tuple[str, Path, int]],
    expected_digests: dict[str, str],
) -> None:
    if not isinstance(document, dict) or not isinstance(document.get("artifacts"), list) \
            or not document["artifacts"]:
        raise AndroidArchiveError(
            f"cannot make the archive: {manifest_rel} does not hold an artifact inventory")
    package_prefix = manifest_rel.rsplit("/", 1)[0] + "/"
    expected_paths = {manifest_rel}
    for record in document["artifacts"]:
        if not isinstance(record, dict) or set(record) != {"path", "sha256"}:
            raise AndroidArchiveError(
                f"cannot make the archive: {manifest_rel} has an invalid artifact record")
        relative = record["path"]
        digest = record["sha256"]
        try:
            relative = package_cache._safe_relative(relative)
        except package_cache.PackageCacheError as exc:
            raise AndroidArchiveError(
                f"cannot make the archive: {manifest_rel} has an unsafe artifact path: {exc}") from exc
        if (not isinstance(digest, str) or len(digest) != 64
                or any(char not in "0123456789abcdef" for char in digest)):
            raise AndroidArchiveError(
                f"cannot make the archive: {manifest_rel} has an invalid artifact digest")
        rel = package_prefix + relative
        if rel in expected_paths:
            raise AndroidArchiveError(
                f"cannot make the archive: {manifest_rel} repeats artifact {relative}")
        expected_paths.add(rel)
        expected_digests[rel] = digest
    actual_paths = {rel for rel, _, _ in package_entries}
    if actual_paths != expected_paths:
        missing = sorted(expected_paths - actual_paths)
        extra = sorted(actual_paths - expected_paths)
        detail = []
        if missing:
            detail.append("missing " + missing[0])
        if extra:
            detail.append("unexpected " + extra[0])
        raise AndroidArchiveError(
            f"cannot make the archive: the package does not match {manifest_rel} inventory "
            f"({'; '.join(detail)})")


def _android_archive_write_entry(
    archive: zipfile.ZipFile, rel: str, source: Path, size: int, expected_digest: str,
    max_entry_bytes: int, remaining_total: int, root_resolved: Path,
) -> None:
    stream = _android_archive_open_source(
        source, rel, size, max_entry_bytes, remaining_total, root_resolved=root_resolved)
    info = zipfile.ZipInfo(rel, date_time=_ANDROID_ARCHIVE_TIMESTAMP)
    info.compress_type = zipfile.ZIP_STORED
    info.create_system = 0
    info.external_attr = 0x20  # MS-DOS archive attribute: a regular file
    info.internal_attr = 0
    info.extra = b""
    info.comment = b""
    info.file_size = size
    if size <= _ANDROID_ARCHIVE_BUFFERED_WRITE_BYTES:
        with stream:
            digest, data = _android_archive_read_chunks(stream, rel, size, collect=True)
        if digest != expected_digest:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} changed while the archive was being made")
        archive.writestr(info, data)
        return
    with stream:
        digest = hashlib.sha256()
        remaining = size
        with archive.open(info, "w") as destination:
            while remaining > 0:
                try:
                    chunk = stream.read(min(_ANDROID_ARCHIVE_READ_CHUNK, remaining))
                except OSError as exc:
                    raise AndroidArchiveError(
                        f"cannot make the archive: {rel} cannot be read: {exc}") from exc
                if not chunk:
                    raise AndroidArchiveError(
                        f"cannot make the archive: {rel} changed while the archive was being made")
                destination.write(chunk)
                digest.update(chunk)
                remaining -= len(chunk)
            try:
                extra = stream.read(1)
            except OSError as exc:
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} cannot be read: {exc}") from exc
            if extra:
                raise AndroidArchiveError(
                    f"cannot make the archive: {rel} changed while the archive was being made")
        if digest.hexdigest() != expected_digest:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} changed while the archive was being made")


def _scan_android_export_archive(
    archive_path: Path, disc_id: str, *, max_entry_bytes: int, max_total_bytes: int,
    keep_data: bool, expected_files: Mapping[str, tuple[int, str]] | None = None,
) -> dict[str, bytes]:
    """Check every entry of an export archive; optionally keep the file bytes."""
    files: dict[str, bytes] = {}
    seen_exact: set[str] = set()
    seen_casefold: dict[str, str] = {}
    expected = dict(expected_files) if expected_files is not None else None
    total = 0
    entry_limit_text = _android_archive_limit_text(max_entry_bytes)
    total_limit_text = _android_archive_limit_text(max_total_bytes)

    def entry_limit_error(name: str) -> AndroidArchiveError:
        return AndroidArchiveError(
            f"archive entry {name!r} is larger than the {entry_limit_text} limit")

    def total_limit_error() -> AndroidArchiveError:
        return AndroidArchiveError(f"archive holds more than the {total_limit_text} total limit")

    try:
        archive = zipfile.ZipFile(archive_path)
    except (zipfile.BadZipFile, zipfile.LargeZipFile, EOFError, ValueError) as exc:
        raise AndroidArchiveError("archive is incomplete or damaged") from exc
    except OSError as exc:
        raise AndroidArchiveError(f"archive cannot be read: {exc}") from exc
    with archive:
        infos = archive.infolist()
        if not infos:
            raise AndroidArchiveError(
                "archive is empty; it must hold packages/ and title-input-identities/")
        for info in infos:
            name = info.filename
            reason = _android_archive_name_refusal(name, disc_id)
            if reason is not None:
                raise AndroidArchiveError(reason)
            reason = _android_archive_entry_refusal(info)
            if reason is not None:
                raise AndroidArchiveError(reason)
            if expected is not None and name not in expected:
                raise AndroidArchiveError(
                    f"archive entry {name!r} is not in the expected package inventory")
            if name in seen_exact:
                raise AndroidArchiveError(f"archive entry {name!r} appears more than once")
            folded = name.casefold()
            if folded in seen_casefold:
                raise AndroidArchiveError(
                    f"archive entry {name!r} differs only by letter case from "
                    f"{seen_casefold[folded]!r}"
                )
            seen_exact.add(name)
            seen_casefold[folded] = name
            if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
                raise AndroidArchiveError(
                    f"archive entry {name!r} uses unsupported compression")
            if info.file_size > max_entry_bytes:
                raise entry_limit_error(name)
            if total + info.file_size > max_total_bytes:
                raise total_limit_error()
            chunks: list[bytes] = []
            digest = hashlib.sha256()
            entry_bytes = 0
            try:
                with archive.open(info) as stream:
                    while True:
                        chunk = stream.read(256 * 1024)
                        if not chunk:
                            break
                        digest.update(chunk)
                        entry_bytes += len(chunk)
                        total += len(chunk)
                        if entry_bytes > max_entry_bytes:
                            raise entry_limit_error(name)
                        if total > max_total_bytes:
                            raise total_limit_error()
                        if keep_data:
                            chunks.append(chunk)
            except AndroidArchiveError:
                raise
            except NotImplementedError as exc:
                raise AndroidArchiveError(
                    f"archive entry {name!r} uses unsupported compression") from exc
            except (zipfile.BadZipFile, EOFError, zlib.error, OSError, RuntimeError) as exc:
                raise AndroidArchiveError(
                    f"archive is incomplete or damaged: entry {name!r} could not be read") from exc
            if entry_bytes != info.file_size:
                raise AndroidArchiveError(
                    f"archive is incomplete or damaged: entry {name!r} ends early")
            if expected is not None:
                expected_size, expected_digest = expected[name]
                if info.file_size != expected_size or digest.hexdigest() != expected_digest:
                    raise AndroidArchiveError(
                        f"archive entry {name!r} does not match the expected package inventory")
            if keep_data:
                files[name] = b"".join(chunks)
        if expected is not None:
            missing = sorted(set(expected) - seen_exact)
            if missing:
                raise AndroidArchiveError(
                    f"archive is missing expected package inventory entry {missing[0]!r}")
        for root in (f"packages/{disc_id}/", f"title-input-identities/{disc_id}/"):
            if not any(name.startswith(root) for name in seen_exact):
                raise AndroidArchiveError(f"archive is missing the {root} folder")
    return files


def read_android_export_archive(
    archive_path: Path, disc_id: str, *,
    max_entry_bytes: int | None = None,
    max_total_bytes: int | None = None,
) -> dict[str, bytes]:
    """Read an Android export archive after checking every entry, or refuse with the reason.

    Only regular files under packages/<disc_id>/ and title-input-identities/<disc_id>/
    are accepted. The returned mapping holds each archive entry name and its bytes.
    """
    entry_limit, total_limit = _android_archive_limits(max_entry_bytes, max_total_bytes)
    return _scan_android_export_archive(
        Path(archive_path), disc_id, max_entry_bytes=entry_limit,
        max_total_bytes=total_limit, keep_data=True,
    )


def write_android_export_archive(
    export_root: Path, disc_id: str, *,
    title_input_identity: Mapping[str, Any] | None = None,
    cache_key: Mapping[str, Any] | None = None,
    completion_manifest_sha256: str | None = None,
    user_root: Path | None = None,
    max_entry_bytes: int | None = None,
    max_total_bytes: int | None = None,
) -> Path:
    """Write one archive beside the two export folders, only when it is complete.

    The rule (#4212): an earlier <disc>.nkandroid is replaced only by an archive written in
    full from a complete, verified, unredirected package. Any doubt at any step raises
    AndroidArchiveError and leaves the earlier archive exactly as it was:

    - the package's completion manifest must be there and mark a complete build whose
      title identity is the one in title-input-identities/<disc>/ (and `title_input_identity`
      and `cache_key`, when the caller gives them); every package file must be one the
      manifest lists, with the digest it lists, read through a handle whose size is checked;
    - `completion_manifest_sha256`, which every build route gives, is the digest of the
      manifest the package validation accepted (package_cache.validate_package_cache's
      expected_completion_sha256): the manifest archived must be those very bytes, so a
      record written after the validation, even one with the same cache key, is refused;
    - the export folder, every folder from `user_root` down to it, and everything inside the
      two export folders must be a plain folder or file, never a link, junction or other
      reparse point, judged on the path as spelled, not as resolved;
    - no metadata may name the PC: an absolute path of any form is refused, an ordinary
      relative path is accepted (see _android_archive_pc_path_in_word).

    Entry order, timestamps and attributes are fixed, so two exports of the same files
    are byte-identical. The file is written under a temporary name and renamed into
    place after its contents pass the reader's checks against that inventory.
    """
    export_root = Path(export_root)
    if not disc_id or "/" in disc_id or "\\" in disc_id or disc_id in (".", ".."):
        raise AndroidArchiveError(
            "cannot make the archive: the disc ID is not a safe folder name")
    max_entry_bytes, max_total_bytes = _android_archive_limits(
        max_entry_bytes, max_total_bytes)
    if user_root is not None:
        _archive_plain_path(Path(user_root), export_root, "the Android export folder")
    if (_android_archive_path_is_redirect(export_root, export_root)
            or not export_root.is_dir()):
        raise AndroidArchiveError(
            f"cannot make the archive: {export_root} is not an export folder")
    export_root_resolved = export_root.resolve(strict=True)
    collected: list[tuple[str, Path, int]] = []
    package_prefix = f"packages/{disc_id}/"
    identity_prefix = f"title-input-identities/{disc_id}/"
    package_root_resolved: Path | None = None
    identity_root_resolved: Path | None = None
    for folder in ("packages", "title-input-identities"):
        parent = export_root / folder
        if _android_archive_path_is_redirect(parent, parent):
            raise AndroidArchiveError(
                f"cannot make the archive: {folder}/ is a link or junction, not a folder")
        root = parent / disc_id
        if (_android_archive_path_is_redirect(root, root)
                or not root.is_dir()):
            raise AndroidArchiveError(
                f"cannot make the archive: {folder}/{disc_id}/ is missing or not a folder")
        root_resolved = root.resolve(strict=True)
        if not _android_archive_path_within(export_root_resolved, root_resolved):
            raise AndroidArchiveError(
                f"cannot make the archive: {folder}/{disc_id}/ resolves outside the export folder")
        if folder == "packages":
            package_root_resolved = root_resolved
        else:
            identity_root_resolved = root_resolved
        _android_archive_collect_tree(root, export_root, root_resolved, folder, disc_id, collected)
    if package_root_resolved is None or identity_root_resolved is None:
        raise AndroidArchiveError(
            "cannot make the archive: an export root could not be resolved")
    package_entries = [
        entry for entry in collected if entry[0].startswith(package_prefix)
    ]
    identity_rel = f"{identity_prefix}title-input-identity.json"
    identity_entries = [entry for entry in collected if entry[0] == identity_rel]
    if not package_entries:
        raise AndroidArchiveError(
            f"cannot make the archive: packages/{disc_id}/ has no files")
    if not identity_entries:
        raise AndroidArchiveError(
            f"cannot make the archive: title-input-identities/{disc_id}/ is missing "
            "the expected title-input-identity.json record")
    entries = package_entries + identity_entries
    entries.sort(key=lambda item: item[0])
    total_size = sum(size for _, _, size in entries)
    for rel, _, size in entries:
        if size > max_entry_bytes:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} is larger than the "
                f"{_android_archive_limit_text(max_entry_bytes)} limit")
    if total_size > max_total_bytes:
        raise AndroidArchiveError(
            f"cannot make the archive: the export holds more than the "
            f"{_android_archive_limit_text(max_total_bytes)} total limit")

    def entry_root(rel: str) -> Path:
        if rel.startswith(package_prefix):
            assert package_root_resolved is not None
            return package_root_resolved
        assert identity_root_resolved is not None
        return identity_root_resolved

    # The completion manifest and the identity record are each read once; the bytes checked
    # here are the bytes archived, since each entry is written only if its digest matches.
    manifest_rel = f"{package_prefix}completion-manifest.json"
    manifest_entry = next((entry for entry in package_entries if entry[0] == manifest_rel), None)
    if manifest_entry is None:
        raise AndroidArchiveError(
            f"cannot make the archive: {manifest_rel} is missing, so the package is not a "
            "complete build; build the package again")
    manifest_bytes, manifest_digest = _android_archive_read_metadata(
        manifest_entry[1], manifest_rel, manifest_entry[2], max_entry_bytes,
        package_cache.MAX_CACHE_JSON_BYTES, package_root_resolved,
    )
    if completion_manifest_sha256 is not None and manifest_digest != completion_manifest_sha256:
        raise AndroidArchiveError(
            f"cannot make the archive: {manifest_rel} is not the completion manifest the "
            "package was checked with; it changed after the check, so build the package again")
    manifest_document = _android_archive_check_metadata(manifest_rel, manifest_bytes)
    identity_bytes, identity_digest = _android_archive_read_metadata(
        identity_entries[0][1], identity_rel, identity_entries[0][2], max_entry_bytes,
        package_cache.MAX_CACHE_JSON_BYTES, identity_root_resolved,
    )
    _android_archive_check_metadata(identity_rel, identity_bytes)
    scanned: dict[str, str] = {}
    for rel, source, size in package_entries:
        if rel != manifest_rel and _android_archive_is_metadata_path(rel):
            scanned[rel] = _android_archive_scan_metadata_source(
                source, rel, size, max_entry_bytes, package_root_resolved)
    manifest_identity = _android_archive_completion_identity(
        manifest_rel, manifest_document, cache_key)
    _android_archive_check_identity_record(
        identity_rel, identity_bytes, manifest_identity, title_input_identity)
    expected_digests: dict[str, str] = {}
    _android_archive_manifest_inventory(
        manifest_rel, manifest_document, package_entries, expected_digests)
    for rel, observed in scanned.items():
        if expected_digests.get(rel) != observed:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} does not match the completion manifest")
    expected_digests[manifest_rel] = manifest_digest
    expected_digests[identity_rel] = identity_digest

    expected_files: dict[str, tuple[int, str]] = {}
    for rel, _, size in entries:
        digest = expected_digests.get(rel)
        if digest is None:
            raise AndroidArchiveError(
                f"cannot make the archive: {rel} has no expected content digest")
        expected_files[rel] = (size, digest)

    final_path = android_export_archive_path(export_root, disc_id)
    temporary: Path | None = None
    try:
        descriptor, temporary_name = tempfile.mkstemp(
            prefix=f".{disc_id}{ANDROID_ARCHIVE_SUFFIX}.", suffix=".tmp", dir=export_root,
        )
        temporary = Path(temporary_name)
        os.close(descriptor)
        written_total = 0
        with zipfile.ZipFile(
            temporary, "w", compression=zipfile.ZIP_STORED, allowZip64=True
        ) as archive:
            for rel, source, size in entries:
                digest = expected_files[rel][1]
                _android_archive_write_entry(
                    archive, rel, source, size, digest, max_entry_bytes,
                    max_total_bytes - written_total, entry_root(rel),
                )
                written_total += size
        with open(temporary, "rb+") as stream:
            stream.flush()
            os.fsync(stream.fileno())
        _scan_android_export_archive(
            temporary, disc_id, max_entry_bytes=max_entry_bytes,
            max_total_bytes=max_total_bytes, keep_data=False,
            expected_files=expected_files,
        )
        os.replace(temporary, final_path)
        temporary = None
    except OSError as exc:
        raise AndroidArchiveError(f"cannot write the export archive: {exc}") from exc
    finally:
        if temporary is not None and temporary.exists():
            try:
                temporary.unlink()
            except OSError:
                pass
    return final_path


def _is_android_export_package(target_dir: Path) -> bool:
    """True for <root>/exports/android/<disc>/packages/<disc>, an Android export's package."""
    parents = target_dir.parents
    return (len(parents) >= 4 and parents[0].name == "packages" and
            parents[1].name == target_dir.name and parents[2].name == "android" and
            parents[3].name == "exports")


def _refuse_android_export_variants(args: argparse.Namespace) -> None:
    """An export is the stock package: the app imports no enhanced or code-hook package."""
    if (getattr(args, "enhancement_package", None) is not None or
            getattr(args, "experimental_60hz", False) or
            getattr(args, "code_hook_package", None) is not None or
            getattr(args, "ace_cull", False)):
        raise PackageBuildError(
            "ANDROID_EXPORT_STOCK_ONLY: a build for Android makes the stock package only. "
            "The Android app imports no enhanced or Ace package; build without "
            "--enhancement-package, --experimental-60hz, --code-hook-package and --ace-cull."
        )


def _android_ndk_host_tag() -> str:
    if sys.platform == "win32":
        return "windows-x86_64"
    if sys.platform == "darwin":
        return "darwin-x86_64"
    return "linux-x86_64"


def _android_ndk_clang(ndk_root: Path) -> Path | None:
    """The NDK's Clang driver for aarch64-linux-android<API>, or None when it has none.

    The NDK ships the driver as a script named for the target and API (a `.cmd` beside it on
    Windows). The name without the extension is the one Make and the cache key resolve on
    every host, as the documented Android route uses it.
    """
    bin_dir = ndk_root / "toolchains" / "llvm" / "prebuilt" / _android_ndk_host_tag() / "bin"
    driver = bin_dir / f"aarch64-linux-android{ANDROID_TITLE_API}-clang"
    if driver.is_file() or (os.name == "nt" and driver.with_name(driver.name + ".cmd").is_file()):
        return driver
    return None


def _android_sdk_roots(environ: Mapping[str, str]) -> list[Path]:
    roots = [Path(environ[name]) for name in ("ANDROID_HOME", "ANDROID_SDK_ROOT") if environ.get(name)]
    if os.name == "nt":
        if environ.get("LOCALAPPDATA"):
            roots.append(Path(environ["LOCALAPPDATA"]) / "Android" / "Sdk")
    elif environ.get("HOME"):
        home = Path(environ["HOME"])
        roots.extend((home / "Android" / "Sdk", home / "Library" / "Android" / "sdk"))
    return roots


def _resolve_android_ndk_clang(explicit: Path | None, environ: Mapping[str, str]) -> Path:
    """The Android Clang an export compiles with.

    An NDK the command names (--android-ndk) is used as it is, any version. Otherwise
    ANDROID_NDK_HOME or ANDROID_NDK_ROOT, then the NDK version the app's own build pins inside
    an Android SDK (ANDROID_HOME, ANDROID_SDK_ROOT, then the SDK manager's default folder).
    Nothing is downloaded: the user installs the NDK, under Google's terms.
    """
    if explicit is not None:
        ndk_root = Path(explicit).expanduser()
        clang = _android_ndk_clang(ndk_root)
        if clang is None:
            raise PackageBuildError(
                f"ANDROID_NDK_UNUSABLE: {ndk_root} holds no aarch64-linux-android"
                f"{ANDROID_TITLE_API}-clang under toolchains/llvm/prebuilt/"
                f"{_android_ndk_host_tag()}/bin. Name the folder of an installed Android NDK."
            )
        return clang
    candidates = [Path(environ[name]) for name in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT")
                  if environ.get(name)]
    candidates.extend(root / "ndk" / ANDROID_NDK_VERSION for root in _android_sdk_roots(environ))
    for candidate in candidates:
        clang = _android_ndk_clang(candidate.expanduser())
        if clang is not None:
            return clang
    raise PackageBuildError(
        "ANDROID_NDK_MISSING: a build for Android needs the Android NDK, which Nakagawa does "
        f"not download. Install NDK {ANDROID_NDK_VERSION} with the Android SDK manager, or name "
        "an installed NDK with --android-ndk (or ANDROID_NDK_HOME)."
    )


# The ELF64 header from e_type on (offset 16), a program header and a section header.
_ELF64_HEADER = struct.Struct("<HHIQQQIHHHHHH")
_ELF64_PROGRAM_HEADER = struct.Struct("<IIQQQQQQ")
_ELF64_SECTION_HEADER = struct.Struct("<IIQQQQIIQQ")
_ELF_PT_LOAD = 1
_ELF_PT_DYNAMIC = 2
_ELF_SHT_NOBITS = 8


def _elf_span_inside(offset: int, size: int, length: int) -> bool:
    """True when the `size` bytes at `offset` lie inside a file of `length` bytes.

    Written as a comparison against what is left after `offset`, so the check holds where
    `offset + size` would wrap in a fixed-width integer.
    """
    return 0 <= offset <= length and 0 <= size <= length - offset


def _android_elf_refusal(data: bytes) -> str | None:
    """Why `data` is not a whole 64-bit little-endian AArch64 shared library, or None.

    Past the header, the program header table, the section header table, the file bytes of
    every segment and of every section that has file bytes must lie inside `data`, so a short
    or malformed library is refused here by name instead of inside the linker.
    """
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return "it is not an ELF file"
    if data[4] != 2 or data[5] != 1:
        return "it is not a 64-bit little-endian ELF file"
    (e_type, e_machine, _version, _entry, e_phoff, e_shoff, _flags, e_ehsize, e_phentsize,
     e_phnum, e_shentsize, e_shnum, e_shstrndx) = _ELF64_HEADER.unpack_from(data, 16)
    if e_machine != _ELF_MACHINE_AARCH64:
        return f"it is built for ELF machine {e_machine}, not AArch64 ({_ELF_MACHINE_AARCH64})"
    if e_type != _ELF_TYPE_SHARED:
        return f"it is ELF type {e_type}, not a shared library ({_ELF_TYPE_SHARED})"
    length = len(data)
    truncated = f"past the end of its {length} bytes; the file is cut short or malformed"
    if e_ehsize != 64:
        return f"its ELF header size is {e_ehsize}, not 64"
    if e_phnum == 0 or e_phentsize != _ELF64_PROGRAM_HEADER.size:
        return (f"it has no program header table of {_ELF64_PROGRAM_HEADER.size}-byte entries "
                f"({e_phnum} entries of {e_phentsize} bytes)")
    if not _elf_span_inside(e_phoff, e_phnum * e_phentsize, length):
        return f"its program header table ({e_phnum} entries at offset {e_phoff}) lies {truncated}"
    loadable = dynamic = 0
    for index in range(e_phnum):
        p_type, _p_flags, p_offset, _vaddr, _paddr, p_filesz, p_memsz, _align = (
            _ELF64_PROGRAM_HEADER.unpack_from(data, e_phoff + index * e_phentsize))
        if not _elf_span_inside(p_offset, p_filesz, length):
            return f"its segment {index} ({p_filesz} bytes at offset {p_offset}) lies {truncated}"
        if p_type == _ELF_PT_LOAD:
            if p_filesz > p_memsz:
                return f"its loadable segment {index} has more file bytes than memory bytes"
            loadable += 1
        elif p_type == _ELF_PT_DYNAMIC:
            dynamic += 1
    if loadable == 0:
        return "it has no loadable segment"
    if dynamic != 1:
        return f"it has {dynamic} dynamic segments, not one"
    if e_shnum == 0 or e_shentsize != _ELF64_SECTION_HEADER.size:
        return (f"it has no section header table of {_ELF64_SECTION_HEADER.size}-byte entries "
                f"({e_shnum} entries of {e_shentsize} bytes)")
    if not _elf_span_inside(e_shoff, e_shnum * e_shentsize, length):
        return f"its section header table ({e_shnum} entries at offset {e_shoff}) lies {truncated}"
    if e_shstrndx >= e_shnum:
        return f"its section name table index {e_shstrndx} is not one of its {e_shnum} sections"
    for index in range(e_shnum):
        _name, sh_type, _sh_flags, _addr, sh_offset, sh_size, _link, _info, _align, _entsize = (
            _ELF64_SECTION_HEADER.unpack_from(data, e_shoff + index * e_shentsize))
        if sh_type != _ELF_SHT_NOBITS and not _elf_span_inside(sh_offset, sh_size, length):
            return f"its section {index} ({sh_size} bytes at offset {sh_offset}) lies {truncated}"
    return None


def _android_sdl3_from_apk(apk: Path, user_root: Path) -> Path:
    """Take the APK's arm64 libSDL3.so into the cache and return the folder that holds it.

    A title library links the SDL3 of the app that loads it, so it links the libSDL3.so of
    the APK the user installs on the device. The copy is named by its SHA-256 and checked as
    an AArch64 shared library first.
    """
    apk = Path(apk).expanduser()
    try:
        with zipfile.ZipFile(apk) as archive:
            try:
                info = archive.getinfo(ANDROID_APK_SDL3_MEMBER)
            except KeyError:
                raise PackageBuildError(
                    f"ANDROID_APK_UNUSABLE: {apk} holds no {ANDROID_APK_SDL3_MEMBER}. Name the "
                    "arm64 Nakagawa APK you install on the device."
                ) from None
            if info.file_size > ANDROID_SDL3_MAX_BYTES:
                raise PackageBuildError(
                    f"ANDROID_APK_UNUSABLE: {ANDROID_APK_SDL3_MEMBER} in {apk} is "
                    f"{info.file_size} bytes, more than the {ANDROID_SDL3_MAX_BYTES} a "
                    "libSDL3.so can be."
                )
            with archive.open(info) as member:
                data = member.read(ANDROID_SDL3_MAX_BYTES + 1)
    except (OSError, zipfile.BadZipFile) as exc:
        raise PackageBuildError(
            f"ANDROID_APK_UNREADABLE: {apk} could not be read as an APK ({exc})."
        ) from exc
    if len(data) > ANDROID_SDL3_MAX_BYTES:
        raise PackageBuildError(
            f"ANDROID_APK_UNUSABLE: {ANDROID_APK_SDL3_MEMBER} in {apk} is larger than its "
            f"recorded size and more than {ANDROID_SDL3_MAX_BYTES} bytes."
        )
    refusal = _android_elf_refusal(data)
    if refusal is not None:
        raise PackageBuildError(
            f"ANDROID_APK_UNUSABLE: {ANDROID_APK_SDL3_MEMBER} in {apk} is unusable: {refusal}."
        )
    digest = hashlib.sha256(data).hexdigest()
    cache_root = _require_child(user_root, user_root / "cache" / "android-sdl3", "SDL3 cache")
    folder = cache_root / digest[:32]
    library = folder / "libSDL3.so"
    if library.is_file() and not library.is_symlink() and \
            package_cache.sha256_file(library) == digest:
        return folder
    folder.mkdir(parents=True, exist_ok=True, mode=0o700)
    _require_child(user_root, folder, "SDL3 cache")
    staging = folder / f".libSDL3.so.{os.getpid()}.tmp"
    staging.write_bytes(data)
    os.replace(staging, library)
    return folder


# Where a Linux or macOS distribution puts SDL3's development headers.
_SYSTEM_INCLUDE_DIRS: tuple[Path, ...] = (
    () if os.name == "nt" else (Path("/usr/local/include"), Path("/usr/include"))
)


def _sdl3_include_has_headers(folder: Path) -> bool:
    return (folder / "SDL3" / "SDL_version.h").is_file()


def _linux_host() -> bool:
    """True when the build runs on Linux for this PC (a test seam)."""
    return sys.platform.startswith("linux")


def _linux_sdl3_gap() -> str | None:
    """Why SDL3's development files cannot be used here, or None when they can."""
    import nk_doctor_checks
    gap: str | None = nk_doctor_checks.linux_sdl3_gap()
    return gap


# A Linux package build for this PC asks the planner to check the system's SDL3 and Vulkan
# development files before it generates or compiles anything (#4053). The check is the
# planner's, not this module's: it runs in the environment Make will run in, after every
# refusal about the game itself (an encrypted executable, a changed disc image), and never
# for a build that reuses a finished package and compiles nothing.
_PLANNER_LIBRARY_CHECK_FLAG = "--check-build-libraries"
_BUILD_LIBRARIES_MISSING_PREFIX = "BUILD_LIBRARIES_MISSING: "


def _report_planner_library_refusal(planner_stderr: str, reporter: Any) -> None:
    """Report the planner's BUILD_LIBRARIES_MISSING stop as the build's refusal (#4053).

    The planner stops on it before anything is generated or compiled, so the build did not
    start: it is a preflight failure, which the player shows as "Build not started" with
    the reason. For any other planner failure this returns, and the caller reports a failed
    compile.
    """
    for line in planner_stderr.splitlines():
        if line.startswith(_BUILD_LIBRARIES_MISSING_PREFIX):
            reporter.report("preflight", "FAIL", line.strip())
            reporter.close()
            raise PackageBuildError(line.strip())


# The SDL3 an unpacked Linux release carries beside its player (#4053): bin/libSDL3.so.0 and
# its public headers under bin/include/SDL3. Ubuntu 24.04 packages no SDL3, so there a game
# is compiled against these headers, linked with this library, and given its own copy of it,
# as a Windows package is given SDL3.dll.
LINUX_SDL3_SONAME = "libSDL3.so.0"
LINUX_BUNDLED_SDL3_ENV = "NK_LINUX_BUNDLED_SDL3"
LINUX_SDL3_MAX_BYTES = 64 * 1024 * 1024


def _linux_install_bin() -> Path:
    """bin/ of the install this source tree belongs to (<install>/source/tools/nk_cli.py)."""
    return ROOT.parent / "bin"


def _linux_sdl3_sdk(install_bin: Path, user_root: Path) -> Path:
    """A folder SDL3_DIR can name, made from the install's library and headers.

    The linker wants the library under its development name libSDL3.so, and the install
    holds it under its soname only (and is not this build's to write into), so the two are
    copied to <user data>/cache/linux-sdl3. The folder is named by a digest of what it holds
    and marked complete last, so a stopped copy is made again and a new release gets its own.
    """
    library = install_bin / LINUX_SDL3_SONAME
    if library.stat().st_size > LINUX_SDL3_MAX_BYTES:
        raise PackageBuildError(
            f"LINUX_BUNDLED_SDL3_UNUSABLE: {library} is larger than the "
            f"{LINUX_SDL3_MAX_BYTES} bytes a {LINUX_SDL3_SONAME} can be."
        )
    data = library.read_bytes()
    if data[:4] != b"\x7fELF":
        raise PackageBuildError(f"LINUX_BUNDLED_SDL3_UNUSABLE: {library} is not an ELF file.")
    headers = [(header.name, header.read_bytes())
               for header in sorted((install_bin / "include" / "SDL3").iterdir())
               if header.is_file() and not header.is_symlink() and header.suffix == ".h"]
    digest = hashlib.sha256(hashlib.sha256(data).digest())
    for name, text in headers:
        digest.update(name.encode("utf-8") + b"\0" + hashlib.sha256(text).digest())
    cache_root = _require_child(user_root, user_root / "cache" / "linux-sdl3", "SDL3 cache")
    folder = cache_root / f"sdk-{digest.hexdigest()[:32]}"
    stamp = folder / ".complete"
    if stamp.is_file():
        return folder
    if folder.exists():
        shutil.rmtree(folder)
    (folder / "include" / "SDL3").mkdir(parents=True, mode=0o700)
    (folder / "lib").mkdir(mode=0o700)
    for name, text in headers:
        (folder / "include" / "SDL3" / name).write_bytes(text)
    (folder / "lib" / "libSDL3.so").write_bytes(data)
    stamp.write_text(f"{len(headers)} headers\n", encoding="ascii")
    return folder


def _linux_bundled_sdl3_environment(user_root: Path, environ: Mapping[str, str], *,
                                    sdl3_gap=None) -> dict[str, str]:
    """The variables that make a Linux build use the install's own SDL3, or none.

    Nothing changes when the caller names an SDL3 (SDL3_DIR, SDL3_PATH), when the system
    has SDL3's development files, or when the install carries no SDL3 headers (a development
    checkout). RUNTIME_RUNPATH_ORIGIN=. makes the game look for the library beside itself,
    where the package step puts the copy.
    """
    if environ.get("SDL3_DIR") or environ.get("SDL3_PATH"):
        return {}
    install_bin = _linux_install_bin()
    library = install_bin / LINUX_SDL3_SONAME
    if not library.is_file() or not (install_bin / "include" / "SDL3" / "SDL.h").is_file():
        return {}
    if (sdl3_gap or _linux_sdl3_gap)() is None:
        return {}
    return {
        "SDL3_DIR": _linux_sdl3_sdk(install_bin, user_root).as_posix(),
        "RUNTIME_RUNPATH_ORIGIN": ".",
        LINUX_BUNDLED_SDL3_ENV: str(library),
    }


def _stage_linux_bundled_sdl3(package_dir: Path, environ: Mapping[str, str]) -> None:
    """Give a game built against the install's SDL3 its own copy of that library."""
    source = environ.get(LINUX_BUNDLED_SDL3_ENV)
    if not source:
        return
    target = package_dir / LINUX_SDL3_SONAME
    if target.is_dir() or target.is_symlink():
        raise PackageBuildError(
            f"{LINUX_SDL3_SONAME} staging collision: {target} is not a regular file."
        )
    if not Path(source).is_file():
        raise PackageBuildError(
            f"LINUX_BUNDLED_SDL3_UNUSABLE: {source}, which this game was linked with, is gone."
        )
    shutil.copyfile(source, target)
    target.chmod(0o755)


def _android_sdl3_include(environ: Mapping[str, str]) -> Path | None:
    """The folder holding SDL3/SDL_version.h that an export compiles against.

    SDL3's public headers are the same on every platform, so the host's own (the player's
    toolchain, or the distribution's) serve: SDL3_DIR, then the include folder beside the gcc
    on PATH, then the system folders.
    """
    candidates: list[Path] = []
    if environ.get("SDL3_DIR"):
        candidates.append(Path(environ["SDL3_DIR"]) / "include")
    gcc = shutil.which("gcc", path=environ.get("PATH", ""))
    if gcc:
        candidates.append(Path(gcc).resolve().parent.parent / "include")
    candidates.extend(_SYSTEM_INCLUDE_DIRS)
    return next((folder for folder in candidates if _sdl3_include_has_headers(folder)), None)


def _android_sdl3_header_copy(source: Path, user_root: Path) -> Path:
    """Copy SDL3's (and SDL3_ttf's) headers out of `source` into a folder that holds only them.

    A host include folder (MSYS2's ucrt64/include) also holds that host's C library
    headers, which would shadow the NDK's on an Android compile, so the title is compiled
    against a private copy of the two SDL folders alone. The copy is named by a digest of
    its files and marked complete last, so a stopped copy is made again.
    """
    files: list[tuple[str, bytes]] = []
    for subfolder in ("SDL3", "SDL3_ttf"):
        if not (source / subfolder).is_dir():
            continue
        for header in sorted((source / subfolder).iterdir()):
            if header.is_file() and header.suffix == ".h":
                files.append((f"{subfolder}/{header.name}", header.read_bytes()))
    digest = hashlib.sha256()
    for name, data in files:
        digest.update(name.encode("utf-8") + b"\0" + hashlib.sha256(data).digest())
    cache_root = _require_child(user_root, user_root / "cache" / "android-sdl3", "SDL3 cache")
    folder = cache_root / f"include-{digest.hexdigest()[:32]}"
    stamp = folder / ".complete"
    if stamp.is_file():
        return folder
    if folder.exists():
        shutil.rmtree(folder)
    for name, data in files:
        target = folder / name
        target.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
        target.write_bytes(data)
    stamp.write_text(f"{len(files)} headers\n", encoding="ascii")
    return folder


def _android_cc_configured(environ: Mapping[str, str]) -> bool:
    """True when CC already names a Clang for an Android target (the developer route)."""
    if not environ.get("CC"):
        return False
    target = package_cache.compiler_target(dict(environ), repository_root=ROOT)
    return re.fullmatch(r"aarch64-[a-z0-9_]*-?linux-android\d*", target) is not None


def _android_export_environment(args: argparse.Namespace, user_root: Path,
                                environ: Mapping[str, str]) -> dict[str, str]:
    """The Make variables an Android export sets: CC and the SDL3 the title links.

    What the command names (--android-ndk, --android-apk) comes first, then what the
    environment already sets (CC naming an Android Clang, ANDROID_SDL3_INCLUDE,
    ANDROID_SDL3_LIBDIR), then discovery. A missing piece stops the build by name.
    """
    overrides: dict[str, str] = {}
    explicit_ndk = getattr(args, "android_ndk", None)
    if explicit_ndk is not None or not _android_cc_configured(environ):
        overrides["CC"] = _resolve_android_ndk_clang(explicit_ndk, environ).as_posix()
    apk = getattr(args, "android_apk", None)
    if apk is not None:
        overrides["ANDROID_SDL3_LIBDIR"] = _android_sdl3_from_apk(apk, user_root).as_posix()
    elif not (environ.get("ANDROID_SDL3_LIBDIR") and
              (Path(environ["ANDROID_SDL3_LIBDIR"]) / "libSDL3.so").is_file()):
        raise PackageBuildError(
            "ANDROID_APK_REQUIRED: a build for Android links the SDL3 of the Nakagawa app that "
            "will load it. Name the arm64 Nakagawa APK you install on the device with "
            "--android-apk."
        )
    include = Path(environ["ANDROID_SDL3_INCLUDE"]) if environ.get("ANDROID_SDL3_INCLUDE") else None
    if include is None or not _sdl3_include_has_headers(include):
        found = _android_sdl3_include(environ)
        if found is None:
            raise PackageBuildError(
                "ANDROID_SDL3_HEADERS_MISSING: SDL3's headers (SDL3/SDL_version.h) were not "
                "found beside the build toolchain. Install the player's build tools, or name "
                "the folder that holds SDL3/ with ANDROID_SDL3_INCLUDE."
            )
        include = _android_sdl3_header_copy(found, user_root)
        overrides["ANDROID_SDL3_INCLUDE"] = include.as_posix()
    if not environ.get("ANDROID_SDL3_TTF_INCLUDE") and (include / "SDL3_ttf" / "SDL_ttf.h").is_file():
        overrides["ANDROID_SDL3_TTF_INCLUDE"] = include.as_posix()
    return overrides


@contextlib.contextmanager
def _environment_overrides(overrides: Mapping[str, str]):
    """Set `overrides` in os.environ for the block, then restore every value it replaced."""
    previous = {name: os.environ.get(name) for name in overrides}
    os.environ.update(overrides)
    try:
        yield
    finally:
        for name, value in previous.items():
            if value is None:
                os.environ.pop(name, None)
            else:
                os.environ[name] = value


def _find_sdl3_runtime_dll() -> Path | None:
    candidates: list[Path] = []
    configured_dll = os.environ.get("SDL3_DLL")
    if configured_dll:
        candidates.append(Path(configured_dll))
    configured_root = os.environ.get("SDL3_DIR") or os.environ.get("SDL3_PATH")
    if configured_root:
        root = Path(configured_root)
        candidates.extend((root / "bin" / "SDL3.dll", root / "lib" / "SDL3.dll",
                           root / "SDL3.dll"))
    gcc = shutil.which("gcc")
    if gcc:
        candidates.append(Path(gcc).resolve().parent / "SDL3.dll")
    return next((candidate for candidate in candidates if candidate.is_file()), None)


def _find_configured_runtime_dll(filename: str) -> Path | None:
    candidates: list[Path] = []
    # SDL's neighbours supply iconv first. For the Vulkan loader, try the SDK
    # used by the build before looking beside an explicit SDL DLL (#4422).
    providers = ("SDL3_DLL", "VULKAN_SDK", "VK_SDK_PATH")
    if filename == "vulkan-1.dll":
        providers = ("VULKAN_SDK", "VK_SDK_PATH", "SDL3_DLL")
    for variable in (*providers, "SDL3_DIR", "SDL3_PATH"):
        configured_root = os.environ.get(variable)
        if configured_root:
            root = Path(configured_root)
            if variable == "SDL3_DLL":
                candidates.append(root.parent / filename)
                continue
            candidates.extend((root / "Bin" / filename,
                               root / "bin" / filename,
                               root / filename))
    gcc = shutil.which("gcc")
    if gcc:
        candidates.append(Path(gcc).resolve().parent / filename)
    return next((candidate for candidate in candidates if candidate.is_file()), None)


def _runtime_dll_stager():
    """The runtime DLL stager module, imported on first use.

    Importing it loads the third-party notice inventory and the codegen planner, which only
    a package build needs, so the CLI's other commands never pay for it. A notice inventory
    the stager cannot load is a named package-build failure, not a traceback.
    """
    module = globals().get("_runtime_dlls")
    if module is None:
        from title_codegen_plan import PackageRouteError
        try:
            import stage_runtime_dlls as module
        except PackageRouteError as exc:
            raise PackageBuildError(
                f"the runtime DLL stager could not load the notice inventory: {exc}"
            ) from exc
        globals()["_runtime_dlls"] = module
    return module


def __getattr__(name: str):
    """``nk_cli._runtime_dlls`` is the stager module, resolved on first access (tests patch it there)."""
    if name == "_runtime_dlls":
        return _runtime_dll_stager()
    raise AttributeError(f"module {__name__!r} has no attribute {name!r}")


def _stage_runtime_assets(package_dir: Path, *, target: str = "host") -> None:
    vfpu_source = ROOT / "assets" / "vfpu"
    if vfpu_source.is_dir():
        vfpu_target = package_dir / "assets" / "vfpu"
        if (package_dir / "assets").is_file():
            raise PackageBuildError(
                f"VFPU asset staging collision: {package_dir / 'assets'} is a file, expecting a directory."
            )
        if vfpu_target.is_file():
            raise PackageBuildError(
                f"VFPU asset staging collision: {vfpu_target} is a file, expecting a directory."
            )
        shutil.copytree(vfpu_source, vfpu_target, dirs_exist_ok=True)
    if _linux_host() and target == "host":
        _stage_linux_bundled_sdl3(package_dir, os.environ)
    # The Windows runtime DLLs belong to a package the PC runs, not to an Android one.
    windows_runtime = _windows_host() and target == "host"
    if windows_runtime and not (package_dir / "SDL3.dll").is_file():
        if (package_dir / "SDL3.dll").is_dir():
            raise PackageBuildError(
                f"SDL3.dll staging collision: {package_dir / 'SDL3.dll'} is a directory, expecting a file."
            )
        found = _find_sdl3_runtime_dll()
        if found is None:
            raise PackageBuildError(
                "SDL3.dll was not bundled in the package and could not be resolved from "
                "SDL3_DIR or the active UCRT64 toolchain PATH; retry the pinned prerequisites."
            )
        shutil.copyfile(found, package_dir / "SDL3.dll")
    if windows_runtime and not (package_dir / "libiconv-2.dll").is_file():
        if (package_dir / "libiconv-2.dll").is_dir():
            raise PackageBuildError(
                f"libiconv-2.dll staging collision: {package_dir / 'libiconv-2.dll'} is a directory, expecting a file."
            )
        found = _find_configured_runtime_dll("libiconv-2.dll")
        if found is None:
            raise PackageBuildError(
                "libiconv-2.dll, required by the packaged SDL3 runtime, could not be resolved from "
                "SDL3_DIR or the active UCRT64 toolchain PATH; retry the pinned prerequisites."
            )
        shutil.copyfile(found, package_dir / "libiconv-2.dll")
    if windows_runtime and not (package_dir / "vulkan-1.dll").is_file():
        if (package_dir / "vulkan-1.dll").is_dir():
            raise PackageBuildError(
                f"vulkan-1.dll staging collision: {package_dir / 'vulkan-1.dll'} is a directory, expecting a file."
            )
        found = _find_configured_runtime_dll("vulkan-1.dll")
        if found is None:
            raise PackageBuildError(
                "vulkan-1.dll was not bundled in the package and could not be resolved from "
                "VULKAN_SDK, SDL3_DIR, or the active UCRT64 toolchain PATH; retry the pinned prerequisites."
            )
        shutil.copyfile(found, package_dir / "vulkan-1.dll")
    if windows_runtime:
        # The SDL3_ttf readable-font closure (#421), through the same mechanical
        # step the Makefile's player target uses. The prerequisite installer
        # (#324) does not provide it yet, so a package without it still builds.
        # There is no bitmap fallback font: without it the title runs with its
        # in-game UI (Ace text, readout, notices) turned off and says why. A staging
        # collision is not that case: a damaged staging target refuses the build.
        stager = _runtime_dll_stager()
        try:
            stager.stage_runtime_dlls(package_dir, roots=("SDL3_ttf.dll",), notices=False)
        except stager.StagingCollisionError as exc:
            raise PackageBuildError(str(exc)) from exc
        except stager.StageError as exc:
            print(f"warning: the readable UI font runtime was not staged: {exc}. "
                  "This package runs without its in-game UI (Ace text, readout and "
                  "notices). Install the MSYS2 UCRT64 sdl3-ttf package, then build "
                  "again.", file=sys.stderr)


def _installed_package_cache_references(
    cache_dir: Path,
) -> tuple[set[Path], set[str]] | None:
    """Return installed package entries/stages that pruning must leave intact.

    An unreadable v2/v3 package manifest makes the references ambiguous. In that
    case pruning is skipped instead of risking an entry the installed package
    still needs for repair.
    """
    if cache_dir.is_symlink():
        return None
    cache_dir = cache_dir.resolve(strict=False)
    disc_id = cache_dir.name.upper()
    try:
        user_root = cache_dir.parents[2]
    except IndexError:
        return None
    # The PC's packages, and the disc's Android export, whose cache entry a PC build
    # would otherwise prune.
    package_dirs: list[Path] = []
    for packages_root in (user_root / "packages",
                          android_export_root(user_root, disc_id) / "packages"):
        if packages_root.is_symlink():
            return None
        if not packages_root.is_dir():
            continue
        try:
            package_dirs.extend(packages_root.iterdir())
        except OSError:
            return None

    protected_entries: set[Path] = set()
    protected_stages: set[str] = set()
    for package_dir in package_dirs:
        if not (
            package_dir.name.upper() == disc_id
            or package_dir.name.upper().startswith(disc_id + "-")
        ):
            continue
        if package_dir.is_symlink():
            return None
        if not package_dir.is_dir():
            continue
        package_path = package_dir / "package.json"
        if package_path.is_symlink():
            return None
        if not package_path.is_file():
            continue
        try:
            document = package_cache.read_bounded_json(package_path)
        except (OSError, ValueError):
            return None
        if not isinstance(document, dict):
            return None
        schema = document.get("schema_version")
        if type(schema) is not int:
            return None
        if schema < 2:
            continue
        if schema not in {2, 3}:
            return None
        cache_key = package_cache.package_cache_key(package_dir)
        if cache_key is None:
            return None
        entry = package_cache.cache_entry_root(cache_dir, cache_key)
        if entry.is_dir() and not entry.is_symlink():
            protected_entries.add(entry)
        try:
            protected_stages.add(package_cache.aot_stage_cache_key(cache_key))
        except package_cache.PackageCacheError:
            return None
    return protected_entries, protected_stages


def _prune_package_cache(cache_dir: Path, protected_entry: Path | None = None) -> None:
    references = _installed_package_cache_references(cache_dir)
    if references is None:
        print("CACHE_PRUNE_SKIPPED: installed package identity is unreadable; cache entries retained")
        return
    protected_entries, protected_stages = references
    if protected_entry is not None:
        protected_entry = protected_entry.resolve(strict=False)
        if protected_entry.is_dir() and not protected_entry.is_symlink():
            protected_entries.add(protected_entry)
    previous_limit = package_cache.cache_entry_limit()
    removed, remaining = package_cache.prune_cache(
        cache_dir,
        max_entries=len(protected_entries) + previous_limit,
        protected_entries=protected_entries,
    )
    removed_stages, remaining_stages = package_cache.prune_aot_stages(
        cache_dir,
        protected_stage_keys=protected_stages,
        max_previous=previous_limit,
    )
    if removed or removed_stages:
        print(
            f"CACHE_PRUNED: removed {removed} package entries and {removed_stages} AOT stages; "
            f"retained {remaining} entries and {remaining_stages} AOT stages"
        )


def _package_codegen_options(manifest: dict, environment: dict[str, str]) -> dict:
    executable = manifest["executable"]
    spans = executable.get("extra_executable_spans", [])
    title_extra_spans = ""
    if spans:
        title_extra_spans = ",".join(
            f"0x{int(span['start']):08x},0x{int(span['end']):08x}" for span in spans
        )
    options = {
        "base": f"0x{int(executable['base']):08x}",
        "entry": f"0x{int(executable['entry']):08x}",
        "title_extra_spans": title_extra_spans,
        "profile": manifest.get("codegen_profile", "none"),
        "funcs_per_chunk": 2000,
        "optional_modules": [],
        "codegen_tool": environment.get("CODEGEN_TOOL", "tools/codegen.py"),
        "codegen_user_args": environment.get("CODEGEN_USER_ARGS", ""),
        "lle_cpu": environment.get("LLE_CPU", ""),
        "stale_code_policy": environment.get(
            "STALE_CODE_POLICY", environment.get("SR_STALE_POLICY", "")
        ),
        # Mirrors the planner: a package chunks by size unless the caller set a target.
        "chunk_target_bytes": package_cache.package_chunking(environment)["CHUNK_TARGET_BYTES"],
        # The planner writes this into the package's cache metadata, so the key must carry it too.
        "planner_sha256": package_cache.sha256_file(ROOT / "tools" / "title_codegen_plan.py"),
    }
    # `make NAN_TRAP=1` adds --nan-trap to codegen inside the Makefile, out of sight of
    # CODEGEN_USER_ARGS above. Named only when on, so untrapped keys are unchanged.
    if package_cache.nan_trap_enabled(environment):
        options["nan_trap"] = True
    enhancement = package_cache.enhancement_package_options(environment)
    if "enhancement_explicit_symbol_map" in enhancement:
        options["codegen_user_args"] = package_cache.package_codegen_user_args(environment)
    options.update(enhancement)
    # Mirrors the planner: the LLVM IR backend (#330) names its sources and toolchain.
    options.update(package_cache.llvm_backend_options(environment, repository_root=ROOT))
    # Mirrors the planner: how many code captures the build translates (#4010).
    options.update(package_cache.code_capture_options(options["codegen_user_args"]))
    return options


def _current_package_cache_key(
    manifest: dict,
    manifest_path: Path,
    executable_sha256: str,
    module_dir: Path | None,
    psp_header: Path | None,
    title_input_identity: dict,
    *,
    public_safe: bool = True,
    instruction_trace: bool = False,
    enhancement_package_path: Path | None = None,
    code_hook_package_path: Path | None = None,
    target: str = "host",
) -> package_cache.PackageCacheKey:
    import title_codegen_plan

    selected_modules = [
        module for module in manifest.get("modules", [])
        if module.get("role") == "guest-prx" and module.get("required", False)
    ]
    module_hashes = []
    for module in sorted(selected_modules, key=lambda item: item["name"]):
        if module_dir is None:
            raise PackageBuildError(f"Required guest PRX {module['name']} is unavailable for cache identity.")
        module_path = module_dir / module["name"]
        if not module_path.is_file():
            raise PackageBuildError(f"Required guest PRX {module['name']} is unavailable for cache identity.")
        module_hashes.append({
            "name": module["name"],
            # The planner's spelling (an address, or "runtime" for a module the guest
            # allocator places), so both routes derive one cache key.
            "load_address": title_codegen_plan._module_placement_text(module),
            "sha256": package_cache.sha256_file(module_path),
        })
    input_hashes = {
        "manifest": {"sha256": package_cache.sha256_file(manifest_path)},
        "executable": {"sha256": executable_sha256},
        "modules": module_hashes,
        "psp_header": (
            {"sha256": package_cache.sha256_file(psp_header)}
            if psp_header is not None else None
        ),
    }
    environment = _runtime_build_environment(instruction_trace=instruction_trace)
    # The planner compiles with these when the environment sets none; the key must agree.
    environment.update(package_cache.package_optimization(environment))
    environment.update(_package_environment(enhancement_package_path, code_hook_package_path))
    try:
        options = _package_codegen_options(manifest, environment)
        # Mirrors the planner: an Android package names the APK libSDL3.so it links (#3967).
        sdl3_library_sha256 = package_cache.android_sdl3_library_sha256(environment, target=target)
    except package_cache.PackageCacheError as exc:
        raise PackageBuildError(str(exc)) from exc
    return package_cache.build_cache_key(
        input_hashes=input_hashes,
        title_input_identity=title_input_identity,
        codegen_options=options,
        analyzer_sha256=package_cache.analyzer_sources_sha256(ROOT / "tools"),
        codegen_sha256=package_cache.sha256_file(ROOT / "tools" / "codegen.py"),
        compiler=package_cache.compiler_identity(
            environment.get("CC", "gcc"), repository_root=ROOT, environment=environment
        ),
        target=package_cache.compiler_target(environment, repository_root=ROOT),
        runtime_source_digest=package_cache.source_tree_digest(ROOT),
        compile_flags=package_cache.native_compile_flags(
            public_safe=public_safe, environment=environment
        ),
        link_flags=environment.get("LDFLAGS", ""),
        sdl3_library_sha256=sdl3_library_sha256,
    )


# Windows refuses to rename a folder while any file inside it is open, and an
# antivirus scan of the package executable that was just copied holds such a
# handle for a moment (#308 sweep: "[WinError 5] Access is denied" on the final
# rename of an otherwise valid package). The rename is retried for about ten
# seconds before the build stops with a named boundary; no other error retries.
PACKAGE_PROMOTION_RETRY_DELAYS_S = (0.1, 0.25, 0.5, 1.0, 2.0, 2.0, 2.0, 2.0)


def _is_transient_folder_lock(exc: OSError) -> bool:
    # [WinError 5] access denied and [WinError 32] sharing violation: another
    # process (an antivirus scan, an indexer) has a file inside the folder open.
    return isinstance(exc, PermissionError) or getattr(exc, "winerror", None) in (5, 32)


def _replace_package_folder(source: Path, target: Path, *, sleeper=None,
                            delays=None) -> None:
    if sleeper is None:
        sleeper = time.sleep
    if delays is None:
        delays = PACKAGE_PROMOTION_RETRY_DELAYS_S if os.name == "nt" else ()
    for delay in (*delays, None):
        try:
            os.replace(source, target)
            return
        except OSError as exc:
            if not _is_transient_folder_lock(exc):
                raise
            if delay is None:
                raise PackageBuildError(
                    "PACKAGE_FOLDER_LOCKED: Windows kept the new package folder in use, so it "
                    "could not be moved into place (an antivirus scan of the new files can do "
                    f"this). Wait a moment, then build again. Detail: {exc}"
                ) from exc
            sleeper(delay)


def _restore_interrupted_swap(target_dir: Path, cache_dir: Path) -> Path | None:
    """Put back the package an interrupted swap left aside, and return where it was.

    _swap_in_package_folder moves the old package to
    ``cache_dir/previous-<target name>-<ns>`` before it moves the new one in. A
    build stopped between the two renames (a cancel, a closed player, a Windows
    lock that outlasted its retries and then the process) leaves no package in
    place. The next build of that package puts its newest backup back before it
    decides anything, so a stopped rebuild costs the user no package that played.
    Every variant of a disc (the authentic package, an enhanced one, a code-hook
    one) shares one cache folder, so only the backups named for this target are
    looked at: another variant's package is never moved into this one's folder.
    """
    if target_dir.exists() or target_dir.is_symlink() or not cache_dir.is_dir():
        return None
    prefix = _swap_backup_prefix(target_dir)
    try:
        backups = [
            path for path in cache_dir.iterdir()
            if path.name.startswith(prefix) and path.name[len(prefix):].isdigit()
            and path.is_dir() and not path.is_symlink()
        ]
    except OSError as exc:
        raise PackageBuildError(
            f"PACKAGE_RESTORE_UNREADABLE: the package cache folder could not be read, so a "
            f"package an interrupted build moved aside could not be looked for. Detail: {exc}"
        ) from exc
    if not backups:
        return None
    newest = max(backups, key=lambda path: int(path.name[len(prefix):]))
    # The backup was renamed out of target_dir's parent, so the two share a file system
    # and the rename back needs no copy; the parent itself may have been removed since.
    target_dir.parent.mkdir(parents=True, exist_ok=True)
    _replace_package_folder(newest, target_dir)
    return newest


def _swap_backup_prefix(target_dir: Path) -> str:
    """The name prefix of the backups _swap_in_package_folder parks for target_dir.

    An Android export's package has the disc's own folder name, so its backups carry an
    `android-` mark: an interrupted export is never restored as the PC's package, nor the
    PC's package as the export.
    """
    if _is_android_export_package(target_dir):
        return f"previous-android-{target_dir.name}-"
    return f"previous-{target_dir.name}-"


def _swap_in_package_folder(staging: Path, target_dir: Path, cache_dir: Path) -> Path | None:
    """Move a verified staging folder into place and return the previous package.

    The previous package moves aside to a backup the caller removes once the new
    one is committed; if the staging folder cannot be moved, it is put back.
    Both renames ride out a transient Windows file lock.
    """
    if target_dir.exists() and target_dir.is_symlink():
        raise PackageBuildError("Existing package destination is a symlink; refusing to replace it.")
    backup = (cache_dir / f"{_swap_backup_prefix(target_dir)}{time.time_ns()}"
              if target_dir.exists() else None)
    if backup is not None:
        _replace_package_folder(target_dir, backup)
    try:
        _replace_package_folder(staging, target_dir)
    except (OSError, PackageBuildError):
        if backup is not None and not target_dir.exists():
            os.replace(backup, target_dir)
        raise
    return backup


def _package_tree_file_bytes(root: Path) -> int:
    """Count package file bytes without following links or overflowing uint64."""
    max_bytes = (1 << 64) - 1
    if root.is_symlink() or not root.is_dir():
        raise PackageBuildError("Package output is not a safe directory for disk-space checks.")
    total = 0
    def fail_walk(error: OSError) -> None:
        raise error

    for parent_text, directories, filenames in os.walk(
        root, followlinks=False, onerror=fail_walk
    ):
        parent = Path(parent_text)
        for name in directories:
            if (parent / name).is_symlink():
                raise PackageBuildError("Package output contains a symlink; disk-space check refused.")
        for name in filenames:
            path = parent / name
            if path.is_symlink() or not path.is_file():
                raise PackageBuildError("Package output contains a non-regular file; disk-space check refused.")
            size = path.stat(follow_symlinks=False).st_size
            if size < 0 or size > max_bytes - total:
                raise PackageBuildError("Package output exceeds the supported disk-space check bound.")
            total += size
    return total


def _package_disk_space_message(needed_bytes: int, free_bytes: int, *, remaining: bool = False) -> str:
    if remaining:
        detail = (
            f"At least {needed_bytes:,} more bytes of package files remain to copy"
            if needed_bytes
            else "The package file data was copied, but staging metadata needs more space"
        )
    else:
        detail = f"The package needs at least {needed_bytes:,} bytes for its files"
    return f"PACKAGE_DISK_FULL: {detail}; {free_bytes:,} bytes are free."


def _is_disk_full_error(exc: OSError) -> bool:
    if exc.errno == errno.ENOSPC or getattr(exc, "winerror", None) in {39, 112}:
        return True
    if isinstance(exc, shutil.Error) and exc.args and isinstance(exc.args[0], list):
        return any(
            isinstance(item, tuple) and len(item) >= 3
            and isinstance(item[2], OSError) and _is_disk_full_error(item[2])
            for item in exc.args[0]
        )
    return False


def _require_package_staging_space(package_dir: Path, destination_dir: Path) -> int:
    """Fail before package promotion when known file data exceeds destination free space."""
    needed_bytes = _package_tree_file_bytes(package_dir)
    free_bytes = shutil.disk_usage(destination_dir).free
    if not _same_volume(package_dir, destination_dir) and needed_bytes > free_bytes:
        raise PackageBuildError(_package_disk_space_message(needed_bytes, free_bytes))
    return needed_bytes


def _same_volume(left: Path, right: Path) -> bool:
    try:
        return os.stat(left).st_dev == os.stat(right).st_dev
    except OSError:
        return False


def _link_fallback_allowed(exc: OSError) -> bool:
    return (
        exc.errno in {errno.EACCES, errno.EPERM, errno.EXDEV}
        or exc.errno in {getattr(errno, "ENOTSUP", -1), getattr(errno, "EOPNOTSUPP", -1)}
        or getattr(exc, "winerror", None) in {1, 5, 17, 50, 1314}
    )


def _hardlink_or_copy(
    source: str, destination: str, copy_stats: dict[str, int] | None = None
) -> str:
    """Share immutable package files on one volume; copy when linking is unavailable."""
    try:
        os.link(source, destination)
    except OSError as exc:
        if not _link_fallback_allowed(exc):
            raise
        size = os.stat(source).st_size
        if copy_stats is not None:
            copy_stats["fallback_bytes"] += size
        try:
            shutil.copy2(source, destination)
        except OSError:
            if copy_stats is not None and Path(destination).is_file():
                copy_stats["copied_bytes"] += min(
                    size, Path(destination).stat().st_size
                )
            raise
        if copy_stats is not None:
            copy_stats["copied_bytes"] += size
    return destination


def _copy_package_for_promotion(
    package_dir: Path, staging_dir: Path, destination_dir: Path, needed_bytes: int, *,
    archive_user_root: Path | None,
) -> None:
    """The package copy of both promotion routes (a fresh build, a cache entry).

    ``archive_user_root`` (an archive build, #4212): the copy's source and the folder that
    receives it are held to the one redirect rule (_archive_plain_path) from that data folder,
    the copy reads the path the rule returns, and the source is judged again once the copy is
    done, so a link swapped in while it ran is refused too."""
    if archive_user_root is not None:
        package_dir = _archive_plain_path(archive_user_root, package_dir, "the copied package")
        _archive_plain_path(archive_user_root, staging_dir.parent, "the package destination")
    _copy_package_tree_with_space_diagnostics(
        package_dir, staging_dir, destination_dir, needed_bytes)
    if archive_user_root is not None:
        _archive_plain_path(archive_user_root, package_dir, "the copied package")


def _copy_package_tree_with_space_diagnostics(
    package_dir: Path, staging_dir: Path, destination_dir: Path, needed_bytes: int
) -> None:
    copy_stats = {"fallback_bytes": 0, "copied_bytes": 0}
    directories: list[tuple[Path, Path]] = []
    try:
        staging_dir.mkdir(parents=True)
        directories.append((package_dir, staging_dir))
        for source in sorted(package_dir.rglob("*")):
            # A junction (any reparse point that stands for another entry) redirects like a
            # symlink (#4212): sorted, it comes before anything listed through it, so nothing
            # behind it is copied.
            if _is_redirect(source, any_reparse_point=False):
                raise PackageBuildError("Package copy source contains a symlink or junction.")
            relative = source.relative_to(package_dir)
            destination = staging_dir / relative
            if source.is_dir():
                destination.mkdir(parents=True, exist_ok=True)
                directories.append((source, destination))
            elif source.is_file():
                destination.parent.mkdir(parents=True, exist_ok=True)
                _hardlink_or_copy(str(source), str(destination), copy_stats)
        for source, destination in reversed(directories):
            shutil.copystat(source, destination)
    except OSError as exc:
        if not _is_disk_full_error(exc):
            raise
        remaining_bytes = max(
            0, copy_stats["fallback_bytes"] - copy_stats["copied_bytes"]
        )
        free_bytes = shutil.disk_usage(destination_dir).free
        raise PackageBuildError(
            _package_disk_space_message(remaining_bytes, free_bytes, remaining=True)
        ) from exc


def _promote_cache_entry(entry_package: Path, target_dir: Path, cache_dir: Path,
                         cache_key: dict, user_root: Path, disc_id: str, *,
                         bind_completion: bool = False) -> str | None:
    """Copy a validated cache entry into place, re-validating the copy before promotion.

    With ``bind_completion`` (an archive build), returns the digest of the completion manifest
    the copy's validation accepted (_validate_package_bound); otherwise None."""
    if target_dir.parent.is_symlink():
        raise PackageBuildError("Package destination root is a symlink; refusing to write outside per-user data.")
    # Checked again before the copy: the copy reads the entry's folders as they are now.
    _refuse_redirected_cache_entry(user_root, cache_dir, entry_package,
                                   write_archive=bind_completion)
    target_dir.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    _require_child(user_root, target_dir.parent, "Package destination root")
    needed_bytes = _require_package_staging_space(entry_package, target_dir.parent)
    try:
        staging = Path(tempfile.mkdtemp(prefix=f".{disc_id}.staging-", dir=target_dir.parent))
    except OSError as exc:
        if not _is_disk_full_error(exc):
            raise
        free_bytes = shutil.disk_usage(target_dir.parent).free
        raise PackageBuildError(
            _package_disk_space_message(needed_bytes, free_bytes)
        ) from exc
    shutil.rmtree(staging)
    completion: str | None = None
    try:
        _copy_package_for_promotion(
            entry_package, staging, target_dir.parent, needed_bytes,
            archive_user_root=user_root if bind_completion else None,
        )
        staged_valid, staged_reason, completion = _validate_package_bound(
            staging, cache_key, bind=bind_completion)
        if not staged_valid:
            raise PackageBuildError(
                f"Copied package cache entry failed validation ({staged_reason}); refusing to promote it."
            )
        backup = _swap_in_package_folder(staging, target_dir, cache_dir)
        if backup is not None:
            shutil.rmtree(backup, ignore_errors=True)
    finally:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
    return completion


def _report_reused_package_stages(stage_observer) -> None:
    # A validated cache entry satisfies codegen, compile and packaging: report them as
    # passed so a bring-up run that reuses a package still records every stage.
    if stage_observer is None:
        return
    for stage in ("codegen", "compile", "build_package"):
        stage_observer(stage, "PASS", 0)


class _BuildProgressReporter:
    def __init__(self, dest: str | Path | None, log_file: Path | None = None):
        self.dest = dest
        self.log_file = log_file
        self.current_stage = "preflight"
        self._out_stream = None
        self._log_stream = None
        self._failed = False
        self.is_json_stdout = False
        self._saved_stdout = None

        if log_file:
            lf = Path(log_file)
            lf.parent.mkdir(parents=True, exist_ok=True)
            self._log_stream = lf.open("a", encoding="utf-8")

        if dest:
            if str(dest) == "-":
                self.is_json_stdout = True
                self._out_stream = sys.__stdout__ or sys.stdout
                self._saved_stdout = sys.stdout
                sys.stdout = self._log_stream if self._log_stream is not None else io.StringIO()
            else:
                p = Path(dest)
                p.parent.mkdir(parents=True, exist_ok=True)
                self._out_stream = p.open("a", encoding="utf-8")

    def report(self, stage: str, status: str, message: str,
               detail: str | None = None, *, completed: int | None = None,
               total: int | None = None, notice: str | None = None,
               speed: str | None = None) -> None:
        self.current_stage = stage
        if status == "FAIL":
            self._failed = True
        payload: dict[str, str | int] = {"stage": stage, "status": status, "message": message}
        if detail:
            payload["detail"] = detail
        if completed is not None and total is not None:
            payload["completed"] = completed
            payload["total"] = total
        if notice:
            payload["notice"] = notice
        if speed:
            payload["speed"] = speed
        line = json.dumps(payload, ensure_ascii=False) + "\n"
        if self._out_stream is not None:
            self._out_stream.write(line)
            self._out_stream.flush()
        if self._log_stream is not None:
            self._log_stream.write(f"[{stage}] {status}: {message}\n")
            if detail:
                self._log_stream.write(f"DETAIL: {detail}\n")
            self._log_stream.flush()

    def report_failure(self, message: str, detail: str | None = None) -> None:
        if not self._failed:
            self.report(self.current_stage, "FAIL", message, detail=detail)

    def log(self, text: str) -> None:
        if self._log_stream is not None:
            self._log_stream.write(text)
            if not text.endswith("\n"):
                self._log_stream.write("\n")
            self._log_stream.flush()

    def log_output(self, text: str, stream: TextIO) -> None:
        """Echo planner output only when the stream has a separate destination."""
        self.log(text)
        if self.is_json_stdout:
            return
        if self._log_stream is not None:
            # The player also redirects stdout and stderr to --log-file.
            try:
                if os.path.sameopenfile(stream.fileno(), self._log_stream.fileno()):
                    return
            except (AttributeError, OSError, ValueError):
                # A captured console stream may have no file descriptor.
                pass
        stream.write(text)

    def close(self) -> None:
        if self._saved_stdout is not None:
            sys.stdout = self._saved_stdout
            self._saved_stdout = None
        if self._out_stream is not None and self._out_stream is not sys.__stdout__ and self._out_stream is not sys.stdout:
            try:
                self._out_stream.close()
            except OSError:
                pass
            self._out_stream = None
        if self._log_stream is not None:
            try:
                self._log_stream.close()
            except OSError:
                pass
            self._log_stream = None


# The planner appends {"completed": N, "total": M} lines here while Make compiles
# (title_codegen_plan.COMPILE_PROGRESS_FILE_ENV).
_COMPILE_PROGRESS_FILE_ENV = "NK_COMPILE_PROGRESS_FILE"
# Compiled objects are shared between package builds from here, inside the player data
# folder (nk_core.package_cache OBJECT_CACHE_DIR_ENV / OBJECT_CACHE_ROOT_PARTS). Setting
# the variable to 0 turns the reuse off for one build.
_OBJECT_CACHE_DIR_ENV = "NK_OBJECT_CACHE_DIR"
_OBJECT_CACHE_ROOT_PARTS = ("cache", "objects")
# The system libraries a disc carries are shared through their own folder, which the
# player's Settings can turn off (--no-shared-libraries) and clear
# (SHARED_LIBRARY_CACHE_DIR_ENV / SHARED_LIBRARY_CACHE_ROOT_PARTS there).
_SHARED_LIBRARY_CACHE_DIR_ENV = "NK_SHARED_LIBRARY_CACHE_DIR"
_SHARED_LIBRARY_CACHE_ROOT_PARTS = ("cache", "shared-libraries")
# The player's Settings > Build speed (--build-speed), passed to the planner, which sizes
# the Make jobs from it (title_codegen_plan.PACKAGE_BUILD_SPEEDS and
# PACKAGE_BUILD_SPEED_ENV). NK_PACKAGE_JOBS (PACKAGE_BUILD_JOBS_ENV there) stays the
# expert override of the job count.
_BUILD_SPEEDS = ("background", "balanced", "fastest")
_BUILD_SPEED_DEFAULT = "balanced"
_BUILD_SPEED_ENV = "NK_PACKAGE_BUILD_SPEED"
_PACKAGE_JOBS_ENV = "NK_PACKAGE_JOBS"
# Win32 priority classes (GetPriorityClass / SetPriorityClass).
_WIN32_IDLE_PRIORITY_CLASS = 0x40
_WIN32_BELOW_NORMAL_PRIORITY_CLASS = 0x4000
# The nice value a Background build runs at on POSIX (NK_PLATFORM_LOW_PRIORITY_NICE in
# src/core/nk_platform.h, which the player starts the build at).
_LOW_PRIORITY_NICE = 10


def lower_build_priority() -> bool:
    """Run this process, and every process it starts, below normal priority.

    A Background build from the player already starts low; this makes one started from
    a terminal low as well. A process already at a lower priority keeps it. True when the
    process now runs below normal.
    """
    # sys.platform, not os.name, so that type checkers narrow the platform-only calls.
    if sys.platform == "win32":
        import ctypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.GetCurrentProcess.restype = ctypes.c_void_p
        kernel32.GetPriorityClass.argtypes = [ctypes.c_void_p]
        kernel32.GetPriorityClass.restype = ctypes.c_uint32
        kernel32.SetPriorityClass.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        kernel32.SetPriorityClass.restype = ctypes.c_int
        process = kernel32.GetCurrentProcess()
        if kernel32.GetPriorityClass(process) in (_WIN32_IDLE_PRIORITY_CLASS,
                                                  _WIN32_BELOW_NORMAL_PRIORITY_CLASS):
            return True
        return bool(kernel32.SetPriorityClass(process, _WIN32_BELOW_NORMAL_PRIORITY_CLASS))
    try:
        if os.getpriority(os.PRIO_PROCESS, 0) < _LOW_PRIORITY_NICE:
            os.setpriority(os.PRIO_PROCESS, 0, _LOW_PRIORITY_NICE)
        return True
    except OSError:
        return False


def build_speed_log_line(speed: str, override: str | None) -> str:
    """The build log's line naming the build speed, and NK_PACKAGE_JOBS when it overrides."""
    what = {
        "background": "at most 2 jobs, below normal priority",
        "balanced": "jobs sized to the free memory and the CPUs, at most 8",
        "fastest": "a job for every logical CPU the free memory allows",
    }[speed]
    line = f"BUILD_SPEED: {speed} ({what})"
    if override is not None and override.strip():
        line += (f"; {_PACKAGE_JOBS_ENV}={override.strip()} overrides its job count "
                 "(the planner ignores a value that is not a number)")
    return line + "\n"


def compile_speed_line(speed: str | None, jobs: int | None, limit: str | None = None,
                       free_gb: float | None = None) -> str | None:
    """The build card's line naming the build speed, the job count and what bound it.

    ``limit`` is the planner's (``PackageBuildPlan.limit``). A row from a planner that
    names no speed gets no line, and the card keeps the speed's bare name.
    """
    if speed not in _BUILD_SPEEDS or not jobs or jobs < 1:
        return None
    name = speed.capitalize()
    parts = "1 part at a time" if jobs == 1 else f"{jobs} parts at a time"
    if limit == "override":
        return f"Build speed: {name}, but {_PACKAGE_JOBS_ENV} sets {parts}."
    free = f" ({free_gb:.1f} GB free)" if free_gb is not None else ""
    why = {
        "cpu": " because your PC reports one processor" if jobs == 1 else
               ", one for each processor",
        "memory": f", as many as the free memory allows{free}",
        "max": ", the most Balanced runs; Fastest can run more",
        "background": "",
        "unknown_memory": ", because the free memory is unknown",
    }.get(limit or "", "")
    low = " at low priority" if speed == "background" else ""
    return f"Build speed: {name}. {parts}{low}{why}."


def compile_progress_message(completed: int, total: int) -> str:
    """Name the part being compiled, or the link once every part is compiled."""
    if completed >= total:
        return f"Linking the package ({total} of {total} parts compiled)"
    return f"Compiling part {completed + 1} of {total}"


def compile_load_notice(jobs: int | None, cpus: int | None, limit: str | None = None,
                        free_gb: float | None = None,
                        speed: str | None = None) -> str | None:
    """A calm note about how the build uses the PC.

    A Background build (``speed``) runs below normal priority, so its note says games and
    other apps come first instead, unless one job runs for want of memory.

    Several jobs get a note that other apps may slow down, sized to the share of the PC in
    use. One job gets a note that parts compile one at a time and the build takes longer,
    with the planner's real reason: ``limit`` is what bound the job count (``"memory"``,
    ``"cpu"`` or ``"override"``) and ``free_gb`` the free memory then. A one-job row from
    an older planner has no ``limit`` and gets no note.
    """
    if not jobs:
        return None
    if speed == "background" and not (jobs <= 1 and limit == "memory"):
        return ("The build runs at low priority, so games and other apps come first. "
                "It takes longer while they are busy.")
    if jobs <= 1:
        if limit == "memory":
            how = (f"only {free_gb:.1f} GB of memory is free" if free_gb is not None
                   else "your PC is low on free memory")
            return (f"Building compiles one part at a time because {how}, so it will "
                    "take longer. Closing other apps or builds frees memory.")
        if limit == "cpu":
            return ("Building compiles one part at a time because your PC reports a single "
                    "processor, so it will take longer.")
        if limit == "override":
            return ("Building compiles one part at a time because the job count was set "
                    "to 1 (NK_PACKAGE_JOBS), so it will take longer.")
        return None
    if not cpus or jobs * 2 >= cpus:
        return ("Building uses most of your PC's power for a few minutes, "
                "so other apps may feel slower until it finishes.")
    return ("Building uses some of your PC's power for a few minutes, "
            "so other apps may feel a little slower until it finishes.")


class _CompileProgressRelay:
    """Report the planner's compile progress file as ``compile`` RUNNING events.

    A thread reads complete lines as the planner appends them, so the player sees
    "Compiling part N of M" while the planner process is still running.
    """

    def __init__(self, reporter: _BuildProgressReporter, path: Path,
                 poll_seconds: float = 0.5):
        self.reporter = reporter
        self.path = path
        self.poll_seconds = poll_seconds
        self.last: tuple[int, int] | None = None
        self._offset = 0
        self._partial = ""
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._run, name="compile-progress", daemon=True)

    def __enter__(self) -> "_CompileProgressRelay":
        self._thread.start()
        return self

    def __exit__(self, *_exc) -> None:
        self._stop.set()
        self._thread.join()
        self.drain()

    def _run(self) -> None:
        while not self._stop.wait(self.poll_seconds):
            self.drain()

    def drain(self) -> None:
        try:
            with self.path.open("r", encoding="utf-8") as stream:
                stream.seek(self._offset)
                text = stream.read()
                self._offset = stream.tell()
        except OSError:
            return
        lines = (self._partial + text).split("\n")
        self._partial = lines.pop()
        for line in lines:
            try:
                row = json.loads(line)
                completed, total = int(row["completed"]), int(row["total"])
            except (ValueError, KeyError, TypeError):
                continue
            if total <= 0 or not 0 <= completed <= total or (completed, total) == self.last:
                continue
            self.last = (completed, total)
            jobs, cpus = row.get("jobs"), row.get("cpus")
            limit, free_gb = row.get("limit"), row.get("free_gb")
            speed = row.get("speed")
            jobs = jobs if isinstance(jobs, int) else None
            limit = limit if isinstance(limit, str) else None
            free_gb = free_gb if isinstance(free_gb, (int, float)) else None
            speed = speed if isinstance(speed, str) else None
            self.reporter.report("compile", "RUNNING",
                                 compile_progress_message(completed, total),
                                 completed=completed, total=total,
                                 notice=compile_load_notice(
                                     jobs, cpus if isinstance(cpus, int) else None,
                                     limit, free_gb, speed),
                                 speed=compile_speed_line(speed, jobs, limit, free_gb))


_BUILD_DIAGNOSTIC_MARKERS = ("error:", "cannot find", "undefined reference")


def _first_build_diagnostic(output: str, limit: int = 300) -> str | None:
    """Return the first compiler/linker diagnostic line, skipping Make noise and warnings."""
    for raw in output.splitlines():
        line = raw.strip()
        if not line or "***" in line or "warning:" in line:
            continue
        if any(marker in line for marker in _BUILD_DIAGNOSTIC_MARKERS):
            return line[:limit].strip()
    return None


def _package_build_failure_message(output: str, returncode: int, log_file: Path | None) -> str:
    diagnostic = _first_build_diagnostic(output)
    log_note = f"full log: {log_file}" if log_file else ""
    if diagnostic:
        notes = [f"exit code {returncode}"] + ([log_note] if log_note else [])
        return f"PACKAGE_BUILD_FAILED: {diagnostic} ({'; '.join(notes)})"
    message = f"PACKAGE_BUILD_FAILED: build exited with code {returncode}"
    return f"{message} ({log_note})" if log_note else message


# The bring-up report's names for how a package build used the codegen stage. A refusal
# names one of package_cache.AOT_STAGE_REFUSAL_CODES; PACKAGE_CACHE_REUSED means a valid
# package already held this cache key's generated C, so no stage ran.
AOT_STAGE_RESULT_STATUSES = ("NOT_RUN", "REUSED", "REGENERATED", "UNKNOWN")
_AOT_STAGE_DECISION_RE = re.compile(r"(?m)^AOT_STAGE_REUSE: (ACCEPTED|REFUSED) ([A-Z_]+)")


def _record_aot_stage_result(args: argparse.Namespace, status: str, reason: str) -> None:
    if getattr(args, "aot_stage_dir", None) is not None:
        args.aot_stage_result = {"status": status, "reason": reason}


def _record_aot_stage_decision(args: argparse.Namespace, planner_output: str) -> None:
    """Record the planner's one-line stage decision; its absence is itself recorded."""
    match = _AOT_STAGE_DECISION_RE.search(planner_output or "")
    if match is None:
        _record_aot_stage_result(args, "UNKNOWN", "AOT_STAGE_DECISION_MISSING")
    elif match.group(1) == "ACCEPTED" and match.group(2) == package_cache.AOT_STAGE_ACCEPTED:
        _record_aot_stage_result(args, "REUSED", "NONE")
    elif match.group(1) == "REFUSED" and match.group(2) in package_cache.AOT_STAGE_REFUSAL_CODES:
        _record_aot_stage_result(args, "REGENERATED", match.group(2))
    else:
        _record_aot_stage_result(args, "UNKNOWN", "AOT_STAGE_DECISION_MISSING")


PACKAGE_BUILD_LOCKED_MESSAGE = (
    "BUILD_ALREADY_RUNNING: {disc_id} is already being built. Wait for that build "
    "to finish, then build again."
)


def _open_user_lock_file(user_root: Path, name: str, label: str) -> BinaryIO:
    """Open ``<user data>/locks/<name>`` for an exclusive lock; ``label`` names the lock folder."""
    lock_dir = user_root / "locks"
    if lock_dir.is_symlink():
        raise PackageBuildError(f"The {label.lower()} folder is a symlink; refusing to write outside per-user data.")
    lock_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    lock_dir = _require_child(user_root, lock_dir, f"{label} folder")
    return open(lock_dir / name, "a+b")


def _try_lock_file(handle: BinaryIO) -> None:
    """Take the exclusive lock on byte 0 without waiting; OSError when another process holds it."""
    if os.name == "nt":
        import msvcrt

        windows_msvcrt = cast(_WindowsMsvcrt, msvcrt)  # Windows' runtime exposes APIs omitted by Linux typeshed.
        handle.seek(0)
        windows_msvcrt.locking(handle.fileno(), windows_msvcrt.LK_NBLCK, 1)
    else:
        import fcntl

        fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)


def _unlock_file(handle: BinaryIO) -> None:
    if os.name == "nt":
        import msvcrt

        windows_msvcrt = cast(_WindowsMsvcrt, msvcrt)  # Windows' runtime exposes APIs omitted by Linux typeshed.
        handle.seek(0)
        with contextlib.suppress(OSError):
            windows_msvcrt.locking(handle.fileno(), windows_msvcrt.LK_UNLCK, 1)
    else:
        import fcntl

        fcntl.flock(handle.fileno(), fcntl.LOCK_UN)


@contextlib.contextmanager
def _package_build_lock(user_root: Path, disc_id: str):
    """Hold the per-title build lock; yields False when another build holds it.

    Two builds of one title promote into the same package folder, so the second
    is refused before it starts. The OS releases the lock with its process, so a
    crashed build never leaves the title locked.
    """
    handle = _open_user_lock_file(user_root, f"build-package-{disc_id}.lock", "Build lock")
    try:
        try:
            _try_lock_file(handle)
        except OSError:
            yield False
            return
        try:
            yield True
        finally:
            _unlock_file(handle)
    finally:
        handle.close()


def cmd_build_package(args: argparse.Namespace, stage_observer=None) -> int:
    reporter = _BuildProgressReporter(getattr(args, "progress_json", None),
                                      getattr(args, "log_file", None))
    if getattr(args, "build_speed", None) == "background" and not lower_build_priority():
        reporter.log("BUILD_SPEED: background, but the build could not lower its own "
                     "priority, so it runs at the priority it was started at\n")
    try:
        disc_id = str(args.disc_id).upper()
        try:
            user_root = _user_data_root(args.user_data_root)
        except PackageBuildError:
            user_root = None
        if user_root is None or not re.fullmatch(r"[A-Z]{4}[0-9]{5}", disc_id):
            # _build_package refuses these with its own message.
            return _build_package(args, stage_observer, reporter)
        with contextlib.ExitStack() as stack:
            try:
                acquired = stack.enter_context(_package_build_lock(user_root, disc_id))
            except (OSError, PackageBuildError) as exc:
                msg = f"Build refused: the build lock could not be taken ({exc})."
                reporter.report("preflight", "FAIL", msg)
                sys.stderr.write(msg + "\n")
                return 2
            if not acquired:
                msg = PACKAGE_BUILD_LOCKED_MESSAGE.format(disc_id=disc_id)
                reporter.report("preflight", "FAIL", msg)
                sys.stderr.write(msg + "\n")
                return 2
            return _build_package(args, stage_observer, reporter)
    finally:
        # Restores stdout even on an unexpected exception; close() is idempotent.
        reporter.close()


def _select_enhancement_package(
    user_root: Path,
    disc_id: str,
    *,
    title_id: str,
    executable_sha256: str,
    enhancement_package: Path | None,
    experimental_60hz: bool,
    environment: Mapping[str, str],
    sfo_disc_id: str | None = None,
    disc_version: str | None = None,
    shipped_enhancements: Path | None = None,
) -> tuple[Path | None, Path]:
    """The enhancement package a build applies and the package directory it writes.

    A package is applied only when the command names it (`--enhancement-package`, or
    `--experimental-60hz` with `<user data>/enhancements/<disc id, lowercase>-60hz.json`, else
    the published package this source tree ships at
    `assets/enhancements/<disc id, lowercase>-60hz.json`). The user's own file comes first, so a
    package author can try a new declaration; a shipped file must be in the published form.
    An environment that names one on its own is refused, explicit package or not: the
    Makefile would read it, and it would otherwise enhance the authentic package or
    override the package checked here. An enhanced build gets its own directory, never
    the authentic `packages/<disc_id>`.

    A published package (docs/ENHANCEMENT_CONTRACT.md section 5.1) names its disc. It is
    refused by name before any site is read: `other_disc` when the disc's PARAM.SFO
    DISC_ID differs, `other_revision` when its DISC_VERSION differs, and
    `modified_executable` when both match but the executable's SHA-256 does not. Codegen
    then checks every keyed stock digest (`site_mismatch`).
    """
    ambient = package_cache.ambient_enhancement_package(environment)
    if ambient is not None:
        raise PackageBuildError(
            f"Build refused: the environment names an enhancement package ({ambient}). "
            "Unset it; build-package applies a package only through --enhancement-package "
            "or --experimental-60hz."
        )
    package_path = enhancement_package
    shipped = False
    if experimental_60hz and package_path is None:
        leaf = f"{disc_id.lower()}-60hz.json"
        candidate = user_root / "enhancements" / leaf
        shipped_candidate = (SHIPPED_ENHANCEMENTS if shipped_enhancements is None
                             else shipped_enhancements) / leaf
        if candidate.is_file():
            package_path = candidate
        elif shipped_candidate.is_file():
            package_path, shipped = shipped_candidate, True
        else:
            raise PackageBuildError(
                f"--experimental-60hz requires an enhancement package at {candidate} "
                f"(or a published one at {shipped_candidate}) or an explicit "
                "--enhancement-package <path>."
            )
    if package_path is None:
        return None, user_root / "packages" / disc_id
    import enhancement_package as enhancement_package_module

    package_path = Path(package_path).expanduser().resolve(strict=False)
    try:
        package = enhancement_package_module.load_and_validate_package(package_path)
    except (OSError, ValueError) as exc:
        raise PackageBuildError(f"Enhancement package rejected: {exc}") from exc
    if shipped and not enhancement_package_module.is_published_package(package):
        raise PackageBuildError(
            f"Enhancement package rejected: {package_path} is shipped with the source tree but is "
            "not in the published form (docs/ENHANCEMENT_CONTRACT.md section 5.1)."
        )
    if enhancement_package_module.is_published_package(package):
        _check_published_package_disc(package, sfo_disc_id, disc_version, executable_sha256)
    if package["target_title_id"] != title_id:
        raise PackageBuildError(
            f"Enhancement package target_title_id {package['target_title_id']!r} "
            f"does not match library title_id {title_id!r}."
        )
    if "executable_sha256" in package and package["executable_sha256"] != executable_sha256:
        raise PackageBuildError(
            f"Enhancement package executable_sha256 {package['executable_sha256']} "
            f"does not match selected executable SHA-256 {executable_sha256}."
        )
    return package_path, user_root / "packages" / f"{disc_id}-enhanced-{package['id']}"


def _package_environment(enhancement_package_path: Path | None,
                         code_hook_package_path: Path | None) -> dict[str, str]:
    """The Make variables that name a build's packages, for its cache key: none for an authentic build."""
    environment: dict[str, str] = {}
    if enhancement_package_path is not None:
        environment["ENHANCEMENT_PACKAGE"] = str(enhancement_package_path)
    if code_hook_package_path is not None:
        environment["ENHANCEMENT_CODE_HOOK_PACKAGE"] = str(code_hook_package_path)
    return environment


def _planner_python_args() -> list[str]:
    """The planner's --python-command: the interpreter running this build (#3505).

    The planner hands it to Make as PYTHON, and the Makefile runs every tool with it. Left to the
    planner's default, Make would run whatever ``python`` is on PATH: on Linux that is often
    missing or an older CPython than the 3.15 or 3.14 the player found and started this build
    with. The Makefile quotes ``"$(PYTHON)"``, so the absolute path is passed as it is. Windows
    keeps the default: ``_runtime_build_environment`` puts this interpreter's folder first on
    PATH there, so ``python`` already names it.
    """
    if os.name == "nt" or not sys.executable:
        return []
    return ["--python-command", sys.executable]


def _planner_package_args(enhancement_package_path: Path | None, code_hook_package_path: Path | None,
                          prepared_root: str) -> list[str]:
    """The planner arguments that name a build's packages: none for an authentic build."""
    args: list[str] = []
    if enhancement_package_path is not None:
        args += ["--enhancement-package", str(enhancement_package_path)]
        # The title's extracted files, where the package's data_files are read.
        if prepared_root and Path(prepared_root).is_dir():
            args += ["--enhancement-data-root", prepared_root]
    if code_hook_package_path is not None:
        args += ["--code-hook-package", str(code_hook_package_path)]
    return args


def _select_code_hook_package(
    user_root: Path,
    disc_id: str,
    *,
    title_id: str,
    executable_sha256: str,
    code_hook_package: Path | None,
    ace_cull: bool,
    sfo_disc_id: str | None = None,
    disc_version: str | None = None,
    shipped_enhancements: Path | None = None,
) -> Path | None:
    """The code-hook package a build applies (docs/ENHANCEMENT_CONTRACT.md section 9.9), or None.

    One is applied only when the command names it: `--code-hook-package`, or `--ace-cull` with
    `<user data>/enhancements/<disc id, lowercase>-cull.json`, else a published one this source
    tree ships under the same name. It must be a `guest_memory_code_hook` package for this
    title and executable, checked as `_select_enhancement_package` checks its package.
    """
    package_path = code_hook_package
    shipped = False
    if ace_cull and package_path is None:
        leaf = f"{disc_id.lower()}-cull.json"
        candidate = user_root / "enhancements" / leaf
        shipped_candidate = (SHIPPED_ENHANCEMENTS if shipped_enhancements is None
                             else shipped_enhancements) / leaf
        if candidate.is_file():
            package_path = candidate
        elif shipped_candidate.is_file():
            package_path, shipped = shipped_candidate, True
        else:
            raise PackageBuildError(
                f"--ace-cull requires a culling package at {candidate} "
                f"(or a published one at {shipped_candidate}) or an explicit "
                "--code-hook-package <path>."
            )
    if package_path is None:
        return None
    import enhancement_package as enhancement_package_module

    package_path = Path(package_path).expanduser().resolve(strict=False)
    try:
        package = enhancement_package_module.load_and_validate_package(package_path)
    except (OSError, ValueError) as exc:
        raise PackageBuildError(f"Code-hook package rejected: {exc}") from exc
    if package["category"] != "guest_memory_code_hook":
        raise PackageBuildError(
            f"Code-hook package rejected: {package_path} has category {package['category']!r}, "
            "not 'guest_memory_code_hook'."
        )
    if not package.get("sites"):
        raise PackageBuildError(f"Code-hook package rejected: {package_path} has no sites.")
    if shipped and not enhancement_package_module.is_published_package(package):
        raise PackageBuildError(
            f"Code-hook package rejected: {package_path} is shipped with the source tree but is "
            "not in the published form (docs/ENHANCEMENT_CONTRACT.md section 5.1)."
        )
    if enhancement_package_module.is_published_package(package):
        _check_published_package_disc(package, sfo_disc_id, disc_version, executable_sha256)
    if package["target_title_id"] != title_id:
        raise PackageBuildError(
            f"Code-hook package target_title_id {package['target_title_id']!r} "
            f"does not match library title_id {title_id!r}."
        )
    if "executable_sha256" in package and package["executable_sha256"] != executable_sha256:
        raise PackageBuildError(
            f"Code-hook package executable_sha256 {package['executable_sha256']} "
            f"does not match selected executable SHA-256 {executable_sha256}."
        )
    return package_path


def _stack_code_hook_package(
    user_root: Path,
    disc_id: str,
    enhancement_package_path: Path | None,
    code_hook_package_path: Path | None,
    target_dir: Path,
) -> tuple[Path | None, Path | None, Path]:
    """The enhancement package, the code-hook package beside it, and the package directory.

    Without a code-hook package all three are as `_select_enhancement_package` chose them. A
    code-hook package on its own is the build's one package, `<disc>-enhanced-<its id>`. Beside
    a timing package the build is `<disc>-enhanced-<timing id>+<hook id>`: no package id holds a
    `+`, so the name is never another variant's. A build carries at most one code-hook package,
    and the name stays within the 64 characters a variant id may have.
    """
    if code_hook_package_path is None:
        return enhancement_package_path, None, target_dir
    import enhancement_package as enhancement_package_module

    hook = enhancement_package_module.load_and_validate_package(code_hook_package_path)
    if enhancement_package_path is None:
        return code_hook_package_path, None, user_root / "packages" / f"{disc_id}-enhanced-{hook['id']}"
    first = enhancement_package_module.load_and_validate_package(enhancement_package_path)
    if first["category"] == "guest_memory_code_hook":
        raise PackageBuildError(
            f"Build refused: the enhancement package {first['id']!r} is a code-hook package too; "
            "a build carries at most one beside its timing package."
        )
    variant = f"{first['id']}+{hook['id']}"
    if len(variant) > 64:
        raise PackageBuildError(
            f"Build refused: the package ids {first['id']!r} and {hook['id']!r} together are "
            f"{len(variant)} characters, more than the 64 a package variant may have."
        )
    return enhancement_package_path, code_hook_package_path, user_root / "packages" / f"{disc_id}-enhanced-{variant}"


def _check_published_package_disc(package: Mapping[str, Any], sfo_disc_id: str | None,
                                  disc_version: str | None, executable_sha256: str) -> None:
    """Refuse a published package for another disc, revision or a modified executable, by name."""
    def refuse(code: str, message: str) -> NoReturn:
        raise PackageBuildError(f"Enhancement package refused ({code}): {message}. "
                                "Nothing was built; the authentic package is unchanged.")

    if not sfo_disc_id or not disc_version:
        raise PackageBuildError("Enhancement package refused: a published package needs the disc's "
                                "PARAM.SFO DISC_ID and DISC_VERSION, and this disc does not give both.")
    if sfo_disc_id.upper() != package["disc_id"]:
        refuse("other_disc", f"the package is for {package['disc_id']}, this disc is {sfo_disc_id.upper()} "
                             "(another region or another game)")
    if disc_version != package["disc_version"]:
        refuse("other_revision", f"the package is for {package['disc_id']} version {package['disc_version']}, "
                                 f"this disc is version {disc_version}")
    if executable_sha256 != package["executable_sha256"]:
        refuse("modified_executable", f"the disc ID and version match, but the executable's SHA-256 "
                                      f"{executable_sha256} is not {package['executable_sha256']} "
                                      "(a patched or re-encoded image)")


@dataclass
class _PackageBuild:
    """What the stages of _build_package hand to each other."""

    args: Any
    stage_observer: Any
    reporter: Any
    actual_hash: Any = None
    aot_stage_dir: Any = None
    build_dir: Any = None
    build_environment: Any = None
    cache_dir: Any = None
    cache_key: Any = None
    cached_header: Any = None
    command: Any = None
    decision: Any = None
    decrypted_eboot: Any = None
    disc_id: Any = None
    elf_path: Any = None
    enhancement_package_path: Any = None
    code_hook_package_path: Any = None
    entry: Any = None
    entry_package: Any = None
    entry_root: Any = None
    expected_hash: Any = None
    identity_path: Any = None
    iso_path: Any = None
    log_command: Any = None
    manifest: Any = None
    manifest_cache_path: Any = None
    manifest_selected: Any = None
    manifest_source: Any = None
    metadata: Any = None
    module_dir: Any = None
    native_only: Any = None
    package_started: Any = None
    preflight: Any = None
    recorded_identity: Any = None
    register_local_identity: Any = None
    requires_local_identity: Any = None
    reuse_source: Any = None
    selected: Any = None
    target_dir: Any = None
    target_valid: Any = None
    target_schema: Any = None
    cache_stage_dir: Any = None
    cache_stage_reusable: bool = False
    reuse_cache_stage: bool = False
    cache_stage_planner_accepted: bool = False
    title_input_identity: Any = None
    user_root: Any = None
    uses_decrypted_eboot: Any = None
    # The recorded code captures the build translates, checked by the preflight (#4010).
    code_captures: Any = None


def _package_preflight(st):
    """Validate the library entry, the selected executable and the manifest."""
    (args, disc_id, manifest_selected, module_dir, register_local_identity, reporter) = (
        st.args,
        st.disc_id,
        st.manifest_selected,
        st.module_dir,
        st.register_local_identity,
        st.reporter,
    )
    reporter.report("preflight", "START", f"Checking {disc_id} in your library")
    user_root = _user_data_root(args.user_data_root)
    entry = _load_library_entry(user_root, disc_id, getattr(args, "iso_path", None))
    iso_path = Path(entry["iso_path"]).expanduser()
    if not iso_path.is_file():
        raise PackageBuildError(f"The library source ISO is unavailable at {iso_path}.")
    metadata = inspect_iso(iso_path, user_data_root=user_root)
    # An entry made before the v2 key keeps its v1 key (docs/YOUR_OWN_GAMES.md); the
    # title list and the qualification are then those of that key.
    try:
        keyed = metadata_for_library_entry(metadata, disc_id, library_record_key_version(entry),
                                           user_data_root=user_root)
    except LibraryRecordError as exc:
        raise PackageBuildError(f"Library entry {disc_id}: {exc}.") from exc
    if keyed is None:
        raise PackageBuildError(f"ISO identity {metadata.disc_id} no longer matches library entry {disc_id}.")
    metadata = keyed
    if metadata.qualification_error and not register_local_identity:
        raise PackageBuildError(
            metadata.qualification_error +
            " Rebuild with --register-local-compatibility-record only after reviewing this exact local input."
        )
    preflight = inspect_compatibility_preflight(iso_path, metadata=metadata,
                                                runtime_root=user_root)
    selected_value = preflight.get("selected_executable")
    uses_decrypted_eboot = selected_value == "EBOOT.elf"
    decrypted_eboot = preflight.get("decrypted_executable") if uses_decrypted_eboot else None
    if preflight.get("modified_dump_cfw_loader") and not uses_decrypted_eboot:
        raise PackageBuildError(
            "This disc image was modified by a custom-firmware patch. The game "
            "executable is EBOOT.OLD (encrypted); supply its decrypted form at "
            "titles/<DISC_ID>/decrypted/EBOOT.elf in user data, or use an unmodified "
            "copy of your disc. The project does not provide decrypted executables. "
            "This boundary is "
            "in the works."
        )
    if selected_value is None or (uses_decrypted_eboot and not decrypted_eboot):
        module_dir = decrypted_module_dir(user_root, disc_id)
        folder = str(module_dir) if module_dir is not None else "the per-title decrypted-module folder"
        raise PackageBuildError(encrypted_executable_message(folder))
    selected = str(selected_value).upper()
    selected_from_library = entry.get("selected_executable", "")
    library_selected = (
        Path(selected_from_library.replace("\\", "/")).name.upper()
        if selected_from_library else ""
    )
    if uses_decrypted_eboot:
        if not library_selected:
            library_selected = "EBOOT.BIN"
        if library_selected not in {"EBOOT.BIN", "BOOT.BIN"}:
            raise PackageBuildError(
                f"Library executable selection {library_selected!r} is invalid for a user-supplied EBOOT.elf."
            )
        manifest_selected = library_selected
    else:
        manifest_selected = selected
    if library_selected not in {"EBOOT.BIN", "BOOT.BIN"} or (
        not uses_decrypted_eboot and library_selected != selected
    ):
        raise PackageBuildError(f"Selected executable changed from library entry {library_selected!r} to {selected!r}; re-import the ISO.")

    manifest_source, manifest, expected_hash = _load_entry_manifest(
        user_root, entry, disc_id, manifest_selected, uses_decrypted_eboot
    )
    if entry.get("is_experimental") and "codegen_profile" not in manifest:
        display_name = metadata.title.strip() if metadata.title else ""
        if not display_name or any(ord(char) < 0x20 for char in display_name):
            display_name = f"PSP Title ({disc_id})"
        region = metadata.region if metadata.region in {
            "JP", "NA", "EU", "KR", "ASIA", "OTHER"
        } else "OTHER"
        if not _is_native_legacy_experimental_manifest(
            manifest, disc_id, entry["title_id"], display_name, region
        ):
            raise ExperimentalProfileBuildError(
                "EXPERIMENTAL_CODEGEN_PROFILE_MISSING",
                730,
                "This experimental profile is missing its generic build setting; "
                "re-import the disc to rebuild the profile, then retry.",
                "codegen_profile is absent from a non-default experimental profile",
            )
        if expected_hash is not None:
            if uses_decrypted_eboot:
                current_executable_hash = package_cache.sha256_file(
                    Path(str(decrypted_eboot))
                )
            else:
                with tempfile.TemporaryDirectory(
                    prefix=".experimental-profile-check-", dir=user_root
                ) as temporary:
                    current_executable_hash = _extract_iso_executable(
                        iso_path, manifest_selected,
                        Path(temporary) / "selected.elf",
                    )
            if current_executable_hash != expected_hash:
                raise PackageBuildError(
                    "Selected executable SHA-256 differs from the experimental "
                    "profile; re-import the ISO before rebuilding."
                )
        try:
            # The player’s native importer predates the shared Python profile
            # writer used by bring-up. Rebuild only its untouched zero-layout
            # default so ELF entry/load metadata and codegen_profile come from
            # the same reviewed generic logic used by bring-up.
            write_experimental_profile(iso_path, user_root, metadata=metadata)
        except (IsoInspectionError, OSError, ValueError) as exc:
            boundary_code = getattr(exc, "boundary_code", None)
            if boundary_code in {
                "EXECUTABLE_LOAD_BINDING_REQUIRED",
                "FIXED_ADDRESS_EXECUTABLE_OUTSIDE_GUEST_RAM",
            }:
                raise ExperimentalProfileBuildError(
                    boundary_code, 308, f"{boundary_code}: {exc}",
                    f"{boundary_code}: {exc}",
                ) from exc
            raise ExperimentalProfileBuildError(
                "GENERIC_EXPERIMENTAL_PROFILE_UNAVAILABLE",
                308,
                "This executable needs a supported generic MIPS ELF layout; "
                "provide a decrypted ELF with a documented load binding, then "
                "retry the build.",
                f"{boundary_code}: {exc}" if boundary_code else str(exc),
            ) from exc
        manifest_source, manifest, expected_hash = _load_entry_manifest(
            user_root, entry, disc_id, manifest_selected, uses_decrypted_eboot
        )
    requires_local_identity = bool(
        manifest.get("disc", {}).get("require_local_compatibility_record", False)
    )
    recorded_identity = package_cache.read_local_title_input_identity(user_root, disc_id)
    if requires_local_identity and recorded_identity is None and not register_local_identity:
        raise PackageBuildError(
            f"Unqualified revision (SFO DISC_VERSION {metadata.version}): this manifest requires "
            "an explicit local compatibility record. Rebuild with "
            "--register-local-compatibility-record after reviewing the selected local inputs."
        )
    if (requires_local_identity and recorded_identity is not None and
        recorded_identity["disc"]["disc_version"] != metadata.version and
        not register_local_identity):
        raise PackageBuildError(
            f"Unqualified revision (SFO DISC_VERSION {metadata.version}): the local compatibility "
            "record names a different SFO revision. Review and register this revision explicitly "
            "with --register-local-compatibility-record."
        )
    manifest = _apply_executable_build(iso_path, manifest_selected, manifest, reporter)
    # A damaged capture is refused here, before anything is built, so the player shows the
    # reason on its "Build not started" card rather than a failed build Try again repeats.
    st.code_captures = _package_code_captures(st, user_root)
    reporter.report("preflight", "PASS", "The game and its title file are in order")
    st.decrypted_eboot = decrypted_eboot
    st.entry = entry
    st.expected_hash = expected_hash
    st.iso_path = iso_path
    st.manifest = manifest
    st.manifest_selected = manifest_selected
    st.manifest_source = manifest_source
    st.metadata = metadata
    st.module_dir = module_dir
    st.preflight = preflight
    st.recorded_identity = recorded_identity
    st.requires_local_identity = requires_local_identity
    st.selected = selected
    st.user_root = user_root
    st.uses_decrypted_eboot = uses_decrypted_eboot


def _package_extract(st):
    """Copy the executable, header and modules into the package cache."""
    (args, decrypted_eboot, disc_id, entry, expected_hash, iso_path, manifest, manifest_selected, manifest_source, preflight, reporter, selected, user_root, uses_decrypted_eboot) = (
        st.args,
        st.decrypted_eboot,
        st.disc_id,
        st.entry,
        st.expected_hash,
        st.iso_path,
        st.manifest,
        st.manifest_selected,
        st.manifest_source,
        st.preflight,
        st.reporter,
        st.selected,
        st.user_root,
        st.uses_decrypted_eboot,
    )
    reporter.report("extract", "START", "Preparing the game's program files")
    spelled_cache_dir = user_root / "cache" / "packages" / disc_id
    if getattr(args, "android_archive", False):
        # Judged as spelled before anything is written: once resolved below, a junction at
        # the cache folder or above it would vanish from every later check (#4212).
        _archive_plain_path(user_root, spelled_cache_dir, "the package cache")
    cache_dir = _require_child(user_root, spelled_cache_dir, "Package cache")
    cache_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
    marker = cache_dir / PACKAGE_CACHE_MARKER
    if not marker.exists():
        # The folder is the player's own (cache/packages/<DISC> under its
        # data root, checked above): one whose marker was lost, for example
        # by a removal that stopped part-way, is adopted, never a dead end.
        marker.write_text("Nakagawa Recomp package cache v1\n", encoding="ascii")
    else:
        if marker.read_text(encoding="ascii") != "Nakagawa Recomp package cache v1\n":
            raise PackageBuildError("Package cache marker is not recognized; refusing to replace it.")
    elf_path = cache_dir / "selected.elf"
    actual_hash = (
        _copy_decrypted_elf(Path(str(decrypted_eboot)), elf_path)
        if uses_decrypted_eboot
        else _extract_iso_executable(iso_path, selected, elf_path)
    )
    if expected_hash and actual_hash != expected_hash:
        raise PackageBuildError("Selected executable SHA-256 differs from the experimental profile; re-import the ISO before rebuilding.")
    if entry.get("is_experimental") and not manifest.get("modules"):
        # A profile that declares no guest modules gets the disc's own: the
        # modules the game loads from its disc are translated like the main
        # executable, so their module_start runs as guest code (#299, #308).
        manifest = _experimental_build_modules(
            iso_path, user_root, disc_id, manifest_selected, elf_path,
            manifest_source, preflight,
        )

    manifest_cache_path = cache_dir / "manifest.json"
    if manifest_source == manifest_cache_path:
        manifest_cache_path = cache_dir / "manifest-source.json"
    canonical = title_manifest.canonical_json(manifest).encode("utf-8") + b"\n"
    _write_private_file(manifest_cache_path, canonical)

    psp_header = args.psp_header.expanduser().resolve(strict=True) if args.psp_header else None
    cached_header = None
    if psp_header is not None:
        cached_header = cache_dir / "selected.psp"
        shutil.copyfile(psp_header, cached_header)
    else:
        cached_header = _disc_psp_header(
            iso_path, manifest, manifest_selected, cache_dir / "selected.psp"
        )
    module_dir = _copy_optional_modules(
        iso_path,
        manifest,
        cache_dir,
        args.module_dir.expanduser().resolve() if args.module_dir else None,
        decrypted_module_dir(user_root, disc_id),
    )
    reporter.report("extract", "PASS", "The game's program files are ready")
    st.actual_hash = actual_hash
    st.cache_dir = cache_dir
    st.cached_header = cached_header
    st.elf_path = elf_path
    st.manifest = manifest
    st.manifest_cache_path = manifest_cache_path
    st.module_dir = module_dir


def _package_identity(st):
    """Hash the title's inputs into its identity and check the local record."""
    (actual_hash, cache_dir, cached_header, iso_path, manifest, manifest_selected, metadata, module_dir, recorded_identity, register_local_identity, requires_local_identity) = (
        st.actual_hash,
        st.cache_dir,
        st.cached_header,
        st.iso_path,
        st.manifest,
        st.manifest_selected,
        st.metadata,
        st.module_dir,
        st.recorded_identity,
        st.register_local_identity,
        st.requires_local_identity,
    )
    identity_modules = []
    for module in sorted(
        (item for item in manifest.get("modules", [])
         if item.get("role") == "guest-prx" and item.get("required", False)),
        key=lambda item: item["name"],
    ):
        if module_dir is None or not (module_dir / module["name"]).is_file():
            raise PackageBuildError(
                f"Required guest PRX {module['name']} is unavailable for title identity."
            )
        identity_modules.append({
            "name": module["name"],
            "sha256": package_cache.sha256_file(module_dir / module["name"]),
        })
    header_magic = None
    if cached_header is not None:
        with cached_header.open("rb") as header_file:
            header_magic = header_file.read(4).decode("ascii", errors="replace")
    title_input_identity = package_cache.build_title_input_identity(
        manifest=manifest,
        executable_name=manifest_selected,
        executable_sha256=actual_hash,
        modules=identity_modules,
        psp_header_sha256=(
            package_cache.sha256_file(cached_header) if cached_header is not None else None
        ),
        psp_header_magic=header_magic,
        disc_id=metadata.disc_id,
        region=(metadata.region if metadata.region in {"JP", "NA", "EU", "KR", "ASIA", "OTHER"}
                else "OTHER"),
        disc_version=metadata.version,
        param_sfo=dict(metadata.param_sfo_facts),
        container=dict(metadata.container_metadata),
        source_media=_source_media_identity(iso_path, manifest_selected, manifest),
    )
    if requires_local_identity and recorded_identity is not None and not register_local_identity:
        identity_changes = package_cache.title_input_identity_changes(
            recorded_identity, title_input_identity
        )
        if identity_changes:
            raise PackageBuildError(
                "Local compatibility record mismatch: " + ", ".join(identity_changes) +
                ". Review and register the changed inputs with "
                "--register-local-compatibility-record."
            )
    identity_path = cache_dir / "title-input-identity.json"
    _write_private_file(
        identity_path,
        package_cache.canonical_json(title_input_identity).encode("utf-8"),
    )
    st.identity_path = identity_path
    st.title_input_identity = title_input_identity


def _package_cache_check(st):
    """Pick the destination and the cache key; reuse a valid package or cache entry."""
    (actual_hash, args, cache_dir, cached_header, disc_id, entry, manifest, manifest_cache_path, module_dir, reporter, stage_observer, title_input_identity, user_root) = (
        st.actual_hash,
        st.args,
        st.cache_dir,
        st.cached_header,
        st.disc_id,
        st.entry,
        st.manifest,
        st.manifest_cache_path,
        st.module_dir,
        st.reporter,
        st.stage_observer,
        st.title_input_identity,
        st.user_root,
    )
    enhancement_package_path, target_dir = _select_enhancement_package(
        user_root,
        disc_id,
        title_id=entry["title_id"],
        executable_sha256=actual_hash,
        enhancement_package=getattr(args, "enhancement_package", None),
        experimental_60hz=bool(getattr(args, "experimental_60hz", False)),
        environment=os.environ,
        sfo_disc_id=title_input_identity["disc"]["id"],
        disc_version=title_input_identity["disc"]["disc_version"],
    )
    code_hook_package_path = _select_code_hook_package(
        user_root,
        disc_id,
        title_id=entry["title_id"],
        executable_sha256=actual_hash,
        code_hook_package=getattr(args, "code_hook_package", None),
        ace_cull=bool(getattr(args, "ace_cull", False)),
        sfo_disc_id=title_input_identity["disc"]["id"],
        disc_version=title_input_identity["disc"]["disc_version"],
    )
    enhancement_package_path, code_hook_package_path, target_dir = _stack_code_hook_package(
        user_root, disc_id, enhancement_package_path, code_hook_package_path, target_dir)
    if _android_export_build(args):
        # The stock package for the Android app, beside the PC's own, never over it.
        target_dir = android_export_root(user_root, disc_id) / "packages" / disc_id
    # An archive is made only from an unredirected export: refuse before anything is reused,
    # promoted or written (#4212).
    _refuse_unusable_archive_request(
        user_root, target_dir, bool(getattr(args, "android_archive", False)))
    _require_child(user_root, target_dir, "Package destination")
    if target_dir.is_symlink() or (target_dir.exists() and not target_dir.is_dir()):
        raise PackageBuildError("Package destination is not a safe directory; refusing to replace it.")
    restored = _restore_interrupted_swap(target_dir, cache_dir)
    if restored is not None:
        reporter.log(f"PACKAGE_RESTORED: the package an interrupted build moved aside is back "
                     f"in place ({restored.name}); the cache check below decides whether it is "
                     f"reused")
    cache_key = _current_package_cache_key(
        manifest,
        manifest_cache_path,
        actual_hash,
        module_dir,
        cached_header,
        title_input_identity,
        instruction_trace=bool(getattr(args, "instruction_trace", False)),
        enhancement_package_path=enhancement_package_path,
        code_hook_package_path=code_hook_package_path,
        target=_package_target(args),
    )
    previous_key = package_cache.package_cache_key(target_dir) if target_dir.is_dir() else None
    decision = package_cache.compare_cache_keys(previous_key, cache_key)
    write_archive = bool(getattr(args, "android_archive", False))
    target_valid = False
    target_reason = "package is missing"
    # An archive is bound to the completion manifest this validation accepts (#4212).
    target_completion: str | None = None
    if target_dir.is_dir() and not target_dir.is_symlink():
        target_valid, target_reason, target_completion = _validate_package_bound(
            target_dir, cache_key, bind=write_archive)
    target_schema = (
        package_cache.package_manifest_schema_version(target_dir)
        if target_valid else None
    )
    # A valid schema 2 package (an older build, or an older planner's output) still
    # launches and is reused as it is; the next build its cache key forces writes v3.
    if target_valid and target_schema in {2, 3} and decision.action == "reuse":
        _prune_package_cache(cache_dir)
        _record_title_input_identity(
            user_root, title_input_identity, target_dir, reporter,
            write_archive=write_archive, cache_key=cache_key,
            completion_manifest_sha256=target_completion)
        if not reporter.is_json_stdout:
            print(f"PACKAGE_REUSED: {target_dir}")
            print("CACHE: unchanged key; AOT and native objects reused")
        reporter.log(f"PACKAGE_REUSED: {target_dir}")
        reporter.log("CACHE: unchanged key; AOT and native objects reused")
        reporter.report("compile", "PASS", "Nothing to compile: the package is already built")
        reporter.report("package", "PASS", f"Package reused: {target_dir}")
        _record_aot_stage_result(args, "NOT_RUN", "PACKAGE_CACHE_REUSED")
        _report_reused_package_stages(stage_observer)
        reporter.close()
        return 0
    if previous_key is not None and decision.reasons:
        if not reporter.is_json_stdout:
            print("CACHE_CHANGED: " + ", ".join(decision.reasons))
        reporter.log("CACHE_CHANGED: " + ", ".join(decision.reasons))

    entry_root = package_cache.cache_entry_root(cache_dir, cache_key)
    entry_package = entry_root / "package"
    if write_archive:
        # The entry as spelled from the data folder, never from the resolved cache folder; the
        # path the rule returns is the one validated and copied (#4212).
        spelled_entry = package_cache.cache_entry_root(
            user_root / "cache" / "packages" / disc_id, cache_key) / "package"
        checked_entry, reason = _archive_plain_path_check(user_root, spelled_entry)
        if checked_entry is None:
            raise PackageBuildError(
                f"Package cache entry {spelled_entry.parent.name} cannot be reused for an "
                f"archive: {reason}. The package cache must be plain folders in the Nakagawa "
                "data folder: put the folder itself there in place of the link (or remove "
                "that entry folder from the package cache), then build again.")
        entry_package = checked_entry
        entry_root = entry_package.parent
    if entry_root.is_symlink():
        raise PackageBuildError("Package cache entry is a symlink; refusing to reuse it.")
    # A junction is a redirect too (for an archive build, so is any reparse point), anywhere from
    # the data folder down to and inside the entry: judged before it is validated or copied (#4212).
    _refuse_redirected_cache_entry(user_root, cache_dir, entry_package,
                                   write_archive=write_archive)
    if entry_package.is_dir() and not entry_package.is_symlink():
        entry_valid, _entry_reason = package_cache.validate_package_cache(
            entry_package,
            expected_key=cache_key,
        )
        entry_schema = package_cache.package_manifest_schema_version(entry_package)
        if entry_valid and entry_schema in {2, 3}:
            entry_completion = _promote_cache_entry(
                entry_package, target_dir, cache_dir, cache_key, user_root, disc_id,
                bind_completion=write_archive)
            _prune_package_cache(cache_dir, entry_root)
            _record_title_input_identity(
                user_root, title_input_identity, target_dir, reporter,
                write_archive=write_archive, cache_key=cache_key,
                completion_manifest_sha256=entry_completion)
            if not reporter.is_json_stdout:
                print(f"PACKAGE: {target_dir}")
                print("CACHE: content-addressed entry reused")
            reporter.log(f"PACKAGE: {target_dir}")
            reporter.log("CACHE: content-addressed entry reused")
            reporter.report("compile", "PASS", "Nothing to compile: this code was built before")
            reporter.report("package", "PASS", f"Package ready: {target_dir}")
            _record_aot_stage_result(args, "NOT_RUN", "PACKAGE_CACHE_REUSED")
            _report_reused_package_stages(stage_observer)
            reporter.close()
            return 0
        if entry_package.is_symlink():
            raise PackageBuildError("Package cache entry is a symlink; refusing to replace it.")
    elif entry_package.exists():
        raise PackageBuildError("Package cache entry is not a directory; refusing to replace it.")

    from title_codegen_plan import _aot_required_outputs, _package_game_name

    game_name = _package_game_name(manifest, None)
    aot_stage_dir = package_cache.aot_stage_root(cache_dir, cache_key)
    aot_stage_root = aot_stage_dir.parent
    if aot_stage_root.is_symlink():
        raise PackageBuildError("AOT stage cache root is a symlink; refusing to write outside per-user data.")
    aot_stage_root.mkdir(parents=True, exist_ok=True, mode=0o700)
    _require_child(user_root, aot_stage_dir, "AOT stage cache")
    if aot_stage_dir.is_symlink() or (aot_stage_dir.exists() and not aot_stage_dir.is_dir()):
        raise PackageBuildError("AOT stage cache entry is not a safe directory.")
    stage_decision = package_cache.evaluate_aot_stage(
        aot_stage_dir,
        cache_key,
        required_paths=_aot_required_outputs(game_name),
    )
    if not stage_decision.accepted and aot_stage_dir.exists():
        # A refused stage is regenerated from source, never compiled.
        shutil.rmtree(aot_stage_dir)
    # The per-user generated-code stage cache. It never replaces a caller's own
    # codegen stage (args.aot_stage_dir, bring-up's codegen-stage/): that caller asked
    # for a generation run it can read.
    st.cache_stage_dir = aot_stage_dir
    st.cache_stage_reusable = stage_decision.accepted
    st.target_schema = target_schema
    st.cache_key = cache_key
    st.decision = decision
    st.enhancement_package_path = enhancement_package_path
    st.code_hook_package_path = code_hook_package_path
    st.entry_package = entry_package
    st.entry_root = entry_root
    st.target_dir = target_dir
    st.target_valid = target_valid


def _package_codegen(st):
    """Plan the build command and, for a codegen stage, generate the AOT code."""
    (args, cached_header, decision, elf_path, enhancement_package_path, entry, entry_package, entry_root, identity_path, manifest_cache_path, module_dir, reporter, stage_observer, target_dir, target_valid) = (
        st.args,
        st.cached_header,
        st.decision,
        st.elf_path,
        st.enhancement_package_path,
        st.entry,
        st.entry_package,
        st.entry_root,
        st.identity_path,
        st.manifest_cache_path,
        st.module_dir,
        st.reporter,
        st.stage_observer,
        st.target_dir,
        st.target_valid,
    )
    aot_stage_dir = getattr(args, "aot_stage_dir", None)
    reuse_source = None
    native_only = False
    reuse_cache_stage = False
    if aot_stage_dir is None and st.cache_stage_reusable:
        # Schema 3 packages carry no generated C; the validated stage cache does.
        # The planner repeats the stage check before it copies anything.
        reuse_cache_stage = True
    elif target_valid and decision.generated_c_reusable and st.target_schema == 2:
        # Only a schema 2 package still holds the generated C a rebuild can reuse.
        reuse_source = target_dir
        native_only = decision.action == "native-recompile"
    entry_root.mkdir(parents=True, exist_ok=True, mode=0o700)
    build_dir = entry_package
    if build_dir.exists():
        if build_dir.is_symlink():
            raise PackageBuildError("Package build staging directory is a symlink; refusing to replace it.")
        shutil.rmtree(build_dir)
    def planner_command(output_dir: Path) -> list[str]:
        planner = [
            sys.executable,
            str(ROOT / "tools" / "title_codegen_plan.py"),
            str(manifest_cache_path),
            "--package",
            "--game-elf",
            str(elf_path),
            "--output-dir",
            str(output_dir),
            "--title-input-identity-file",
            str(identity_path),
            "--public-safe",
        ]
        package_target = getattr(args, "target", None)
        if package_target is not None:
            planner.extend(("--target", package_target))
        if _linux_host() and _package_target(args) == "host":
            planner.append(_PLANNER_LIBRARY_CHECK_FLAG)
        if module_dir is not None:
            planner.extend(("--module-dir", str(module_dir)))
        if cached_header is not None:
            planner.extend(("--psp-header", str(cached_header)))
        planner.extend(_planner_package_args(enhancement_package_path, st.code_hook_package_path,
                                             entry.get("prepared_root") or ""))
        planner.extend(_planner_python_args())
        return planner

    def log_command(planner: list[str]) -> None:
        if os.name == "nt":
            cmd_line = "COMMAND: " + subprocess.list2cmdline(planner)
        else:
            import shlex
            cmd_line = "COMMAND: " + shlex.join(planner)
        reporter.log_output(cmd_line + "\n", sys.stdout)

    build_environment = _runtime_build_environment(
        instruction_trace=bool(getattr(args, "instruction_trace", False))
    )
    speed = getattr(args, "build_speed", None) or _BUILD_SPEED_DEFAULT
    build_environment[_BUILD_SPEED_ENV] = speed
    reporter.log(build_speed_log_line(speed, build_environment.get(_PACKAGE_JOBS_ENV)))
    command = planner_command(build_dir)
    if reuse_source is not None:
        command.extend(("--reuse-aot-from", str(reuse_source)))
    if native_only:
        command.append("--native-only")
    if reuse_cache_stage:
        command.extend(("--reuse-aot-stage", str(st.cache_stage_dir)))
    elif aot_stage_dir is not None and reuse_source is not None:
        # The previous package's validated generated C is compiled; nothing is generated.
        _record_aot_stage_result(args, "NOT_RUN", "PACKAGE_CACHE_REUSED")
        if stage_observer is not None:
            stage_observer("codegen", "PASS", 0)
    elif aot_stage_dir is not None:
        # The codegen stage: the generation phase alone, through the same planner,
        # inputs and environment as the package build below. The package build then
        # compiles this output only if it passes the native-only reuse checks.
        reporter.report("compile", "START", "Translating the game's code")
        if stage_observer is not None:
            stage_observer("codegen", "START", 0)
        stage_command = planner_command(Path(aot_stage_dir)) + ["--aot-stage"]
        log_command(stage_command)
        stage_started = time.perf_counter()
        staged = subprocess.run(
            stage_command,
            cwd=ROOT,
            env=build_environment,
            capture_output=True,
            text=True,
            check=False,
        )
        stage_ms = int((time.perf_counter() - stage_started) * 1000)
        if staged.stdout:
            reporter.log_output(staged.stdout, sys.stdout)
        if staged.stderr:
            reporter.log_output(staged.stderr, sys.stderr)
        if staged.returncode != 0:
            if stage_observer is not None:
                stage_observer("codegen", "FAIL", stage_ms)
            _report_planner_library_refusal(staged.stderr or "", reporter)
            reporter.report(
                "compile", "FAIL",
                _package_build_failure_message(
                    staged.stderr + staged.stdout,
                    staged.returncode,
                    reporter.log_file,
                ),
            )
            reporter.close()
            return staged.returncode
        if stage_observer is not None:
            stage_observer("codegen", "PASS", stage_ms)
        command.extend(("--reuse-aot-stage", str(aot_stage_dir)))
    st.aot_stage_dir = aot_stage_dir
    st.reuse_cache_stage = reuse_cache_stage
    st.build_dir = build_dir
    st.build_environment = build_environment
    st.command = command
    st.log_command = log_command
    st.native_only = native_only
    st.reuse_source = reuse_source


def _package_compile(st):
    """Compile the package."""
    (aot_stage_dir, args, build_environment, command, log_command, reporter, reuse_source, stage_observer, user_root) = (
        st.aot_stage_dir,
        st.args,
        st.build_environment,
        st.command,
        st.log_command,
        st.reporter,
        st.reuse_source,
        st.stage_observer,
        st.user_root,
    )
    reporter.report("compile", "START", "Compiling the translated code")
    if stage_observer is not None:
        stage_observer("compile", "START", 0)
    log_command(command)
    compile_started = time.perf_counter()
    with tempfile.TemporaryDirectory(
        prefix="nk-compile-progress-", ignore_cleanup_errors=True
    ) as progress_dir:
        progress_path = Path(progress_dir) / "compile-progress.jsonl"
        compile_environment = dict(build_environment)
        compile_environment[_COMPILE_PROGRESS_FILE_ENV] = str(progress_path)
        compile_environment.setdefault(
            _OBJECT_CACHE_DIR_ENV,
            str(user_root.joinpath(*_OBJECT_CACHE_ROOT_PARTS)),
        )
        if compile_environment[_OBJECT_CACHE_DIR_ENV] == "0":
            del compile_environment[_OBJECT_CACHE_DIR_ENV]
        if getattr(args, "no_shared_libraries", False):
            compile_environment.pop(_SHARED_LIBRARY_CACHE_DIR_ENV, None)
        else:
            compile_environment.setdefault(
                _SHARED_LIBRARY_CACHE_DIR_ENV,
                str(user_root.joinpath(*_SHARED_LIBRARY_CACHE_ROOT_PARTS)),
            )
        with _CompileProgressRelay(reporter, progress_path):
            completed = subprocess.run(
                command,
                cwd=ROOT,
                env=compile_environment,
                capture_output=True,
                text=True,
                check=False,
            )
    if completed.stdout:
        reporter.log_output(completed.stdout, sys.stdout)
    if aot_stage_dir is not None and reuse_source is None:
        _record_aot_stage_decision(args, completed.stdout)
    if st.reuse_cache_stage:
        # Whether the planner compiled the cached stage or refused it and generated
        # the code again; a refused stage is replaced after the build, never re-signed.
        match = _AOT_STAGE_DECISION_RE.search(completed.stdout or "")
        st.cache_stage_planner_accepted = (
            match is not None and match.group(1) == "ACCEPTED"
            and match.group(2) == package_cache.AOT_STAGE_ACCEPTED
        )
    if completed.returncode != 0:
        if stage_observer is not None:
            stage_observer(
                "compile", "FAIL",
                int((time.perf_counter() - compile_started) * 1000),
            )
        if completed.stderr:
            reporter.log_output(completed.stderr, sys.stderr)
        _report_planner_library_refusal(completed.stderr or "", reporter)
        if "PUBLIC_SAFE=0 requires the private PGF and PGD backends" in (
            completed.stderr + completed.stdout
        ):
            boundary_err = (
                "This checkout lacks the production PGF/PGD runtime backends required "
                "for a private-backend build."
            )
            reporter.report("compile", "FAIL", boundary_err)
            reporter.close()
            raise PackageBuildError(boundary_err, status=completed.returncode)
        if "PACKAGE_UNSUPPORTED_PATH" in completed.stderr or "PACKAGE_UNSUPPORTED_PATH" in completed.stdout:
            output = completed.stderr + completed.stdout
            path_err = None
            for line in output.splitlines():
                if "PACKAGE_UNSUPPORTED_PATH:" in line:
                    path_err = line.split("PACKAGE_UNSUPPORTED_PATH:", 1)[1].strip()
                    break
            if not path_err:
                path_err = (
                    "A build path contains spaces and 8.3 short names are unavailable on this volume; "
                    "set NK_BUILD_ROOT to a folder without spaces."
                )
            reporter.report("compile", "FAIL", path_err)
            reporter.close()
            raise PackageBuildError(path_err, status=completed.returncode)
        reporter.report(
            "compile", "FAIL",
            _package_build_failure_message(
                completed.stderr + completed.stdout,
                completed.returncode,
                reporter.log_file,
            ),
        )
        reporter.close()
        return completed.returncode
    if stage_observer is not None:
        stage_observer(
            "compile", "PASS",
            int((time.perf_counter() - compile_started) * 1000),
        )


_PACKAGE_PROFILE_FILES = frozenset({
    "codegen_profile.json", "runtime_profile.json", "recomp_profile.json",
})
_PACKAGE_COMPILER_SUFFIXES = frozenset({".c", ".o", ".d", ".map", ".rsp", ".mk", ".rc"})


def _package_build_output_paths(root: Path) -> frozenset[str]:
    """The files the package build wrote, as paths relative to its output folder.

    Taken when the planner returns, before the runtime assets and guest modules are
    staged, so the runtime-only cleanup can never remove a file the build did not
    write (a guest PRX may carry any disc file name, ``STAGE.MAP`` included).
    """
    outputs: set[str] = set()
    for path in root.rglob("*"):
        if path.is_symlink():
            raise PackageBuildError("Package build output contains a symlink; refusing to clean it.")
        if path.is_file():
            outputs.add(path.relative_to(root).as_posix())
    return frozenset(outputs)


def _remove_package_build_outputs(
    root: Path,
    game_name: str,
    build_outputs: frozenset[str],
) -> tuple[int, int]:
    """Drop the build-only files among ``build_outputs``; nothing else is touched."""
    removed = 0
    removed_bytes = 0
    for relative in sorted(build_outputs):
        path = root / relative
        if path.is_symlink():
            raise PackageBuildError("Package build output contains a symlink; refusing to clean it.")
        if not path.is_file():
            continue
        name = path.name
        discard = (
            path.suffix.lower() in _PACKAGE_COMPILER_SUFFIXES
            or package_cache._PROFILE_STAMP_HASH_RE.search(name) is not None
            or name in _PACKAGE_PROFILE_FILES
            or name in {
                ".game-inputs", ".codegen-profile-entries",
                ".runtime-profile-entries", ".runtime-invalidate.lst",
                f"{game_name}_recomp_coverage.json",
                f"{game_name}_imports.toml",
                f"{game_name}_recomp_funcs.h",
                "sr_title_config.h",
            }
            or relative.startswith("staged-inputs/")
        )
        if discard:
            removed_bytes += path.stat().st_size
            path.unlink()
            removed += 1
    staged_inputs = root / "staged-inputs"
    if staged_inputs.is_dir() and not staged_inputs.is_symlink():
        # Only folders the cleanup emptied go; anything left was not the build's.
        for folder in sorted(
            (p for p in staged_inputs.rglob("*") if p.is_dir() and not p.is_symlink()),
            key=lambda p: len(p.parts), reverse=True,
        ):
            if not any(folder.iterdir()):
                folder.rmdir()
        if not any(staged_inputs.iterdir()):
            staged_inputs.rmdir()
    return removed, removed_bytes


def _link_aot_runtime_artifact(package_dir: Path, aot_stage_dir: Path, name: str) -> bool:
    """Link an identical runtime artifact to its cache-stage copy when possible."""
    source = aot_stage_dir / name
    destination = package_dir / name
    if (
        source.is_symlink() or destination.is_symlink()
        or not source.is_file() or not destination.is_file()
    ):
        return False
    if source.samefile(destination):
        return True
    if package_cache.sha256_file(source) != package_cache.sha256_file(destination):
        return False
    handle, temporary_name = tempfile.mkstemp(
        prefix=f".{destination.name}.link-", dir=destination.parent
    )
    os.close(handle)
    temporary = Path(temporary_name)
    temporary.unlink()
    try:
        os.link(source, temporary)
        os.replace(temporary, destination)
    except OSError:
        temporary.unlink(missing_ok=True)
        return False
    return True


def _cache_aot_stage(
    build_dir: Path,
    build_outputs: frozenset[str],
    stage_dir: Path,
    cache_key: dict,
    title_input_identity: dict,
    game_name: str,
    *,
    planner_accepted: bool,
) -> Path | None:
    """Keep this build's generated code in the per-user stage cache for later rebuilds.

    An existing stage is kept only when the planner compiled it (``AOT_STAGE_REUSE:
    ACCEPTED``) and it still passes its own record; it is never re-signed. Otherwise it
    is replaced by the generated code this build just compiled, recorded once, as the
    planner records a stage. Returns the stage, or None when there is none to keep (the
    build still succeeds; a later rebuild generates the code again).
    """
    from title_codegen_plan import _aot_required_outputs, _is_aot_output

    required = _aot_required_outputs(game_name)
    stage_root = stage_dir.parent
    if stage_root.is_symlink() or stage_dir.is_symlink():
        raise PackageBuildError("AOT stage cache entry is not a safe directory.")
    if stage_dir.exists():
        if planner_accepted and package_cache.evaluate_aot_stage(
            stage_dir, cache_key, required_paths=required,
        ).accepted:
            return stage_dir
        shutil.rmtree(stage_dir)
    names = sorted(
        relative for relative in build_outputs
        if "/" not in relative and _is_aot_output(relative, game_name)
    )
    if not required.issubset(names):
        print("AOT_STAGE_NOT_CACHED: the build did not write every generated-code output")
        return None
    stage_root.mkdir(parents=True, exist_ok=True, mode=0o700)
    temporary = Path(tempfile.mkdtemp(prefix=f".{stage_dir.name}.new-", dir=stage_root))
    try:
        for name in names:
            source = build_dir / name
            if source.is_symlink() or not source.is_file():
                raise PackageBuildError(f"Generated-code output disappeared before caching: {name}")
            _hardlink_or_copy(str(source), str(temporary / name))
        package_cache.write_completion_manifest(
            temporary, cache_key, title_input_identity=title_input_identity,
        )
        decision = package_cache.evaluate_aot_stage(
            temporary, cache_key, required_paths=required,
        )
        if not decision.accepted:
            raise PackageBuildError(
                f"Generated-code stage failed its own check ({decision.detail})."
            )
        os.replace(temporary, stage_dir)
    except BaseException:
        shutil.rmtree(temporary, ignore_errors=True)
        raise
    return stage_dir


def _trim_runtime_package(
    package_dir: Path,
    game_name: str,
    aot_stage_dir: Path | None,
    build_outputs: frozenset[str],
) -> tuple[int, int]:
    removed, removed_bytes = _remove_package_build_outputs(package_dir, game_name, build_outputs)
    if aot_stage_dir is not None:
        for name in (f"{game_name}_image.bin", f"{game_name}_recomp_stubs.txt"):
            _link_aot_runtime_artifact(package_dir, aot_stage_dir, name)
    return removed, removed_bytes


def _require_packaged_modules(package_dir: Path, package_json: dict) -> None:
    """Fail when a guest module the package was built against is not in modules/."""
    inputs = package_json.get("inputs")
    modules = inputs.get("modules") if isinstance(inputs, dict) else None
    if not isinstance(modules, list):
        raise PackageBuildError("Generated package lists no guest module inputs.")
    for module in modules:
        name = module.get("name") if isinstance(module, dict) else None
        if not isinstance(name, str):
            raise PackageBuildError("Generated package lists an invalid guest module.")
        path = package_dir / "modules" / name
        if path.is_symlink() or not path.is_file():
            raise PackageBuildError(f"Package guest module is missing: modules/{name}")
        if package_cache.sha256_file(path) != module.get("sha256"):
            raise PackageBuildError(f"Package guest module differs from its input: modules/{name}")


def _package_validate(st):
    """Stage runtime assets, write the completion manifest and validate the build."""
    (actual_hash, build_dir, cache_key, entry, manifest, module_dir,
     reporter, stage_observer, title_input_identity) = (
        st.actual_hash,
        st.build_dir,
        st.cache_key,
        st.entry,
        st.manifest,
        st.module_dir,
        st.reporter,
        st.stage_observer,
        st.title_input_identity,
    )
    reporter.report("compile", "PASS", "Compiling finished")
    reporter.report("package", "START", "Putting the package together and checking it")
    if stage_observer is not None:
        stage_observer("build_package", "START", 0)
    package_started = time.perf_counter()
    # What the build wrote, before anything else is staged beside it: the runtime-only
    # cleanup below removes build-only files from this set and nothing else.
    build_outputs = _package_build_output_paths(build_dir)
    _stage_runtime_assets(build_dir, target=_package_target(st.args))
    if module_dir is not None:
        # The runtime loads each guest PRX's data at run time from SR_MODULE_DIR,
        # by its manifest name. Ship the modules the build compiled against
        # inside the package so a launch needs nothing outside it.
        package_modules = build_dir / "modules"
        if package_modules.is_file():
            raise PackageBuildError(
                f"Guest module staging collision: {package_modules} is a file, expecting a directory."
            )
        package_modules.mkdir(parents=True, exist_ok=True)
        for module_file in sorted(module_dir.iterdir()):
            if module_file.is_file():
                target_module = package_modules / module_file.name
                if target_module.is_dir():
                    raise PackageBuildError(
                        f"Guest module staging collision: {target_module} is a directory, expecting a file."
                    )
                shutil.copyfile(module_file, target_module)
    backends_mode = "public"
    backend_limits = [
        "Fonts: import your own PSP fonts; the public PGF reader is available for supported inputs.",
        "PGD-protected data: unavailable; broader ISO-to-Play support is in the works.",
    ]
    try:
        package_json = package_cache.read_bounded_json(build_dir / "package.json")
    except (OSError, ValueError) as exc:
        raise PackageBuildError(f"Generated package metadata is unreadable before cleanup: {exc}") from exc
    if not isinstance(package_json, dict):
        raise PackageBuildError("Generated package metadata is not an object.")
    if entry.get("is_experimental"):
        # The device may still hold the native import's zero-layout profile.
        # Carry the exact manifest the planner hashed, including its load binding,
        # so the shared launcher can use the build's validated title snapshot.
        launch_manifest = build_dir / "title-manifest.json"
        shutil.copyfile(st.manifest_cache_path, launch_manifest)
        if package_cache.sha256_file(launch_manifest) != \
                package_json.get("inputs", {}).get("manifest", {}).get("sha256"):
            raise PackageBuildError("Packaged title manifest differs from the build input.")
    if package_json.get("schema_version") == 3:
        # Schema 3 is the runtime-only package. Any other schema (an older planner's
        # schema 2 output) keeps its build outputs and the generated objects it
        # declares; validate_package_cache below decides whether it is a package.
        if package_json.get("generated_objects") != []:
            raise PackageBuildError("Runtime package schema v3 must not declare generated objects.")
        from title_codegen_plan import _package_game_name

        game_name = _package_game_name(manifest, None)
        stage_dir = _cache_aot_stage(
            build_dir,
            build_outputs,
            st.cache_stage_dir,
            cache_key,
            title_input_identity,
            game_name,
            planner_accepted=bool(st.reuse_cache_stage and st.cache_stage_planner_accepted),
        ) if st.cache_stage_dir is not None else None
        removed_files, removed_bytes = _trim_runtime_package(
            build_dir, game_name, stage_dir, build_outputs,
        )
        if removed_files:
            print(f"PACKAGE_RUNTIME_ONLY: removed {removed_files} build outputs ({removed_bytes} bytes)")
    if module_dir is not None:
        _require_packaged_modules(build_dir, package_json)
    package_cache.write_completion_manifest(
        build_dir,
        cache_key,
        title_input_identity=title_input_identity,
        backends=backends_mode,
        limits=backend_limits,
    )
    valid_package, package_reason = package_cache.validate_package_cache(
        build_dir,
        expected_key=cache_key,
    )
    if not valid_package:
        raise PackageBuildError(f"Generated package failed cache verification: {package_reason}")

    if package_json.get("title", {}).get("id") != entry["title_id"] or \
            package_json.get("inputs", {}).get("executable", {}).get("sha256") != actual_hash:
        raise PackageBuildError("Generated package identity or input hash differs from the library entry.")
    st.package_started = package_started


def _android_archive_difference(export_root: Path, disc_id: str) -> str | None:
    """The first difference found between an earlier archive and the current export folders.

    Compared: the archive's list of files, each file's size, and the bytes of the completion
    manifest and the identity record (the manifest lists every package file's digest). None
    means all of those are equal; nothing else is claimed. Raises when it cannot compare.
    """
    package_root = export_root / "packages" / disc_id
    manifest_rel = f"packages/{disc_id}/completion-manifest.json"
    identity_rel = f"title-input-identities/{disc_id}/title-input-identity.json"
    current: dict[str, int] = {}

    def unreadable(error: OSError) -> None:
        raise error

    for parent, _folders, names in os.walk(package_root, onerror=unreadable):
        for name in names:
            path = Path(parent) / name
            current[path.relative_to(export_root).as_posix()] = path.stat().st_size
    current[identity_rel] = (export_root / identity_rel).stat().st_size
    with zipfile.ZipFile(android_export_archive_path(export_root, disc_id)) as archive:
        archived = {info.filename: info.file_size for info in archive.infolist()}
        for name in sorted(set(current) | set(archived)):
            if name not in archived:
                return f"it has no {name}"
            if name not in current:
                return f"it holds {name}, which the folders no longer have"
            if archived[name] != current[name]:
                return f"{name} has a different size"
        for name in (manifest_rel, identity_rel):
            if name not in archived:
                return f"it has no {name}"
            if archived[name] > package_cache.MAX_CACHE_JSON_BYTES:
                raise ValueError(f"{name} is larger than a completion or identity record")
            if archive.read(name) != (export_root / name).read_bytes():
                return f"{name} differs"
    return None


def _report_unrefreshed_android_archive(export_root: Path, disc_id: str, reporter: Any) -> None:
    """Say what is known about an earlier archive an export without the option leaves in place."""
    archive_path = android_export_archive_path(export_root, disc_id)
    try:
        if not archive_path.is_file():
            return
    except OSError:
        return
    replace = ("Build again with --android-archive to replace it, or copy the two folders "
               "instead.")
    try:
        difference = _android_archive_difference(export_root, disc_id)
    except (OSError, ValueError, KeyError, EOFError, zipfile.BadZipFile,
            zipfile.LargeZipFile, zlib.error, NotImplementedError, RuntimeError) as exc:
        # Any file the comparison cannot read, a damaged compressed entry (zlib.error), an
        # unsupported compression method or an encrypted entry included, is only reported:
        # the earlier file is kept and the export goes on (#4212).
        message = (f"WARNING: {archive_path.name} was not rewritten by this export and could not "
                   f"be compared with the current export folders ({exc}), so it may be stale. "
                   + replace)
    else:
        if difference is None:
            message = (f"NOTE: {archive_path.name} was not rewritten by this export; its file "
                       "list, file sizes, completion manifest and identity record are the same "
                       "as in the current export folders.")
        else:
            message = (f"WARNING: {archive_path.name} is from an earlier export and does not "
                       f"match the current export folders: {difference}. " + replace)
    if not reporter.is_json_stdout:
        print(message)
    reporter.log(message)


def _refuse_unusable_archive_request(user_root: Path, target_dir: Path,
                                     write_archive: bool) -> None:
    """Refuse an archive request before anything is written when no archive could follow.

    The export package folder, its identity folder, and every folder from the data folder down
    to them must be plain folders as spelled (#4212): a link or junction anywhere on the way
    would make the archive of another folder than the export's.
    """
    if not write_archive:
        return
    if not _is_android_export_package(target_dir):
        raise AndroidArchiveError(
            "--android-archive writes the single file only for an Android export folder.")
    identity_dir = target_dir.parents[1] / "title-input-identities" / target_dir.name
    for path in (target_dir, identity_dir):
        _archive_plain_path(user_root, path, "the export")


def _install_title_input_identity(user_root: Path, identity: Mapping[str, Any],
                                  target_dir: Path) -> None:
    """Write the title's input identity record; an Android export also gets its own copy.

    The app's package import reads the record from title-input-identities/<disc>/ beside
    packages/<disc>/ (docs/ANDROID_DEVELOPMENT.md), so the export folder carries both.
    """
    package_cache.write_local_title_input_identity(user_root, identity)
    if _is_android_export_package(target_dir):
        package_cache.write_local_title_input_identity(target_dir.parents[1], identity)


def _publish_android_export(user_root: Path, identity: Mapping[str, Any], target_dir: Path,
                            reporter: Any, *, write_archive: bool,
                            cache_key: Mapping[str, Any] | None,
                            completion_manifest_sha256: str | None = None) -> None:
    """After the identity is installed: write the archive if asked, then tell the player.

    ``completion_manifest_sha256`` is the digest of the completion manifest the route's own
    package validation accepted (_validate_package_bound); every build route passes it."""
    if not _is_android_export_package(target_dir):
        return
    export_root = target_dir.parents[1]
    archive_path: Path | None = None
    if write_archive:
        _require_child(user_root, export_root, "Android export folder")
        # The export folder keeps the spelling it was checked with: resolving it here would
        # hide a junction or link that replaced it since (#4212).
        archive_path = write_android_export_archive(
            export_root, target_dir.name, title_input_identity=identity, cache_key=cache_key,
            completion_manifest_sha256=completion_manifest_sha256, user_root=user_root)
    else:
        _report_unrefreshed_android_archive(export_root, target_dir.name, reporter)
    message = (f"ANDROID_EXPORT: {export_root} holds packages/ and title-input-identities/; "
               "copy both into the Nakagawa app's files/package-import/ folder")
    if archive_path is not None:
        message += (f". The file {archive_path.name} holds the same two folders in one file "
                    "for moving them to the phone; the two folders are still there, and "
                    "the phone app cannot open this file yet.")
    if not reporter.is_json_stdout:
        print(message)
    reporter.log(message)


def _record_title_input_identity(user_root: Path, identity: Mapping[str, Any],
                                 target_dir: Path, reporter: Any, *,
                                 write_archive: bool = False,
                                 cache_key: Mapping[str, Any] | None = None,
                                 completion_manifest_sha256: str | None = None) -> None:
    """Record the title's input identity, then publish an Android export (and its archive)."""
    _refuse_unusable_archive_request(user_root, target_dir, write_archive)
    _install_title_input_identity(user_root, identity, target_dir)
    _publish_android_export(user_root, identity, target_dir, reporter,
                            write_archive=write_archive, cache_key=cache_key,
                            completion_manifest_sha256=completion_manifest_sha256)


def _validate_package_bound(package_dir: Path, cache_key: Mapping[str, Any], *,
                            bind: bool) -> tuple[bool, str, str | None]:
    """validate_package_cache, and for an archive build the manifest it accepted (#4212).

    With ``bind``, the completion manifest's bytes are digested first and the validation must
    accept exactly those bytes (expected_completion_sha256); the digest returned is then the
    one the archive is bound to. A manifest that cannot be read is a failed validation here,
    as it is in the validator. Without ``bind`` this is validate_package_cache, unchanged."""
    if not bind:
        valid, reason = package_cache.validate_package_cache(package_dir, expected_key=cache_key)
        return valid, reason, None
    digest = package_cache.completion_manifest_sha256(package_dir)
    if digest is None:
        return False, "completion manifest is missing or unreadable", None
    valid, reason = package_cache.validate_package_cache(
        package_dir, expected_key=cache_key, expected_completion_sha256=digest)
    return valid, reason, (digest if valid else None)


def _cache_entry_redirect_refusal(user_root: Path, cache_dir: Path, entry_package: Path, *,
                                  any_reparse_point: bool) -> str | None:
    """Why a content-addressed cache entry may not supply a package, or None (#4212).

    The entry is trusted because it is the cache's own folder: every folder from the data
    folder down to the entry's package folder, and every folder and file inside it, must be a
    plain one as spelled (never a link or a junction; for an archive build, never any reparse
    point, as the export's own checks require), and the package must resolve inside the cache
    folder. Judged before the entry is validated or copied."""
    # From the data folder when the entry is spelled below it; otherwise (a PC build whose
    # cache folder the user moved elsewhere) from the cache folder itself. An archive build
    # spells its entry from the data folder (_archive_plain_path), so it is always below it.
    if any_reparse_point and not entry_package.is_relative_to(user_root):
        return "it is not inside the Nakagawa data folder"
    base = user_root if entry_package.is_relative_to(user_root) else cache_dir
    try:
        relative = entry_package.relative_to(base)
    except ValueError:
        return "it is not inside the package cache"
    try:
        current = base
        for part in relative.parts:
            current = current / part
            if not os.path.lexists(current):
                return None  # no entry: nothing is reused from it
            if _is_redirect(current, any_reparse_point=any_reparse_point):
                return f"{current} is a link or junction, not a plain folder"
        if not _android_archive_path_within(cache_dir, entry_package):
            return "it resolves outside the package cache"
        pending = [entry_package]
        while pending:
            with os.scandir(pending.pop()) as iterator:
                for item in iterator:
                    if _is_redirect(item, any_reparse_point=any_reparse_point):
                        return f"{item.path} is a link or junction, not a plain file or folder"
                    if item.is_dir(follow_symlinks=False):
                        pending.append(Path(item.path))
    except OSError as exc:
        return f"it cannot be read: {exc}"
    return None


def _refuse_redirected_cache_entry(user_root: Path, cache_dir: Path, entry_package: Path, *,
                                   write_archive: bool) -> None:
    reason = _cache_entry_redirect_refusal(user_root, cache_dir, entry_package,
                                           any_reparse_point=write_archive)
    if reason is not None:
        raise PackageBuildError(
            f"Package cache entry {entry_package.parent.name} cannot be reused: {reason}. "
            "Remove that entry folder from the package cache, then build again.")


def _package_promote(st: Any) -> int:
    """Copy the package into place and swap it in."""
    (args, build_dir, cache_dir, cache_key, disc_id, entry_root, native_only, package_started, reporter, stage_observer, target_dir, title_input_identity, user_root) = (
        st.args,
        st.build_dir,
        st.cache_dir,
        st.cache_key,
        st.disc_id,
        st.entry_root,
        st.native_only,
        st.package_started,
        st.reporter,
        st.stage_observer,
        st.target_dir,
        st.title_input_identity,
        st.user_root,
    )
    write_archive = bool(getattr(args, "android_archive", False))
    # Checked again here, before the folder is touched: the cache check is a separate stage.
    _refuse_unusable_archive_request(user_root, target_dir, write_archive)
    # The folder that holds the package: packages/, or an Android export's packages/.
    packages_root = target_dir.parent
    if packages_root.is_symlink():
        raise PackageBuildError("Package destination root is a symlink; refusing to write outside per-user data.")
    try:
        packages_root.mkdir(parents=True, exist_ok=True, mode=0o700)
    except OSError as exc:
        if _is_disk_full_error(exc):
            needed_bytes = _package_tree_file_bytes(build_dir)
            free_bytes = shutil.disk_usage(user_root).free
            raise PackageBuildError(
                _package_disk_space_message(needed_bytes, free_bytes)
            ) from exc
        raise
    packages_root = _require_child(user_root, packages_root, "Package destination root")
    needed_bytes = _require_package_staging_space(build_dir, packages_root)
    try:
        staging = Path(tempfile.mkdtemp(prefix=f".{disc_id}.staging-", dir=packages_root))
        shutil.rmtree(staging)
    except OSError as exc:
        if _is_disk_full_error(exc):
            free_bytes = shutil.disk_usage(packages_root).free
            raise PackageBuildError(
                _package_disk_space_message(needed_bytes, free_bytes)
            ) from exc
        raise
    backup: Path | None = None
    identity_installed = False
    completion: str | None = None
    try:
        _copy_package_for_promotion(
            build_dir, staging, packages_root, needed_bytes,
            archive_user_root=user_root if write_archive else None,
        )
        _require_child(user_root, staging, "Package staging directory")
        # An archive is bound to the completion manifest this validation accepts (#4212).
        valid_staging, staging_reason, completion = _validate_package_bound(
            staging, cache_key, bind=write_archive)
        if not valid_staging:
            raise PackageBuildError(f"Package staging verification failed: {staging_reason}")
        _refuse_unusable_archive_request(user_root, target_dir, write_archive)
        backup = _swap_in_package_folder(staging, target_dir, cache_dir)
        _install_title_input_identity(user_root, title_input_identity, target_dir)
        identity_installed = True
    finally:
        if staging.exists():
            shutil.rmtree(staging, ignore_errors=True)
        # The previous package stays parked in the cache until the new one's identity record
        # is written: a failure before that keeps it for recovery. Once the record is written
        # the new package is the one in use, so the backup goes even if the archive below
        # fails (#4212).
        if identity_installed and backup is not None:
            shutil.rmtree(backup, ignore_errors=True)
    # The archive comes last, after the backup is gone: a failure in any earlier step,
    # cleanup included, has not touched an earlier archive.
    _publish_android_export(user_root, title_input_identity, target_dir, reporter,
                            write_archive=write_archive, cache_key=cache_key,
                            completion_manifest_sha256=completion)
    _prune_package_cache(cache_dir, entry_root)
    if not reporter.is_json_stdout:
        print(f"PACKAGE: {target_dir}")
        stage_result = getattr(args, "aot_stage_result", None) or {}
        if native_only:
            print("CACHE: generated C reused; native objects recompiled")
        elif stage_result.get("status") == "REUSED" or (
            st.reuse_cache_stage and st.cache_stage_planner_accepted
        ):
            print("CACHE: generated C from the codegen stage compiled")
        elif stage_result.get("status") == "REGENERATED":
            print("CACHE: codegen stage refused (" + str(stage_result.get("reason")) +
                  "); AOT regenerated")
        elif st.reuse_cache_stage:
            print("CACHE: codegen stage refused; AOT regenerated")
        else:
            print("CACHE: AOT regenerated for changed cache key")
    reporter.log(f"PACKAGE: {target_dir}")
    reporter.report("package", "PASS", f"Package checked and ready: {target_dir}")
    if stage_observer is not None:
        stage_observer(
            "build_package", "PASS",
            int((time.perf_counter() - package_started) * 1000),
        )
    reporter.close()
    return 0


def _build_package(args: argparse.Namespace, stage_observer,
                   reporter: _BuildProgressReporter) -> int:
    _record_aot_stage_result(args, "NOT_RUN", "NONE")
    disc_id = args.disc_id.upper()
    register_local_identity = bool(
        getattr(args, "register_local_compatibility_record", False)
    )
    if not re.fullmatch(r"[A-Z]{4}[0-9]{5}", disc_id):
        msg = "Build refused: disc ID must be a nine-character PSP ID."
        reporter.report("preflight", "FAIL", msg)
        reporter.close()
        sys.stderr.write(msg + "\n")
        return 2
    st = _PackageBuild(args=args, stage_observer=stage_observer, reporter=reporter)
    st.disc_id = disc_id
    st.register_local_identity = register_local_identity
    try:
        if getattr(args, "android_archive", False) and not _android_export_build(args):
            raise PackageBuildError(
                "--android-archive writes the single export file only when this command "
                "builds an Android export on a PC; add --target android.")
        with contextlib.ExitStack() as stack:
            if _android_export_build(args):
                _refuse_android_export_variants(args)
                overrides = _android_export_environment(
                    args, _user_data_root(args.user_data_root), os.environ)
                for name in sorted(overrides):
                    reporter.log(f"ANDROID_EXPORT_ENV: {name}={overrides[name]}")
                stack.enter_context(_environment_overrides(overrides))
            return _run_package_stages(st)
    except (PackageBuildError, OSError, ValueError, KeyError, TypeError) as exc:
        if isinstance(exc, ExperimentalProfileBuildError):
            reporter.report_failure(exc.user_message, detail=exc.detail)
            stderr_message = exc.user_message
        else:
            reporter.report_failure(str(exc))
            stderr_message = str(exc)
        reporter.close()
        sys.stderr.write(f"Package build refused: {stderr_message}\n")
        return exc.status if isinstance(exc, PackageBuildError) else 1


def _run_package_stages(st: Any) -> int:
    """The stages of one package build, in order; the first that finishes the build returns."""
    _package_preflight(st)
    _package_extract(st)
    _package_identity(st)
    with _code_captures_in_codegen_args(st.code_captures):
        return _run_package_build_stages(st)


def _package_code_captures(st: Any, user_root: Path) -> list[Path]:
    """The recorded code captures this build translates (#4010), checked by the preflight.

    The player's launcher has the runtime record each call into code the game installed at run
    time (#1933); the build translates the title's captures the same way ``bringup`` does
    (title_code_captures), so a rebuild takes a call the last run stopped at. ``bringup`` hands
    over the set its round checked (``code_captures``); every other build reads the title's
    folder itself. A damaged or misnamed capture is a preflight refusal that names the file:
    the player shows it on its "Build not started" card, and nothing is built. A title with
    none builds exactly as before. Experimental: shown on synthetic captures only."""
    given = getattr(st.args, "code_captures", None)
    if given is not None:
        captures = list(given)
    else:
        import title_codegen_plan
        try:
            captures = title_code_captures(user_root, st.disc_id)
        except title_codegen_plan.PackageRouteError as exc:
            raise PackageBuildError(f"{exc.code}: {exc}") from exc
    # Before anything is built: an archive cannot carry a capture's path (#4212).
    _refuse_archive_of_code_captures(st.args, st.disc_id, captures)
    if captures:
        st.reporter.log(
            f"CODE_CAPTURES: translating {len(captures)} recorded code capture(s) of "
            f"{st.disc_id} (Experimental: not yet measured on a retail title)"
        )
    return captures


ANDROID_ARCHIVE_CODE_CAPTURES = "ANDROID_ARCHIVE_CODE_CAPTURES"


def _refuse_archive_of_code_captures(args: Any, disc_id: str, captures: list[Path]) -> None:
    """--android-archive cannot carry a title built with recorded code captures yet (#4212).

    The build names each capture by its path on this PC in its codegen arguments, which the
    package's cache metadata records (package.json, build-report.json), and an archive never
    carries a local path. Refused by name in the preflight, before anything is built, rather
    than after a full build; the two folders of an export without the option are unchanged."""
    if not captures or not getattr(args, "android_archive", False):
        return
    raise PackageBuildError(
        f"{ANDROID_ARCHIVE_CODE_CAPTURES}: --android-archive cannot be used for {disc_id} yet. "
        f"The build translates {len(captures)} recorded code capture(s), and the package "
        "records each one by its path on this PC, which the archive must not carry. Build "
        "again without --android-archive and copy the two folders packages/ and "
        "title-input-identities/ instead.")


def _run_package_build_stages(st: Any) -> int:
    """The stages from the cache check on, with the build's codegen arguments in place."""
    rc: int | None = _package_cache_check(st)
    if rc is not None:
        return rc
    with _linux_bundled_sdl3_for_build(st):
        rc = _package_codegen(st)
        if rc is not None:
            return rc
        rc = _package_compile(st)
        if rc is not None:
            return rc
        _package_validate(st)
        return _package_promote(st)


@contextlib.contextmanager
def _linux_bundled_sdl3_for_build(st: Any):
    """The install's own SDL3 in the environment of the stages that generate, compile and package.

    Only those stages use a library, so this is asked only once the game itself has been
    accepted (the preflight, its program files, its identity) and no finished package answers
    the request. A game the build refuses is refused for its own reason whatever state the
    install's SDL3 is in, and a reused package needs none (#4053). An unusable library is a
    build that did not start: a failed preflight, like the planner's BUILD_LIBRARIES_MISSING.
    """
    if not (_linux_host() and _package_target(st.args) == "host"):
        yield
        return
    try:
        overrides = _linux_bundled_sdl3_environment(st.user_root, os.environ)
    except PackageBuildError as exc:
        st.reporter.report("preflight", "FAIL", str(exc))
        raise
    for name in sorted(overrides):
        st.reporter.log(f"LINUX_BUNDLED_SDL3_ENV: {name}={overrides[name]}")
    with _environment_overrides(overrides):
        yield


def print_progress(event: ProgressEvent) -> None:
    pct_str = f"{event.percentage:.1f}%" if event.percentage is not None else "..."
    sys.stdout.write(f"[{event.stage.value}] {pct_str} {event.operation} - {event.message}\n")
    sys.stdout.flush()


def _font_choices(items: list[str] | None) -> dict[str, str]:
    choose: dict[str, str] = {}
    for item in items or []:
        slot, _, name = item.partition("=")
        if not slot or not name:
            raise ValueError(f"--choose takes SLOT=FILE, got '{item}'")
        choose[slot] = name
    return choose


def cmd_fonts_import(args: argparse.Namespace) -> int:
    try:
        from nk_core.fonts import FontImportError, FontValidationError, import_fonts

        # The user's own console fonts are never written into the checkout (AGENTS.md
        # Section 5), where they could be staged and committed.
        user_root = _user_data_root(args.user_data_root, "Imported fonts")
        result = import_fonts(
            args.folder, user_data_root=user_root, choose=_font_choices(args.choose)
        )
        if args.json:
            print(json.dumps(result, indent=2))
        else:
            for outcome in result["outcomes"]:
                print(f"{outcome['name']}: {outcome['detail']}")
            if result["imported_count"]:
                print(f"Imported {result['imported_count']} font slot(s) into {result['cache_dir']}.")
            if result["replacement_count"]:
                print(f"{result['replacement_count']} of them are replacement fonts, not your PSP's own: "
                      "games still show text that looks different.")
        if not result["imported_count"]:
            sys.stderr.write("Font import error: no font slot was imported.\n")
            return 1
        return 0
    except (FontValidationError, FontImportError, PackageBuildError, OSError,
            ValueError) as exc:
        sys.stderr.write(f"Font import error: {exc}\n")
        return 1


def cmd_report(args: argparse.Namespace) -> int:
    """Write (or, with --preview, only list) the local problem report bundle (#1849)."""
    from nk_core import report_bundle

    try:
        user_root = _user_data_root(args.user_data_root)
        logs_dir, config_dir = report_bundle.resolve_layout(user_root, args.logs_dir, args.config_dir)
        inputs = report_bundle.ReportInputs(
            user_data_root=user_root, logs_dir=logs_dir, config_dir=config_dir,
            title_id=args.title or "", title_name=args.title_name or "", region=args.region or "",
            flight_recorder=args.flight_recorder, build_commit=args.build_commit or "")
        doctor = (
            (lambda _root: "nk_doctor was skipped (--no-doctor).")
            if args.no_doctor else report_bundle.run_doctor
        )
        plan = report_bundle.build_plan(inputs, report_bundle.Identity.from_environment(), ROOT,
                                        doctor=doctor)
        path = None if args.preview else report_bundle.write_bundle(plan, args.output_dir or user_root / "reports")
    except (report_bundle.ReportError, PackageBuildError) as exc:
        sys.stderr.write(f"Report error: {exc}\n")
        return 1
    files = plan.preview()
    if args.json:
        print(json.dumps({"path": str(path) if path else None, "archive": plan.archive_name,
                          "files": files, "skipped": [list(item) for item in plan.skipped]}, indent=2))
    else:
        for item in files:
            print(f"{item['name']}  ({item['bytes']} bytes)")
        print(f"Report written: {path}" if path else f"Preview only; would write {plan.archive_name}")
    return 0


def cmd_redump_import(args: argparse.Namespace) -> int:
    """Import a Redump PSP datafile (the .dat, or the zip Redump serves) into the user's data
    folder, where it takes precedence over the bundled list. Nothing is uploaded."""
    try:
        user_root = _user_data_root(args.user_data_root)
        dat = disc_verify.import_dat(args.datafile, user_root)
    except (disc_verify.DiscVerifyError, PackageBuildError, OSError) as exc:
        code = getattr(exc, "boundary_code", None)
        detail = f" [{code}]" if code else ""
        sys.stderr.write(f"Redump list not imported{detail}: {exc}\n")
        return 1
    # The version is the datafile's own text: printed without control characters.
    shown = "".join(ch for ch in dat.version if ch.isprintable())[:64]
    version = f" (version {shown})" if shown else ""
    print(f"Imported a Redump list of {len(dat)} discs{version}. Discs nk_cli.py bringup adds "
          "from now on are checked against it, in place of the list bundled with Nakagawa.")
    return 0


def cmd_fonts_status(args: argparse.Namespace) -> int:
    from nk_core.fonts import SLOTS, latin_index_states, own_font_count, slot_states

    try:
        user_root = _user_data_root(args.user_data_root, "Imported fonts")
    except PackageBuildError as exc:
        sys.stderr.write(f"Font status error: {exc}\n")
        return 1
    states = slot_states(user_data_root=user_root, project_root=args.project_root)
    latin = latin_index_states(user_data_root=user_root, project_root=args.project_root)
    own = own_font_count(states, latin)
    if args.json:
        result: dict[str, Any] = {slot: states[slot] for slot in SLOTS if slot != "latin"}
        result["latin_indices"] = {str(index + 1): latin[index] for index in range(len(latin))}
        result["own_font_count"] = own
        print(json.dumps(result, indent=2))
    else:
        for slot in ("japanese",):
            print(states[slot]["detail"])
        for state in latin:
            print(state["detail"])
        print(states["korean"]["detail"])
        print(f"{own} of the {len(latin) + 2} PSP fonts are your PSP's own; the rest are stand-ins, "
              "replacement fonts or missing." if own < len(latin) + 2
              else f"All {own} PSP fonts are your PSP's own.")
    return 0


def cmd_fonts_remove(args: argparse.Namespace) -> int:
    from nk_core.fonts import SLOTS, FontImportError, remove_imports

    slots = list(SLOTS) if args.all else args.slot
    if not slots:
        sys.stderr.write("Font remove error: name a slot with --slot, or pass --all.\n")
        return 1
    try:
        user_root = _user_data_root(args.user_data_root, "Imported fonts")
        removed = remove_imports(user_data_root=user_root, slots=slots)
    except (FontImportError, PackageBuildError, OSError) as exc:
        sys.stderr.write(f"Font remove error: {exc}\n")
        return 1
    print(f"Removed {removed} imported font file(s).")
    return 0


def cmd_inspect(args: argparse.Namespace) -> int:
    try:
        user_data_root = _user_data_root(
            Path(args.root) if args.root is not None else None
        )
        from nk_core.title_registry import TitleRegistry

        registry = TitleRegistry(include_defaults=True)
        registry.load_local_manifests(user_data_root / "manifests")
        meta = inspect_iso(args.iso, registry=registry,
                           user_data_root=user_data_root)
        profile_validation = registry.profile_refusal_for_disc(meta.disc_id)
        preflight = inspect_compatibility_preflight(
            args.iso, metadata=meta, runtime_root=user_data_root
        )
    except Exception as exc:
        boundary = getattr(exc, "boundary_code", None)
        sys.stderr.write(
            f"Error inspecting ISO{' [' + boundary + ']' if boundary else ''}: {exc}\n"
        )
        return 1

    payload = {
        "disc_id": meta.disc_id,
        "sfo_disc_id": meta.sfo_disc_id,
        "non_retail": meta.non_retail,
        "identity_sha256": meta.identity_sha256,
        "title": meta.title,
        "version": meta.version,
        "region": meta.region,
        "volume_id": meta.volume_id,
        "size_bytes": meta.size_bytes,
        "catalogued": meta.matched_profile is not None,
        "supported": meta.is_supported,
        "matched_profile": meta.matched_profile.id if meta.matched_profile else None,
        "profile_validation": profile_validation,
        "format_warnings": list(meta.container_metadata.get("format_warnings", [])),
        "compatibility_preflight": preflight,
    }
    if args.json:
        print(json.dumps(payload, indent=2))
    else:
        print(f"Disc ID:    {meta.disc_id}")
        if meta.non_retail:
            print(f"Beta / unofficial: the disc's own ID {meta.sfo_disc_id!r} is not a "
                  "retail disc ID, so Nakagawa names it by its contents "
                  f"(SHA-256 {meta.identity_sha256})")
        print(f"Title:      {meta.title}")
        print(f"Region:     {meta.region}")
        print(f"Catalogued: {'YES' if meta.matched_profile else 'NO'}")
        print(f"Supported:  {'YES' if meta.is_supported else 'NO'}")
        if meta.matched_profile:
            print(f"Profile:    {meta.matched_profile.name} ({meta.matched_profile.id})")
        if profile_validation:
            print(f"Profile validation: {profile_validation}")
        for warning in payload["format_warnings"]:
            print(f"Disc format note: {warning}")
        if preflight.get("modified_dump_cfw_loader"):
            print(f"Game executable: {preflight['selected_executable_source']}")
            print(f"Analysis input: {preflight['selected_executable'] or 'none'}")
        else:
            print(f"Executable: {preflight['selected_executable'] or 'none'}")
        print("Compatibility preflight:")
        for check in preflight["checks"]:
            print(f"  {check['status']}: {check['message']}")
    return 0 if meta.is_supported else 2


def cmd_prepare(args: argparse.Namespace) -> int:
    try:
        user_data_root = _user_data_root(args.user_data_root)
    except PackageBuildError as exc:
        sys.stderr.write(f"\nPreparation failed [USER_DATA_ROOT_INVALID]: {exc}\n")
        return 1
    # The same title list the player uses: the built-in manifests plus the
    # user's own manifests in <user data>/manifests.
    registry = get_default_registry()
    registry.load_local_manifests(user_data_root / "manifests")
    stager = NativeTitleStager(user_data_root, player=args.player)
    # The engine resolves expanded disc images and the default games folder from
    # its base folder. Name it: left out, it is the invoking shell's working
    # directory, so the same command run from two checkouts wrote into two
    # different places, the repository itself among them (#368).
    engine = PreparationEngine(base_dir=user_data_root, registry=registry,
                               native_stager=stager)
    result = engine.prepare_game(
        args.iso,
        on_progress=print_progress,
        destination_root=Path(args.dest) if args.dest else None,
    )
    if not result.success:
        sys.stderr.write(f"\nPreparation failed [{result.error_code}]: {result.error_message}\n")
        return 1
    if result.manifest_path is not None:
        print(f"\nPreparation successful! Manifest written to: {result.manifest_path}")
        return 0
    already = " were already in place and" if stager.reused else ""
    print(
        f"\nPreparation successful! The game's files{already} are in {result.prepared_root}, "
        f"and {result.disc_id} is in your Nakagawa library.\n"
        f"Next: build the game with `python tools/nk_cli.py build-package {result.disc_id}"
        + (f" --user-data-root {user_data_root}" if args.user_data_root else "")
        + "`, then press Play in the Nakagawa player."
    )
    return 0


def cmd_launch(args: argparse.Namespace) -> int:
    # The CLI's runtime assets belong to its checkout, even when the command is
    # invoked from another working directory.
    launcher = RuntimeLauncher(repo_root=ROOT)
    try:
        user_root = _user_data_root(args.user_data_root)
        cmd, env = launcher.build_launch_plan(
            args.game_dir,
            profile=args.profile,
            fps_cap=args.fps_cap,
            software_render=args.software,
            user_data_root=user_root,
        )
        print("Launch plan prepared:")
        print(f"Executable: {cmd[0]}")
        print(f"PSP_ISO:    {env.get('PSP_ISO')}")
        print(f"DATAROOT:   {env.get('SR_DATAROOT')}")
        print(f"LOOSE_ROOTS: {env.get('SR_LOOSE_CONTENT_ROOTS')}")
        print(f"FPS_CAP:    {env.get('SR_FPS_CAP')}")
        print(f"SR_USER_DATA_ROOT: {env.get('SR_USER_DATA_ROOT')}")
        print(f"SR_FONTDIR: {env.get('SR_FONTDIR')}")
        return 0
    except Exception as exc:
        sys.stderr.write(f"Launch planning error: {exc}\n")
        return 1


BRINGUP_STAGES = (
    "inspect", "prepare_import", "analyze", "codegen", "compile",
    "build_package", "launch",
)
BRINGUP_SCHEMA_PATH = ROOT / "assets" / "bringup_report.schema.json"
# Hard launch limit of one bring-up run, in seconds; tools/library_sweep.py validates its
# --launch-timeout against the same range.
BRINGUP_LAUNCH_TIMEOUT_DEFAULT_SECONDS = 20
BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS = 120
# How many build-and-launch rounds one bring-up may take while its run keeps stopping at code
# the game installed at run time (#1933, --capture-rounds). Round 1 is the first launch.
BRINGUP_CAPTURE_ROUNDS_DEFAULT = 4
BRINGUP_CAPTURE_ROUNDS_MAX = 16


_BRINGUP_VALIDATOR: json_schema_subset.SchemaValidator | None = None


def _bringup_validator() -> json_schema_subset.SchemaValidator:
    """The bring-up report schema, read and checked once per process (tools/json_schema_subset.py)."""
    global _BRINGUP_VALIDATOR
    if _BRINGUP_VALIDATOR is None:
        _BRINGUP_VALIDATOR = json_schema_subset.SchemaValidator(
            json.loads(BRINGUP_SCHEMA_PATH.read_text(encoding="utf-8")))
    return _BRINGUP_VALIDATOR


def validate_bringup_report(report: dict) -> None:
    """Validate the report against its checked-in, strict public-safe schema.

    A violation raises ``json_schema_subset.SchemaViolation`` (a ``ValueError``)."""
    _bringup_validator().validate(report, "report")


def new_bringup_report() -> dict:
    """Return a bring-up report with every stage NOT_RUN, the shape every bring-up producer starts from."""
    return {
        "schema_version": 1,
        "reached_stage": "none",
        "stages": {
            stage: {"status": "NOT_RUN", "duration_ms": 0}
            for stage in BRINGUP_STAGES
        },
        "preflight_checks": [],
        "failure_class": "NONE",
        "issue_numbers": [],
        "unsupported_imports": [],
        "runtime_imports": [],
        "runtime_output_kind": "NOT_RUN",
        "runtime_boundary": None,
        "presentation": {
            "status": "NOT_RUN",
            "frame_submissions": 0,
            "backend": "unknown",
        },
        "process_exit_code": None,
        "counts": {
            "functions": None,
            "instructions": None,
            "modules": None,
            "encrypted_modules": None,
            "unsupported_opcodes": {},
        },
        "exit_classification": "NOT_RUN",
        "codegen_reuse": {"status": "NOT_RUN", "reason": "NONE"},
    }


# Public names for tools/title_qualification.py. The underscore names below stay as
# aliases of the same objects, so existing nk_cli callers and tests are unchanged.
_new_bringup_report = new_bringup_report


def _update_issues(report: dict, values) -> None:
    allowed = {118, 280, 308, 313, 1139, 4323}
    report["issue_numbers"] = sorted(
        set(report["issue_numbers"]) | {value for value in values if value in allowed}
    )


class _BringupProgressWriter:
    """Persist private sweep stage transitions so a parent can classify a kill."""

    def __init__(self, path: Path | None):
        self.path = path
        self.stages: dict[str, dict] = {}

    @staticmethod
    def _now_ms() -> int:
        return time.time_ns() // 1_000_000

    def _write(self) -> None:
        if self.path is None:
            return
        self.path.parent.mkdir(parents=True, exist_ok=True)
        temporary = self.path.with_name(self.path.name + ".tmp")
        temporary.write_text(
            json.dumps({"schema_version": 1, "stages": self.stages}, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        os.replace(temporary, self.path)

    def start(self, stage: str) -> None:
        self.stages[stage] = {
            "status": "RUNNING",
            "started_at_unix_ms": self._now_ms(),
            "finished_at_unix_ms": None,
            "duration_ms": 0,
        }
        self._write()

    def retarget(self, stage: str, replacement: str) -> None:
        """Move a still-running stage's entry to ``replacement``, keeping its start."""
        detail = self.stages.get(stage)
        if detail is None or detail["status"] != "RUNNING":
            return
        del self.stages[stage]
        self.stages[replacement] = detail
        self._write()

    def finish(self, stage: str, status: str, duration_ms: int) -> None:
        now_ms = self._now_ms()
        previous = self.stages.get(stage)
        started_at = (
            previous["started_at_unix_ms"]
            if previous is not None
            else max(0, now_ms - max(0, int(duration_ms)))
        )
        measured_duration = max(0, now_ms - started_at)
        self.stages[stage] = {
            "status": status,
            "started_at_unix_ms": started_at,
            "finished_at_unix_ms": now_ms,
            "duration_ms": max(measured_duration, max(0, int(duration_ms))),
        }
        self._write()


def _set_bringup_stage(
    report: dict,
    stage: str,
    status: str,
    duration_ms: int,
    progress: _BringupProgressWriter | None = None,
) -> None:
    report["reached_stage"] = stage
    report["stages"][stage] = {
        "status": status,
        "duration_ms": max(0, int(duration_ms)),
    }
    if progress is not None:
        progress.finish(stage, status, duration_ms)


def _fail_bringup(
    report: dict,
    stage: str,
    failure_class: str,
    issues=(),
    duration_ms=0,
    progress: _BringupProgressWriter | None = None,
) -> None:
    _set_bringup_stage(report, stage, "FAIL", duration_ms, progress)
    report["failure_class"] = failure_class
    _update_issues(report, issues)


def _bringup_import_failure(exc: Exception, checks: dict) -> tuple[str, list[int], str | None]:
    detail = str(exc)
    if getattr(exc, "boundary_code", None) in {
        "EXECUTABLE_LOAD_BINDING_REQUIRED",
        "FIXED_ADDRESS_EXECUTABLE_OUTSIDE_GUEST_RAM",
    }:
        return "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE", [308], detail
    if detail.startswith(("DISC_MODULE_", "DUPLICATE_DISC_MODULE_")):
        return "GUEST_MODULE_DISCOVERY_FAILED", [308], detail

    failure = "EXPERIMENTAL_IMPORT_FAILED"
    issues = [308]
    if isinstance(exc, IsoInspectionError) and "load binding" in detail:
        failure = "RELOCATABLE_ELF_LOAD_BINDING_REQUIRED"
    if checks.get("EXECUTABLE", {}).get("issue_numbers") and \
            failure == "EXPERIMENTAL_IMPORT_FAILED":
        issues = checks["EXECUTABLE"]["issue_numbers"]
    return failure, issues, None


def _sanitized_checks(preflight: dict) -> list[dict]:
    known_codes = {
        "DISC_SFO", "EXECUTABLE", "EXPERIMENTAL", "GUEST_MODULES", "RUNTIME_PACKAGE",
        "SYSTEM_FONTS", "AUDIO_OUTPUT", "MODIFIED_DUMP_CFW_LOADER",
    }
    known_status = {"OK", "MISSING", "UNSUPPORTED", "IN_PROGRESS"}
    checks = []
    for check in preflight.get("checks", []):
        if check.get("code") not in known_codes or check.get("status") not in known_status:
            continue
        checks.append({
            "code": check["code"],
            "status": check["status"],
            "issue_numbers": sorted(set(check.get("issues", []))),
        })
    return checks


#: Failure class recorded when a report carries a class the schema does not know.
#: The stage reached still names where the run stopped; the report itself cannot
#: repeat a class outside its closed vocabulary, so REPORT_SCHEMA_INVALID names the
#: discrepancy in this run's output instead.
_STAGE_FAILURE_CLASS = {
    "inspect": "INVALID_ISO",
    "prepare_import": "EXPERIMENTAL_IMPORT_FAILED",
    "analyze": "ANALYZER_INTERNAL_ERROR",
    "codegen": "CODEGEN_FAILED",
    "compile": "COMPILE_FAILED",
    "build_package": "BUILD_PACKAGE_FAILED",
    "launch": "LAUNCH_FAILED",
}

_ANALYZER_BOUNDARY_MESSAGES = {
    # An exception that carries no boundary code is a defect in the analyzer itself, not a
    # property of the game (docs/FAILURE_CODES.md).
    "ANALYZER_INTERNAL_ERROR": (
        "The analyzer stopped on an internal error. "
        "This is a defect in Nakagawa, not a game feature that is unsupported."
    ),
    "ANALYZER_IMPORT_NID_TABLE_MISSING": (
        "The PSP import table declares functions without NID data. "
        "This import-table layout is not supported yet."
    ),
    "ANALYZER_IMPORT_LIBRARY_NAME_UNMAPPED": (
        "The PSP import table points to a library name outside file-backed input data. "
        "This import-table layout is not supported yet."
    ),
    "ANALYZER_IMPORT_REGIONS_MISMATCH": (
        "The PSP import stub and NID regions do not pair one-to-one. "
        "This import-table layout is not supported yet."
    ),
    "ANALYZER_IMPORT_TABLE_INVALID": (
        "The PSP import table is invalid or outside mapped data. "
        "This import-table layout is not supported yet."
    ),
    "ANALYZER_ELF_INVALID": (
        "The executable or one of its modules is not an ELF image the analyzer can read. "
        "This input is not supported yet."
    ),
    "ANALYZER_NO_EXECUTABLE_REGIONS": (
        "The analyzer found no executable code in the executable or one of its modules. "
        "This input is not supported yet."
    ),
    "ANALYZER_INPUT_MISSING": (
        "An input the analyzer needs (the executable, a module or the module folder) "
        "is missing."
    ),
}

#: The package route's analyze-stage boundaries (title_codegen_plan._make_input_images),
#: named as analyzer failure classes. Import-table boundaries already carry their class.
_ANALYZER_ROUTE_CLASSES = {
    "PACKAGE_INVALID_ELF": "ANALYZER_ELF_INVALID",
    "PACKAGE_INVALID_IMPORT_TABLE": "ANALYZER_IMPORT_TABLE_INVALID",
    "PACKAGE_NO_EXECUTABLE_REGIONS": "ANALYZER_NO_EXECUTABLE_REGIONS",
    "PACKAGE_INPUT_MISSING": "ANALYZER_INPUT_MISSING",
    "PACKAGE_MODULE_DIR_REQUIRED": "ANALYZER_INPUT_MISSING",
}


def _minimal_valid_bringup_report(report: dict) -> dict:
    """Return a schema-valid report carrying every field of ``report`` that validates.

    A schema violation must not erase the evidence the run did collect: the stage
    reached, its status and its failure class survive whenever they are legal, and
    so do the other valid fields.  A class the schema does not know is replaced by
    the stage's failure class so the report never claims success for a failed run.
    """
    minimal = _new_bringup_report()
    validator = _bringup_validator()
    properties = validator.root.get("properties", {})
    for key, value in report.items():
        property_schema = properties.get(key)
        if property_schema is None:
            continue
        try:
            validator.validate(value, f"report.{key}", property_schema)
        except ValueError:
            continue
        minimal[key] = value
    original_class = report.get("failure_class")
    if (
        isinstance(original_class, str)
        and original_class != "NONE"
        and minimal["failure_class"] == "NONE"
    ):
        stage = minimal["reached_stage"]
        minimal["failure_class"] = _STAGE_FAILURE_CLASS.get(stage, "INVALID_ISO")
        if stage in minimal["stages"] and minimal["stages"][stage]["status"] != "FAIL":
            minimal["stages"][stage] = {"status": "FAIL", "duration_ms": 0}
    return minimal


def write_bringup_file(report: dict, path: Path) -> None:
    """Write a bring-up report as sorted, indented JSON, replacing ``path`` atomically.

    The report is written as given. Callers validate it first (see validate_bringup_report).
    """
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".tmp")
    temporary.write_text(json.dumps(report, sort_keys=True, indent=2) + "\n", encoding="utf-8")
    os.replace(temporary, path)


_write_bringup_file = write_bringup_file


def _write_bringup_report(report: dict, path: Path) -> bool:
    """Write ``report``, degrading to a minimal valid report when validation fails.

    Returns True only when the complete report was written.  A schema violation is
    reported under the REPORT_SCHEMA_INVALID boundary together with its validation
    error and never escapes as a traceback that would leave the run with no report.
    """
    try:
        validate_bringup_report(report)
    except ValueError as exc:
        minimal = _minimal_valid_bringup_report(report)
        _write_bringup_file(minimal, path)
        detail = str(exc)
        original_class = report.get("failure_class")
        if isinstance(original_class, str) and original_class != minimal["failure_class"]:
            detail = f"{detail}; failure class {original_class} is not in the report schema"
        print(
            "REPORT_SCHEMA_INVALID: the bring-up report failed schema validation "
            f"({detail}); a minimal report naming the stage reached was written "
            "instead, so the full result for this run is not available."
        )
        return False
    _write_bringup_file(report, path)
    return True


def _write_private_sweep_import_report(
    path: Path,
    work_dir: Path,
    imports: list[dict],
    *,
    analyzer_diagnostic: str | None = None,
) -> None:
    """Write private sweep import evidence and an optional analyzer diagnostic."""
    resolved_work_dir = work_dir.resolve(strict=False)
    resolved_path = path.expanduser().resolve(strict=False)
    if not resolved_path.is_relative_to(resolved_work_dir):
        raise ValueError("private sweep import report must stay under the bring-up work directory")
    rows = []
    for item in imports:
        nid = item.get("nid")
        if isinstance(nid, str):
            digits = nid[2:] if nid[:2].casefold() == "0x" else ""
            if (
                not digits
                or len(digits) > 8
                or any(char not in "0123456789abcdefABCDEF" for char in digits)
            ):
                continue
            nid = int(digits, 16)
        if not isinstance(nid, int) or isinstance(nid, bool) or not 0 <= nid <= 0xFFFFFFFF:
            continue
        rows.append({
            "library": item.get("library"),
            "nid": f"0x{nid:08x}",
            "nid_name": item.get("name"),
        })
    payload = {"schema_version": 1, "unsupported_imports": rows}
    if analyzer_diagnostic:
        payload["analyzer_diagnostic"] = " ".join(analyzer_diagnostic.split())[:300]
    _write_private_file(
        resolved_path,
        (json.dumps(payload, sort_keys=True, indent=2) + "\n").encode("utf-8"),
    )


def _time_limit_stall_words(record: dict) -> str:
    """A time-limit stall in plain words: how long without a frame, what the runtime refused
    last, and what the threads were doing (#3382)."""
    window = record.get("frame_window_seconds")
    since = record.get("seconds_since_last_frame")
    words = (f"no new frame for {since:g} s" if isinstance(since, (int, float))
             else "no frame at all")
    if isinstance(window, (int, float)):
        words += f" (the window is {window:g} s)"
    words += " when the launch time limit ended it"
    if record.get("refusal_since_last_frame"):
        words += f"; since its last frame the runtime refused {record['refusal_since_last_frame']}"
    watchdog = record.get("watchdog") or {}
    if watchdog.get("busy_import"):
        words += (f"; a running thread kept calling {watchdog['busy_import']}, "
                  f"{watchdog['busy_repeats']} time(s) in a row with result "
                  f"{watchdog['busy_import_result']}")
    threads = record.get("threads") or []
    waiting = [thread for thread in threads if thread.get("why") not in (None, "-")]
    if waiting:
        described = []
        for thread in waiting[:4]:
            text = f"{thread['uid']} {thread['why']}"
            if thread.get("waits_on"):
                text += f" on a {thread['waits_on']}"
            if thread.get("blocked_in"):
                text += f" in {thread['blocked_in']}"
            if not thread.get("wait_forever"):
                text += " (timed)"
            if thread.get("last_import"):
                text += f", last import {thread['last_import']} -> {thread['last_import_result']}"
            described.append(text)
        more = len(waiting) - len(described)
        words += "; waiting: " + "; ".join(described) + (f"; {more} more" if more > 0 else "")
    elif watchdog:
        words += "; the runtime's thread table lists no waiting thread"
    else:
        words += "; the runtime printed no watchdog record after its last frame"
    return words


def _bringup_human_summary(report: dict) -> str:
    summary = _bringup_stage_summary(report)
    capture_rounds = _bringup_capture_summary(report)
    return f"{summary}\n{capture_rounds}" if capture_rounds else summary


def _bringup_stage_summary(report: dict) -> str:
    uses_cfw_original = any(
        check.get("code") == "MODIFIED_DUMP_CFW_LOADER"
        and check.get("status") == "IN_PROGRESS"
        for check in report.get("preflight_checks", [])
    )
    cfw_prefix = (
        "Custom-firmware-patched dump: using the original executable EBOOT.OLD "
        "through the supplied decrypted EBOOT.elf; the EBOOT.BIN loader and patch "
        "modules are excluded. Broader CFW dump support is in the works. "
        if uses_cfw_original else ""
    )
    if report["failure_class"] == "NONE":
        submissions = report["presentation"]["frame_submissions"]
        backend = report["presentation"].get("backend", "unknown")
        presenter = (
            f"{backend} presenter accepted"
            if backend != "unknown"
            else "GUI presenter received"
        )
        return (
            f"{cfw_prefix}Bring-up reached {report['reached_stage']}; launch "
            f"{report['exit_classification'].lower()}; {presenter} "
            f"{submissions} frame submission(s). Visual contents are not verified."
        )
    if report["failure_class"] == "MODIFIED_DUMP_CFW_LOADER":
        return (
            "Bring-up stopped at inspect: this disc image was modified by a custom-firmware "
            "patch. The game executable is EBOOT.OLD (encrypted); supply its decrypted "
            "form at titles/<DISC_ID>/decrypted/EBOOT.elf in user data, or use an unmodified "
            "copy of your disc. The project does not provide decrypted executables. "
            "This boundary is in the works."
        )
    analyzer_message = _ANALYZER_BOUNDARY_MESSAGES.get(report["failure_class"])
    if analyzer_message is not None:
        return (
            f"{cfw_prefix}Bring-up stopped at analyze: "
            f"{report['failure_class']}. {analyzer_message}"
        )
    suffix = (
        "; related support is in the works"
        if report["issue_numbers"] else ""
    )
    detail = ""
    if report["failure_class"] == "UNSUPPORTED_IMPORT" and report.get("runtime_imports"):
        imported = report["runtime_imports"][0]
        library = imported["library"] or "unknown PSP library"
        detail = f" ({library}, NID {imported['nid']}"
        if imported["nid_name"]:
            detail += f", {imported['nid_name']}"
        detail += ")"
    elif report["failure_class"] == "UNSUPPORTED_IMPORT" and report.get("runtime_boundary"):
        detail = f" ({report['runtime_boundary']} was called in a way that is not supported yet)"
    elif report["failure_class"] == "RUNTIME_SEMANTIC_BOUNDARY" and report.get(
            "runtime_boundary") == "GUEST_DEADLOCK":
        detail = (" (the game deadlocked: a thread waits and nothing the runtime runs can wake "
                  "one; the launch log lists what each thread waits on)")
    elif report["failure_class"] == "RUNTIME_SEMANTIC_BOUNDARY":
        detail = f" (the runtime stopped at {report['runtime_boundary']}, which is not supported yet)"
    elif report["failure_class"] == "ENTRY_NOT_COMPILED":
        detail = " (the selected executable entry has no generated function)"
    elif report["failure_class"] == "RUNTIME_INPUT_UNAVAILABLE":
        detail = f" (runtime could not read a packaged input; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "RUNTIME_ELF_REJECTED":
        detail = f" (runtime rejected the selected ELF load layout; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "RUNTIME_TRACE_UNAVAILABLE":
        detail = f" (runtime could not read a usable reference trace; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "RUNTIME_ARGUMENT_FAILURE":
        detail = f" (runtime rejected its launch arguments; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "NATIVE_RUNTIME_CRASH":
        detail = f" (native runtime reported a crash; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "UNRESOLVED_DISPATCH_TARGET":
        detail = " (the runtime rejected an unresolved dispatch target)"
    elif report["failure_class"] == "EXITED_ZERO_BEFORE_HLE":
        detail = " (the runtime exited zero before its first PSP kernel import)"
    elif report["failure_class"] == "MODULE_SELF_UNLOAD_BEFORE_FRAMEBUFFER_SETUP":
        detail = " (the guest module unloaded itself before PSP display framebuffer setup; why is not yet established, and the stop/unload lifecycle still needs investigation)"
    elif report["failure_class"] == "EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP":
        detail = " (the runtime exited zero before PSP display framebuffer setup)"
    elif report["failure_class"] == "GUEST_ACTIVITY_UNVERIFIED":
        detail = " (runtime telemetry did not verify a PSP kernel import)"
    elif report["failure_class"] == "RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP":
        detail = (" (the run budget ended while the guest was still running, before PSP display "
                  "framebuffer setup; the runtime did not exit on its own)")
    elif report["failure_class"] == "DISPLAY_PROGRESS_UNVERIFIED":
        detail = " (runtime telemetry did not verify PSP display framebuffer setup)"
    elif report["failure_class"] == "DISC_FILES_STAGE_FAILED":
        detail = (" (the game's files on the disc could not be set up; the message above "
                  "says why and what to do next)")
    elif report["failure_class"] == "EXECUTABLE_UNSUPPORTED":
        detail = (" (the disc's program file is not usable yet; an encrypted one is "
                  "decrypted by the player's disc check. Run this again with "
                  "--decrypt-with-disc-check to run that check here; a file it refuses is "
                  "named above. Or open this disc in the player once, then run this again "
                  "with --user-data-root set to the player's data folder: this run looks "
                  "for the decrypted program only in its own data folder)")
    elif report["failure_class"] == "GUEST_EXIT_REQUESTED":
        frames = (report.get("presentation") or {}).get("frame_submissions") or 0
        detail = (f" (the game asked to exit, with sceKernelExitGame, after presenting {frames} "
                  f"frame(s); the launch log shows what it printed before)")
    elif report["failure_class"] == "GUEST_THREADS_ENDED":
        frames = (report.get("presentation") or {}).get("frame_submissions") or 0
        detail = (f" (every one of the game's threads ended after it presented {frames} "
                  f"frame(s), so nothing was left to run)")
    elif report["failure_class"] == "GUEST_THREADS_ASLEEP":
        frames = (report.get("presentation") or {}).get("frame_submissions") or 0
        detail = (f" (after the game presented {frames} frame(s), each of its remaining threads "
                  f"went to sleep and nothing was left to wake one)")
    elif report["failure_class"] == "LAUNCH_TIMEOUT":
        frames = (report.get("presentation") or {}).get("frame_submissions") or 0
        detail = (
            f" (the game was still running when the launch time limit ended and had presented "
            f"{frames} frame(s); raise --launch-timeout to watch it longer)"
            if frames else
            " (the game was still running when the launch time limit ended without presenting "
            "a frame; raise --launch-timeout to wait longer)"
        )
    elif report["failure_class"] == "LAUNCH_TIMEOUT_PRESENTING":
        frames = (report.get("presentation") or {}).get("frame_submissions") or 0
        detail = (f" (the game was still presenting new frames when the launch time limit ended "
                  f"it, {frames} frame(s) in all, and nothing had stopped it; raise "
                  f"--launch-timeout to watch it longer)")
    elif report["failure_class"] == "LAUNCH_TIMEOUT_NO_NEW_FRAMES":
        detail = " (" + _time_limit_stall_words(report.get("time_limit") or {}) + ")"
    elif report["failure_class"] == "NO_FRAME_SUBMISSIONS":
        detail = " (no validated framebuffer was submitted to the GUI presenter)"
    elif report["failure_class"] == "DISC_IMAGE_REFUSED":
        detail = (" (the compressed disc image could not be expanded into a plain .iso; "
                  "the message above names the reason)")
    elif report["failure_class"] == "PBP_PACKAGE_UNSUPPORTED":
        detail = (" (the file is a PlayStation Store package (PBP), not a disc image; "
                  "the player converts PSN releases of UMD games, the command line does not)")
    elif str(report["failure_class"]).startswith("PBP_"):
        detail = (" (the file is a PlayStation Store package (PBP) whose embedded title "
                  "information could not be read)")
    elif report["failure_class"] == "LAUNCH_FAILED":
        kind = report.get("runtime_output_kind")
        if kind == "EMPTY":
            detail = f" (runtime emitted no diagnostic; exit code {report['process_exit_code']})"
        elif kind == "OTHER":
            detail = f" (runtime output did not match a known boundary; exit code {report['process_exit_code']})"
    elif report["failure_class"] == "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE":
        detail = " (guest modules do not fit in available user memory with the main executable)"
    elif report["failure_class"] == "GUEST_MODULE_LOAD_BINDING_REQUIRED":
        detail = " (a guest module requires an explicit load address binding)"
    elif report["failure_class"] == "GUEST_MODULE_FORMAT_UNSUPPORTED":
        detail = (
            " (a guest module uses a file layout or PSP kernel-mode code "
            "that is not supported yet)"
        )
    elif report["failure_class"] == "GUEST_MODULE_DECRYPTION_REQUIRED":
        detail = (
            " (ENCRYPTED_MODULE: a guest module is encrypted. The player's disc check "
            "decrypts it from your own disc: run this again with "
            "--decrypt-with-disc-check to run that check here; a module it refuses is "
            "named above. Or open this disc in the player once, then run this again with "
            "--user-data-root set to the player's data folder, or place a decrypted copy "
            "from your own copy in the title's decrypted folder)"
        )
    elif report["failure_class"] == "RUNTIME_HLE_REGISTRY_UNAVAILABLE":
        detail = (
            " (the runtime's list of built-in system functions could not be read; "
            "the installation may be incomplete)"
        )
    return (
        f"{cfw_prefix}Bring-up stopped at {report['reached_stage']}: "
        f"{report['failure_class']}{detail}{suffix}."
    )


LIBRARY_LOCK_TIMEOUT_SECONDS = 300.0


@contextlib.contextmanager
def _library_lock(user_root: Path, timeout_seconds: float = LIBRARY_LOCK_TIMEOUT_SECONDS):
    """Hold the per-user library's write lock while a library entry is read, changed and saved.

    Several bring-ups may build into one data folder at once (``bringup --user-data-root``);
    each rewrites library.json from what it read, so without the lock one would drop the
    title another just added. The OS releases the lock with its process.
    """
    handle = _open_user_lock_file(user_root, "library.lock", "Library lock")
    try:
        deadline = time.monotonic() + timeout_seconds
        while True:
            try:
                _try_lock_file(handle)
                break
            except OSError:
                if time.monotonic() >= deadline:
                    raise PackageBuildError(
                        f"The per-user library stayed locked for {int(timeout_seconds)} s; "
                        "another build is still writing it."
                    ) from None
                time.sleep(0.05)
        try:
            yield
        finally:
            _unlock_file(handle)
    finally:
        handle.close()


def _library_content_sha1(game: object) -> str:
    """A library record's whole-image SHA-1, or "" for a record written before hashing."""
    value = game.get("content_sha1") if isinstance(game, dict) else None
    return value.lower() if isinstance(value, str) and re.fullmatch(r"[0-9a-fA-F]{40}", value) else ""


def _library_same_path(game: dict, iso_path: Path) -> bool:
    value = game.get("iso_path")
    return (isinstance(value, str) and bool(value)
            and Path(value).expanduser().resolve(strict=False) == iso_path.resolve(strict=False))


def _library_record_to_replace(games: list, disc_id: str, digest: disc_verify.DiscDigest | None,
                               iso_path: Path, dat: disc_verify.RedumpDat | None) -> int | None:
    """The one record a new record for this image replaces, or None to add it.

    The rules of src/core/nk_library.c's add_or_update: the record with the same disc ID and
    SHA-1, else the record of the same file (which now holds this image). An image that could
    not be hashed also replaces the only record with its disc ID when that record was never
    hashed either, as before hashing, and is added beside a hashed one or several. A hashed
    image of another file never replaces a
    record it is not shown to be: a record written before hashing is hashed now, from its own
    file, and replaced only when that file is this image (the player cannot hash on its UI
    thread, so it keeps both instead). No record of another image is ever dropped.
    """
    same_id = [index for index, game in enumerate(games) if isinstance(game, dict)
               and str(game.get("disc_id", "")).upper() == disc_id]
    if digest is not None and digest.sha1:
        for index in same_id:
            if _library_content_sha1(games[index]) == digest.sha1:
                return index
    for index in same_id:
        if _library_same_path(games[index], iso_path):
            return index
    if digest is None or not digest.sha1:
        if len(same_id) == 1 and not _library_content_sha1(games[same_id[0]]):
            return same_id[0]
        return None
    for index in (index for index in same_id if not _library_content_sha1(games[index])):
        game = games[index]
        other = Path(str(game.get("iso_path") or "")).expanduser()
        try:
            if not game.get("iso_path") or not other.is_file() or \
                    other.stat().st_size != digest.size_bytes:
                continue  # gone, unreachable or another size: kept, never guessed at
            other_digest = disc_verify.hash_image(other)
        except (OSError, disc_verify.DiscVerifyError):
            continue
        if other_digest.sha1 == digest.sha1:
            return index
        # Another image: the record is kept, and now carries its own hashes and tier.
        game.update({"content_sha1": other_digest.sha1, "content_crc32": other_digest.crc32})
        tier = disc_verify.classify(disc_id, other_digest, dat)
        if tier != disc_verify.NOT_CHECKED:
            game["disc_verification"] = tier
    return None


def _bringup_library_records(user_root: Path) -> list:
    """The bring-up library's records, for choosing a disc's key; none when there is no
    library yet. A library that cannot be read is refused by its writer
    (_write_bringup_library_locked) before anything is added."""
    library_path = user_root / "library.json"
    if not library_path.is_file():
        return []
    try:
        payload = _read_library_json(library_path)
    except (OSError, ValueError) as exc:
        raise PackageBuildError(
            f"The bring-up user library at {library_path} is unreadable or exceeds a bounded-input limit: {exc}"
        ) from exc
    games = payload.get("games") if isinstance(payload, dict) else None
    return list(games) if isinstance(games, list) else []


def _write_bringup_library(user_root: Path, iso_path: Path, metadata, title_id: str,
                           selected: str, is_experimental: bool,
                           boot_executable: str = "",
                           digest: disc_verify.DiscDigest | None = None) -> None:
    with _library_lock(user_root):
        _write_bringup_library_locked(user_root, iso_path, metadata, title_id, selected,
                                      is_experimental, boot_executable, digest)


def _write_bringup_library_locked(user_root: Path, iso_path: Path, metadata, title_id: str,
                                  selected: str, is_experimental: bool,
                                  boot_executable: str,
                                  digest: disc_verify.DiscDigest | None = None) -> None:
    library_path = user_root / "library.json"
    games = []
    if library_path.exists():
        try:
            payload = _read_library_json(library_path)
        except (OSError, ValueError) as exc:
            raise PackageBuildError(
                f"The bring-up user library at {library_path} is unreadable or exceeds a bounded-input limit: {exc}"
            ) from exc
        if not isinstance(payload, dict) or type(payload.get("schema_version")) is not int or \
                payload["schema_version"] != 1 or \
                not isinstance(payload.get("games"), list):
            raise PackageBuildError("The bring-up user library has an unsupported schema.")
        if len(payload["games"]) > MAX_LIBRARY_GAMES:
            raise PackageBuildError(
                f"The bring-up user library holds {len(payload['games'])} games, "
                f"over the {MAX_LIBRARY_GAMES}-record limit."
            )
        games = list(payload["games"])
    dat = _verification_dat(user_root) if digest is not None else None
    replaced = _library_record_to_replace(games, metadata.disc_id.upper(), digest, iso_path, dat)
    # The player's own fields (prepared_root, is_prepared, assets_staged, status, the
    # executable and extraction counts, last_played) describe the image a record holds.
    # They are kept when the replaced record is shown to hold this same image (its
    # SHA-1 matches); a record of other or unhashed bytes starts again.
    record: dict[str, Any] = {}
    if replaced is not None:
        old = games.pop(replaced)
        if digest is not None and digest.sha1 and \
                isinstance(old, dict) and _library_content_sha1(old) == digest.sha1:
            record = dict(old)
    # The version of a content key (1 or 2), so an entry's key is never read as the other
    # kind; a disc keyed by its own ID records none.
    key_version = getattr(metadata, "disc_key_version", 0)
    if type(key_version) is int and key_version in (1, 2):
        record["disc_key_version"] = key_version
    else:
        record.pop("disc_key_version", None)
    record.update({
        "disc_id": metadata.disc_id.upper(),
        "title_id": title_id,
        "iso_path": str(iso_path),
        "selected_executable": selected,
        "boot_executable": boot_executable,
        "is_experimental": is_experimental,
    })
    # The player keeps a record's hashes on a re-add only while the size matches.
    size = digest.size_bytes if digest is not None else (
        iso_path.stat().st_size if iso_path.is_file() else None)
    if size is not None:
        record["iso_size_bytes"] = size
    if digest is not None:
        _add_disc_verification(record, digest, games, dat)
    # The disc's own name and version, so the player's card names the game: a record
    # without them shows as an untitled disc.
    title = getattr(metadata, "title", "")
    if isinstance(title, str) and title.strip():
        record["title_name"] = title.strip()
    version = getattr(metadata, "version", "")
    if isinstance(version, str) and version.strip():
        record["disc_version"] = version.strip()
    games.append(record)
    if len(games) > MAX_LIBRARY_GAMES:
        raise PackageBuildError(
            f"The bring-up user library would exceed the {MAX_LIBRARY_GAMES}-record limit."
        )
    text = json.dumps({"schema_version": 1, "games": games}, separators=(",", ":"))
    data = text.encode("utf-8")
    if len(data) > MAX_LIBRARY_JSON_BYTES:
        raise PackageBuildError(
            f"The bring-up user library would exceed the {MAX_LIBRARY_JSON_BYTES}-byte limit."
        )
    # Reject output the corresponding reader cannot accept before atomic replace.
    # Existing records can contain nested metadata outside the CLI's own fields.
    try:
        package_cache.bounded_json_loads(
            text, max_depth=MAX_LIBRARY_JSON_DEPTH,
            max_members=MAX_LIBRARY_JSON_MEMBERS, max_items=MAX_LIBRARY_JSON_ITEMS,
            max_nodes=MAX_LIBRARY_JSON_NODES,
        )
    except ValueError as exc:
        raise PackageBuildError(f"The bring-up user library output exceeds a bounded-input limit: {exc}") from exc
    _write_private_file(library_path, data)


def _verification_dat(user_root: Path) -> disc_verify.RedumpDat | None:
    """The Redump list a disc check uses: the one imported into this data folder, else the
    list bundled with Nakagawa; None (tier not checked) when neither can be used. Says which
    list it used, or why none was used."""
    try:
        dat = disc_verify.load_verification_dat(user_root)
    except disc_verify.DiscVerifyError as exc:
        if exc.list_source == disc_verify.LIST_BUNDLED:
            print(f"The Redump list bundled with Nakagawa was not used [{exc.boundary_code}]: "
                  f"{exc} The disc was not checked; reinstall Nakagawa, or import a list with "
                  "nk_cli.py redump-import.")
        else:
            print(f"The imported Redump list was not used [{exc.boundary_code}]: {exc} The disc "
                  "was not checked; import a list again with nk_cli.py redump-import.")
        return None
    if dat is None:
        print("No Redump list was found (neither an imported one nor the bundled "
              f"{disc_verify.BUNDLED_DAT_RELATIVE_PATH.as_posix()}), so the disc was not checked.")
    else:
        print(f"Disc check: compared with {dat.describe()}.")
    return dat


def _add_disc_verification(record: dict, digest: disc_verify.DiscDigest, games: list,
                           dat: disc_verify.RedumpDat | None) -> None:
    """The image's hashes and verification tier on its new library record.

    A disc ID is known retail when another record with it is verified, so a verified image
    also turns an unknown record of its disc ID into a modified one.
    """
    disc_id = record["disc_id"]
    verified_ids = {
        str(game.get("disc_id", "")).upper() for game in games
        if isinstance(game, dict) and game.get("disc_verification") == disc_verify.VERIFIED_RETAIL
    }
    tier = disc_verify.classify(disc_id, digest, dat, verified_ids)
    record.update({"content_sha1": digest.sha1, "content_crc32": digest.crc32})
    if tier != disc_verify.NOT_CHECKED:
        record["disc_verification"] = tier
    if tier == disc_verify.VERIFIED_RETAIL:
        for game in games:
            if (isinstance(game, dict) and str(game.get("disc_id", "")).upper() == disc_id
                    and game.get("disc_verification") == disc_verify.UNKNOWN):
                game["disc_verification"] = disc_verify.MODIFIED


def _write_experimental_module_bindings(profile_path: Path, profile: dict,
                                         module_bindings: list[dict]) -> dict:
    manifest = title_manifest.validate_manifest({
        **profile["manifest"], "modules": module_bindings,
    })
    profile["manifest"] = manifest
    _write_private_file(
        profile_path,
        (json.dumps(profile, ensure_ascii=False, sort_keys=True, separators=(",", ":")) + "\n")
        .encode("utf-8"),
    )
    returned: dict[str, Any] = manifest
    return returned


def _public_import_rows(rows: list[dict]) -> list[dict]:
    identifier = re.compile(r"^[A-Za-z][A-Za-z0-9_.$-]{0,63}$")
    symbol = re.compile(r"^[A-Za-z_][A-Za-z0-9_.$-]{0,95}$")
    result = []
    for row in rows:
        library = row.get("library")
        name = row.get("name")
        if not isinstance(library, str) or not identifier.fullmatch(library):
            continue
        result.append({
            "library": library,
            "nid_name": name if isinstance(name, str) and symbol.fullmatch(name) else None,
        })
    return sorted(result, key=lambda row: (row["library"], row["nid_name"] or ""))


def _runtime_import_rows(output: str, imports: list[dict]) -> list[dict]:
    """Keep only the runtime's structured unknown-NID line and public import IDs."""
    line_pattern = re.compile(
        r"^HLE: unimplemented nid (0x[0-9a-fA-F]{8}) "
        r"\(([A-Za-z_][A-Za-z0-9_.$-]{0,95}|unknown)\) "
        r"\(thread uid 0x[0-9a-fA-F]+\)$"
    )
    identifier = re.compile(r"^[A-Za-z][A-Za-z0-9_.$-]{0,63}$")
    symbol = re.compile(r"^[A-Za-z_][A-Za-z0-9_.$-]{0,95}$")
    by_nid: dict[str, set[str]] = {}
    for row in imports:
        nid = row.get("nid")
        library = row.get("library")
        if (isinstance(nid, str) and re.fullmatch(r"0x[0-9a-fA-F]{8}", nid)
                and isinstance(library, str) and identifier.fullmatch(library)):
            by_nid.setdefault(nid.lower(), set()).add(library)

    result = set()
    for line in output.splitlines():
        match = line_pattern.fullmatch(line.strip())
        if not match:
            continue
        nid, name = match.groups()
        libraries = by_nid.get(nid.lower(), set())
        result.add((next(iter(libraries)) if len(libraries) == 1 else None,
                    nid.lower(), name if name != "unknown" and symbol.fullmatch(name) else None))
    return [
        {"library": library, "nid": nid, "nid_name": name}
        for library, nid, name in sorted(result, key=lambda row: (row[1], row[0] or ""))
    ]


# The runtime's named stops (src/rt). The dispatcher, GE and I/O boundaries print
# "SEMANTIC_BOUNDARY: <code>; ..." (a few "<code>: ..."); an import the runtime cannot serve
# as called prints "UNSUPPORTED_IMPORT: <import> <detail>; the run stops here (#N)"; other
# refusals print "<TAG>: ..." ending "the run stops here (#N)" or "stops at <boundary>".
_RUNTIME_SEMANTIC_BOUNDARY = re.compile(r"^SEMANTIC_BOUNDARY: ([A-Za-z][A-Za-z0-9_-]{0,95})[;:] ")
_RUNTIME_IMPORT_STOP = re.compile(
    r"^UNSUPPORTED_IMPORT: ([A-Za-z_][A-Za-z0-9_]{0,95}) .*; the run stops here \(#\d+\)$"
)
_RUNTIME_NAMED_STOP = re.compile(
    r"^([A-Z][A-Z0-9_]{3,95}): .*(?:the run stops here \(#\d+\)|stops at [a-z0-9-]+)$"
)


def runtime_stop(output: str) -> tuple[str, str] | None:
    """The last named stop in one runtime's output, as (kind, name), or None.

    kind is IMPORT for an import the runtime refused as called (name: the import) and
    BOUNDARY for every other named stop (name: the runtime's boundary code or line tag). The
    last one wins: a fatal stop is the runtime's last word. A boundary the runtime only
    reports and runs on (the GE names one depth-buffer limit once) is named here only when
    nothing later is.
    """
    stop = None
    for line in output.splitlines():
        line = line.strip()
        if match := _RUNTIME_IMPORT_STOP.fullmatch(line):
            stop = ("IMPORT", match.group(1))
        elif match := _RUNTIME_SEMANTIC_BOUNDARY.match(line):
            stop = ("BOUNDARY", match.group(1))
        elif match := _RUNTIME_NAMED_STOP.fullmatch(line):
            stop = ("BOUNDARY", match.group(1))
    return stop


def _import_stop_issue(name: str | None) -> int:
    # Match hle_import_stop_issue in src/rt/hle.c, regardless of the number a log cites.
    if name:
        if name.startswith("sceNetAdhoc"):
            return 1139
        if name.startswith(("sceNet", "sceHttp", "sceSsl")):
            return 4323
    return 308


def _runtime_import_issues(rows: list[dict], stop: tuple[str, str] | None) -> list[int]:
    issues = []
    for row in rows:
        name = row["nid_name"]
        if name is None:
            # Use the same public NID corpus as the analyzer when stderr only gives the NID.
            from import_audit import _corpus_nid_names
            name = _corpus_nid_names().get(int(row["nid"], 16))
        issues.append(_import_stop_issue(name))
    if stop and stop[0] == "IMPORT":
        issues.append(_import_stop_issue(stop[1]))
    return issues or [308]  # Legacy unstructured import diagnostics have no public identifier.


def runtime_output_kind(output: str, runtime_imports: list[dict]) -> str:
    """Classify one runtime's captured output into the bring-up runtime_output_kind vocabulary."""
    folded = output.casefold()
    if runtime_imports:
        return "UNIMPLEMENTED_IMPORT"
    # src/rt/recomp.c prints one DISPATCH_MISS_NEW line per new miss as it happens, and the
    # summary block only from atexit; a run that ends without atexit (abort, a kill at the
    # launch timeout) has only the per-miss lines, so either one names the miss.
    if any(re.match(r"^DISPATCH_MISS_NEW\[\d+\]: target=0x[0-9a-fA-F]{8} ", line.strip())
           or re.fullmatch(r"--- UNIQUE DISPATCH MISSES SUMMARY \(\d+ entries\) ---", line.strip())
           for line in output.splitlines()):
        return "DISPATCH_MISS"
    if "unsupported instruction" in folded or "aot-gap" in folded:
        return "UNSUPPORTED_INSTRUCTION"
    if any(re.match(r"^sr_unimplemented: function 0x[0-9a-f]{8}: ", line.strip())
           for line in output.splitlines()):
        return "UNSUPPORTED_INSTRUCTION"
    if "no recompiled function at entry" in folded:
        return "ENTRY_NOT_COMPILED"
    lines = [line.strip() for line in output.splitlines()]
    if any(line == "invalid read_file params"
           or re.match(r"^(cannot (open|seek|size|rewind) |short read |file too large |allocation failure for )", line)
           for line in lines):
        return "DRIVER_INPUT_READ_FAILURE"
    if any(line in {
        "not an ELF or truncated header",
        "ELF program header entry too small",
        "ELF program header table size overflow",
        "ELF program header table out of range",
        "ELF PT_LOAD filesz exceeds memsz",
        "ELF PT_LOAD data out of range",
    } or line.startswith(("ELF PT_LOAD guest range invalid:", "image guest span invalid:"))
           for line in lines):
        return "DRIVER_ELF_REJECTION"
    if any(line.startswith("no '# init' in ") for line in lines):
        return "DRIVER_TRACE_INPUT_FAILURE"
    if any(line.startswith(("invalid or duplicate --expect-u32 option:", "usage: driver "))
           for line in lines):
        return "DRIVER_ARGUMENT_FAILURE"
    if "=== PSP RECOMPILER CRASH REPORT ===" in output:
        return "NATIVE_CRASH_REPORT"
    if runtime_stop(output) is not None:
        return "SEMANTIC_BOUNDARY"
    # SDL's generic dummy-driver diagnostic can accompany a more useful PSP
    # boundary. Keep it as a fallback so it cannot mask named runtime failures.
    if "no available video device" in folded or "video driver" in folded:
        return "VIDEO_UNAVAILABLE"
    return "EMPTY" if not output.strip() else "OTHER"


_runtime_output_kind = runtime_output_kind


_HOST_PRESENT_SUBMITTED = re.compile(
    r"^HOST_PRESENT_SUBMITTED f=\d+ buf=0x[0-9a-fA-F]{8} "
    r"fmt=[0-3] stride=\d+$"
)
_OFFSCREEN_FRAME_PRESENT = re.compile(
    r"^BOOT_EVENT phase=frame_present backend=offscreen frame=\d+"
    r"(?: t_ns=\d+)?$"
)
_WINDOW_READY_BACKEND = re.compile(
    r"^BOOT_EVENT phase=window_ready backend=([A-Za-z0-9_-]+)"
    r"(?: t_ns=\d+)?$"
)
_PRESENTER_BACKENDS = frozenset({"offscreen", "vulkan", "gdi", "none"})
_ACCEPTING_PRESENTER_BACKENDS = frozenset({"offscreen"})


def set_bringup_presentation(report: dict, output: str, *, stopped: bool = False) -> bool:
    """Record presenter identity and accept only ordered, validated evidence.

    stopped: the run was killed at its time limit, so its output can end part-way through a
    frame: on an unfinished last line, or after a frame's present event but before its
    submission line. That one cut-off frame is not counted; everything before it is.
    """
    lines = [line.strip() for line in output.splitlines()]
    if stopped and lines and not output.endswith(("\n", "\r")):
        lines.pop()
    submission_indices: list[int] = []
    malformed_submission = False
    for index, line in enumerate(lines):
        if not line.startswith("HOST_PRESENT_SUBMITTED "):
            continue
        if _HOST_PRESENT_SUBMITTED.fullmatch(line):
            submission_indices.append(index)
        else:
            malformed_submission = True

    frame_indices: list[int] = []
    malformed_frame = False
    for index, line in enumerate(lines):
        if not line.startswith("BOOT_EVENT phase=frame_present backend=offscreen "):
            continue
        if _OFFSCREEN_FRAME_PRESENT.fullmatch(line):
            frame_indices.append(index)
        else:
            malformed_frame = True
    if (stopped and len(frame_indices) == len(submission_indices) + 1
            and (not submission_indices or frame_indices[-1] > submission_indices[-1])):
        frame_indices.pop()

    backends = {
        match.group(1)
        for line in lines
        if (match := _WINDOW_READY_BACKEND.fullmatch(line))
    }
    backend_candidate = next(iter(backends), None)
    backend = (
        backend_candidate
        if len(backends) == 1 and backend_candidate in _PRESENTER_BACKENDS
        else "unknown"
    )
    # cmd_bringup pins SR_VIDEO=offscreen, so a different recognized backend is
    # still a truthful identity but cannot satisfy this route's host-sink proof.
    evidence_ok = (
        backend in _ACCEPTING_PRESENTER_BACKENDS
        and not malformed_submission
        and not malformed_frame
        and bool(frame_indices)
        and len(frame_indices) == len(submission_indices)
        and all(
            frame < submission
            for frame, submission in zip(frame_indices, submission_indices, strict=True)
        )
    )
    report["presentation"] = {
        "status": "FRAME_SUBMITTED" if evidence_ok else "NO_FRAME_SUBMISSIONS",
        "frame_submissions": len(submission_indices) if evidence_ok else 0,
        "backend": backend,
    }
    return evidence_ok


_set_bringup_presentation = set_bringup_presentation


# The runtime's own record of the SR_EXIT_AT_VBLANK run budget (src/rt/hle.c). The budget
# exit is a clean process exit with status 0 in the middle of a live guest.
_RUNTIME_RUN_BUDGET_END = re.compile(
    r"^BOOT_EVENT phase=exit_at_vblank vblanks=\d+ \(SR_EXIT_AT_VBLANK=\d+\)\s*$",
    re.MULTILINE,
)


def _runtime_run_budget_ended(launch_output: str | None) -> bool:
    """True when the runtime stopped at its vblank run budget, not at a guest exit."""
    return bool(_RUNTIME_RUN_BUDGET_END.search(launch_output or ""))


# The runtime's own words for a run that ended with status 0 (#3382): the game's exit request
# (src/rt/hle_kernel_module.c, h_ExitGame) and the scheduler's end once nothing can be woken
# (src/rt/sched.c, sched_classify_end). A GUEST_DEADLOCK end has a failure status and is named
# through runtime_stop instead.
_RUNTIME_GUEST_EXIT_REQUEST = re.compile(r"^GAMELOG: Guest requested exit \(sceKernelExitGame\(\)\)")
_RUNTIME_GUEST_THREADS_ENDED = re.compile(r"^GUEST_THREADS_ENDED: ")
_RUNTIME_GUEST_THREADS_ASLEEP = re.compile(r"^GUEST_THREADS_ASLEEP: ")


def _runtime_guest_end(launch_output: str | None) -> str | None:
    """How a run that exited with status 0 ended, by the runtime's own line: "exit" (the game
    called sceKernelExitGame), "ended" (every guest thread ended), "asleep" (every remaining
    thread sleeps and nothing can wake one), or None when it said none of these."""
    lines = [line.strip() for line in (launch_output or "").splitlines()]
    if any(_RUNTIME_GUEST_EXIT_REQUEST.match(line) for line in lines):
        return "exit"
    if any(_RUNTIME_GUEST_THREADS_ENDED.match(line) for line in lines):
        return "ended"
    if any(_RUNTIME_GUEST_THREADS_ASLEEP.match(line) for line in lines):
        return "asleep"
    return None


# A launch stopped at its time limit is named by what the game was doing then (#3382). The frame
# window is the runtime watchdog's 600 VBLANKs, about 10 s (src/rt/hle_display.c), or half of a
# shorter limit. It is measured in host time, as each frame line reaches the bring-up: a guest
# that stops returning to the scheduler stops the VBLANKs the watchdog counts as well.
BRINGUP_TIME_LIMIT_FRAME_WINDOW_SECONDS = 10.0
BRINGUP_TIME_LIMIT_THREADS_MAX = 16
# How long the bring-up waits for the end of a launch's output once its process has ended.
_LAUNCH_OUTPUT_DRAIN_SECONDS = 30.0

# The runtime's no-new-frame watchdog record (src/rt/hle_display.c and
# sched_watchdog_summary_format in src/rt/sched.c), then its thread table (sched_dump_threads).
_RUNTIME_STALL_EVENT = re.compile(
    r"^BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=(\d+) seconds=\d+ "
    r"ready=(\d+) delay=(\d+) wait=(\d+) spin=(\d+)(?: running=(\d+))?"
    r"(?: busy_uid=0x[0-9a-f]+ busy_pri=-?\d+ busy_import=(\S+) busy_import_ret=(0x[0-9a-f]{8})"
    r" busy_repeats=(\d+))?(?: t_ns=\d+)?$"
)
_RUNTIME_THREAD_TABLE = re.compile(r"^--- threads \(\d+\) cur=-?\d+ tick=\d+ ---$")
_RUNTIME_THREAD_ROW = re.compile(
    r"^uid=0x([0-9a-f]+) entry=0x[0-9a-f]+ pc=0x[0-9a-f]+ ([A-Z_]+)\s+pri=-?\d+ "
    r"wait_obj=0x[0-9a-f]+ wake=\d+ why=([a-z-]+) in=(\S+) "
)
_RUNTIME_THREAD_DETAIL = re.compile(r"^uid=0x([0-9a-f]+) waits(.*);( last import .*| no import returned yet)$")
_RUNTIME_THREAD_LAST_IMPORT = re.compile(
    r"^ last import (nid 0x[0-9a-f]{8}|[A-Za-z_][A-Za-z0-9_]{0,95}) -> (0x[0-9a-f]{8}) \(x(\d+)\)$"
)
_RUNTIME_THREAD_BLOCKED_IN = re.compile(r" in (nid 0x[0-9a-f]{8}|[A-Za-z_][A-Za-z0-9_]{0,95})$")
# Only the kind of object a thread waits on is kept: the object's own name is the game's text.
_RUNTIME_WAIT_OBJECT_KIND = re.compile(r"^ on ([a-z][a-z ]{0,31}?) 0x[0-9a-f]+\b")
_RUNTIME_IMPORT_NAME = re.compile(r"^(nid 0x[0-9a-f]{8}|[A-Za-z_][A-Za-z0-9_]{0,95})$")
# Operations the runtime refuses, names, and returns to the game (#341, #704, #302): a game that
# keeps retrying one stops presenting while its threads go on running.
_RUNTIME_CONTROLLED_REFUSAL = re.compile(
    r"^HLE: controlled refusal: ([A-Za-z_][A-Za-z0-9_]{0,95}) \(NID 0x[0-9a-f]{8}\) "
    r"returned 0x[0-9a-f]{8};"
)
_RUNTIME_GUEST_MODULE_BOUNDARY = re.compile(r"^GUEST_MODULE_BOUNDARY: ([a-z][a-z0-9-]{0,95}) ")
_RUNTIME_MEDIA_CONTRACT = re.compile(r"^MPEG_CONTRACT: ([A-Za-z_][A-Za-z0-9_]{0,95}): ")


def _runtime_refusal(line: str) -> str | None:
    """The name one runtime line gives to an operation it refused or a boundary it reached."""
    for pattern in (_RUNTIME_SEMANTIC_BOUNDARY, _RUNTIME_CONTROLLED_REFUSAL,
                    _RUNTIME_GUEST_MODULE_BOUNDARY, _RUNTIME_MEDIA_CONTRACT):
        if match := pattern.match(line):
            return match.group(1)
    for pattern in (_RUNTIME_IMPORT_STOP, _RUNTIME_NAMED_STOP):
        if match := pattern.fullmatch(line):
            return match.group(1)
    return None


# The watchdog's own display and media counters sit between the record and its thread table.
_RUNTIME_THREAD_TABLE_WITHIN_LINES = 3


def _runtime_thread_register_line(line: str) -> bool:
    """A thread table's `live` register line, or one of its saved-register lines."""
    return line.startswith("live ") or bool(re.match(r"^[as][0-7]=0x[0-9a-f]{8} ", line))


def _runtime_thread_waits(lines: list[str]) -> tuple[list[dict], int]:
    """The thread table printed right after a watchdog record: each thread's state and wait,
    the import it blocked in and the last import it finished. Lines are stripped. Returns the
    first BRINGUP_TIME_LIMIT_THREADS_MAX threads and how many more the table held."""
    rows: dict[str, dict] = {}
    started = False
    for line in lines:
        if not started:
            if _RUNTIME_THREAD_TABLE.fullmatch(line):
                started = True
                continue
            return [], 0
        if match := _RUNTIME_THREAD_ROW.match(line):
            uid, state, why, deadline = match.groups()
            rows[uid] = {
                "uid": f"0x{uid}", "state": state, "why": why,
                "wait_forever": deadline == "INF",
                "waits_on": None, "blocked_in": None,
                "last_import": None, "last_import_result": None, "last_import_repeats": None,
            }
        elif match := _RUNTIME_THREAD_DETAIL.fullmatch(line):
            row = rows.get(match.group(1))
            if row is None:
                continue
            waits, last = match.group(2), match.group(3)
            if blocked := _RUNTIME_THREAD_BLOCKED_IN.search(waits):
                row["blocked_in"] = blocked.group(1)
                waits = waits[:blocked.start()]
            # A uid no kernel object has (src/rt/sched.c) is printed as `on uid 0x...`; checked
            # first because the kind pattern would read it as a kind called "uid" (#3551).
            if waits.startswith(" on uid 0x"):
                row["waits_on"] = "unknown object"
            elif kind := _RUNTIME_WAIT_OBJECT_KIND.match(waits):
                row["waits_on"] = kind.group(1)
            if imported := _RUNTIME_THREAD_LAST_IMPORT.fullmatch(last):
                row["last_import"] = imported.group(1)
                row["last_import_result"] = imported.group(2)
                row["last_import_repeats"] = int(imported.group(3))
        elif not _runtime_thread_register_line(line):
            break
    threads = list(rows.values())
    return threads[:BRINGUP_TIME_LIMIT_THREADS_MAX], max(0, len(threads) - BRINGUP_TIME_LIMIT_THREADS_MAX)


def bringup_time_limit_record(output: str, seconds_since_last_frame: float | None,
                              window_seconds: float, presented: bool) -> dict:
    """What a launch its time limit stopped was doing then (#3382).

    PRESENTING: a checked frame's submission line reached the bring-up in the last
    `window_seconds` of the launch, so the game was still running and nothing had stopped it.
    NO_NEW_FRAMES otherwise, with the runtime's own evidence for why, from what it printed after
    its last frame: the last operation it refused and named, and its last no-new-frame watchdog
    record (the scheduler's counts, the import a running thread kept repeating, and each thread's
    wait). Object names and other text of the game's are left out.
    """
    presenting = (presented and seconds_since_last_frame is not None
                  and seconds_since_last_frame <= window_seconds)
    record: dict[str, Any] = {
        "state": "PRESENTING" if presenting else "NO_NEW_FRAMES",
        "frame_window_seconds": window_seconds,
        "seconds_since_last_frame": (None if seconds_since_last_frame is None
                                     else round(seconds_since_last_frame, 1)),
    }
    if presenting:
        return record
    lines = [line.strip() for line in output.splitlines()]
    last_frame = max((index for index, line in enumerate(lines)
                      if _HOST_PRESENT_SUBMITTED.fullmatch(line)), default=-1)
    after = lines[last_frame + 1:]
    refusal = None
    for line in after:
        refusal = _runtime_refusal(line) or refusal
    watchdog = None
    threads: list[dict] = []
    omitted = 0
    stall = -1
    stall_event = None
    for index, line in enumerate(after):
        found = _RUNTIME_STALL_EVENT.fullmatch(line)
        if found:
            stall, stall_event = index, found
    if stall_event is not None:
        fields = stall_event.groups()
        busy_import = fields[6] if fields[6] and _RUNTIME_IMPORT_NAME.fullmatch(fields[6]) else None
        watchdog = {
            "no_frame_vblanks": int(fields[0]),
            "ready": int(fields[1]), "delay": int(fields[2]), "wait": int(fields[3]),
            "spin": int(fields[4]),
            "running": int(fields[5]) if fields[5] is not None else None,
            "busy_import": busy_import,
            "busy_import_result": fields[7] if busy_import else None,
            "busy_repeats": int(fields[8]) if busy_import else None,
        }
        window = range(stall + 1, min(len(after), stall + 1 + _RUNTIME_THREAD_TABLE_WITHIN_LINES))
        table = next((index for index in window
                      if _RUNTIME_THREAD_TABLE.fullmatch(after[index])), None)
        if table is not None:
            threads, omitted = _runtime_thread_waits(after[table:])
    record.update({
        "refusal_since_last_frame": refusal,
        "watchdog": watchdog,
        "threads": threads,
        "threads_omitted": omitted,
    })
    return record


# The launch pump keeps a bounded part of what the runtime prints, however much it prints
# (#3644): the launch log's head and tail, and the output's lines the bring-up classifies the
# launch by. One line of the output is what one read returns, up to its newline; a longer line
# is kept as its first and last characters with the classified markers found between them (no
# runtime record is that long). More distinct unknown-NID records, or more thread-table rows,
# than a runtime prints are not kept beyond these limits.
_LAUNCH_LINE_MAX_CHARS = 4096
_LAUNCH_LONG_LINE_KEEP_CHARS = 2048
_LAUNCH_IMPORT_RECORDS_MAX = 1024
_LAUNCH_THREAD_TABLE_LINES_MAX = 1024
# The words the bring-up looks for anywhere in the output, not as a line: those of
# runtime_output_kind and the import and instruction words _bringup_launch reads, casefolded as
# both compare them, and the crash report's banner as printed.
_LAUNCH_FOLDED_MARKERS = (
    "unsupported instruction", "aot-gap", "no recompiled function at entry",
    "no available video device", "video driver", "unknown nid", "unimplemented import",
)
_LAUNCH_EXACT_MARKERS = ("=== PSP RECOMPILER CRASH REPORT ===",)
# Longer than any match of _CODE_CAPTURE_STOP_RE, so a capture split across reads is found.
_LAUNCH_CAPTURE_OVERLAP_CHARS = 128


class _PresentationCount:
    """set_bringup_presentation's evidence, counted line by line instead of kept as lines."""

    def __init__(self) -> None:
        self.frames = 0
        self.submissions = 0
        self.frame_last = False         # the last checked frame or submission line was a frame
        self.out_of_order = False       # a submission came before its own frame
        self.malformed = False
        self.backend: str | None = None
        self.backends_differ = False

    def add(self, line: str) -> None:
        """One stripped line."""
        if line.startswith("HOST_PRESENT_SUBMITTED "):
            if _HOST_PRESENT_SUBMITTED.fullmatch(line):
                self.submissions += 1
                self.out_of_order |= self.submissions > self.frames
                self.frame_last = False
            else:
                self.malformed = True
        if line.startswith("BOOT_EVENT phase=frame_present backend=offscreen "):
            if _OFFSCREEN_FRAME_PRESENT.fullmatch(line):
                self.frames += 1
                self.frame_last = True
            else:
                self.malformed = True
        if match := _WINDOW_READY_BACKEND.fullmatch(line):
            if self.backend is None:
                self.backend = match.group(1)
            self.backends_differ |= match.group(1) != self.backend

    def write_report(self, report: dict, *, stopped: bool) -> bool:
        frames = self.frames
        if stopped and frames == self.submissions + 1 and self.frame_last:
            frames -= 1
        backend = (self.backend if self.backend in _PRESENTER_BACKENDS and not self.backends_differ
                   else "unknown")
        evidence_ok = (
            backend in _ACCEPTING_PRESENTER_BACKENDS
            and not self.malformed
            and frames > 0
            and frames == self.submissions
            and not self.out_of_order
        )
        report["presentation"] = {
            "status": "FRAME_SUBMITTED" if evidence_ok else "NO_FRAME_SUBMISSIONS",
            "frame_submissions": self.submissions if evidence_ok else 0,
            "backend": backend,
        }
        return evidence_ok


class _LaunchOutputDigest:
    """What the bring-up reads from a launch's output, kept while it is read (#3644).

    `output` is the lines the bring-up's classifiers read, in the order they arrived: for each
    classification the line that decides it (the first of each runtime_output_kind, marker,
    guest end, unknown-NID record and budget line, the last named stop and code capture). Each
    of those classifiers gives the same answer for it as for the whole output, because each
    answers from its own deciding lines. Presentation is counted instead (one line per frame
    would grow with the launch), and the time-limit record keeps what it reads after the last
    frame: the last watchdog record with its thread table, and the last refusal.
    """

    def __init__(self, log_limit: int) -> None:
        self._log_limit = log_limit
        self._log_head = bytearray()
        # The bytes after the head, of which the last _log_limit are kept. Trimmed only when it
        # holds twice that, so a run of tiny reads costs bytes, not one object per read.
        self._log_tail = bytearray()
        self._log_total = 0
        self._lines: dict[int, tuple[str, set]] = {}
        self._arrivals = 0
        self._held: set = set()
        self._last: dict[str, int] = {}
        self._imports = 0
        self._presentation = _PresentationCount()
        self._pending: str | None = None
        self._ends_line = False
        self._refusal: str | None = None
        self._watchdog: list[str] = []
        self._watchdog_state = ""
        self._table_lines = 0
        self._long: dict | None = None

    # The launch log: exactly _bounded_launch_output of everything read.

    def _log(self, data: bytes) -> None:
        self._log_total += len(data)
        room = max(0, self._log_limit - len(self._log_head))
        self._log_head += data[:room]
        data = data[room:]
        if data:
            self._log_tail += data
            if len(self._log_tail) >= 2 * self._log_limit:
                del self._log_tail[:len(self._log_tail) - self._log_limit]

    def log_bytes(self) -> bytes:
        tail_data = bytes(self._log_tail)
        if self._log_total <= self._log_limit:
            return bytes(self._log_head) + tail_data
        keep = self._log_limit - 128  # as _bounded_launch_output
        head = keep // 4
        tail = keep - head
        dropped = self._log_total - head - tail
        marker = b"\n[... %d bytes elided to keep the launch log bounded ...]\n" % dropped
        if len(tail_data) < tail:
            # Nothing was dropped from the tail yet: the head and tail hold every byte.
            tail_data = bytes(self._log_head) + tail_data
        return bytes(self._log_head[:head]) + marker + tail_data[len(tail_data) - tail:]

    # Reading.

    def feed(self, chunk: str) -> bool:
        """One read of at most _LAUNCH_LINE_MAX_CHARS + 1 characters. True when it ended a
        line that is a checked frame submission."""
        self._log(chunk.encode("utf-8", errors="replace"))
        if self._long is None and (chunk.endswith("\n") or len(chunk) <= _LAUNCH_LINE_MAX_CHARS):
            return self._line(chunk)
        self._long_part(chunk)
        return self._line(self._long_line()) if chunk.endswith("\n") else False

    def end(self) -> bool:
        """The stream ended: a long line still being read is its last line."""
        return self._line(self._long_line()) if self._long is not None else False

    def _long_part(self, chunk: str) -> None:
        part = self._long
        if part is None:
            part = self._long = {"head": chunk[:_LAUNCH_LONG_LINE_KEEP_CHARS], "tail": "",
                                 "folded": "", "text": "", "markers": set(), "capture": None,
                                 "blank": True}
        part["blank"] = part["blank"] and not chunk.strip()
        folded = part["folded"] + chunk.casefold()
        text = part["text"] + chunk
        part["markers"].update(m for m in _LAUNCH_FOLDED_MARKERS if m in folded)
        part["markers"].update(m for m in _LAUNCH_EXACT_MARKERS if m in text)
        captures = list(_CODE_CAPTURE_STOP_RE.finditer(text))
        if captures:
            part["capture"] = captures[-1].group(0)
        part["folded"] = folded[-_LAUNCH_CAPTURE_OVERLAP_CHARS:]
        part["text"] = text[-_LAUNCH_CAPTURE_OVERLAP_CHARS:]
        part["tail"] = (part["tail"] + chunk)[-_LAUNCH_LONG_LINE_KEEP_CHARS:]

    def _long_line(self) -> str:
        """A long line as it is classified: its head, the markers and last capture anywhere in
        it, and its tail. NUL separates them, so no marker or record spans two of them. A line
        of whitespace alone is its tail, which is whitespace too, so it stays a blank line."""
        part = self._long
        assert part is not None
        self._long = None
        if part["blank"]:
            return str(part["tail"])
        middle = [m for m in _LAUNCH_FOLDED_MARKERS + _LAUNCH_EXACT_MARKERS
                  if m in part["markers"]]
        if part["capture"] is not None:
            middle.append(part["capture"])  # before the tail, which may hold a later one
        return "\x00".join([part["head"], *middle, part["tail"]])

    def _hold(self, arrival: int, line: str, reason: Any) -> None:
        self._lines.setdefault(arrival, (line, set()))[1].add(reason)

    def _hold_first(self, arrival: int, line: str, reason: Any) -> bool:
        if reason in self._held:
            return False
        self._held.add(reason)
        self._hold(arrival, line, reason)
        return True

    def _hold_last(self, arrival: int, line: str, reason: str) -> None:
        previous = self._last.get(reason)
        if previous is not None:
            reasons = self._lines[previous][1]
            reasons.discard(reason)
            if not reasons:
                del self._lines[previous]
        self._last[reason] = arrival
        self._hold(arrival, line, reason)

    def _line(self, line: str) -> bool:
        self._arrivals += 1
        arrival = self._arrivals
        # Each classifier the bring-up runs on `output`, on this one line.
        self._hold_first(arrival, line, ("kind", runtime_output_kind(line, [])))
        folded = line.casefold()
        for marker in _LAUNCH_FOLDED_MARKERS:
            if marker in folded:
                self._hold_first(arrival, line, ("marker", marker))
        for marker in _LAUNCH_EXACT_MARKERS:
            if marker in line:
                self._hold_first(arrival, line, ("marker", marker))
        if "unimplemented nid" in line:
            for row in _runtime_import_rows(line, []):
                if self._imports < _LAUNCH_IMPORT_RECORDS_MAX and self._hold_first(
                        arrival, line, ("import", row["nid"], row["nid_name"])):
                    self._imports += 1
        if "exit_at_vblank" in line and _runtime_run_budget_ended(line):
            self._hold_first(arrival, line, ("budget",))
        if (guest_end := _runtime_guest_end(line)) is not None:
            self._hold_first(arrival, line, ("guest_end", guest_end))
        if runtime_stop(line) is not None:
            self._hold_last(arrival, line, "stop")
        if _bringup_capture_stop(line) is not None:
            self._hold_last(arrival, line, "capture")

        for each in line.splitlines():
            each = each.strip()
            # A stopped launch's last line can be unfinished: held until the next one.
            if self._pending is not None:
                self._presentation.add(self._pending)
            self._pending = each
            self._watch(each)
        self._ends_line = line.endswith(("\n", "\r"))
        return _HOST_PRESENT_SUBMITTED.fullmatch(line.strip()) is not None

    def _watch(self, line: str) -> None:
        """bringup_time_limit_record's input after the last frame: the last watchdog record,
        the three lines it reads for its thread table and that table, and the last refusal."""
        if _HOST_PRESENT_SUBMITTED.fullmatch(line):
            self._refusal, self._watchdog, self._watchdog_state = None, [], ""
            return
        if _runtime_refusal(line) is not None:
            self._refusal = line
        if _RUNTIME_STALL_EVENT.fullmatch(line):
            self._watchdog, self._watchdog_state = [line], "window"
        elif self._watchdog_state == "window":
            self._watchdog.append(line)
            if _RUNTIME_THREAD_TABLE.fullmatch(line):
                self._watchdog_state, self._table_lines = "table", 0
            elif len(self._watchdog) == 1 + _RUNTIME_THREAD_TABLE_WITHIN_LINES:
                self._watchdog_state = ""
        elif self._watchdog_state == "table":
            if _RUNTIME_THREAD_ROW.match(line) or _RUNTIME_THREAD_DETAIL.fullmatch(line):
                self._table_lines += 1
                if self._table_lines > _LAUNCH_THREAD_TABLE_LINES_MAX:
                    self._watchdog_state = ""
                else:
                    self._watchdog.append(line)
            elif not _runtime_thread_register_line(line):
                self._watchdog_state = ""
            # The table's register lines are skipped where it is read, so they are not kept.

    # What the bring-up reads.

    def output(self) -> str:
        return "".join(line for line, _reasons in self._lines.values())

    def set_presentation(self, report: dict, *, stopped: bool = False) -> bool:
        count = copy.copy(self._presentation)
        if self._pending is not None and not (stopped and not self._ends_line):
            count.add(self._pending)
        return count.write_report(report, stopped=stopped)

    def time_limit_output(self) -> str:
        # The last refusal goes last: it is the last of those lines, and it ends the table.
        return "\n".join(self._watchdog + ([self._refusal] if self._refusal is not None else []))

    def retained_chars(self) -> int:
        """Characters held for classification: bounded, however long the launch."""
        held = sum(len(line) for line, _reasons in self._lines.values())
        held += sum(map(len, self._watchdog)) + len(self._refusal or "") + len(self._pending or "")
        if self._long is not None:
            held += sum(len(self._long[key]) for key in ("head", "tail", "folded", "text"))
        return held


class _LaunchOutputPump:
    """Reads a launched runtime's merged output on a host thread, line by line, and keeps the
    host time the last checked frame-submission line arrived, so a launch stopped at its time
    limit can say whether the game was still presenting (#3382). What it keeps of the output
    is bounded while it reads (#3644): see _LaunchOutputDigest."""

    def __init__(self, stream: Any, clock: Any = time.monotonic) -> None:
        self._stream = stream
        self._clock = clock
        self._lock = threading.Lock()
        self._finished = False
        self.digest = _LaunchOutputDigest(BRINGUP_LAUNCH_LOG_MAX_BYTES)
        self.last_frame_at: float | None = None
        self._thread = threading.Thread(target=self._run, name="bringup-launch-output",
                                        daemon=True)
        self._thread.start()

    def _run(self) -> None:
        try:
            while True:
                chunk = self._stream.readline(_LAUNCH_LINE_MAX_CHARS + 1)
                with self._lock:
                    if self._finished:
                        if not chunk:
                            break
                        continue   # read on, so the runtime is not blocked on a full pipe
                    frame = self.digest.feed(chunk) if chunk else self.digest.end()
                    if frame:
                        self.last_frame_at = self._clock()
                if not chunk:
                    break
        except (OSError, ValueError):
            pass   # the pipe closed under the reader: what arrived is kept
        finally:
            with contextlib.suppress(OSError, ValueError):
                self._stream.close()

    def finish(self, timeout: float = _LAUNCH_OUTPUT_DRAIN_SECONDS) -> str:
        """The bounded launch log's text, once the stream has ended or `timeout` has passed.
        Nothing read after this changes the digest."""
        self._thread.join(timeout)
        with self._lock:
            self._finished = True
        return self.digest.log_bytes().decode("utf-8", errors="replace")


BRINGUP_LAUNCH_LOG_NAME = "bringup-launch.log"
BRINGUP_LAUNCH_LOG_MAX_BYTES = 4 * 1024 * 1024


def _bounded_launch_output(text: str | None, limit: int) -> bytes:
    """Return the launch output within `limit` bytes: its head and tail, with the middle elided.

    The start of a run (how it came up) and its last events (where it stopped) are what
    triage reads, so both ends are kept and the elided span is named in the middle.
    """
    data = (text or "").encode("utf-8", errors="replace")
    if len(data) <= limit:
        return data
    reserve = 128  # room for the elision marker, which is always shorter
    keep = limit - reserve
    head = keep // 4
    tail = keep - head
    dropped = len(data) - head - tail
    marker = b"\n[... %d bytes elided to keep the launch log bounded ...]\n" % dropped
    return data[:head] + marker + data[len(data) - tail:]


def _write_bringup_launch_log(work_dir: Path, log: bytes) -> None:
    """Keep the launched runtime's stdout and stderr in the work dir, bounded as
    _bounded_launch_output bounds it.

    A failure to write the log is reported and does not change the launch result.
    """
    try:
        (work_dir / BRINGUP_LAUNCH_LOG_NAME).write_bytes(log)
    except OSError as exc:
        print(f"bring-up: could not keep the launch log: {exc}", file=sys.stderr)


def _load_flight_bundle(path: Path | None) -> tuple[list, int] | None:
    """The private flight bundle's (events, dropped count), or None when it is unusable.

    None means the bundle is missing, malformed, or has no valid recorder drop count. The
    bundle itself is never copied into the sanitized bring-up report.
    """
    if path is None:
        return None
    try:
        bundle = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    recorder = bundle.get("recorder") if isinstance(bundle, dict) else None
    events = bundle.get("events") if isinstance(bundle, dict) else None
    dropped = recorder.get("dropped") if isinstance(recorder, dict) else None
    if (not isinstance(events, list) or isinstance(dropped, bool)
            or not isinstance(dropped, int) or dropped < 0):
        return None
    return events, dropped


def _flight_has_hle_call(bundle: tuple[list, int] | None, nids: frozenset[int] | None = None) -> bool | None:
    """Whether a loaded flight bundle holds an HLE import event (with an ``arg0`` in ``nids``).

    ``None`` means the bundle is unusable, or its ring buffer dropped events before any
    retained match, so a missing match proves nothing.
    """
    if bundle is None:
        return None
    events, dropped = bundle
    if any(
        isinstance(event, dict) and event.get("class") == "hle" and event.get("kind") == 1
        and (nids is None or event.get("arg0") in nids)
        for event in events
    ):
        return True
    return False if dropped == 0 else None


# sceDisplaySetFrameBuf: the guest configured a display framebuffer. It does not claim that
# a host frame was presented or visually verified.
_FLIGHT_DISPLAY_FRAMEBUFFER_NIDS = frozenset({0x289D82FE})
# The guest module self-unload calls.
_FLIGHT_MODULE_SELF_UNLOAD_NIDS = frozenset({0x8F2DF740, 0xD675EBB8})


def _count_instructions(sources: list[dict]) -> int:
    return sum((end - start) // 4 for source in sources
               for start, end in source.get("ranges", []))


def _opcode_identity_report_name(mnemonic) -> str:
    """Project an analyzer opcode identity onto the report schema's key pattern.

    ``assets/bringup_report.schema.json`` allows only ``^[A-Z][A-Z0-9_.]*$`` as a
    ``counts.unsupported_opcodes`` key, while analyzer identities carry separators
    (``regimm-other``).  The projection is deterministic: upper-case, then every
    character outside ``[A-Z0-9_.]`` becomes ``_``, so the same identity always
    reports the same name.
    """
    token = re.sub(r"[^A-Z0-9_.]", "_", str(mnemonic).upper())
    if not token or not ("A" <= token[0] <= "Z"):
        token = f"OP_{token}"
    return token


def _packaged_stub_report(package_dir: Path) -> Path:
    """The code generator's stub report inside a built package, beside its executable."""
    package = json.loads((package_dir / "package.json").read_text(encoding="utf-8"))
    executable = Path(str(package["executable"]["path"]))
    return package_dir / executable.with_name(f"{executable.stem}_recomp_stubs.txt")


def _count_unsupported_opcodes(codegen_report: Path, sources: list[dict]) -> dict[str, int]:
    import analyze
    import title_codegen_plan

    if not codegen_report.is_file():
        return {}
    _regions, instructions = title_codegen_plan._read_codegen_fallbacks(codegen_report, sources)
    counts: Counter[str] = Counter()
    for row in instructions:
        if row.get("word") is None:
            continue
        word = int(row["word"], 16)
        mnemonic = _opcode_identity_report_name(analyze._cfg_opcode_identity(word)["mnemonic"])
        counts[mnemonic] += 1
    return dict(sorted(counts.items()))


@dataclass
class _Bringup:
    """What the stages of cmd_bringup hand to each other."""

    args: Any
    boot_path: Any = None
    checks: Any = None
    codegen_dir: Any = None
    fail_stage: Any = None
    game_name: Any = None
    iso_path: Any = None
    launch_output: Any = None
    manifest: Any = None
    metadata: Any = None
    module_dir: Any = None
    module_stage_dir: Any = None
    preflight: Any = None
    private_sweep_import_report: Any = None
    progress: Any = None
    report: Any = None
    report_path: Any = None
    selected: Any = None
    selected_elf: Any = None
    set_stage: Any = None
    sources: Any = None
    staged_root: Any = None
    unsupported_imports: Any = None
    user_root: Any = None
    work_dir: Any = None
    # The round's checked captures (title_code_captures), handed to its package build.
    code_captures: Any = None


def _bringup_open(st):
    """Resolve the work directory, user data root and disc path."""
    (args, fail_stage, iso_path, private_sweep_import_report, report, report_path, user_root, work_dir) = (
        st.args,
        st.fail_stage,
        st.iso_path,
        st.private_sweep_import_report,
        st.report,
        st.report_path,
        st.user_root,
        st.work_dir,
    )
    try:
        work_dir = _user_data_root(Path(args.work_dir))
        work_dir.mkdir(parents=True, exist_ok=True)
        requested_progress = getattr(args, "sweep_progress_report", None)
        if requested_progress is not None:
            progress_path = Path(requested_progress).expanduser().resolve(strict=False)
            if not progress_path.is_relative_to(work_dir):
                raise PackageBuildError(
                    "Private sweep progress report must stay under the bring-up work directory."
                )
            st.progress = _BringupProgressWriter(progress_path)
            st.progress.start("inspect")
        requested_private_report = getattr(args, "private_sweep_import_report", None)
        if requested_private_report is not None:
            private_sweep_import_report = Path(requested_private_report).expanduser().resolve(strict=False)
            if not private_sweep_import_report.is_relative_to(work_dir):
                raise PackageBuildError("Private sweep import report must stay under the bring-up work directory.")
        shared_root = getattr(args, "user_data_root", None)
        if shared_root is not None:
            # A data folder several bring-ups build into (a whole collection the player
            # opens with --user-data-root); the run's own files stay in the work directory.
            user_root = _user_data_root(Path(shared_root))
        else:
            user_root = _user_data_root(work_dir / "user-data")
            if not user_root.is_relative_to(work_dir):
                raise PackageBuildError("Bring-up user data escaped the selected work directory.")
        user_root.mkdir(parents=True, exist_ok=True)
        iso_path = Path(args.iso).expanduser().resolve(strict=True)
    except (PackageBuildError, OSError, ValueError):
        fail_stage(report, "inspect", "INVALID_ISO")
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    st.iso_path = iso_path
    st.private_sweep_import_report = private_sweep_import_report
    st.user_root = user_root
    st.work_dir = work_dir


def _bringup_expand_disc(st):
    """Expand a compressed disc image to a plain ISO."""
    (fail_stage, iso_path, report, report_path, user_root) = (
        st.fail_stage,
        st.iso_path,
        st.report,
        st.report_path,
        st.user_root,
    )
    # A compressed disc image (.cso, .zso, .chd) is expanded once into this
    # bring-up's user-data root by the player's own C code, and every later
    # stage reads the expanded .iso.
    started = time.perf_counter()
    try:
        iso_path = disc_expand_tool.ensure_plain_iso(iso_path, user_root)
    except disc_expand_tool.DiscImageRefused as exc:
        print(f"The disc image was not expanded [{exc.code}]: {exc}")
        fail_stage(report, "inspect",
                   "INVALID_ISO" if exc.code == "DISC_NOT_PSP" else "DISC_IMAGE_REFUSED",
                   duration_ms=int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    except (RuntimeError, OSError) as exc:
        print(f"The disc image could not be expanded: {exc}")
        fail_stage(report, "inspect", "DISC_IMAGE_REFUSED",
                   duration_ms=int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    st.iso_path = iso_path


def _bringup_disc_check(iso_path: Path, user_root: Path, disc_id: str) -> None:
    """Run the player's disc check here (``bringup --decrypt-with-disc-check``).

    The disc's own encrypted program and modules are decrypted by the project's one
    decryption boundary (``nk_decrypt``, through ``decrypt_tool.decrypt_disc`` as the
    library build runs it) into ``titles/<DISC_ID>/decrypted`` of this bring-up's data
    folder, where the inspection below looks for them. This route decides nothing about a
    file: one the boundary refuses stays encrypted and is named here, and the bring-up
    then stops at its own boundary for that file.
    """
    try:
        rows = decrypt_tool.decrypt_disc(iso_path, user_root, disc_id,
                                         decrypt_tool.find_or_build_tool(ROOT))
    except (RuntimeError, OSError, ValueError) as exc:
        print(f"The disc check could not run: {exc}")
        return
    refused = [row for row in rows if row["status"] != 0]
    for row in refused:
        print(f"The disc check did not decrypt {row['name']} [{row['code']}]: {row['message']}")
    if rows:
        print(f"The disc check decrypted {len(rows) - len(refused)} of {len(rows)} "
              "encrypted file(s) on this disc.")


def _bringup_inspect(st):
    """Inspect the disc and check the executable is one the route supports."""
    (fail_stage, iso_path, metadata, module_dir, preflight, report, report_path, set_stage, user_root) = (
        st.fail_stage,
        st.iso_path,
        st.metadata,
        st.module_dir,
        st.preflight,
        st.report,
        st.report_path,
        st.set_stage,
        st.user_root,
    )
    started = time.perf_counter()
    module_dir: Path | None = None
    try:
        # The player's title list: the built-in manifests plus the user's own
        # manifests in the bring-up user-data root.
        from nk_core.title_registry import TitleRegistry

        registry = TitleRegistry(include_defaults=True)
        registry.load_local_manifests(user_root / "manifests")
        metadata = inspect_iso(iso_path, registry=registry)
        # The same disc added before the v2 key keeps its entry's v1 key, and is
        # looked up in the title list under it.
        metadata = metadata_for_new_library_record(
            metadata, _bringup_library_records(user_root), registry
        )
        if getattr(st.args, "decrypt_with_disc_check", False):
            _bringup_disc_check(iso_path, user_root, metadata.disc_id)
        preflight = inspect_compatibility_preflight(
            iso_path, metadata=metadata, runtime_root=user_root
        )
    except LibraryRecordError as exc:
        # A record the library cannot be read by is named, not called a bad disc.
        print(f"The bring-up library cannot be read: {exc}.", file=sys.stderr)
        fail_stage(report, "inspect", "LIBRARY_RECORD_INVALID",
                   duration_ms=int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    except Exception as exc:
        elapsed = int((time.perf_counter() - started) * 1000)
        fail_stage(report, "inspect",
                   getattr(exc, "boundary_code", None) or "INVALID_ISO",
                   duration_ms=elapsed)
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    report["preflight_checks"] = _sanitized_checks(preflight)
    checks = {check["code"]: check for check in report["preflight_checks"]}
    disc_ok = checks.get("DISC_SFO", {}).get("status") == "OK"
    executable_ok = checks.get("EXECUTABLE", {}).get("status") == "OK"
    selected = preflight.get("selected_executable")
    if not disc_ok:
        fail_stage(report, "inspect", "INVALID_ISO",
                      checks.get("DISC_SFO", {}).get("issue_numbers", []),
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    if preflight.get("modified_dump_cfw_loader") and selected != "EBOOT.elf":
        fail_stage(report, "inspect", "MODIFIED_DUMP_CFW_LOADER", [308],
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    if not executable_ok or selected not in {"EBOOT.BIN", "BOOT.BIN", "EBOOT.elf"}:
        exec_issues = checks.get("EXECUTABLE", {}).get("issue_numbers", [])
        failure = "EXECUTABLE_UNSUPPORTED" if exec_issues else "INVALID_ISO"
        fail_stage(report, "inspect", failure, exec_issues,
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    boot_path = _psp_boot_path(preflight.get("selected_executable_source"))
    if boot_path is None:
        fail_stage(report, "inspect", "EXECUTABLE_UNSUPPORTED", [308],
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    set_stage(report, "inspect", "PASS", int((time.perf_counter() - started) * 1000))
    st.boot_path = boot_path
    st.checks = checks
    st.metadata = metadata
    st.module_dir = module_dir
    st.preflight = preflight
    st.selected = selected


def _bringup_prepare_import(st):
    """Stage the disc's files and write the library entry and profile."""
    (checks, fail_stage, iso_path, manifest, metadata, module_dir, preflight, report, report_path, selected, selected_elf, set_stage, staged_root, user_root, work_dir) = (
        st.checks,
        st.fail_stage,
        st.iso_path,
        st.manifest,
        st.metadata,
        st.module_dir,
        st.preflight,
        st.report,
        st.report_path,
        st.selected,
        st.selected_elf,
        st.set_stage,
        st.staged_root,
        st.user_root,
        st.work_dir,
    )
    if st.progress is not None:
        st.progress.start("prepare_import")
    started = time.perf_counter()
    # A disc whose data ships in archives gets its files from the player's
    # staging transaction (the one the setup wizard and `prepare` run), into
    # this bring-up's own user-data root; the launch below reads them there.
    staged_root: Path | None = None
    if (metadata.matched_profile is not None and
            metadata.matched_profile.archive_format not in SUPPORTED_ARCHIVE_FORMATS):
        staged = NativeTitleStager(user_root)(
            iso_path, metadata.disc_id.upper(), lambda _percent, _files: None
        )
        if not staged.success or staged.prepared_root is None:
            print(f"Setting up the game's files failed [{staged.error_code}]: "
                  f"{staged.error_message}")
            fail_stage(report, "prepare_import", "DISC_FILES_STAGE_FAILED", [],
                       int((time.perf_counter() - started) * 1000))
            _write_bringup_report(report, report_path)
            print(_bringup_human_summary(report))
            return 1
        staged_root = staged.prepared_root
    try:
        profile_path: Path | None = None
        profile: dict | None = None
        if metadata.matched_profile is None:
            profile_path = write_experimental_profile(
                iso_path, user_root, metadata=metadata
            )
            profile = package_cache.read_bounded_json(profile_path, max_bytes=256 * 1024)
            manifest = title_manifest.validate_manifest(profile["manifest"])
            title_id = manifest["id"]
            is_experimental = True
        else:
            _manifest_source, manifest = _find_public_manifest(
                metadata.matched_profile.id, user_root
            )
            title_id = manifest["id"]
            is_experimental = False
        selected_elf = work_dir / "selected.elf"
        if selected == "EBOOT.elf":
            decrypted_eboot = preflight.get("decrypted_executable")
            if not isinstance(decrypted_eboot, str):
                raise PackageBuildError("User-supplied decrypted EBOOT.elf is unavailable.")
            _copy_decrypted_elf(Path(decrypted_eboot), selected_elf)
        else:
            _extract_iso_executable(iso_path, str(selected).upper(), selected_elf)
        if is_experimental:
            try:
                module_candidates = _discover_iso_module_candidates(
                    iso_path, str(selected).upper()
                )
            except (OSError, IsoInspectionError, PackageBuildError) as exc:
                fail_stage(
                    report, "prepare_import", "GUEST_MODULE_DISCOVERY_FAILED",
                    [308], int((time.perf_counter() - started) * 1000),
                )
                detail = str(exc)
                if detail.startswith(("DISC_MODULE_", "DUPLICATE_DISC_MODULE_")):
                    print(detail)
                _write_bringup_report(report, report_path)
                print(_bringup_human_summary(report))
                return 1
            report["counts"]["modules"] = len(module_candidates)
            report["counts"]["encrypted_modules"] = sum(
                candidate["kind"] == "encrypted-prx" for candidate in module_candidates
            )
            # Every candidate must resolve to a plain module; the shared intake
            # (_declare_experimental_disc_modules) is the player's build route's too.
            try:
                module_bindings, deferred_modules, module_dir = \
                    _declare_experimental_disc_modules(
                        iso_path, user_root, metadata.disc_id, module_candidates,
                        selected_elf, preflight.get("module_decryption") or {},
                    )
                # cmd_bringup removes the staged copies when the bring-up ends, on
                # every path; the package build takes its own copies of them.
                st.module_stage_dir = module_dir
            except ExperimentalModuleIntakeError as exc:
                for line in exc.lines:
                    print(line)
                if exc.log_lines:
                    _write_private_file(
                        work_dir / "bringup-module-layout.log",
                        ("\n".join(exc.log_lines) + "\n").encode("utf-8"),
                    )
                fail_stage(
                    report, "prepare_import", exc.boundary_code,
                    [308], int((time.perf_counter() - started) * 1000),
                )
                _write_bringup_report(report, report_path)
                print(_bringup_human_summary(report))
                return 1
            if deferred_modules:
                deferred_lines = [
                    f"DEFERRED_MODULE {item['name']}: {item['reason']}"
                    for item in deferred_modules
                ]
                for line in deferred_lines:
                    print(line)
                _write_private_file(
                    work_dir / "bringup-module-deferred.log",
                    ("\n".join(deferred_lines) + "\n").encode("utf-8"),
                )
            if module_dir is not None:
                if profile_path is None or profile is None:
                    raise PackageBuildError("Experimental guest-module profile is unavailable.")
                try:
                    manifest = _write_experimental_module_bindings(
                        profile_path, profile, module_bindings
                    )
                except (OSError, KeyError, ValueError):
                    fail_stage(
                        report, "prepare_import", "GUEST_MODULE_STAGE_FAILED",
                        [308], int((time.perf_counter() - started) * 1000),
                    )
                    _write_bringup_report(report, report_path)
                    print(_bringup_human_summary(report))
                    return 1
                if not module_bindings:
                    # Every staged module is provided by the runtime or is
                    # kernel code nothing translated calls, so no guest module
                    # is translated: continue exactly as for a disc without
                    # modules rather than hand on a folder nothing selects from.
                    module_dir = None
        else:
            report["counts"]["modules"] = len(manifest.get("modules", []))
            report["counts"]["encrypted_modules"] = 0
            module_dir = _copy_optional_modules(
                iso_path, manifest,
                user_root / "cache" / "bringup" / metadata.disc_id.upper(), None,
                decrypted_module_dir(user_root, metadata.disc_id),
            )
        library_executable = "EBOOT.BIN" if selected == "EBOOT.elf" else str(selected).upper()
        # The whole image is hashed on add (the expansion, for a compressed image), so the
        # library keeps a fan translation beside its retail disc and labels it.
        try:
            digest = disc_verify.hash_image(iso_path)
        except disc_verify.DiscVerifyError as exc:
            print(f"The disc image was not hashed [{exc.boundary_code}]: {exc}")
            digest = None
        _write_bringup_library(
            user_root, iso_path, metadata, title_id, library_executable,
            is_experimental, str(preflight["selected_executable_source"]), digest,
        )
    except Exception as exc:
        failure, issues, module_detail = _bringup_import_failure(exc, checks)
        if module_detail is not None:
            print(module_detail)
        fail_stage(report, "prepare_import", failure, issues,
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    set_stage(report, "prepare_import", "PASS", int((time.perf_counter() - started) * 1000))
    st.manifest = manifest
    st.module_dir = module_dir
    st.selected_elf = selected_elf
    st.staged_root = staged_root


def _bringup_analyze(st):
    """Run the analyzer over the executable and modules."""
    (fail_stage, manifest, module_dir, private_sweep_import_report, report, report_path, selected_elf, set_stage, sources, unsupported_imports, work_dir) = (
        st.fail_stage,
        st.manifest,
        st.module_dir,
        st.private_sweep_import_report,
        st.report,
        st.report_path,
        st.selected_elf,
        st.set_stage,
        st.sources,
        st.unsupported_imports,
        st.work_dir,
    )
    if st.progress is not None:
        st.progress.start("analyze")
    started = time.perf_counter()
    try:
        import title_codegen_plan
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            sources, analysis_summary, unsupported_imports, _diagnostics = \
                title_codegen_plan._make_input_images(
                    manifest, selected_elf, module_dir, None, set()
                )
        report["counts"]["functions"] = int(analysis_summary["analyzed_functions"])
        report["counts"]["instructions"] = _count_instructions(sources)
        report["unsupported_imports"] = _public_import_rows(unsupported_imports)
        if private_sweep_import_report is not None:
            try:
                _write_private_sweep_import_report(
                    private_sweep_import_report, work_dir, unsupported_imports
                )
            except OSError:
                # The private sidecar is optional telemetry. The sweep records
                # that its NID detail was unavailable without changing the
                # production bring-up result.
                pass
    except Exception as exc:
        analyzer_boundary = getattr(exc, "code", None)
        failure = _ANALYZER_ROUTE_CLASSES.get(analyzer_boundary, analyzer_boundary)
        if not isinstance(failure, str) or failure not in _ANALYZER_BOUNDARY_MESSAGES:
            failure = "ANALYZER_INTERNAL_ERROR"
        diagnostic = (
            f"{analyzer_boundary}: {type(exc).__name__}: {exc}"
            if isinstance(analyzer_boundary, str)
            else f"{type(exc).__name__}: {exc}"
        )
        if private_sweep_import_report is not None:
            try:
                _write_private_sweep_import_report(
                    private_sweep_import_report,
                    work_dir,
                    [],
                    analyzer_diagnostic=diagnostic,
                )
            except (OSError, ValueError):
                # Private analyzer telemetry is optional and cannot change the
                # fail-closed bring-up result.
                pass
        fail_stage(report, "analyze", failure, [308],
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    set_stage(report, "analyze", "PASS", int((time.perf_counter() - started) * 1000))
    _update_issues(report, (_import_stop_issue(row["nid_name"]) for row in report["unsupported_imports"]))
    st.sources = sources
    st.unsupported_imports = unsupported_imports


def _bringup_codegen(st):
    """Prepare the empty code-generation stage directory."""
    (fail_stage, game_name, manifest, report, report_path, work_dir) = (
        st.fail_stage,
        st.game_name,
        st.manifest,
        st.report,
        st.report_path,
        st.work_dir,
    )
    # Code generation runs once per bring-up, inside the package build: its codegen
    # stage generates the code into codegen-stage/ with the package's own inputs, cache
    # key and Make environment, and the package compiles that output only after the
    # native-only reuse checks accept it (otherwise it regenerates, naming why).
    if st.progress is not None:
        st.progress.start("codegen")
    started = time.perf_counter()
    codegen_dir = work_dir / "codegen-stage"
    try:
        import title_codegen_plan
        if codegen_dir.is_symlink() or not codegen_dir.resolve(strict=False).is_relative_to(work_dir):
            raise PackageBuildError("Code generation output escaped the work directory.")
        if codegen_dir.exists():
            # The stage must start empty: generation never removes a chunk it did not
            # write, so an earlier run's leftovers would be recorded as this run's output.
            shutil.rmtree(codegen_dir)
        # The package route's naming rule: game_name is optional in a title
        # manifest (a user manifest often omits it) and defaults to the id.
        game_name = title_codegen_plan._package_game_name(manifest, None)
    except Exception:
        _write_private_file(
            work_dir / "bringup-codegen.log",
            ("codegen stage raised:\n" + traceback.format_exc()).encode(
                "utf-8", errors="replace"
            ),
        )
        fail_stage(report, "codegen", "CODEGEN_FAILED", [308],
                      int((time.perf_counter() - started) * 1000))
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    st.codegen_dir = codegen_dir
    st.game_name = game_name


def _bringup_package(st):
    """Build the package, whose codegen stage generates the code first."""
    (args, codegen_dir, fail_stage, game_name, iso_path, metadata, module_dir, report, report_path, set_stage, sources, user_root, work_dir) = (
        st.args,
        st.codegen_dir,
        st.fail_stage,
        st.game_name,
        st.iso_path,
        st.metadata,
        st.module_dir,
        st.report,
        st.report_path,
        st.set_stage,
        st.sources,
        st.user_root,
        st.work_dir,
    )
    observer_events = {}
    def observe_package_stage(stage, status, duration_ms):
        observer_events[stage] = (status, duration_ms)
        if status == "START":
            if stage == "compile" and st.progress is not None:
                st.progress.start("compile")
            return
        set_stage(report, stage, status, duration_ms)

    build_args = argparse.Namespace(
        disc_id=metadata.disc_id,
        iso_path=iso_path,
        user_data_root=user_root,
        module_dir=module_dir,
        psp_header=None,
        instruction_trace=bool(getattr(args, "instruction_trace", False)),
        log_file=work_dir / "bringup-build.log",
        aot_stage_dir=codegen_dir,
        code_captures=st.code_captures,
    )
    stdout_capture = io.StringIO()
    stderr_capture = io.StringIO()
    with contextlib.redirect_stdout(stdout_capture), contextlib.redirect_stderr(stderr_capture):
        build_status = cmd_build_package(build_args, stage_observer=observe_package_stage)
    stage_result = getattr(build_args, "aot_stage_result", None)
    if isinstance(stage_result, dict):
        report["codegen_reuse"] = dict(stage_result)
    codegen_status = observer_events.get("codegen", (None,))[0]
    if st.progress is not None and codegen_status is None:
        # The package build stopped before its codegen stage, in the package preparation
        # this route always attributed to compile.
        st.progress.retarget("codegen", "compile")
    if build_status == 0:
        # The report describes what shipped: the stub report packaged with the build.
        try:
            report["counts"]["unsupported_opcodes"] = _count_unsupported_opcodes(
                _packaged_stub_report(user_root / "packages" / metadata.disc_id.upper()),
                sources,
            )
        except Exception:
            fail_stage(report, "build_package", "BUILD_PACKAGE_FAILED", [308], 0)
            _write_bringup_report(report, report_path)
            print(_bringup_human_summary(report))
            return 1
    elif codegen_status in {"PASS", "FAIL"}:
        # No package was built; the generated output is the best description of it.
        try:
            report["counts"]["unsupported_opcodes"] = _count_unsupported_opcodes(
                codegen_dir / f"{game_name}_recomp_stubs.txt", sources
            )
        except Exception:
            report["counts"]["unsupported_opcodes"] = {}
    if build_status != 0:
        combined = (stdout_capture.getvalue() + stderr_capture.getvalue()).casefold()
        if codegen_status == "FAIL":
            failure, stage, issues = "CODEGEN_FAILED", "codegen", [308]
        elif "production pgf/pgd runtime backends" in combined:
            failure, stage, issues = "PRODUCTION_RUNTIME_BACKEND_UNAVAILABLE", "compile", [308]
        elif "package_build_failed" in combined or observer_events.get("compile", (None,))[0] == "FAIL":
            failure, stage, issues = "COMPILE_FAILED", "compile", [308]
        else:
            failure, stage, issues = "BUILD_PACKAGE_FAILED", "build_package", [308]
        if report["stages"][stage]["status"] == "NOT_RUN":
            fail_stage(report, stage, failure, issues, 0)
        else:
            report["failure_class"] = failure
            _update_issues(report, issues)
        _write_bringup_report(report, report_path)
        print(_bringup_human_summary(report))
        return 1
    if report["stages"]["compile"]["status"] == "NOT_RUN":
        set_stage(report, "compile", "PASS", 0)
    if report["stages"]["build_package"]["status"] == "NOT_RUN":
        set_stage(report, "build_package", "PASS", 0)


def _package_executable_path(package_dir: Path, value: object) -> Path:
    """The executable package.json names, refused unless it stays inside the package.

    An absolute path, a drive, a ``..`` or a link out of the folder would otherwise
    replace package_dir and launch a program the package does not contain.
    """
    if not isinstance(value, str) or not value:
        raise PackageBuildError("The generated package names no executable path.")
    executable = package_dir / value
    try:
        executable.resolve(strict=False).relative_to(package_dir.resolve(strict=False))
    except (OSError, ValueError) as exc:
        raise PackageBuildError(
            f"The generated package's executable path {value!r} leaves the package folder."
        ) from exc
    return executable


def _bringup_launch(st):
    """Launch the built package and record the result."""
    (args, boot_path, fail_stage, iso_path, manifest, metadata, report, report_path, set_stage, staged_root, unsupported_imports, user_root, work_dir) = (
        st.args,
        st.boot_path,
        st.fail_stage,
        st.iso_path,
        st.manifest,
        st.metadata,
        st.report,
        st.report_path,
        st.set_stage,
        st.staged_root,
        st.unsupported_imports,
        st.user_root,
        st.work_dir,
    )
    if st.progress is not None:
        st.progress.start("launch")
    started = time.perf_counter()
    package_dir = user_root / "packages" / metadata.disc_id.upper()
    try:
        package = json.loads((package_dir / "package.json").read_text(encoding="utf-8"))
        executable = _package_executable_path(package_dir, package["executable"]["path"])
        if not executable.is_file():
            raise PackageBuildError("The generated package executable is missing.")
        env = _bringup_child_environment(user_root)
        # The title's code-capture folder (#1933): a call into code the game installed at run
        # time writes a capture there, which the next round's build translates. Always this
        # folder, so an inherited one cannot hide a capture from the rounds.
        capture_dir = bringup_capture_dir(user_root, metadata.disc_id)
        capture_dir.mkdir(parents=True, exist_ok=True, mode=0o700)
        env["SR_CODE_CAPTURE"] = str(capture_dir)
        # The package ships the guest modules it was compiled against in
        # <package>/modules; the runtime loads them from SR_MODULE_DIR, as a
        # player launch of the same package does. Without it the runtime falls
        # back to its development path and every module load fails.
        env.pop("SR_MODULE_DIR", None)
        if (package_dir / "modules").is_dir():
            env["SR_MODULE_DIR"] = str(package_dir / "modules")
        # The same order the launcher resolves SR_DATAROOT in: the staged
        # copy of the disc first, then the source tree.
        # A manifest without a data root (the generic profile) names none, as the
        # player's launcher leaves SR_DATAROOT unset for it.
        declared_data_root = manifest["filesystem"]["data_root"]
        if not declared_data_root:
            data_root = None
        elif (staged_root is not None and
                (staged_root / declared_data_root).is_dir()):
            data_root = (staged_root / declared_data_root).resolve()
        else:
            data_root = (ROOT / declared_data_root).resolve(strict=False)
        try:
            loose_roots = title_manifest.encode_loose_content_roots(manifest, data_root)
        except (OSError, ValueError) as exc:
            fail_stage(
                report, "launch", "LOOSE_CONTENT_ROOTS_UNAVAILABLE", [308],
                int((time.perf_counter() - started) * 1000),
            )
            print(str(exc), file=sys.stderr)
            _write_bringup_report(report, report_path)
            print(_bringup_human_summary(report))
            return 1
        env.update({
            # SDL3 prefers the singular selector names. Pin both spellings so
            # an inherited modern or legacy selector cannot replace the
            # dummy backend used by this headless route.
            "SDL_VIDEO_DRIVER": "dummy",
            "SDL_VIDEODRIVER": "dummy",
            "SDL_AUDIO_DRIVER": "dummy",
            "SDL_AUDIODRIVER": "dummy",
            # Bring-up still uses the production --gui scheduler route so the
            # display latch and presenter boundary execute. Select the explicit
            # host-memory sink instead of asking that route to create a window
            # or a Vulkan-presentable surface. Interactive launches do not use
            # this policy.
            "SR_VIDEO": "offscreen",
            "PSP_ISO": str(iso_path),
            "SR_LOOSE_CONTENT_ROOTS": loose_roots,
            "SR_BOOT_PATH": boot_path,
        })
        if data_root is not None:
            env["SR_DATAROOT"] = str(data_root)
        flight_output: Path | None = None
        try:
            flight_fd, flight_name = tempfile.mkstemp(
                prefix="bringup-flight-", suffix=".json", dir=work_dir
            )
            os.close(flight_fd)
            flight_output = Path(flight_name)
            # media is in the class list so a named media boundary (for example a PSMF
            # stream the demuxer refused) is retained as a structured event in the flight
            # bundle instead of existing only as text in this run's output.
            env["SR_FLIGHT"] = "hle,sched,prx,unsupported,fault,fatal,media;4096"
            env["SR_FLIGHT_OUTPUT"] = str(flight_output)
        except OSError:
            env.pop("SR_FLIGHT", None)
            env.pop("SR_FLIGHT_OUTPUT", None)
        image = package_dir / f"{Path(package['executable']['path']).stem}_image.bin"
        base = int(manifest["executable"]["base"])
        base_argument = str(base) if base == 0 else f"0x{base:08x}"
        instruction_trace_path = (
            work_dir / "instructions.trace"
            if bool(getattr(args, "instruction_trace", False))
            else None
        )
        launch_command = [
            str(executable), "--image", str(image), base_argument,
            package["runtime"]["run_entry"], "none",
            str(instruction_trace_path) if instruction_trace_path else "none",
            "--sched",
            "--gui",
        ]
        env["SR_PRESENT_TRACE"] = "1"
        # --launch-timeout is range-checked when parsed (_launch_timeout_argument).
        timeout = int(args.launch_timeout)
        # The game's own text reaches this output and need not be UTF-8; a strict decode
        # would lose the whole output, and with it the report.
        process = subprocess.Popen(
            launch_command, cwd=package_dir, env=env,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            encoding="utf-8", errors="replace",
            creationflags=(subprocess.CREATE_NO_WINDOW if os.name == "nt" else 0),
        )
        # Read as it arrives, so the time limit can tell a game still presenting from one
        # that stopped (#3382).
        pump = _LaunchOutputPump(process.stdout)
        try:
            process.wait(timeout=timeout)
            pump.finish()
            # The lines every classification below reads (#3644), not the whole output.
            launch_output = pump.digest.output()
            st.launch_output = launch_output
            _write_bringup_launch_log(work_dir, pump.digest.log_bytes())
            presentation_evidence_ok = pump.digest.set_presentation(report)
            report["runtime_imports"] = _runtime_import_rows(launch_output, unsupported_imports)
            report["runtime_output_kind"] = _runtime_output_kind(
                launch_output, report["runtime_imports"]
            )
            report["process_exit_code"] = process.returncode
            budget_ended = _runtime_run_budget_ended(launch_output)
            if process.returncode != 0:
                report["exit_classification"] = "EXITED_NONZERO"
            elif budget_ended:
                report["exit_classification"] = "RUN_BUDGET_ENDED"
            else:
                report["exit_classification"] = "EXITED_ZERO"
            if process.returncode == 0:
                # Read and parse the bundle once for the three questions below.
                flight_bundle = _load_flight_bundle(flight_output)
                hle_observed = _flight_has_hle_call(flight_bundle)
                if hle_observed is False:
                    # A run the budget ended is a live guest, not an exit: name the budget.
                    failure = ("RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP" if budget_ended
                               else "EXITED_ZERO_BEFORE_HLE")
                    fail_stage(
                        report, "launch", failure, [308],
                        int((time.perf_counter() - started) * 1000),
                    )
                elif hle_observed is None:
                    fail_stage(
                        report, "launch", "GUEST_ACTIVITY_UNVERIFIED", [308],
                        int((time.perf_counter() - started) * 1000),
                    )
                else:
                    framebuffer_observed = _flight_has_hle_call(
                        flight_bundle, _FLIGHT_DISPLAY_FRAMEBUFFER_NIDS
                    )
                    if framebuffer_observed is False:
                        if _flight_has_hle_call(flight_bundle, _FLIGHT_MODULE_SELF_UNLOAD_NIDS) is True:
                            failure, issues = "MODULE_SELF_UNLOAD_BEFORE_FRAMEBUFFER_SETUP", [280, 308]
                        elif budget_ended:
                            failure, issues = "RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP", [308]
                        else:
                            failure, issues = "EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP", [308]
                        fail_stage(report, "launch", failure, issues,
                                      int((time.perf_counter() - started) * 1000))
                    elif framebuffer_observed is None:
                        fail_stage(
                            report, "launch", "DISPLAY_PROGRESS_UNVERIFIED", [308],
                            int((time.perf_counter() - started) * 1000),
                        )
                    else:
                        if not presentation_evidence_ok:
                            fail_stage(
                                report, "launch", "NO_FRAME_SUBMISSIONS", [308],
                                int((time.perf_counter() - started) * 1000),
                            )
                        else:
                            # A clean exit after frames is named by how it ended, when the
                            # runtime said (#3382): the game asked to exit, or the scheduler
                            # found every thread ended or asleep. Otherwise the launch passes,
                            # as a run its budget ended does.
                            failure = None if budget_ended else {
                                "exit": "GUEST_EXIT_REQUESTED",
                                "ended": "GUEST_THREADS_ENDED",
                                "asleep": "GUEST_THREADS_ASLEEP",
                            }.get(_runtime_guest_end(launch_output))
                            if failure is not None:
                                fail_stage(report, "launch", failure, [308],
                                           int((time.perf_counter() - started) * 1000))
                            else:
                                set_stage(report, "launch", "PASS",
                                          int((time.perf_counter() - started) * 1000))
            else:
                folded = launch_output.casefold()
                stop = runtime_stop(launch_output)
                report["runtime_boundary"] = stop[1] if stop else None
                if (report["runtime_imports"] or "unknown nid" in folded
                      or "unimplemented import" in folded
                      or (report["runtime_output_kind"] == "SEMANTIC_BOUNDARY"
                          and stop and stop[0] == "IMPORT")):
                    failure = "UNSUPPORTED_IMPORT"
                    issues = _runtime_import_issues(report["runtime_imports"], stop)
                elif (report["runtime_output_kind"] == "UNSUPPORTED_INSTRUCTION"
                      or "unsupported instruction" in folded or "aot-gap" in folded):
                    failure, issues = "UNSUPPORTED_INSTRUCTION", [118]
                elif report["runtime_output_kind"] == "ENTRY_NOT_COMPILED":
                    failure, issues = "ENTRY_NOT_COMPILED", [308]
                elif report["runtime_output_kind"] == "DRIVER_INPUT_READ_FAILURE":
                    failure, issues = "RUNTIME_INPUT_UNAVAILABLE", [308]
                elif report["runtime_output_kind"] == "DRIVER_ELF_REJECTION":
                    failure, issues = "RUNTIME_ELF_REJECTED", [308]
                elif report["runtime_output_kind"] == "DRIVER_TRACE_INPUT_FAILURE":
                    failure, issues = "RUNTIME_TRACE_UNAVAILABLE", [308]
                elif report["runtime_output_kind"] == "DRIVER_ARGUMENT_FAILURE":
                    failure, issues = "RUNTIME_ARGUMENT_FAILURE", [308]
                elif report["runtime_output_kind"] == "NATIVE_CRASH_REPORT":
                    failure, issues = "NATIVE_RUNTIME_CRASH", [308]
                elif report["runtime_output_kind"] == "DISPATCH_MISS":
                    failure, issues = "UNRESOLVED_DISPATCH_TARGET", [118]
                elif report["runtime_output_kind"] == "SEMANTIC_BOUNDARY":
                    failure, issues = "RUNTIME_SEMANTIC_BOUNDARY", [308]
                elif report["runtime_output_kind"] == "VIDEO_UNAVAILABLE":
                    failure, issues = "HEADLESS_UNAVAILABLE", [308]
                    report["exit_classification"] = "HEADLESS_UNAVAILABLE"
                else:
                    failure, issues = "LAUNCH_FAILED", [308]
                fail_stage(report, "launch", failure, issues,
                              int((time.perf_counter() - started) * 1000))
        except subprocess.TimeoutExpired:
            stopped_at = time.monotonic()
            process.kill()
            process.wait()
            pump.finish()
            launch_output = pump.digest.output()
            st.launch_output = launch_output
            _write_bringup_launch_log(work_dir, pump.digest.log_bytes())
            presented = pump.digest.set_presentation(report, stopped=True)
            # The runtime ran until the limit: its output is classified as an exit's is, so
            # the report keeps the import, miss or boundary it printed before the kill.
            report["runtime_imports"] = _runtime_import_rows(launch_output, unsupported_imports)
            report["runtime_output_kind"] = _runtime_output_kind(
                launch_output, report["runtime_imports"]
            )
            stop = runtime_stop(launch_output)
            report["runtime_boundary"] = stop[1] if stop else None
            report["exit_classification"] = "TIMED_OUT"
            # Name what the game was doing when the limit stopped it (#3382): still
            # presenting, or stopped with the runtime's record of what its threads waited on.
            report["time_limit"] = bringup_time_limit_record(
                pump.digest.time_limit_output(),
                None if pump.last_frame_at is None else max(0.0, stopped_at - pump.last_frame_at),
                min(BRINGUP_TIME_LIMIT_FRAME_WINDOW_SECONDS, timeout / 2),
                presented,
            )
            failure = ("LAUNCH_TIMEOUT_PRESENTING"
                       if report["time_limit"]["state"] == "PRESENTING"
                       else "LAUNCH_TIMEOUT_NO_NEW_FRAMES")
            fail_stage(report, "launch", failure, [308],
                          int((time.perf_counter() - started) * 1000))
    except (OSError, ValueError, KeyError, TypeError) as exc:
        # A package that cannot be launched (its executable missing, a damaged package.json
        # or manifest) is a launch failure the report records, not a traceback that leaves
        # no report and the sweep's progress at launch RUNNING. PackageBuildError is a
        # ValueError.
        print(f"LAUNCH_FAILED: {type(exc).__name__}: {exc}", file=sys.stderr)
        report["exit_classification"] = "EXITED_NONZERO"
        fail_stage(report, "launch", "LAUNCH_FAILED", [308],
                      int((time.perf_counter() - started) * 1000))


def _bringup_finish(st: Any) -> int:
    """Write the report and return the exit code."""
    report, report_path = st.report, st.report_path
    # Experimental intake has its own preflight check. For an import stop, the top-level
    # issues already describe the import evidence; intake alone is not another blocker.
    if not st.metadata.matched_profile and report["failure_class"] != "UNSUPPORTED_IMPORT":
        _update_issues(report, [308])
    report_written = _write_bringup_report(report, report_path)
    print(_bringup_human_summary(report))
    if not report_written:
        return 1
    return 0 if report["failure_class"] == "NONE" else 1


def bringup_capture_dir(user_root: Path, disc_id: str) -> Path:
    """The title's code-capture folder (#1933), beside its bring-up cache.

    The player's launcher names the same folder to the runtime as SR_CODE_CAPTURE
    (src/core/nk_launch.c launch_code_capture_dir), so a capture a player run wrote is
    translated by the title's next package build (BUILD PACKAGE, REBUILD PACKAGE, or a
    bring-up; title_code_captures). It is removed with the title's build cache.
    """
    return user_root / "cache" / "bringup" / disc_id.upper() / "captures"


def _bringup_captures(folder: Path) -> list[Path]:
    """The complete captures in ``folder``, by name (a ``.part`` file is still being written)."""
    if not folder.is_dir():
        return []
    return sorted(path for path in folder.glob("code_capture_*.nkcap") if path.is_file())


_CODE_CAPTURE_STOP_RE = re.compile(
    r"CODE_CAPTURE: (?:wrote|already holds) (code_capture_[0-9a-f]{8}_[0-9a-f]{16}\.nkcap) "
)


def _bringup_capture_stop(launch_output: str | None) -> str | None:
    """The capture the run stopped at (src/rt/recomp.c code_capture_note), or None."""
    names = _CODE_CAPTURE_STOP_RE.findall(launch_output or "")
    return names[-1] if names else None


def _bringup_make_safe_captures(captures: list[Path]) -> list[Path]:
    """``captures`` named so the Make recipes can carry them.

    CODEGEN_USER_ARGS reaches the codegen recipe unquoted (mk/pipeline.mk), so a capture
    folder under a data root with a space (a Windows profile folder whose user name has a space)
    would be split into a truncated path and a stray argument. Such a folder is named by its
    Windows 8.3 short form, as the planner names a spaced input directory it reads in place;
    with no safe form it is refused by name (title_codegen_plan.PackageRouteError,
    PACKAGE_UNSUPPORTED_PATH). The runtime names a capture code_capture_<target>_<hash>.nkcap;
    a file in the folder whose own name is not safe is refused the same way."""
    import title_codegen_plan

    named: dict[Path, Path] = {}
    result = []
    for path in captures:
        if not title_codegen_plan._make_unsafe(path.as_posix()):
            result.append(path)
            continue
        if path.parent not in named:
            named[path.parent] = title_codegen_plan._make_safe_directory(
                path.parent, "code-capture folder"
            )
        result.append(title_codegen_plan._require_make_safe(
            named[path.parent] / path.name, "code capture"
        ))
    return result


CODE_CAPTURE_INVALID = "PACKAGE_CODE_CAPTURE_INVALID"


def title_code_captures(user_root: Path, disc_id: str) -> list[Path]:
    """The title's recorded code captures (#1933) a package build translates, checked and in a
    fixed order: the one rule the player's BUILD PACKAGE and ``bringup`` share (#4010).

    The captures are the complete ``code_capture_*.nkcap`` files in the title's capture folder
    (bringup_capture_dir), sorted by name. Each must parse as a capture (tools/code_capture.py)
    and carry the name the runtime gives those bytes, ``code_capture_<target>_<FNV-1a 64 of the
    bytes>.nkcap``. The build names each file in its codegen arguments, which the package cache
    key holds, so the name has to stand for the content: then a new capture changes the key and
    an unchanged set reuses the cached package. A damaged file, or one whose name does not match
    its content, is refused by name (PACKAGE_CODE_CAPTURE_INVALID) and nothing is built; it is
    never skipped. The returned paths are named so the Make recipes can carry them
    (_bringup_make_safe_captures). Raises title_codegen_plan.PackageRouteError."""
    import code_capture
    import title_codegen_plan

    folder = bringup_capture_dir(user_root, disc_id)
    captures = _bringup_captures(folder)
    for path in captures:
        try:
            (parsed,) = code_capture.read_captures([path])
        except code_capture.CaptureError as exc:
            reason = str(exc).removeprefix(f"{path.name}: ")
            raise title_codegen_plan.PackageRouteError(
                CODE_CAPTURE_INVALID,
                f"Recorded code capture {path.name} is damaged ({reason}). Remove it from "
                f"{folder}, then build again.",
            ) from exc
        expected = code_capture.capture_file_name(parsed)
        if path.name != expected:
            raise title_codegen_plan.PackageRouteError(
                CODE_CAPTURE_INVALID,
                f"Recorded code capture {path.name} does not hold the bytes its name records "
                f"(its contents would be named {expected}). Remove it from {folder}, then "
                "build again.",
            )
    return _bringup_make_safe_captures(captures)


@contextlib.contextmanager
def _code_captures_in_codegen_args(captures: list[Path]):
    """Translate ``captures`` in the package build: each one is a ``--code-capture`` codegen
    option in CODEGEN_USER_ARGS, the codegen argument route every package build reads and its
    cache key names. Each file is named, not the folder, so the key changes with the set of
    captures (a capture's name carries its target and a hash of its bytes) and a build of a
    larger set is never served from the cache of a smaller one. A value the caller set is
    kept, and it is restored afterwards."""
    if not captures:
        yield
        return
    previous = os.environ.get("CODEGEN_USER_ARGS")
    added = " ".join(f"--code-capture={path.as_posix()}" for path in captures)
    os.environ["CODEGEN_USER_ARGS"] = f"{previous} {added}" if previous else added
    try:
        yield
    finally:
        if previous is None:
            os.environ.pop("CODEGEN_USER_ARGS", None)
        else:
            os.environ["CODEGEN_USER_ARGS"] = previous


_CAPTURE_OUTCOME_TEXT = {
    "NO_CAPTURE_STOP": "did not stop at a capture",
    "NEW_CAPTURE": "stopped at a new capture",
    "CAPTURE_ALREADY_TRANSLATED": "stopped at a capture its build translated",
    "CAPTURE_MISSING": "stopped at a capture the folder does not hold",
}


def _bringup_capture_summary(report: dict) -> str:
    """The human lines for the report's code-capture rounds; empty when it has none."""
    rounds = report.get("code_capture")
    if not rounds:
        return ""
    lines = [f"Code capture rounds (at most {rounds['round_limit']}):"]
    for entry in rounds["rounds"]:
        lines.append(
            f"  round {entry['round']}: translated {entry['captures_translated']} capture(s); "
            f"the run {_CAPTURE_OUTCOME_TEXT[entry['outcome']]} ({entry['failure_class']})"
        )
    if rounds["stop"] != "NONE":
        lines.append(f"  stopped: {rounds['stop']}")
    return "\n".join(lines)


def _bringup_capture_rounds(st: Any) -> int:
    """Build and launch; while the run stops at a new code capture, build again with it (#1933).

    A run that calls code the game installed at run time stops, and the runtime writes a capture
    of that code to the title's capture folder. The next round's build translates every capture
    in the folder, and the run goes on to the next such call or to the end. A title whose folder
    holds no capture and whose run writes none takes one round, exactly as before: its report
    has no ``code_capture`` field. The rounds are bounded by ``--capture-rounds``; a run that
    still stops at a new capture in the last round is the named stop BRINGUP_CAPTURE_BOUND, and a
    run that stops at a capture its own build translated is BRINGUP_CAPTURE_NOT_BOUND, since
    another round would build the same thing. Either exits non-zero, never as success.
    """
    import title_codegen_plan

    limit = getattr(st.args, "capture_rounds", BRINGUP_CAPTURE_ROUNDS_DEFAULT)
    folder = bringup_capture_dir(st.user_root, st.metadata.disc_id)
    # Every round starts from the report as analysis left it; earlier rounds are kept as rows.
    analyzed_report = copy.deepcopy(st.report)
    rounds: list[dict] = []
    round_number = 0
    while True:
        round_number += 1
        if round_number > 1:
            st.report = copy.deepcopy(analyzed_report)
        if rounds or _bringup_captures(folder):
            st.report["code_capture"] = {"round_limit": limit, "stop": "NONE", "rounds": rounds}
        st.launch_output = None
        try:
            translated = title_code_captures(st.user_root, st.metadata.disc_id)
        except title_codegen_plan.PackageRouteError as exc:
            # PACKAGE_UNSUPPORTED_PATH: the build would word-split the capture path;
            # PACKAGE_CODE_CAPTURE_INVALID: a capture is damaged or misnamed. Either way this
            # round's codegen cannot translate the folder.
            print(f"{exc.code}: {exc}", file=sys.stderr)
            st.fail_stage(st.report, "codegen", "CODEGEN_FAILED", [308], 0)
            return _bringup_finish(st)
        # The package build's preflight takes them as given (_package_code_captures) and puts
        # them in its codegen arguments (_run_package_stages).
        st.code_captures = translated
        rc: int | None = _bringup_codegen(st)
        if rc is None:
            rc = _bringup_package(st)
        if rc is not None:
            return rc
        rc = _bringup_launch(st)
        if rc is not None:
            return rc
        stopped = _bringup_capture_stop(st.launch_output)
        if stopped is None and "code_capture" not in st.report:
            return _bringup_finish(st)
        named_stop, message = "NONE", None
        if stopped is None:
            outcome = "NO_CAPTURE_STOP"
        elif stopped in {path.name for path in translated}:
            outcome = "CAPTURE_ALREADY_TRANSLATED"
            named_stop = "BRINGUP_CAPTURE_NOT_BOUND"
            message = (
                f"{named_stop}: round {round_number} stopped at {stopped}, which its build "
                "translated; the translation did not bind (guest memory did not hold the captured "
                "words when the game called them), so another round would stop there again"
            )
        elif not (folder / stopped).is_file():
            outcome = "CAPTURE_MISSING"
            named_stop = "BRINGUP_CAPTURE_MISSING"
            message = (
                f"{named_stop}: round {round_number} stopped at {stopped}, which {folder} does "
                "not hold, so no round can translate it"
            )
        else:
            outcome = "NEW_CAPTURE"
            if round_number >= limit:
                named_stop = "BRINGUP_CAPTURE_BOUND"
                message = (
                    f"{named_stop}: {round_number} rounds reached; last capture {stopped} "
                    "(raise --capture-rounds to translate it)"
                )
        rounds.append({
            "round": round_number,
            "captures_translated": len(translated),
            "outcome": outcome,
            "failure_class": st.report["failure_class"],
        })
        st.report["code_capture"] = {"round_limit": limit, "stop": named_stop, "rounds": rounds}
        if outcome == "NEW_CAPTURE" and named_stop == "NONE":
            continue
        status = _bringup_finish(st)
        if message is not None:
            print(message)
            return status or 1
        return status


def _capture_rounds_argument(value: str) -> int:
    """``--capture-rounds``: 1..BRINGUP_CAPTURE_ROUNDS_MAX launches."""
    try:
        rounds = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a whole number: {value!r}") from None
    if not 1 <= rounds <= BRINGUP_CAPTURE_ROUNDS_MAX:
        raise argparse.ArgumentTypeError(
            f"must be 1..{BRINGUP_CAPTURE_ROUNDS_MAX}, not {rounds}"
        )
    return rounds


def _launch_timeout_argument(value: str) -> int:
    """``--launch-timeout``: 1..BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS seconds, refused outside it."""
    try:
        seconds = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(f"not a whole number: {value!r}") from None
    if not 1 <= seconds <= BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS:
        raise argparse.ArgumentTypeError(
            f"must be 1..{BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS}, not {seconds}"
        )
    return seconds


def cmd_bringup(args: argparse.Namespace) -> int:
    """Run the consumer route while writing only schema-checked safe evidence."""
    st = _Bringup(args=args)
    report = _new_bringup_report()
    report_path = Path(args.report).expanduser().resolve(strict=False)
    private_sweep_import_report: Path | None = None
    st.progress = None

    def fail_stage(report_value, stage, failure_class, issues=(), duration_ms=0):
        _fail_bringup(
            report_value, stage, failure_class, issues, duration_ms
        )
        if st.progress is not None:
            progress_stage = "compile" if stage in {"compile", "build_package"} else stage
            st.progress.finish(progress_stage, "FAIL", duration_ms)

    def set_stage(report_value, stage, status, duration_ms):
        _set_bringup_stage(report_value, stage, status, duration_ms)
        if st.progress is not None and not (stage == "compile" and status == "PASS"):
            progress_stage = "compile" if stage in {"compile", "build_package"} else stage
            st.progress.finish(progress_stage, status, duration_ms)
    st.fail_stage = fail_stage
    st.private_sweep_import_report = private_sweep_import_report
    st.report = report
    st.report_path = report_path
    st.set_stage = set_stage
    try:
        return _bringup_stages(st)
    finally:
        # Each bring-up stages the title's plain modules in a new module-stage-*
        # folder, so a rerun must not leave another copy beside the last one.
        if st.module_stage_dir is not None:
            _remove_module_stage(st.module_stage_dir)


def _bringup_stages(st: _Bringup) -> int:
    rc: int | None = _bringup_open(st)
    if rc is not None:
        return rc
    rc = _bringup_expand_disc(st)
    if rc is not None:
        return rc
    rc = _bringup_inspect(st)
    if rc is not None:
        return rc
    rc = _bringup_prepare_import(st)
    if rc is not None:
        return rc
    rc = _bringup_analyze(st)
    if rc is not None:
        return rc
    return _bringup_capture_rounds(st)


def _use_utf8_standard_streams() -> None:
    """Write UTF-8 to stdout and stderr whether they are a console, a pipe or a file.

    Titles are UTF-8 (PARAM.SFO TITLE is validated as UTF-8). A redirected Windows
    stream defaults to the ANSI code page, which wrote a title's trademark and
    registered signs as single bytes 0x99 and 0xAE; a UTF-8 reader then saw
    U+FFFD. The same mapping nk_doctor.py applies, so every tool agrees.
    """
    for stream in (sys.stdout, sys.stderr):
        reconfigure = getattr(stream, "reconfigure", None)
        if reconfigure is None:
            continue
        try:
            reconfigure(encoding="utf-8", errors="replace")
        except (OSError, ValueError):
            pass


def main() -> int:
    _use_utf8_standard_streams()
    parser = argparse.ArgumentParser(description="Nakagawa Recomp Headless CLI")
    subparsers = parser.add_subparsers(dest="subcommand", required=True)

    p_redump = subparsers.add_parser(
        "redump-import",
        help="Import a newer Redump PSP datafile: discs added later are checked against it "
             "instead of the list bundled with Nakagawa",
    )
    p_redump.add_argument("datafile", type=Path,
                          help="The Redump PSP datafile you downloaded: the zip as served, or "
                               "the .dat inside it")
    p_redump.add_argument("--user-data-root", type=Path, help="Override player per-user data directory")
    p_redump.set_defaults(func=cmd_redump_import)

    p_report = subparsers.add_parser(
        "report",
        help="Write a redacted local problem report ZIP you can attach to an issue (nothing is uploaded)",
    )
    p_report.add_argument("--title", help="Disc id of the game the report is about")
    p_report.add_argument("--title-name", help="Display name, used in the file name")
    p_report.add_argument("--region", help="Region of the title, for about.txt")
    p_report.add_argument("--build-commit", help="The source commit the player was built from (its About page)")
    p_report.add_argument("--user-data-root", type=Path, help="Override player per-user data directory")
    p_report.add_argument("--logs-dir", type=Path, help="The player's logs folder")
    p_report.add_argument("--config-dir", type=Path, help="The player's settings folder")
    p_report.add_argument("--flight-recorder", type=Path, help="A flight-recorder bundle to summarise")
    p_report.add_argument("--output-dir", type=Path, help="Where the ZIP goes (default <user data>/reports)")
    p_report.add_argument("--no-doctor", action="store_true", help="Leave out the toolchain check (faster)")
    p_report.add_argument("--preview", action="store_true", help="List the files without writing the ZIP")
    p_report.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    p_report.set_defaults(func=cmd_report)

    p_fonts = subparsers.add_parser("fonts", help="Manage PSP firmware system fonts")
    fonts_subparsers = p_fonts.add_subparsers(dest="fonts_subcommand", required=True)
    p_fonts_import = fonts_subparsers.add_parser(
        "import", help="Import PSP PGF fonts from your own console (any .pgf in the folder)"
    )
    p_fonts_import.add_argument("folder", type=Path, help="Folder holding your .pgf font files (not subfolders)")
    p_fonts_import.add_argument(
        "--choose", action="append", metavar="SLOT=FILE",
        help="Pick the file for a slot several files name (slots: japanese, latin, korean)",
    )
    p_fonts_import.add_argument("--user-data-root", type=Path, help="Override player per-user data directory")
    p_fonts_import.add_argument("--root", type=Path, dest="user_data_root", help=argparse.SUPPRESS)
    p_fonts_import.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    p_fonts_import.set_defaults(func=cmd_fonts_import)
    p_fonts_status = fonts_subparsers.add_parser("status", help="Show the font source for each slot")
    p_fonts_status.add_argument("--user-data-root", type=Path, help="Override player per-user data directory")
    p_fonts_status.add_argument("--root", type=Path, dest="user_data_root", help=argparse.SUPPRESS)
    p_fonts_status.add_argument(
        "--project-root", type=Path, default=ROOT,
        help="Project root whose font/ folder holds the project fonts (default: this checkout)",
    )
    p_fonts_status.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    p_fonts_status.set_defaults(func=cmd_fonts_status)
    p_fonts_remove = fonts_subparsers.add_parser("remove", help="Remove the fonts this tool imported")
    p_fonts_remove.add_argument(
        "--slot", action="append", choices=("japanese", "latin", "korean"), help="A slot to remove"
    )
    p_fonts_remove.add_argument("--all", action="store_true", help="Remove every imported slot")
    p_fonts_remove.add_argument("--user-data-root", type=Path, help="Override player per-user data directory")
    p_fonts_remove.add_argument("--root", type=Path, dest="user_data_root", help=argparse.SUPPRESS)
    p_fonts_remove.set_defaults(func=cmd_fonts_remove)

    p_inspect = subparsers.add_parser("inspect", help="Inspect a PSP ISO image")
    p_inspect.add_argument("iso", help="Path to PSP ISO image")
    p_inspect.add_argument("--json", action="store_true", help="Emit machine-readable JSON")
    p_inspect.add_argument("--user-data-root", "--root", dest="root", default=None,
                           help="Player per-user data directory for package, font, and decrypted-input checks")
    p_inspect.set_defaults(func=cmd_inspect)

    p_prep = subparsers.add_parser("prepare", help="Prepare an ISO for native execution")
    p_prep.add_argument("iso", help="Path to PSP ISO image")
    p_prep.add_argument("--dest", help="Optional destination games directory (raw discs only)")
    p_prep.add_argument("--user-data-root", type=Path,
                        help="Override the player per-user data directory")
    p_prep.add_argument("--player", type=Path,
                        help="The nakagawa_player executable that sets up archive discs "
                             "(default: build/ in this checkout, or the release bin/ folder)")
    p_prep.set_defaults(func=cmd_prepare)

    p_launch = subparsers.add_parser("launch", help="Plan launch arguments for a prepared game")
    p_launch.add_argument("game_dir", help="Path to prepared game directory (containing manifest.json)")
    p_launch.add_argument("--profile", default="Standard", choices=["Standard", "Performance", "Benchmark", "Diagnostics"])
    p_launch.add_argument("--fps-cap", type=int, default=-1,
                          help="Host presentation cap (-1 uses PSP scanout pacing)")
    p_launch.add_argument("--software", action="store_true", help="Use software GE rasterizer")
    p_launch.add_argument("--user-data-root", type=Path,
                          help="Override player per-user data directory (the imported fonts live under it)")
    p_launch.set_defaults(func=cmd_launch)

    p_build = subparsers.add_parser(
        "build-package", help="Build the generated runtime package for a library disc ID"
    )
    p_build.add_argument("disc_id", help="Nine-character disc ID from the player library")
    p_build.add_argument("--iso-path", type=Path, default=None,
                         help="The disc image to build when two images in the library share "
                              "the disc ID (a retail disc and a modified copy)")
    p_build.add_argument("--user-data-root", type=Path,
                         help="Override the player per-user data directory")
    p_build.add_argument("--module-dir", type=Path,
                         help="Optional directory containing required guest PRXs")
    p_build.add_argument("--psp-header", type=Path,
                         help="PSP header required by some title manifests")
    p_build.add_argument(
        "--enhancement-package", type=Path, default=None,
        help="Experimental: apply a validated enhancement package (e.g. 60 Hz logic rescale) in a separate AOT epoch",
    )
    p_build.add_argument(
        "--experimental-60hz", action="store_true", default=False,
        help="Experimental: opt in to building the native 60 Hz enhanced package (default: off / authentic 30 Hz)",
    )
    p_build.add_argument(
        "--code-hook-package", type=Path, default=None,
        help="Experimental: apply a guest_memory_code_hook package beside the enhancement package",
    )
    p_build.add_argument(
        "--ace-cull", action="store_true", default=False,
        help="Experimental: apply the title's culling package (<disc id>-cull.json, Ace's wider culling)",
    )
    p_build.add_argument(
        "--register-local-compatibility-record", action="store_true",
        help="explicitly record this exact local input identity for a manifest that requires it",
    )
    p_build.add_argument("--progress-json", nargs="?", const="-", default=None,
                         help="Emit machine-readable progress JSON objects (one per line)")
    p_build.add_argument("--log-file", type=Path, default=None,
                         help="Write build log to the specified file")
    p_build.add_argument("--no-shared-libraries", action="store_true",
                         help="compile the disc's system libraries for this game only, "
                              "without the shared library cache")
    p_build.add_argument("--build-speed", choices=_BUILD_SPEEDS, default=_BUILD_SPEED_DEFAULT,
                         help="background: at most 2 jobs at low priority; balanced (default): "
                              "jobs sized to the free memory and the CPUs, at most 8; fastest: "
                              "a job for every logical CPU the free memory allows. "
                              f"{_PACKAGE_JOBS_ENV} overrides the job count")
    p_build.add_argument("--target", choices=("host", "android"), default=None,
                         help="system the package runs on: host, or android for the "
                              "shared library the Android app loads (default: android "
                              "when this runs on Android, else host). Experimental on "
                              "another host: the package is written to "
                              "<user data>/exports/android/<disc id>/, laid out as the "
                              "app's package-import folder, and the PC's own package is "
                              "left as it is")
    p_build.add_argument("--android-ndk", type=Path, default=None,
                         help="with --target android: the Android NDK folder whose Clang "
                              "compiles the package (default: ANDROID_NDK_HOME, else NDK "
                              f"{ANDROID_NDK_VERSION} in the Android SDK)")
    p_build.add_argument("--android-apk", type=Path, default=None,
                         help="with --target android: the arm64 Nakagawa APK installed on the "
                              "device; the package links its libSDL3.so")
    p_build.add_argument("--android-archive", action="store_true", default=False,
                         help="with --target android on a PC: also write <disc id>.nkandroid "
                              "beside packages/ and title-input-identities/, one file that "
                              "holds both folders")
    p_build.set_defaults(func=cmd_build_package)

    p_bringup = subparsers.add_parser(
        "bringup", help="Run and report a sanitized PSP ISO consumer bring-up"
    )
    p_bringup.add_argument("iso", help="Path to the PSP ISO image")
    p_bringup.add_argument("--work-dir", required=True,
                           help="Private work directory outside the repository")
    p_bringup.add_argument("--report", required=True,
                           help="Destination for the public-safe JSON report")
    p_bringup.add_argument("--user-data-root", type=Path, default=None,
                           help="Player data folder to build into, shared with other bring-ups "
                                "(default: <work-dir>/user-data, this run's own)")
    p_bringup.add_argument("--decrypt-with-disc-check", action="store_true",
                           help="Run the player's disc check first: decrypt the disc's own "
                                "encrypted program and modules into the data folder")
    p_bringup.add_argument("--launch-timeout", type=_launch_timeout_argument,
                           default=BRINGUP_LAUNCH_TIMEOUT_DEFAULT_SECONDS,
                           help="Hard launch limit in seconds "
                                f"(1..{BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS}; "
                                f"default {BRINGUP_LAUNCH_TIMEOUT_DEFAULT_SECONDS})")
    p_bringup.add_argument("--instruction-trace", action="store_true",
                           help="Write guest instruction trace under --work-dir")
    p_bringup.add_argument("--capture-rounds", type=_capture_rounds_argument,
                           default=BRINGUP_CAPTURE_ROUNDS_DEFAULT,
                           help="Build-and-launch rounds while the run stops at code the game "
                                "installed at run time, each translating the captures so far "
                                f"(1..{BRINGUP_CAPTURE_ROUNDS_MAX}; "
                                f"default {BRINGUP_CAPTURE_ROUNDS_DEFAULT})")
    p_bringup.add_argument("--private-sweep-import-report", type=Path, default=None,
                           help=argparse.SUPPRESS)
    p_bringup.add_argument("--sweep-progress-report", type=Path, default=None,
                           help=argparse.SUPPRESS)
    p_bringup.set_defaults(func=cmd_bringup)

    p_vram = subparsers.add_parser("vram", help="Decode a captured PSP VRAM image to PNG")
    p_vram.add_argument("image", nargs="?", type=Path,
                        help="exact 2 MiB raw VRAM image (omit with --from-sidecar)")
    p_vram.add_argument("--from-sidecar", type=Path,
                        help="export every surface described by a runtime capture sidecar")
    p_vram.add_argument("--out-dir", type=Path,
                        help="destination directory for sidecar exports")
    p_vram.add_argument("--addr", type=_vram_address, help="surface guest address (decimal or 0x hex)")
    p_vram.add_argument("--width", type=int, help="surface width in pixels")
    p_vram.add_argument("--height", type=int, help="surface height in pixels")
    p_vram.add_argument("--stride", type=int, help="row stride in pixels; defaults to width")
    p_vram.add_argument("--format", choices=tuple(_VRAM_FORMATS),
                        help="5650, 5551, 4444, 8888, CLUT4/8/16/32, DXT1/3/5, or DEPTH16")
    p_vram.add_argument("--clut-addr", type=_vram_address,
                        help="CLUT guest address for indexed texture formats")
    p_vram.add_argument("--clut-format", type=_clut_format, default=0,
                        help="palette format (5650/5551/4444/8888 or a GE format word)")
    p_vram.add_argument("--swizzled", action="store_true", help="decode PSP swizzled texture storage")
    p_vram.add_argument("--output", type=Path, help="destination PNG for a direct surface export")
    p_vram.set_defaults(func=cmd_vram)

    args = parser.parse_args()
    returned: int = args.func(args)
    return returned


if __name__ == "__main__":
    sys.exit(main())
