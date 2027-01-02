#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Vulkan SDK validation and discovery shared by the workspace doctor."""

from __future__ import annotations

from collections.abc import Iterable
from pathlib import Path
import os
import platform
import re
import sys


class VulkanSdkError(RuntimeError):
    """Raised when an explicitly configured or discoverable SDK is unusable."""


_VERSION_RE = re.compile(r"^\d+(?:\.\d+)+$")

#: The header and import library a usable SDK provides, as path parts below the SDK
#: root. tools/vulkan_sdk.ps1 (the Windows manager's copy) lists the same candidates;
#: tools/test_vulkan_sdk.py checks that the two agree.
HEADER_CANDIDATES: tuple[tuple[str, ...], ...] = (
    ("Include", "vulkan", "vulkan.h"),
    ("include", "vulkan", "vulkan.h"),
)
LIBRARY_CANDIDATES: tuple[tuple[str, ...], ...] = (
    ("Lib", "vulkan-1.lib"),
    ("lib", "vulkan-1.lib"),
    # The project also supports the official MSYS2 UCRT64 loader package,
    # whose GCC import archive uses MinGW's DLL-import naming convention.
    ("lib", "libvulkan-1.dll.a"),
    ("Lib", "libvulkan-1.dll.a"),
)


def _resolve(path: Path) -> Path:
    try:
        return path.expanduser().resolve(strict=True)
    except OSError:
        return path.expanduser()


def _macos_sdk_root(path: Path) -> Path | None:
    """Return the usable macOS Vulkan root (either *path* or *path*/macOS), or None.

    Kept separate from HEADER_CANDIDATES/LIBRARY_CANDIDATES so Windows PowerShell
    parity with tools/vulkan_sdk.ps1 stays exact.
    """

    root = _resolve(path)
    if (root / "include" / "vulkan" / "vulkan.h").is_file() and any(
        (root / "lib" / lib).is_file() for lib in ("libvulkan.dylib", "libvulkan.1.dylib")
    ):
        return root
    macos_sub = root / "macOS"
    if (macos_sub / "include" / "vulkan" / "vulkan.h").is_file() and any(
        (macos_sub / "lib" / lib).is_file() for lib in ("libvulkan.dylib", "libvulkan.1.dylib")
    ):
        return _resolve(macos_sub)
    return None


def is_usable_vulkan_sdk(path: Path) -> bool:
    """Return whether *path* contains the header and import library the build needs."""

    root = _resolve(path)

    def present(candidates: tuple[tuple[str, ...], ...]) -> bool:
        return any(root.joinpath(*candidate).is_file() for candidate in candidates)

    if present(HEADER_CANDIDATES) and present(LIBRARY_CANDIDATES):
        return True
    if sys.platform == "darwin":
        return _macos_sdk_root(root) is not None
    return False


def _version_key(name: str) -> tuple[int, ...] | None:
    if not _VERSION_RE.fullmatch(name):
        return None
    return tuple(int(part) for part in name.split("."))


#: Where discover_vulkan_sdk_source found the SDK, in the order it looks.
SOURCE_EXPLICIT = "explicit path"
SOURCE_ENVIRONMENT = "VULKAN_SDK"
SOURCE_INSTALL_ROOT = "Vulkan SDK install folder"
SOURCE_UCRT64 = "MSYS2 UCRT64 packages"
SOURCE_HOMEBREW = "Homebrew Vulkan packages"

_DEFAULT_UCRT64_PREFIX = r"C:\msys64\ucrt64"


def default_macos_prefixes() -> list[Path]:
    """The Homebrew prefixes to inspect on macOS, native architecture first."""

    if sys.platform != "darwin":
        return []
    if platform.machine().lower() in {"arm64", "aarch64"}:
        return [Path("/opt/homebrew"), Path("/usr/local")]
    return [Path("/usr/local"), Path("/opt/homebrew")]


def default_ucrt64_prefixes() -> list[Path]:
    """The MSYS2 UCRT64 prefixes to look in, in the order the build picks its toolchain.

    A ``bin`` folder of a prefix named ``ucrt64`` already on PATH, then MSYS_PATH (the
    prefix or its ``bin``), then the default MSYS2 install. Windows only: elsewhere the
    Vulkan headers are system headers and there is no SDK folder by default.
    """

    if os.name != "nt":
        return []
    prefixes: list[Path] = []
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        folder = Path(entry.strip().strip('"'))
        if folder.name.lower() == "bin" and folder.parent.name.lower() == "ucrt64":
            prefixes.append(folder.parent)
    msys_path = os.environ.get("MSYS_PATH", "").strip()
    if msys_path:
        folder = Path(msys_path)
        prefixes.append(folder.parent if folder.name.lower() == "bin" else folder)
    prefixes.append(Path(_DEFAULT_UCRT64_PREFIX))
    return prefixes


