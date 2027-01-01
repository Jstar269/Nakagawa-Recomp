#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Deterministic third-party notice generation and licensing gate for native packages.

Enumerates bundled binaries, resolves and validates required license notices from
``assets/third_party_components.json`` (the single machine-readable source of truth)
with the local toolchain as a fallback source of the same texts, emits the
THIRD_PARTY_NOTICES bundle and LGPL relinking materials (RELINK.md), and fails
closed if any bundled binary lacks a license record.
"""

from __future__ import annotations

import argparse
import contextlib
import hashlib
import json
import os
from functools import lru_cache, wraps
from pathlib import Path
import re
import secrets
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Callable, Collection, Concatenate, Iterator, NamedTuple, ParamSpec, TypeVar

# Python's embeddable distribution, which the release ZIP bundles for BUILD PACKAGE, never puts the
# script's own folder on sys.path (its ._pth file wins). tools/copy_build_assets.ps1 runs this script at
# the end of every compile, so add tools/ before importing the sibling packages, as nk_cli.py does.
_TOOLS_DIR = str(Path(__file__).resolve().parent)
if _TOOLS_DIR not in sys.path:
    sys.path.insert(0, _TOOLS_DIR)

from makefile_text import read_makefile  # noqa: E402
from nk_core import plain_names  # noqa: E402
from nk_core.prereq_fetcher import PrerequisiteFetchError, default_data_root  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent

#: Machine-readable source of truth for every third-party component that can enter
#: a release artifact. The native package, the SBOM and the release gate all read
#: this one file.
COMPONENTS_IDENTITY = "assets/third_party_components.json"
COMPONENTS_PATH = ROOT / COMPONENTS_IDENTITY

try:
    from title_codegen_plan import PackageRouteError
except ImportError:
    class PackageRouteError(Exception):  # type: ignore[no-redef]
        def __init__(self, code: str, message: str) -> None:
            super().__init__(f"{code}: {message}")
            self.code = code
            self.message = message


@lru_cache(maxsize=16)
def _load_component_inventory_cached(source_path: str) -> dict[str, Any]:
    """Return the third-party component inventory, failing closed when unusable.

    The inventory is the authority for every license record, so a missing or
    malformed file is a named packaging failure rather than a silent fallback to
    an empty record set that would let an unrecorded binary through.
    """
    source = Path(source_path)
    if not source.is_file():
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_SOURCE_MISSING: third-party component inventory "
            f"{COMPONENTS_IDENTITY} is missing from the source tree",
        )
    try:
        data = json.loads(source.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_SOURCE_UNREADABLE: {COMPONENTS_IDENTITY} could not be parsed: {exc}",
        ) from exc
    dlls = data.get("native", {}).get("dlls")
    if not isinstance(dlls, dict) or not dlls:
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_SOURCE_INCOMPLETE: {COMPONENTS_IDENTITY} declares no native.dlls records",
        )
    returned: dict[str, Any] = data
    return returned


def load_component_inventory(path: Path | None = None) -> dict[str, Any]:
    source = (path or COMPONENTS_PATH).resolve()
    return _load_component_inventory_cached(str(source))


def notice_file_name(record: dict[str, Any]) -> str:
    """Return the notice filename for a component record.

    The inventory names it explicitly so the emitted filename stays stable when a
    display name is reworded; a record without one falls back to a slug.
    """
    declared = record.get("notice_file")
    if declared:
        return str(declared)
    return re.sub(r"[^A-Za-z0-9._-]", "_", record["name"]).strip("_") + ".txt"


#: Set to 1 by the Make targets that build for this computer (player, the package compile).
#: The release staging runs tools/copy_build_assets.ps1 and stage_runtime_dlls.py itself, without it.
LOCAL_BUILD_ENV = "NK_LOCAL_BUILD_NOTICES"


def component_license_sources(
    record: dict[str, Any], toolchain_root: Path | None, repo_root: Path, *, local_build: bool = False
) -> list[tuple[Path, str]]:
    """Resolve every declared license text, preferring in-tree copies.

    Each inventory entry is required. The local toolchain is a per-entry
    fallback; finding one declared text must not hide another missing notice.
    A toolchain text that differs from the recorded one stops a release, whose
    library versions are fixed. A ``local_build`` copies the libraries of the
    user's own toolchain, so it takes the text that came with them (#5710).
    """
    sources: list[tuple[Path, str]] = []
    missing: list[str] = []
    for entry in record.get("license_texts", []):
        in_tree = repo_root / entry["file"]
        toolchain_rel = entry.get("toolchain_license_rel")
        toolchain_copy = toolchain_root / toolchain_rel if toolchain_root and toolchain_rel else None
        expected_sha256 = entry.get("sha256")
        if toolchain_copy is not None and toolchain_copy.is_file() and expected_sha256:
            try:
                actual_sha256 = hashlib.sha256(toolchain_copy.read_bytes()).hexdigest()
            except OSError as exc:
                raise PackageRouteError(
                    "PACKAGE_LICENSE_TEXT_MISSING",
                    f"LICENSE_TEXT_DRIFT: cannot read the toolchain license for "
                    f"{record.get('name', 'component')} ({toolchain_rel}): {exc}",
                ) from exc
            if actual_sha256 != expected_sha256 and local_build and toolchain_copy.read_bytes().strip():
                print(f"LICENSE_TEXT_LOCAL: {record.get('name', 'component')}: this build takes the licence "
                      f"text of your build tools ({toolchain_rel}), which differs from the recorded one")
                sources.append((toolchain_copy, entry["file"]))
                continue
            if actual_sha256 != expected_sha256:
                raise PackageRouteError(
                    "PACKAGE_LICENSE_TEXT_MISSING",
                    f"LICENSE_TEXT_DRIFT: toolchain license for "
                    f"{record.get('name', 'component')} ({toolchain_rel}) does not match "
                    f"the recorded SHA-256 {expected_sha256}",
                )
        if in_tree.is_file():
            sources.append((in_tree, entry["file"]))
            continue
        if toolchain_copy is not None and toolchain_copy.is_file():
            sources.append((toolchain_copy, toolchain_rel))
            continue
        missing.append(entry["file"])

    if missing:
        component = record.get("name", "component")
        declared = ", ".join(missing)
        raise PackageRouteError(
            "PACKAGE_LICENSE_TEXT_MISSING",
            f"LICENSE_TEXT_MISSING: required license text(s) for {component} "
            f"were not found in the source tree or local toolchain: {declared}",
        )
    return sources


@lru_cache(maxsize=16)
def _known_runtime_dlls_for(repo_root_path: str) -> dict[str, dict[str, Any]]:
    """Map every lowercased bundleable DLL name to its inventory record.

    Includes ``host_resolved_components`` so a loader a user places beside the
    package still gets a named notice rather than an unexplained refusal.
    """
    repo_root = Path(repo_root_path)
    inventory = load_component_inventory(repo_root / COMPONENTS_IDENTITY)
    records: dict[str, dict[str, Any]] = {}
    for dll_name, record in inventory["native"]["dlls"].items():
        records[dll_name.lower()] = record
    for record in inventory["native"].get("host_resolved_components", []):
        dll = record.get("dll")
        if dll:
            records[dll.lower()] = record
    return records


def known_runtime_dlls(repo_root: Path = ROOT) -> dict[str, dict[str, Any]]:
    return _known_runtime_dlls_for(str(repo_root.resolve()))


def packaged_dll_names(repo_root: Path = ROOT) -> set[str]:
    """Return the lowercased DLL names the packaging routes may copy into a package.

    Deliberately excludes ``host_resolved_components``: the Vulkan loader is
    resolved from the host and this repository does not redistribute it
    (NOTICE.md), so it is recorded for attribution but never staged.
    """
    return {
        name.lower()
        for name, record in load_component_inventory(
            repo_root.resolve() / COMPONENTS_IDENTITY
        )["native"]["dlls"].items()
        if record.get("disposition") == "copied_into_package"
    }


@lru_cache(maxsize=16)
def _system_dll_patterns_for(repo_root_path: str) -> tuple[re.Pattern[str], ...]:
    inventory = load_component_inventory(Path(repo_root_path) / COMPONENTS_IDENTITY)
    return tuple(
        re.compile(pattern, re.IGNORECASE)
        for pattern in inventory["native"]["system_dll_patterns"]
    )


def system_dll_patterns(repo_root: Path = ROOT) -> tuple[re.Pattern[str], ...]:
    return _system_dll_patterns_for(str(repo_root.resolve()))


@lru_cache(maxsize=16)
def _host_library_patterns_for(repo_root_path: str) -> tuple[re.Pattern[str], ...]:
    inventory = load_component_inventory(Path(repo_root_path) / COMPONENTS_IDENTITY)
    patterns = inventory["native"].get("host_library_patterns")
    if not isinstance(patterns, list) or not all(isinstance(item, str) and item for item in patterns):
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_SOURCE_INCOMPLETE: {COMPONENTS_IDENTITY} declares no native.host_library_patterns "
            "list for the Linux shared libraries the host provides",
        )
    return tuple(re.compile(pattern) for pattern in patterns)


def host_library_patterns(repo_root: Path = ROOT) -> tuple[re.Pattern[str], ...]:
    return _host_library_patterns_for(str(repo_root.resolve()))


def is_host_library(name: str) -> bool:
    """Whether an ELF ``DT_NEEDED`` name is a shared library the Linux host provides.

    These (the C library family and its loader, the GCC runtime, the Vulkan loader) are
    never staged beside the player: ``native.host_library_patterns`` in the inventory.
    ELF names are case-sensitive, so the patterns are too.
    """
    return any(pattern.fullmatch(name.strip()) is not None for pattern in host_library_patterns())


def __getattr__(name: str) -> Any:
    """Build legacy inventory constants only when an importer asks for them."""
    value: Any
    if name == "KNOWN_RUNTIME_DLLS":
        value = known_runtime_dlls()
    elif name == "SYSTEM_DLL_PATTERNS":
        value = system_dll_patterns()
    else:
        raise AttributeError(f"module {__name__!r} has no attribute {name!r}")
    globals()[name] = value
    return value


def installed_package_version(toolchain_root: Path | None, package: str | None) -> str:
    """Return the installed MSYS2 package version for `package`, or "unknown".

    Reads `<msys root>/var/lib/pacman/local/<prefix>-<package>-<version>/desc` for the
    toolchain's own package prefix (for example mingw-w64-ucrt-x86_64-).
    """
    if toolchain_root is None or not package:
        return "unknown"
    local_db = toolchain_root.parent / "var" / "lib" / "pacman" / "local"
    if not local_db.is_dir():
        return "unknown"
    wanted = re.compile(rf"^mingw-w64-[a-z0-9_]+-x86_64-{re.escape(package)}$")
    for entry in sorted(local_db.iterdir()):
        desc = entry / "desc"
        if not desc.is_file():
            continue
        fields = desc.read_text(encoding="utf-8", errors="replace").split("\n\n")
        values = {}
        for field in fields:
            lines = field.strip().splitlines()
            if len(lines) >= 2 and lines[0].startswith("%"):
                values[lines[0]] = lines[1].strip()
        if wanted.match(values.get("%NAME%", "")):
            return values.get("%VERSION%", "unknown")
    return "unknown"


def _pacman_sections(path: Path) -> dict[str, list[str]]:
    """The ``%NAME%`` sections of a pacman database file, each with its lines."""
    sections: dict[str, list[str]] = {}
    for block in path.read_text(encoding="utf-8", errors="replace").split("\n\n"):
        lines = block.strip().splitlines()
        if lines and lines[0].startswith("%"):
            sections[lines[0]] = [line.strip() for line in lines[1:]]
    return sections


def toolchain_dll_record(toolchain_root: Path | None, binary: Path) -> dict[str, Any] | None:
    """A license record for a DLL the inventory does not know, from the MSYS2 package that installed it.

    An MSYS2 update can add a library to SDL3_ttf before the inventory names it. A build on
    that computer then takes the package's own license files, license name and version from
    pacman's database (#5710). None when no package owns these exact bytes, or it installed
    no license text: the DLL stays refused.
    """
    if toolchain_root is None:
        return None
    installed = toolchain_root / "bin" / binary.name
    local_db = toolchain_root.parent / "var" / "lib" / "pacman" / "local"
    if not installed.is_file() or not local_db.is_dir() or installed.read_bytes() != binary.read_bytes():
        return None
    prefix = f"{toolchain_root.name}/"
    owned = f"{prefix}bin/{binary.name}".lower()
    for entry in sorted(local_db.iterdir()):
        if not (entry / "files").is_file() or not (entry / "desc").is_file():
            continue
        files = _pacman_sections(entry / "files").get("%FILES%", [])
        if owned not in (name.lower() for name in files):
            continue
        desc = _pacman_sections(entry / "desc")
        package = "".join(desc.get("%NAME%", [])[:1])
        short_name = re.sub(r"^mingw-w64-[a-z0-9_]+-x86_64-", "", package)
        texts = [name.removeprefix(prefix) for name in files
                 if name.startswith(f"{prefix}share/licenses/") and not name.endswith("/")]
        licenses = [
            name.removeprefix("spdx:") if name.startswith("spdx:")
            else "LicenseRef-MSYS2-" + re.sub(r"[^A-Za-z0-9.-]+", "-", name)
            for name in desc.get("%LICENSE%", [])
        ]
        if not package or not texts or not licenses:
            return None
        url = "".join(desc.get("%URL%", [])[:1])
        return {
            "name": short_name,
            "spdx_id": licenses[0] if len(licenses) == 1 else " AND ".join(f"({name})" for name in licenses),
            "pacman_package": short_name,
            "upstream_origin": url if url.startswith("https://") else f"https://packages.msys2.org/package/{package}",
            "disposition": "copied_into_package",
            "license_texts": [{"file": name, "toolchain_license_rel": name} for name in texts],
        }
    return None


PREREQUISITE_INSTALL_RECORD = "installed.json"


def bundled_package_version(toolchain_root: Path | None, package: str | None, binary: Path) -> str:
    """Return the version of the pinned MSYS2 package that installed `binary`, or "unknown".

    The release ZIP's ``prereqs/`` and the per-user prerequisite install unpack the pinned
    packages without pacman, so they have no pacman database (#3450). For each package,
    tools/nk_core/prereq_fetcher.py records the name and version from its ``.PKGINFO`` and
    the SHA-256 of every DLL it installed in ``<install root>/installed.json``, where the
    toolchain root is ``<install root>/msys64/<prefix>``. "unknown" means no record names
    the package. A record that names it but holds other bytes for ``<prefix>/bin/<binary>``
    (or none) is refused by name: the version would not describe the DLL being shipped.
    """
    if toolchain_root is None or not package:
        return "unknown"
    try:
        record = json.loads(
            (toolchain_root.parent.parent / PREREQUISITE_INSTALL_RECORD).read_text(encoding="utf-8")
        )
        installed = record["installed"]
        packages = [entry["package"] for entry in installed.values()
                    if isinstance(entry, dict) and isinstance(entry.get("package"), dict)]
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return "unknown"
    wanted = re.compile(rf"^mingw-w64-[a-z0-9_]+-x86_64-{re.escape(package)}$")
    key = f"{toolchain_root.name}/bin/{binary.name}".lower()
    named = [entry for entry in packages if wanted.match(str(entry.get("name", "")))]
    if not named:
        return "unknown"
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    for entry in named:
        dlls = entry.get("dlls")
        recorded = {str(path).lower(): value for path, value in dlls.items()} if isinstance(dlls, dict) else {}
        if recorded.get(key) == digest and isinstance(entry.get("version"), str) and entry["version"]:
            return str(entry["version"])
    raise PackageRouteError(
        "PACKAGE_LICENSE_RECORD_MISMATCH",
        f"LICENSE_RECORD_MISMATCH: {binary.name!r} is not the {toolchain_root.name}/bin/{binary.name} "
        f"that the prerequisite record says {named[0].get('name')} {named[0].get('version')} installed; "
        "its package version cannot be stated",
    )


# What a user does about build tools installed before #3450, in the player's own words
# (Settings > "Remove build tools"; the next build downloads them again).
OLD_PREREQUISITES_REMEDY = (
    "These build tools were installed by an older Nakagawa Recomp, which did not record "
    "which package each DLL came from. To fix it, open Settings, choose Remove build tools, "
    "and build again: Nakagawa Recomp then offers to download them again. If these build tools "
    "came with a release zip, extract a newer release zip instead."
)


def prerequisites_lack_package_records(toolchain_root: Path | None) -> bool:
    """True when the toolchain is a pinned-prerequisite install (its ``installed.json``
    exists) that carries no package records: one staged before #3450, without pacman."""
    if toolchain_root is None or (toolchain_root.parent / "var" / "lib" / "pacman" / "local").is_dir():
        return False
    try:
        record = json.loads(
            (toolchain_root.parent.parent / PREREQUISITE_INSTALL_RECORD).read_text(encoding="utf-8")
        )
        installed = record["installed"]
        return isinstance(installed, dict) and not any(
            isinstance(entry, dict) and isinstance(entry.get("package"), dict)
            for entry in installed.values()
        )
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return False


def package_version(toolchain_root: Path | None, package: str | None, binary: Path) -> str:
    """The MSYS2 package version of a copied DLL: pacman's database when the toolchain has
    one, otherwise the pinned prerequisites' own install record (#3450)."""
    if toolchain_root is not None and (toolchain_root.parent / "var" / "lib" / "pacman" / "local").is_dir():
        return installed_package_version(toolchain_root, package)
    return bundled_package_version(toolchain_root, package, binary)


def is_system_dll(name: str) -> bool:
    """Check if a DLL name is a standard Windows system DLL."""
    clean = name.strip()
    return any(pat.fullmatch(clean) is not None for pat in system_dll_patterns())


def _prerequisite_toolchain_root() -> Path | None:
    """The pinned-prerequisite installer's UCRT64 root, when installed.

    the installer extracts each MSYS2 package under ``<data root>/prerequisites/msys64``,
    so its toolchain root is ``<data root>/prerequisites/msys64/ucrt64`` with
    ``bin/`` and ``share/licenses/`` coming from the packages themselves.
    """
    try:
        data_root = default_data_root()
    except PrerequisiteFetchError:
        return None
    returned: Path | None = data_root / "prerequisites" / "msys64" / "ucrt64"
    return returned


def resolve_toolchain_root() -> Path | None:
    """Discover the local compiler toolchain root (e.g. C:/msys64/ucrt64)."""
    def is_toolchain_root(candidate: Path) -> bool:
        # A compiler toolchain root carries its packages' license texts; a bare gcc on PATH
        # (for example one bundled with another application) does not qualify.
        return (candidate / "bin" / "gcc.exe").is_file() and (candidate / "share" / "licenses").is_dir()

    candidates: list[Path] = []
    mingw_env = os.environ.get("MINGW_PREFIX")
    if mingw_env:
        candidates.append(Path(mingw_env))
    msys_bin_env = os.environ.get("MSYS_PATH")
    if msys_bin_env:
        msys_bin = Path(msys_bin_env)
        candidates.append(msys_bin.parent if msys_bin.name.lower() == "bin" else msys_bin)
    gcc_path = shutil.which("gcc")
    if gcc_path:
        gcc_bin = Path(gcc_path).resolve().parent
        if gcc_bin.name.lower() == "bin":
            candidates.append(gcc_bin.parent)
    # The one-consent installer's pinned toolchain outranks the hardcoded MSYS2
    # fallback, so the clean-PATH route stages the closure from the toolchain the
    # build just used.
    prerequisite_root = _prerequisite_toolchain_root()
    if prerequisite_root is not None:
        candidates.append(prerequisite_root)
    candidates.append(Path("C:/msys64/ucrt64"))
    for candidate in candidates:
        if is_toolchain_root(candidate):
            return candidate.resolve()
    return None


def _pe_import_failure(binary_path: Path, detail: str) -> PackageRouteError:
    return PackageRouteError(
        "PACKAGE_BUILD_FAILED",
        f"cannot parse PE imports from {binary_path.name}: {detail}. "
        "If another build is still writing this file, wait for it to finish and try again.",
    )


def parse_pe_imports(binary_path: Path) -> list[str]:
    """Parse a valid PE import table, refusing malformed binaries instead of claiming no imports."""
    try:
        data = binary_path.read_bytes()
    except OSError as exc:
        raise _pe_import_failure(binary_path, f"file read failed ({type(exc).__name__})") from exc
    if len(data) < 64 or data[:2] != b"MZ":
        raise _pe_import_failure(binary_path, "DOS header is missing or truncated")

    try:
        pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
        if pe_offset + 24 > len(data) or data[pe_offset:pe_offset + 4] != b"PE\0\0":
            raise _pe_import_failure(binary_path, "PE signature or COFF header is missing")
        num_sections = struct.unpack_from("<H", data, pe_offset + 6)[0]
        optional_size = struct.unpack_from("<H", data, pe_offset + 20)[0]
        optional_offset = pe_offset + 24
        optional_end = optional_offset + optional_size
        if optional_end > len(data):
            raise _pe_import_failure(binary_path, "optional header is truncated")
        optional_magic = struct.unpack_from("<H", data, optional_offset)[0]
        if optional_magic == 0x10B:  # PE32
            directory_count_offset, directory_offset = 92, 96
        elif optional_magic == 0x20B:  # PE32+
            directory_count_offset, directory_offset = 108, 112
        else:
            raise _pe_import_failure(binary_path, "optional header format is unsupported")
        if optional_size < directory_count_offset + 4:
            raise _pe_import_failure(binary_path, "optional header omits the data-directory count")
        directory_count = struct.unpack_from("<I", data, optional_offset + directory_count_offset)[0]
        if directory_count <= 1:
            return []
        if optional_size < directory_offset + 16:
            raise _pe_import_failure(binary_path, "import data-directory entry is truncated")
        import_rva, import_size = struct.unpack_from(
            "<II", data, optional_offset + directory_offset + 8
        )
        if import_rva == 0:
            if import_size != 0:
                raise _pe_import_failure(binary_path, "empty import RVA has a nonzero size")
            return []
        # GNU ld records the size of the whole import section here, names and lookup tables included, so the
        # table ends at its empty descriptor, not at a multiple of 20 (#5997).
        if import_size < 20:
            raise _pe_import_failure(binary_path, "import table size holds no descriptor")

        section_offset = optional_end
        sections: list[tuple[int, int, int, int]] = []
        for index in range(num_sections):
            header_offset = section_offset + index * 40
            if header_offset + 40 > len(data):
                raise _pe_import_failure(binary_path, "section table is truncated")
            virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from(
                "<IIII", data, header_offset + 8
            )
            if raw_size and (raw_offset > len(data) or raw_size > len(data) - raw_offset):
                raise _pe_import_failure(binary_path, "section raw data extends past end of file")
            sections.append((virtual_address, max(virtual_size, raw_size), raw_size, raw_offset))

        def rva_to_file_range(rva: int, size: int = 1) -> tuple[int, int] | None:
            for virtual_address, span, raw_size, raw_offset in sections:
                if virtual_address <= rva < virtual_address + span:
                    delta = rva - virtual_address
                    if delta > raw_size or size > raw_size - delta:
                        return None
                    return raw_offset + delta, raw_offset + raw_size
            return None

        descriptor_range = rva_to_file_range(import_rva, import_size)
        if descriptor_range is None:
            raise _pe_import_failure(binary_path, "import table RVA is not file-backed")
        descriptor_offset, _descriptor_end = descriptor_range

        dlls: list[str] = []
        terminated = False
        for index in range(import_size // 20):
            offset = descriptor_offset + index * 20
            fields = struct.unpack_from("<IIIII", data, offset)
            if not any(fields):
                terminated = True
                break
            name_rva = fields[3]
            name_range = rva_to_file_range(name_rva)
            if name_range is None:
                raise _pe_import_failure(binary_path, "import name RVA is not file-backed")
            name_offset, name_limit = name_range
            name_end = data.find(b"\0", name_offset, name_limit)
            if name_end == -1:
                raise _pe_import_failure(binary_path, "import name is not NUL-terminated")
            try:
                dll_name = data[name_offset:name_end].decode("ascii").strip()
            except UnicodeDecodeError as exc:
                raise _pe_import_failure(binary_path, "import name is not ASCII") from exc
            if not dll_name:
                raise _pe_import_failure(binary_path, "import name is empty")
            dlls.append(dll_name)
        if not terminated:
            raise _pe_import_failure(binary_path, "import table has no terminating descriptor")
        return dlls
    except struct.error as exc:
        raise _pe_import_failure(binary_path, "PE structure is truncated") from exc


#: The four bytes every ELF file starts with.
ELF_MAGIC = b"\x7fELF"

_PT_LOAD = 1
_PT_DYNAMIC = 2
_PN_XNUM = 0xFFFF
_DT_NULL = 0
_DT_NEEDED = 1
_DT_STRTAB = 5
_DT_STRSZ = 10
_DT_SONAME = 14


class ElfDynamic(NamedTuple):
    """The dynamic-linking identity of an ELF file: its ``DT_SONAME`` and ``DT_NEEDED`` names."""

    soname: str | None
    needed: tuple[str, ...]


def _elf_failure(binary_path: Path, code: str, detail: str) -> PackageRouteError:
    return PackageRouteError(
        "PACKAGE_BUILD_FAILED",
        f"{code}: cannot read the ELF dynamic section of {binary_path.name}: {detail}",
    )


def is_elf_file(path: Path) -> bool:
    """Whether ``path`` is a readable file that starts with the ELF magic."""
    try:
        with path.open("rb") as stream:
            return stream.read(4) == ELF_MAGIC
    except OSError:
        return False


def parse_elf_dynamic(binary_path: Path) -> ElfDynamic:
    """Read ``DT_SONAME`` and ``DT_NEEDED`` from an ELF file's ``PT_DYNAMIC`` segment.

    Handles ELF32 and ELF64 in either byte order. ``DT_STRTAB`` holds an address, so it is
    mapped to a file offset through the ``PT_LOAD`` segment that file-backs it. A file with
    no ``PT_DYNAMIC`` (a static executable) has no soname and needs nothing. A truncated file
    raises ``ELF_TRUNCATED`` and a structurally invalid one ``ELF_MALFORMED``, never an empty
    answer that would read as "needs no library".
    """
    try:
        data = binary_path.read_bytes()
    except OSError as exc:
        raise _elf_failure(binary_path, "ELF_UNREADABLE", f"file read failed ({type(exc).__name__})") from exc
    if len(data) < 16:
        raise _elf_failure(binary_path, "ELF_TRUNCATED", "the identification bytes are cut short")
    if data[:4] != ELF_MAGIC:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "the file does not start with the ELF magic")
    elf_class, elf_data = data[4], data[5]
    if elf_class not in (1, 2):
        raise _elf_failure(binary_path, "ELF_MALFORMED", f"unknown ELF class {elf_class}")
    if elf_data not in (1, 2):
        raise _elf_failure(binary_path, "ELF_MALFORMED", f"unknown ELF data encoding {elf_data}")
    is64 = elf_class == 2
    order = "<" if elf_data == 1 else ">"
    word = "Q" if is64 else "I"
    try:
        if is64:
            header_size, min_phentsize, dyn_size = 64, 56, 16
            (phoff,) = struct.unpack_from(order + "Q", data, 32)
            phentsize, phnum = struct.unpack_from(order + "HH", data, 54)
        else:
            header_size, min_phentsize, dyn_size = 52, 32, 8
            (phoff,) = struct.unpack_from(order + "I", data, 28)
            phentsize, phnum = struct.unpack_from(order + "HH", data, 42)
    except struct.error as exc:
        raise _elf_failure(binary_path, "ELF_TRUNCATED", "the ELF header is cut short") from exc
    if len(data) < header_size:
        raise _elf_failure(binary_path, "ELF_TRUNCATED", "the ELF header is cut short")
    if phnum == _PN_XNUM:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "extended program-header numbering is not supported")
    if phnum and phentsize < min_phentsize:
        raise _elf_failure(binary_path, "ELF_MALFORMED", f"program-header entry size {phentsize} is too small")
    if phnum and phoff + phnum * phentsize > len(data):
        raise _elf_failure(binary_path, "ELF_TRUNCATED", "the program-header table extends past the end of the file")

    loads: list[tuple[int, int, int]] = []  # (vaddr, offset, filesz)
    dynamic: tuple[int, int] | None = None
    for index in range(phnum):
        base = phoff + index * phentsize
        if is64:
            p_type, _flags, p_offset, p_vaddr, _paddr, p_filesz = struct.unpack_from(order + "IIQQQQ", data, base)
        else:
            p_type, p_offset, p_vaddr, _paddr, p_filesz = struct.unpack_from(order + "IIIII", data, base)
        if p_type == _PT_LOAD:
            if p_offset + p_filesz > len(data):
                raise _elf_failure(binary_path, "ELF_TRUNCATED", "a PT_LOAD segment extends past the end of the file")
            loads.append((p_vaddr, p_offset, p_filesz))
        elif p_type == _PT_DYNAMIC:
            if dynamic is not None:
                raise _elf_failure(binary_path, "ELF_MALFORMED", "the file has more than one PT_DYNAMIC segment")
            dynamic = (p_offset, p_filesz)
    if dynamic is None:
        return ElfDynamic(None, ())

    dyn_offset, dyn_filesz = dynamic
    if dyn_offset + dyn_filesz > len(data):
        raise _elf_failure(binary_path, "ELF_TRUNCATED", "the PT_DYNAMIC segment extends past the end of the file")
    needed_offsets: list[int] = []
    soname_offset: int | None = None
    strtab_addr: int | None = None
    strsz: int | None = None
    terminated = False
    for index in range(dyn_filesz // dyn_size):
        d_tag, d_val = struct.unpack_from(order + ("q" if is64 else "i") + word, data, dyn_offset + index * dyn_size)
        if d_tag == _DT_NULL:
            terminated = True
            break
        if d_tag == _DT_NEEDED:
            needed_offsets.append(d_val)
        elif d_tag == _DT_SONAME:
            soname_offset = d_val
        elif d_tag == _DT_STRTAB:
            strtab_addr = d_val
        elif d_tag == _DT_STRSZ:
            strsz = d_val
    if not terminated:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "the dynamic section has no DT_NULL terminator")
    if not needed_offsets and soname_offset is None:
        return ElfDynamic(None, ())
    if strtab_addr is None:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "DT_NEEDED or DT_SONAME is present without DT_STRTAB")

    strtab: tuple[int, int] | None = None  # (file offset, file-backed bytes available)
    for vaddr, offset, filesz in loads:
        if vaddr <= strtab_addr < vaddr + filesz:
            delta = strtab_addr - vaddr
            strtab = (offset + delta, filesz - delta)
            break
    if strtab is None:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "DT_STRTAB is not file-backed by a PT_LOAD segment")
    strtab_offset, available = strtab
    table_size = available if strsz is None else strsz
    if table_size > available:
        raise _elf_failure(binary_path, "ELF_MALFORMED", "DT_STRSZ runs past the PT_LOAD segment that holds the string table")
    table = data[strtab_offset:strtab_offset + table_size]

    def name_at(offset: int) -> str:
        if offset >= len(table):
            raise _elf_failure(binary_path, "ELF_MALFORMED", "a dynamic name lies outside the string table")
        end = table.find(b"\0", offset)
        if end == -1:
            raise _elf_failure(binary_path, "ELF_MALFORMED", "a dynamic name is not NUL-terminated")
        try:
            text = table[offset:end].decode("ascii")
        except UnicodeDecodeError as exc:
            raise _elf_failure(binary_path, "ELF_MALFORMED", "a dynamic name is not ASCII") from exc
        if not text:
            raise _elf_failure(binary_path, "ELF_MALFORMED", "a dynamic name is empty")
        return text

    soname = name_at(soname_offset) if soname_offset is not None else None
    return ElfDynamic(soname, tuple(name_at(offset) for offset in needed_offsets))


def get_binary_imports(binary_path: Path, toolchain_root: Path | None = None) -> list[str]:
    """Deterministically enumerate the libraries a binary imports.

    An ELF file (``\\x7fELF``) is read by :func:`parse_elf_dynamic` and answers its
    ``DT_NEEDED`` names. Anything else is read as PE: the DLL names of its import table,
    through ``objdump -p`` or the pure-Python PE fallback.
    """
    if is_elf_file(binary_path):
        return sorted(set(parse_elf_dynamic(binary_path).needed))
    objdump = shutil.which("objdump")
    if not objdump and toolchain_root:
        candidate = toolchain_root / "bin" / "objdump.exe"
        if candidate.is_file():
            objdump = str(candidate)

    if objdump:
        # objdump, as the rest of binutils, can't read every folder name on Windows (#5618).
        try:
            folder = plain_names.NAMES.name(binary_path.parent)
            res = subprocess.run(
                [objdump, "-p", str(folder / binary_path.name)],
                capture_output=True,
                text=True,
                errors="replace",
                check=True,
            )
            dlls: list[str] = []
            for line in res.stdout.splitlines():
                stripped = line.strip()
                if stripped.startswith("DLL Name:"):
                    dll_name = stripped.split(":", 1)[1].strip()
                    if dll_name:
                        dlls.append(dll_name)
            if dlls:
                return sorted(set(dlls))
        except (subprocess.SubprocessError, OSError, plain_names.PlainNameError):
            pass

    return sorted(set(parse_pe_imports(binary_path)))