def discover_vulkan_sdk(
    explicit: Path | str | None = None,
    *,
    environment: str | None = None,
    install_root: Path | str = r"C:\VulkanSDK",
    ucrt64_prefixes: Iterable[Path | str] | None = None,
) -> Path:
    """Resolve an SDK: explicit, environment, newest valid install, then MSYS2 UCRT64."""

    return discover_vulkan_sdk_source(
        explicit, environment=environment, install_root=install_root,
        ucrt64_prefixes=ucrt64_prefixes,
    )[0]


def discover_vulkan_sdk_source(
    explicit: Path | str | None = None,
    *,
    environment: str | None = None,
    install_root: Path | str = r"C:\VulkanSDK",
    ucrt64_prefixes: Iterable[Path | str] | None = None,
) -> tuple[Path, str]:
    """The SDK discover_vulkan_sdk resolves, and which of the ``SOURCE_*`` places held it.

    An explicit path or VULKAN_SDK that is unusable is an error, never a reason to look
    further. The MSYS2 UCRT64 prefixes (*ucrt64_prefixes*; ``default_ucrt64_prefixes()``
    when None) are tried only after no installed SDK was found.
    """

    explicit_value = str(explicit) if explicit is not None else ""
    if explicit_value.strip():
        candidate = _resolve(Path(explicit_value))
        if sys.platform == "darwin":
            macos_root = _macos_sdk_root(candidate)
            if macos_root is not None:
                return macos_root, SOURCE_EXPLICIT
        if is_usable_vulkan_sdk(candidate):
            return candidate, SOURCE_EXPLICIT
        raise VulkanSdkError(
            f"Explicit -vulkan-sdk path is not usable: {explicit_value}. "
            "It must contain Include/vulkan/vulkan.h and Lib/vulkan-1.lib."
        )

    environment_value = os.environ.get("VULKAN_SDK") if environment is None else environment
    if environment_value and environment_value.strip():
        candidate = _resolve(Path(environment_value))
        if sys.platform == "darwin":
            macos_root = _macos_sdk_root(candidate)
            if macos_root is not None:
                return macos_root, SOURCE_ENVIRONMENT
        if is_usable_vulkan_sdk(candidate):
            return candidate, SOURCE_ENVIRONMENT
        missing = "That folder does not exist. " if not candidate.exists() else ""
        raise VulkanSdkError(
            f"VULKAN_SDK points to an unusable Vulkan SDK: {environment_value}. {missing}"
            "Clear it, correct it, or pass --vulkan-sdk with a current SDK."
        )

    root = _resolve(Path(install_root))
    candidates: list[tuple[tuple[int, ...], Path]] = []
    try:
        directories = [entry for entry in root.iterdir() if entry.is_dir()]
    except OSError:
        directories = []
    for directory in directories:
        version = _version_key(directory.name)
        if version is not None:
            candidates.append((version, directory))

    for _version, candidate in sorted(candidates, key=lambda item: item[0], reverse=True):
        if sys.platform == "darwin":
            macos_root = _macos_sdk_root(candidate)
            if macos_root is not None:
                return macos_root, SOURCE_INSTALL_ROOT
        if is_usable_vulkan_sdk(candidate):
            return _resolve(candidate), SOURCE_INSTALL_ROOT

    # The project's own Windows setup installs the loader and its headers as MSYS2 UCRT64
    # packages, which are a usable SDK without a separate Vulkan SDK install.
    prefixes = default_ucrt64_prefixes() if ucrt64_prefixes is None else ucrt64_prefixes
    for prefix in prefixes:
        if is_usable_vulkan_sdk(Path(prefix)):
            return _resolve(Path(prefix)), SOURCE_UCRT64

    # On macOS (when callers did not explicitly pass ucrt64_prefixes=()), fall back to
    # Homebrew vulkan-headers + vulkan-loader prefixes (/opt/homebrew or /usr/local).
    if sys.platform == "darwin" and ucrt64_prefixes is None:
        for prefix in default_macos_prefixes():
            macos_root = _macos_sdk_root(prefix)
            if macos_root is not None:
                return macos_root, SOURCE_HOMEBREW

    raise VulkanSdkError(
        "No usable Vulkan SDK found. Pass --vulkan-sdk <path>, set VULKAN_SDK to a current "
        "SDK containing Include/vulkan/vulkan.h and Lib/vulkan-1.lib, install the MSYS2 "
        "UCRT64 vulkan-headers and vulkan-loader packages, or on macOS run: "
        "brew install vulkan-headers vulkan-loader."
    )


def vulkan_sdk_build_error(value: str) -> str:
    """Return why the build's VULKAN_SDK is unusable, or "" when it is usable.

    The Windows player build calls this before its compile. An explicit VULKAN_SDK
    skips discovery, so without this check a stale value reaches the compiler as a
    missing vulkan/vulkan.h. The reason is the one discovery gives for the same value.
    """

    if not value.strip():
        return "No usable Vulkan SDK found; set VULKAN_SDK to the SDK root."
    try:
        discover_vulkan_sdk(environment=value)
    except VulkanSdkError as exc:
        return str(exc)
    return ""