def make_relative_path(path: Path, toolchain_root: Path | None, repo_root: Path) -> str:
    """Convert an absolute path to a toolchain-relative or repo-relative POSIX path.

    Never emits absolute local machine paths or user profiles into distribution artifacts.
    """
    resolved = path.resolve()
    if toolchain_root is not None:
        try:
            return resolved.relative_to(toolchain_root.resolve()).as_posix()
        except ValueError:
            pass
    try:
        return resolved.relative_to(repo_root.resolve()).as_posix()
    except ValueError:
        pass
    return path.name


def atrac3p_object_names(repo_root: Path = ROOT) -> list[str]:
    """Return the ATRAC3+ object paths the Makefile builds, derived from ATRAC3P_SRCS."""
    try:
        text = read_makefile(repo_root)
    except OSError:
        return []
    match = re.search(r"^ATRAC3P_SRCS\s*:?=\s*((?:.*\\\n)*.*)$", text, re.MULTILINE)
    if not match:
        return []
    sources = match.group(1).replace("\\\n", " ").split()
    objects = [
        "$(BUILD_DIR)/atrac3p_" + src[len("src/rt/atrac3p/"):-2] + ".o"
        for src in sources
        if src.startswith("src/rt/atrac3p/") and src.endswith(".c")
    ]
    objects.append("$(BUILD_DIR)/atrac3p_bridge.o")
    return objects


def h264_sub_source_files(repo_root: Path = ROOT) -> list[str]:
    """Return the H.264 translation units selected by the Makefile's H264_SUB_SRCS."""
    try:
        text = read_makefile(repo_root)
    except OSError:
        return []
    match = re.search(r"^H264_SUB_SRCS\s*:?=\s*((?:.*\\\n)*.*)$", text, re.MULTILINE)
    if not match:
        return []
    sources = match.group(1).replace("\\\n", " ").split()
    return [
        source for source in sources
        if source.startswith("src/rt/h264_ffmpeg_sub/") and source.endswith(".c")
    ]


def _h264_feature_enabled(
    repo_root: Path,
    object_glob: str,
    package_dir: Path | None = None,
) -> bool:
    recorded = os.environ.get("H264_FFMPEG", "").strip()
    if recorded:
        return recorded == "1"
    if package_dir is not None and any(package_dir.glob("h264sub_*.o")):
        return True
    if any(repo_root.glob(object_glob)):
        return True
    target_os = os.environ.get("NK_TARGET_OS", "").strip().lower()
    if target_os:
        return target_os != "windows"
    return os.name != "nt"


PROJECT_REPOSITORY_URL = "https://github.com/Jstar269/nakagawa-recomp"


def _git_text(repo_root: Path, *args: str) -> str | None:
    try:
        completed = subprocess.run(
            ["git", "-C", str(repo_root), *args],
            capture_output=True, text=True, errors="replace", timeout=30, check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    if completed.returncode != 0:
        return None
    return completed.stdout.strip()


INSTALL_RECORD_NAME = ".nakagawa-install.json"
_COMMIT_RE = re.compile(r"^[0-9a-f]{40}$")


def runtime_source_commit(repo_root: Path = ROOT) -> dict[str, Any]:
    """The commit of the runtime source a package is built from, as already recorded.

    An installed player builds packages from ``<install>/source``, which carries no
    git metadata; ``tools/stage_install.py`` records that tree's ``source_commit``
    in ``<install>/.nakagawa-install.json``. That record is read, never re-derived.
    A development tree is a git checkout, so its ``HEAD`` is used. When neither
    exists, the commit is ``None`` with the reason, never a guess (#2875).
    """
    root = Path(repo_root)
    record_path = root.parent / INSTALL_RECORD_NAME
    if root.name == "source" and record_path.is_file():
        try:
            record = json.loads(record_path.read_text(encoding="utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            record = None
        commit = record.get("source_commit") if isinstance(record, dict) else None
        if isinstance(commit, str) and _COMMIT_RE.match(commit):
            return {"commit": commit, "origin": "install-record", "reason": None}
        return {
            "commit": None,
            "origin": "unknown",
            "reason": "the install record has no valid source_commit",
        }
    commit = _git_text(root, "rev-parse", "HEAD")
    if commit and _COMMIT_RE.match(commit):
        return {"commit": commit, "origin": "git", "reason": None}
    return {
        "commit": None,
        "origin": "unknown",
        "reason": "the source tree has no install record and no git metadata",
    }


def source_reference(repo_root: Path = ROOT) -> dict[str, Any]:
    """The exact source a package was built from.

    The project's own code is GPL-3.0-or-later, the statically linked xBRZ
    scaler and the player's pspdecrypt-derived decryption files are
    GPL-3.0-only, and the FFmpeg ATRAC3+ subset is LGPL-2.1-or-later,
    statically linked. The maintainer's decision is
    that the complete corresponding source is the relink mechanism, so every
    package names the repository, commit and (when built from one) tag it came
    from, and says so plainly when the working tree carried local changes.
    An installed tree has no git metadata; its commit comes from the install
    record (runtime_source_commit). Without either, the commit is recorded as
    unknown rather than guessed.
    """
    resolved = runtime_source_commit(repo_root)
    commit = resolved["commit"]
    from_git = resolved["origin"] == "git"
    tag = _git_text(repo_root, "describe", "--tags", "--match", "v*", "--exact-match", "HEAD") if from_git else None
    status = _git_text(repo_root, "status", "--porcelain", "--untracked-files=no") if from_git else None
    return {
        "repository": PROJECT_REPOSITORY_URL,
        "commit": commit or None,
        "tag": tag or None,
        "local_changes": bool(status) if status is not None else None,
    }


def render_source_notice(
    reference: dict[str, Any], components: list[dict[str, Any]] | None = None
) -> str:
    """SOURCE.txt: where the complete corresponding source of this build is."""
    commit = reference.get("commit") or "unknown (built without git metadata)"
    lines = [
        "COMPLETE CORRESPONDING SOURCE",
        "",
        "This package is Nakagawa Recomp. The project's own code is licensed under",
        "the GNU General Public License version 3 or later. The package also",
        "includes the xBRZ texture scaler, which is licensed under the GNU General",
        "Public License version 3 only, and the Nakagawa player links decryption",
        "files ported from pspdecrypt, which are licensed under the GNU General",
        "Public License version 3 only except the KIRK engine (NOTICE.md in the",
        "source). It statically links a subset of the FFmpeg",
        "ATRAC3+ decoder, which is licensed under the GNU Lesser General Public",
        "License version 2.1 or later. The complete corresponding source of this",
        "build, including that subset, is available from:",
        "",
        f"  Repository: {reference.get('repository', PROJECT_REPOSITORY_URL)}",
        f"  Commit:     {commit}",
    ]
    if reference.get("tag"):
        lines.append(f"  Tag:        {reference['tag']}")
    if reference.get("local_changes"):
        lines.extend([
            "",
            "This build was made from a working tree with local changes to tracked",
            "files; its source is the commit above plus those changes.",
        ])
    source_components = [
        component for component in (components or [])
        if component.get("disposition") in ("copied_into_package", "statically_linked_subset")
        and "GPL" in str(component.get("spdx_id", ""))
    ]
    if source_components:
        lines.extend([
            "",
            "LGPL and GPL components in this package:",
            "",
        ])
        for component in source_components:
            item = component["name"]
            if component.get("binary"):
                item += f" ({component['binary']})"
            lines.append(f"  Component: {item}")
            if component.get("msys2_package"):
                lines.append(
                    f"  MSYS2 package: {component['msys2_package']} "
                    f"{component['msys2_package_version']}"
                )
            elif component.get("version"):
                lines.append(f"  Version: {component['version']}")
            lines.append(f"  Upstream source: {component['upstream_origin']}")
            lines.append("")
        dll_components = [component for component in source_components if component.get("binary")]
        if dll_components:
            lines.extend([
                "WRITTEN SOURCE OFFER",
                "",
                "For three years after distribution of this package, the distributor",
                "offers to provide the complete corresponding source code, including",
                "build and installation scripts, for each LGPL or GPL runtime DLL",
                "listed above. Send a written request through the project's GitHub",
                "Discussions Help category at:",
                "",
                "  https://github.com/Jstar269/Nakagawa-Recomp/discussions/categories/help",
                "",
                "Identify this package, the DLL, and its MSYS2 package version. The",
                "upstream source URLs above identify each component's source project.",
            ])
    lines.extend([
        "",
        "You may modify that source, including the ATRAC3+ subset, rebuild, and",
        "relink the program; RELINK.md describes the steps.",
    ])
    return "\n".join(lines) + "\n"


def render_relink_guide(
    repo_root: Path = ROOT,
    *,
    h264_enabled: bool | None = None,
    h264_object_glob: str = "build/*/h264sub_*.o",
) -> str:
    """Generate the RELINK.md instructions explaining how to relink the runtime against modified ATRAC3+."""
    if h264_enabled is None:
        h264_enabled = _h264_feature_enabled(repo_root, h264_object_glob)
    objects = atrac3p_object_names(repo_root)
    object_lines = "\n".join(f"- `{obj}`" for obj in objects) or "- (see `ATRAC3P_SRCS` in the Makefile)"
    guide = f"""# RELINK.md — Relinking Against Modified FFmpeg ATRAC3+ Objects

Nakagawa Recomp incorporates a subset of the FFmpeg ATRAC3+ audio decoder (`src/rt/atrac3p/`), licensed under the GNU Lesser General Public License version 2.1 or later (LGPL-2.1-or-later).

Under LGPL v2.1 Section 6 you may modify the ATRAC3+ decoder source code and relink the recompiled application executable with your modified library objects.

The project's own code is licensed under the GNU General Public License version 3 or later. The program also includes the xBRZ texture scaler, which is licensed under the GNU General Public License version 3 only, and the Nakagawa player links decryption files ported from pspdecrypt, which are licensed under the GNU General Public License version 3 only except the KIRK engine (`NOTICE.md` in the source). The complete corresponding source is published, so you can rebuild and relink every part of it, not only the decoder. `SOURCE.txt` in this package names the exact repository commit this build came from.

## 1. ATRAC3+ Source Files

The decoder subset lives in `src/rt/atrac3p/` (import record: `src/rt/atrac3p/PROVENANCE.md`). The bridge interface is `src/rt/atrac3p_bridge.c` and `src/rt/atrac3p_bridge.h`.

## 2. Decoder Object Files

The Makefile (`ATRAC3P_SRCS`) builds these objects in `$(BUILD_DIR)`:

{object_lines}

## 3. How to Relink

1. **Modify the source** inside `src/rt/atrac3p/`.
2. **Rebuild the runtime objects** (this includes the ATRAC3+ objects).
   On Windows, open an MSYS2 UCRT64 shell with mingw32-make on PATH:

   ```sh
   mingw32-make runtime-objects GAME_NAME=<game>
   ```

3. **Relink the application**:

   ```sh
   mingw32-make compile GAME_NAME=<game>
   ```

   The `compile` target links the generated game translation units, the runtime objects and the rebuilt ATRAC3+ objects into `<game>.exe`.
"""
    if not h264_enabled:
        return guide
    h264_sources = h264_sub_source_files(repo_root)
    h264_source_lines = "\n".join(f"- `{source}`" for source in h264_sources)
    if not h264_source_lines:
        h264_source_lines = "- (see `H264_SUB_SRCS` in the Makefile)"
    return guide + f"""
## 4. FFmpeg H.264 Source Files and Objects

This package includes the FFmpeg H.264 decoder subset in `src/rt/h264_ffmpeg_sub/`, licensed under LGPL-2.1-or-later. The Makefile's `H264_SUB_SRCS` selects these translation units:

{h264_source_lines}

Their object files match `{h264_object_glob}`. Rebuild them with `H264_FFMPEG=1`, then relink the application with the same `compile` target above. `SOURCE.txt` names the pinned FFmpeg source revision.
"""


def _validate_spdx_id(spdx_id: Any, comp_type: str, comp_name: str) -> None:
    if not spdx_id or "NOASSERTION" in str(spdx_id) or "UNKNOWN" in str(spdx_id):
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_INCOMPLETE: {comp_type} {comp_name!r} "
            f"lacks a valid SPDX license identifier ({spdx_id!r})",
        )


#: The project's own notice and credit pages. Every package carries them next to the generated
#: bundle, so the credits and the "not endorsed" statement travel with the binaries and the installer
#: (the installer copies the whole package directory).
PROJECT_NOTICE_FILES = ("NOTICE.md", "CREDITS.md")


def _wait_for_sole_writer(package_dir: Path) -> Callable[[], None]:
    """Wait until no other process writes notices into ``package_dir``; return what lets the next one in."""
    if sys.platform == "win32":
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateMutexW.argtypes = (ctypes.c_void_p, wintypes.BOOL, wintypes.LPCWSTR)
        kernel32.CreateMutexW.restype = wintypes.HANDLE
        kernel32.WaitForSingleObject.argtypes = (wintypes.HANDLE, wintypes.DWORD)
        kernel32.WaitForSingleObject.restype = wintypes.DWORD
        kernel32.ReleaseMutex.argtypes = (wintypes.HANDLE,)
        kernel32.CloseHandle.argtypes = (wintypes.HANDLE,)
        wait_object, wait_abandoned, wait_timeout = 0x0, 0x80, 0x102

        folder = os.path.normcase(package_dir).encode("utf-8", "surrogatepass")
        mutex = kernel32.CreateMutexW(None, False, f"Global\\nakagawa-notices-{hashlib.sha256(folder).hexdigest()}")
        if not mutex:
            raise ctypes.WinError(ctypes.get_last_error())
        try:
            # Short waits, so that Ctrl+C still ends a build that waits.
            while (state := kernel32.WaitForSingleObject(mutex, 200)) == wait_timeout:
                pass
            if state not in (wait_object, wait_abandoned):  # abandoned: its owner was killed, and it is ours now
                raise ctypes.WinError(ctypes.get_last_error())
        except BaseException:
            kernel32.CloseHandle(mutex)
            raise

        def release() -> None:
            kernel32.ReleaseMutex(mutex)
            kernel32.CloseHandle(mutex)
    else:
        import fcntl

        directory = os.open(package_dir, os.O_RDONLY)
        try:
            fcntl.flock(directory, fcntl.LOCK_EX)
        except BaseException:
            os.close(directory)
            raise

        def release() -> None:
            os.close(directory)
    return release


@contextlib.contextmanager
def _sole_writer(package_dir: Path) -> Iterator[None]:
    """Let one process at a time read ``package_dir`` and replace its notices; the next one waits (#6229).

    Two launchers are staged into one build folder, by one make call or from two windows, and
    :func:`_promote_notice_bundle` expects to be alone there. The lock is the system's own (a named
    mutex on Windows, ``flock`` on the folder elsewhere): it ends with the process that holds it, so a
    killed build leaves nothing that blocks the next one, and it puts no file into a package.
    """
    try:
        release = _wait_for_sole_writer(package_dir)
    except OSError as exc:
        raise PackageRouteError(
            "PACKAGE_BUILD_FAILED",
            f"cannot replace the generated notice bundle ({type(exc).__name__})",
        ) from exc
    try:
        yield
    finally:
        release()


def copy_runtime_library(source: Path, destination: Path) -> None:
    """Publish a whole library with the same permissions as a fresh copyfile."""
    pending = destination.with_name(f".{destination.name}.{secrets.token_hex(8)}.tmp")
    # Exclusive creation respects the umask. NamedTemporaryFile would force 0600.
    with pending.open("xb"):
        pass
    try:
        shutil.copyfile(source, pending)
        pending.replace(destination)
    finally:
        pending.unlink(missing_ok=True)


_Options = ParamSpec("_Options")
_Result = TypeVar("_Result")


def _one_at_a_time(
    generate: Callable[Concatenate[Path, _Options], _Result],
) -> Callable[Concatenate[Path, _Options], _Result]:
    """Run ``generate`` for a package folder while no other process does."""
    @wraps(generate)
    def alone(package_dir: Path, /, *args: _Options.args, **kwargs: _Options.kwargs) -> _Result:
        with _sole_writer(package_dir.resolve()):
            return generate(package_dir, *args, **kwargs)
    return alone


def _promote_notice_bundle(package_dir: Path, staged_root: Path) -> None:
    """Replace all generated notice outputs as a rollback-capable transaction.

    The caller is the only one that writes notices into ``package_dir`` (:func:`_sole_writer`)."""
    outputs = ("THIRD_PARTY_NOTICES", "SOURCE.txt", "RELINK.md", "THIRD_PARTY_NOTICES.txt", *PROJECT_NOTICE_FILES)
    backup_root = staged_root / ".previous-notices"
    backup_root.mkdir()
    moved_previous: list[str] = []
    moved_new: list[str] = []
    try:
        for name in outputs:
            target = package_dir / name
            if target.exists() or target.is_symlink():
                target.rename(backup_root / name)
                moved_previous.append(name)
        for name in outputs:
            (staged_root / name).rename(package_dir / name)
            moved_new.append(name)
    except OSError as exc:
        for name in reversed(moved_new):
            target = package_dir / name
            if target.is_dir() and not target.is_symlink():
                shutil.rmtree(target)
            elif target.exists() or target.is_symlink():
                target.unlink()
        for name in reversed(moved_previous):
            (backup_root / name).rename(package_dir / name)
        raise PackageRouteError(
            "PACKAGE_BUILD_FAILED",
            f"cannot replace the generated notice bundle ({type(exc).__name__})",
        ) from exc


def _copyright_notices(record: dict[str, Any], label: str) -> list[str]:
    """The record's copyright_notices lines, refusing anything but a list of strings."""
    notices = record.get("copyright_notices")
    if notices is None:
        return []
    # A string would iterate as characters and a dict as keys: refuse anything but a list of lines.
    if not isinstance(notices, list) or not all(isinstance(line, str) for line in notices):
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"LICENSE_RECORD_MALFORMED: {label} "
            f"copyright_notices must be a list of strings in {COMPONENTS_IDENTITY}",
        )
    return list(notices)


#: A shared object's file name: ``libSDL3.so``, ``libSDL3.so.0``, ``libSDL3.so.0.4.20``.
_SHARED_OBJECT_NAME = re.compile(r".+\.so(?:\.[0-9]+)*")


def _is_package_binary(path: Path) -> bool:
    """A file the notices must cover: a PE ``.exe``/``.dll``, an ELF shared object, or an
    extensionless ELF executable (``bin/nakagawa_player`` on Linux)."""
    if path.suffix.lower() in {".exe", ".dll"} or _SHARED_OBJECT_NAME.fullmatch(path.name):
        return True
    return not path.suffix and is_elf_file(path)


def _is_package_executable(path: Path) -> bool:
    """Whether a package binary is the project's own executable rather than a library.

    A ``.exe`` is; a ``.dll`` or ``*.so*`` name is not; an extensionless ELF file is an
    executable when it has no ``DT_SONAME``.
    """
    suffix = path.suffix.lower()
    if suffix == ".exe":
        return True
    if suffix == ".dll" or _SHARED_OBJECT_NAME.fullmatch(path.name):
        return False
    return parse_elf_dynamic(path).soname is None


def _generate_package_notices_locked(
    package_dir: Path,
    *,
    repo_root: Path = ROOT,
    toolchain_root: Path | None = None,
    custom_license_map: dict[str, dict[str, Any]] | None = None,
    project_outputs: Collection[str] = (),
    local_build: bool | None = None,
) -> dict[str, Any]:
    """Generate THIRD_PARTY_NOTICES bundle, copy verbatim license texts, and enforce licensing gates.

    ``project_outputs`` names the files in ``package_dir`` that the build itself linked from
    the project's runtime and the title's generated code, such as the ``lib<title>.so`` an
    Android package loads. Each is covered by ``native.project_output`` like the package's
    executable, not by a third-party record. A name that is also a recorded third-party
    runtime library is refused, so a caller cannot relabel one.

    ``local_build`` says that the package is for this computer, not a release: a library of
    the user's own MSYS2 brings its own license text (component_license_sources,
    toolchain_dll_record). None reads LOCAL_BUILD_ENV, which the Make targets set.

    Raises:
        PackageRouteError("PACKAGE_LICENSE_RECORD_MISSING", ...): if any bundled binary lacks a license.
        PackageRouteError("PACKAGE_LICENSE_TEXT_MISSING", ...): if required license text is missing.
    """
    package_dir = package_dir.resolve()
    if toolchain_root is None:
        toolchain_root = resolve_toolchain_root()
    if local_build is None:
        local_build = os.environ.get(LOCAL_BUILD_ENV) == "1"

    # Discover all bundled binaries: PE (.exe and .dll) and ELF (shared objects by name,
    # executables by content).
    binaries: list[Path] = sorted(
        [
            p for p in package_dir.iterdir()
            if p.is_file() and _is_package_binary(p)
        ],
        key=lambda p: p.name.lower(),
    )

    # Check imports of all binaries to ensure any dependent toolchain runtime DLLs are staged if available
    if toolchain_root:
        bin_dir = toolchain_root / "bin"
        if bin_dir.is_dir():
            staged_names = packaged_dll_names()
            for binary in [p for p in binaries if p.suffix.lower() in {".exe", ".dll"}]:
                imports = get_binary_imports(binary, toolchain_root)
                for imp in imports:
                    imp_lower = imp.lower()
                    if imp_lower in staged_names:
                        dst = package_dir / imp
                        if not dst.is_file():
                            src = bin_dir / imp
                            if src.is_file():
                                copy_runtime_library(src, dst)
                                binaries.append(dst)

    binaries = sorted(set(binaries), key=lambda p: p.name.lower())

    # Build component license records
    components: list[dict[str, Any]] = []
    license_files_to_copy: list[tuple[str, Path, str]] = []  # (target_filename, src_path, display_name)

    # Linked/host-resolved components, driven by the inventory rather than a second
    # literal. The LGPL subset ships inside every runtime executable, so it is
    # named whenever the package contains one.
    inventory = load_component_inventory()
    h264_record = next(
        (component for component in inventory["native"].get("linked_components", [])
         if component.get("id") == "ffmpeg-h264"),
        None,
    )
    h264_object_glob = (
        str(h264_record.get("object_glob", "build/*/h264sub_*.o"))
        if h264_record is not None else "build/*/h264sub_*.o"
    )
    h264_enabled = _h264_feature_enabled(repo_root, h264_object_glob, package_dir)
    runtime_dlls = known_runtime_dlls()
    project_output_names = {name.lower() for name in project_outputs}
    relabelled = sorted(name for name in project_outputs if name.lower() in runtime_dlls)
    if relabelled:
        raise PackageRouteError(
            "PACKAGE_LICENSE_RECORD_MISSING",
            f"PROJECT_OUTPUT_IS_THIRD_PARTY: {', '.join(relabelled)} named as the build's own output "
            f"but recorded as a third-party runtime library in {COMPONENTS_IDENTITY}",
        )
    for linked in inventory["native"].get("linked_components", []):
        if linked.get("id") == "ffmpeg-h264" and not h264_enabled:
            continue
        _validate_spdx_id(linked.get("spdx_id"), "linked component", linked.get("name", "linked"))
        sources = component_license_sources(linked, toolchain_root, repo_root)
        if not sources:
            declared = [entry["file"] for entry in linked.get("license_texts", [])]
            raise PackageRouteError(
                "PACKAGE_LICENSE_TEXT_MISSING",
                f"LICENSE_TEXT_MISSING: {linked['name']} license text is missing from the "
                f"source tree; {COMPONENTS_IDENTITY} declares {declared}",
            )
        slug = notice_file_name(linked)
        component: dict[str, Any] = {
            "name": linked["name"],
            "spdx_id": linked["spdx_id"],
            "source_path": make_relative_path(sources[0][0], toolchain_root, repo_root),
            "license_file": slug,
            "upstream_origin": linked.get("upstream_origin", "NOASSERTION"),
            "disposition": linked.get("disposition", "linked"),
        }
        if linked.get("upstream_revision"):
            component["version"] = linked["upstream_revision"]
        if linked.get("relink_doc"):
            component["relink_doc"] = linked["relink_doc"]
        notices = _copyright_notices(linked, f"linked component {linked.get('id', linked['name'])!r}")
        if notices:
            component["copyright_notices"] = notices
        components.append(component)
        license_files_to_copy.append((slug, sources[0][0], linked["name"]))
        for extra_src, extra_display in sources[1:]:
            extra_name = f"{Path(slug).stem}-{Path(extra_display).name}"
            component.setdefault("additional_license_files", []).append(extra_name)
            license_files_to_copy.append(
                (extra_name, extra_src, f"{linked['name']} ({Path(extra_display).name})")
            )
        if "object_glob" in linked:
            raise PackageRouteError(
                "PACKAGE_LICENSE_RECORD_MISSING",
                f"LICENSE_RECORD_MALFORMED: linked component {linked.get('id', linked['name'])!r} "
                f"uses the retired single-pattern object_glob; record object_globs in {COMPONENTS_IDENTITY}",
            )
        object_globs = linked.get("object_globs")
        if object_globs is not None:
            # Objects live both beside the build directory and in per-library
            # subdirectories, so one glob cannot name them all: require a list.
            if (
                not isinstance(object_globs, list)
                or not object_globs
                or not all(isinstance(glob, str) and glob for glob in object_globs)
            ):
                raise PackageRouteError(
                    "PACKAGE_LICENSE_RECORD_MISSING",
                    f"LICENSE_RECORD_MALFORMED: linked component {linked.get('id', linked['name'])!r} "
                    f"object_globs must be a non-empty list of glob strings in {COMPONENTS_IDENTITY}",
                )
            component["relink_objects"] = list(object_globs)

    # Process bundled binaries
    for binary in binaries:
        bin_name = binary.name
        bin_lower = bin_name.lower()

        if bin_lower in project_output_names or _is_package_executable(binary):
            # Recompiled executable, or the library the build linked in its place (Android's
            # lib<title>.so): governed by the project license recorded for the package
            # output, and by the LGPL relink obligations above.
            runtime_record = inventory["native"].get("project_output")
            if runtime_record is None:
                raise PackageRouteError(
                    "PACKAGE_LICENSE_RECORD_MISSING",
                    f"LICENSE_RECORD_SOURCE_INCOMPLETE: {COMPONENTS_IDENTITY} declares no "
                    f"native.project_output record for the packaged executable",
                )
            _validate_spdx_id(runtime_record.get("spdx_id"), "project output", bin_name)
            runtime_sources = component_license_sources(runtime_record, toolchain_root, repo_root)
            if not runtime_sources:
                raise PackageRouteError(
                    "PACKAGE_LICENSE_TEXT_MISSING",
                    f"LICENSE_TEXT_MISSING: project license text is missing for the packaged "
                    f"executable {bin_name!r}",
                )
            components.append({
                "name": f"{runtime_record['name']} ({bin_name})",
                "binary": bin_name,
                "spdx_id": runtime_record["spdx_id"],
                "source_path": make_relative_path(runtime_sources[0][0], toolchain_root, repo_root),
                "license_file": runtime_record.get("notice_file", "Nakagawa-Recomp-LICENSE.txt"),
                "upstream_origin": runtime_record.get("upstream_origin", "NOASSERTION"),
                "disposition": runtime_record.get("disposition", "project_output"),
            })
            license_files_to_copy.append((
                runtime_record.get("notice_file", "Nakagawa-Recomp-LICENSE.txt"),
                runtime_sources[0][0],
                runtime_record["name"],
            ))
            continue

        # For DLLs, match known runtime DLLs or custom mapping
        record = None
        if custom_license_map and bin_lower in custom_license_map:
            record = custom_license_map[bin_lower]
        elif bin_lower in runtime_dlls:
            record = runtime_dlls[bin_lower]
        elif local_build:
            record = toolchain_dll_record(toolchain_root, binary)
            if record is not None:
                print(f"LICENSE_RECORD_LOCAL: {bin_name}: no licence is recorded for it, so this build takes "
                      f"those of its MSYS2 package {record['name']}")

        if record is None:
            raise PackageRouteError(
                "PACKAGE_LICENSE_RECORD_MISSING",
                f"bundled binary {bin_name!r} lacks a license record; packaging refused",
            )

        # Locate the license text files. A caller-supplied license_path wins; every
        # other record resolves through the inventory's license_texts, preferring the
        # in-tree copy so notices generation does not depend on a host toolchain.
        bundled_sources: list[tuple[Path, str]] = []
        if "license_path" in record and Path(record["license_path"]).is_file():
            bundled_sources.append((Path(record["license_path"]), record["license_path"]))
        else:
            bundled_sources = component_license_sources(
                record, toolchain_root, repo_root, local_build=local_build)

        if not bundled_sources:
            declared = [entry["file"] for entry in record.get("license_texts", [])]
            raise PackageRouteError(
                "PACKAGE_LICENSE_TEXT_MISSING",
                f"LICENSE_TEXT_MISSING: license text for bundled binary {bin_name!r} "
                f"({record.get('name')}) was not found in the source tree or the "
                f"local toolchain; {COMPONENTS_IDENTITY} declares {declared}",
            )

        _validate_spdx_id(record.get("spdx_id"), "bundled binary", bin_name)
        clean_slug = notice_file_name(record)
        target_lic_name = clean_slug
        rel_src = make_relative_path(bundled_sources[0][0], toolchain_root, repo_root)

        msys2_package = record.get("pacman_package")
        spdx_id = str(record["spdx_id"])
        requires_source_offer = "GPL" in spdx_id
        upstream_origin = record.get("upstream_origin", "NOASSERTION")
        source_offer_copy = (
            record.get("disposition") == "copied_into_package" and requires_source_offer
        )
        if source_offer_copy:
            # The written source offer names the exact package the shipped bytes came
            # from: a pacman database, or the pinned prerequisites' record of the DLL.
            version = package_version(toolchain_root, msys2_package, binary)
            if (
                not msys2_package
                or version == "unknown"
                or not isinstance(upstream_origin, str)
                or not upstream_origin.startswith("https://")
            ):
                remedy = (
                    f". {OLD_PREREQUISITES_REMEDY}"
                    if prerequisites_lack_package_records(toolchain_root) else ""
                )
                raise PackageRouteError(
                    "PACKAGE_LICENSE_RECORD_MISSING",
                    f"LICENSE_RECORD_INCOMPLETE: {bin_name!r} needs its exact MSYS2 package "
                    "version and an HTTPS upstream source URL for the written source offer"
                    f"{remedy}",
                )
        else:
            version = str(record.get("version") or "")
            if not version:
                try:
                    version = package_version(toolchain_root, msys2_package, binary)
                except PackageRouteError:
                    # A permissive DLL's notice only reports the version: bytes that no
                    # record describes leave it unknown, as a missing record does.
                    version = "unknown"
        components.append({
            "name": record["name"],
            "binary": bin_name,
            "version": version,
            "spdx_id": record["spdx_id"],
            "source_path": rel_src,
            "license_file": target_lic_name,
            "upstream_origin": upstream_origin,
            "disposition": record.get("disposition", "bundled_binary"),
        })
        if source_offer_copy:
            components[-1]["msys2_package"] = msys2_package
            components[-1]["msys2_package_version"] = version
        # A credit a licence requires in the distribution documentation (the FTL's
        # "based in part on the work of the FreeType Team") travels with the DLL's record.
        bundled_notices = _copyright_notices(record, f"bundled binary {bin_name!r}")
        if bundled_notices:
            components[-1]["copyright_notices"] = bundled_notices
        license_files_to_copy.append((target_lic_name, bundled_sources[0][0], record["name"]))
        for extra_src, extra_display in bundled_sources[1:]:
            extra_name = f"{Path(clean_slug).stem}-{Path(extra_display).name}"
            if extra_name in components[-1].get("additional_license_files", []):
                # A package can hold two texts of one name in different folders.
                extra_name = f"{Path(clean_slug).stem}-{'-'.join(Path(extra_display).parts)}"
            components[-1].setdefault("additional_license_files", []).append(extra_name)
            license_files_to_copy.append(
                (extra_name, extra_src, f"{record['name']} ({Path(extra_display).name})")
            )

    # Read and validate every source before replacing any existing package notice.
    license_contents: dict[str, str] = {}
    for target_name, src_file, display_name in license_files_to_copy:
        try:
            text = src_file.read_text(encoding="utf-8", errors="replace").strip()
        except OSError as exc:
            raise PackageRouteError(
                "PACKAGE_LICENSE_TEXT_MISSING",
                f"LICENSE_TEXT_MISSING: cannot read the license text for {display_name} "
                f"({type(exc).__name__})",
            ) from exc
        if not text:
            raise PackageRouteError(
                "PACKAGE_LICENSE_TEXT_MISSING",
                f"LICENSE_TEXT_MISSING: license text file for {display_name} is empty",
            )
        license_contents[target_name] = text

    reference = source_reference(repo_root)
    source_content = render_source_notice(reference, components)
    relink_content = render_relink_guide(
        repo_root, h264_enabled=h264_enabled, h264_object_glob=h264_object_glob
    )
    index_data = {
        "schema_version": 1,
        "bundle_type": "native_package_third_party_notices",
        "source": reference,
        "components": components,
    }

    combined_lines = [
        "================================================================================",
        "                       THIRD-PARTY SOFTWARE NOTICES",
        "================================================================================",
        "",
        "This distribution contains third-party software components licensed under",
        "open-source licenses. The complete text of each applicable notice and license",
        "is set forth below. See THIRD_PARTY_NOTICES/index.json for the machine-readable",
        "index, SOURCE.txt for where this build's complete source is, and RELINK.md",
        "for LGPL relinking documentation.",
        "",
    ]
    for comp in components:
        comp_name = comp["name"]
        lic_text = license_contents[comp["license_file"]]
        combined_lines.extend([
            "--------------------------------------------------------------------------------",
            f"Component: {comp_name}",
            f"SPDX License: {comp['spdx_id']}",
            f"Source Path: {comp['source_path']}",
        ])
        if "binary" in comp:
            combined_lines.append(f"Binary: {comp['binary']}")
        if comp.get("version") and comp["version"] != "unknown":
            combined_lines.append(f"Version: {comp['version']}")
        if comp.get("upstream_origin") and comp["upstream_origin"] != "NOASSERTION":
            combined_lines.append(f"Upstream source: {comp['upstream_origin']}")
        if comp.get("msys2_package"):
            combined_lines.append(
                f"MSYS2 package: {comp['msys2_package']} {comp['msys2_package_version']}"
            )
        if "relink_doc" in comp:
            combined_lines.append(f"Relink Guide: {comp['relink_doc']}")
        for notice_line in comp.get("copyright_notices", []):
            combined_lines.append(f"Copyright: {notice_line}")
        combined_lines.extend([
            "--------------------------------------------------------------------------------",
            "",
            lic_text.strip(),
            "",
            "",
        ])
        for extra_file in comp.get("additional_license_files", []):
            combined_lines.extend([license_contents[extra_file].strip(), "", ""])
    combined_content = "\n".join(combined_lines)

    with tempfile.TemporaryDirectory(prefix=".package-notices-", dir=package_dir) as staged_name:
        staged_root = Path(staged_name)
        staged_notices = staged_root / "THIRD_PARTY_NOTICES"
        staged_notices.mkdir()
        for target_name, text in license_contents.items():
            (staged_notices / target_name).write_text(
                text + "\n", encoding="utf-8", newline="\n"
            )
        (staged_root / "SOURCE.txt").write_text(
            source_content, encoding="utf-8", newline="\n"
        )
        (staged_root / "RELINK.md").write_text(
            relink_content, encoding="utf-8", newline="\n"
        )
        (staged_notices / "SOURCE.txt").write_text(
            source_content, encoding="utf-8", newline="\n"
        )
        (staged_notices / "RELINK.md").write_text(
            relink_content, encoding="utf-8", newline="\n"
        )
        (staged_notices / "index.json").write_text(
            json.dumps(index_data, indent=2) + "\n", encoding="utf-8", newline="\n"
        )
        (staged_root / "THIRD_PARTY_NOTICES.txt").write_text(
            combined_content, encoding="utf-8", newline="\n"
        )
        for project_notice in PROJECT_NOTICE_FILES:
            source = repo_root / project_notice
            if not source.is_file():
                raise PackageRouteError(
                    "PACKAGE_LICENSE_TEXT_MISSING",
                    f"LICENSE_TEXT_MISSING: {project_notice} is missing from the source tree "
                    f"and cannot be staged into the package",
                )
            (staged_root / project_notice).write_bytes(source.read_bytes().replace(b"\r\n", b"\n"))
        _promote_notice_bundle(package_dir, staged_root)

    return index_data


# DLL staging already holds this lock. Standalone notice writers take it here.
generate_package_notices = _one_at_a_time(_generate_package_notices_locked)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package_dir", type=Path, help="Directory containing the native package")
    args = parser.parse_args(argv)

    if not args.package_dir.is_dir():
        print(f"PACKAGE_INVALID_PATH: {args.package_dir} is not a directory", file=sys.stderr)
        return 2

    try:
        generate_package_notices(args.package_dir)
        print(f"Generated third-party notices bundle in {args.package_dir}")
        return 0
    except PackageRouteError as exc:
        message = getattr(exc, "message", None)
        if message is None:
            message = str(exc)
        print(f"{exc.code}: {message}", file=sys.stderr)
        return 2
    except Exception as exc:
        print(f"PACKAGE_BUILD_FAILED: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
