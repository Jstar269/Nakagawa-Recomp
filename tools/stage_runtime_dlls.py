#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Stage the host runtime DLL closure beside a built player or title package.

The player resolves its SDL3_ttf shared library at run time with
``SDL_LoadObject``. On Windows the loader only searches the executable's own
directory and ``PATH``, so a player started from Explorer or a plain ``cmd.exe``
(with no MSYS2 toolchain on ``PATH``) silently lost its readable UI font unless
the library and its whole dependency closure sat beside the executable.

This module is the one mechanical staging step both packaging routes share:

* ``tools/nk_cli.py build-package`` stages the closure into each built package;
* the Makefile's ``player`` target stages it beside ``build/nakagawa_player.exe``
  and copies the project's UI font assets beside the player.

The closure is determined by walking each PE binary's import table
(``objdump -p`` with a pure-Python PE fallback in ``tools/package_notices.py``),
recursively, stopping at Windows system DLLs. It is never hand-guessed. A
non-system import that cannot be resolved to a file is a named, fail-closed
error -- a half-staged closure would merely move the silent fallback.

Root DLLs follow the ``SDL3_DLL`` override pattern: an environment
override names the exact file, otherwise the search directories are consulted --
an explicit ``MSYS_PATH`` bin directory first, then the discovered toolchain
root (``MINGW_PREFIX``, a ``gcc`` on ``PATH``, or the installer's pinned
toolchain), then ``C:/msys64/ucrt64/bin`` as the last resort. Resolution
failures name both the per-file override and those environment knobs (#368).

Licence texts are staged beside the DLLs through
``tools/package_notices.py`` (``THIRD_PARTY_NOTICES/``), which fails closed when
any staged binary has no licence record in ``assets/third_party_components.json``.

The runtime manifest (#324, ``runtime-manifest.json`` beside the executables)
records the identity of every executable and DLL in the folder: its size, its
SHA-256 and the non-system DLLs it imports. Writing it fails closed when an
import resolves to no file in the folder, and ``--verify-runtime-manifest``
re-checks a staged or extracted folder against it, so a release cannot ship a
changed, missing, extra or unlisted runtime library unnoticed. With
``--require-identical NAME=SOURCE`` the same run also proves that a staged file
has the bytes of a named source, which is how the release job ties the staged
``SDL3.dll`` to the locked toolchain install (#4120).

The Linux install (``tools/stage_install.py``, #306) stages the same roots as ELF
shared libraries, ``libSDL3.so.0`` and ``libSDL3_ttf.so.0``
(:func:`stage_linux_runtime_libraries`): their ``DT_NEEDED`` closure, stopping at
the host libraries of ``native.host_library_patterns``, copied as regular files
under their sonames beside the player, whose run path is ``$ORIGIN``. The runtime
manifest covers ELF files by content: one with a ``DT_SONAME`` is a runtime
library, one without is an executable.
"""

from __future__ import annotations

import argparse
from collections import deque
import filecmp
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Callable, Mapping, Sequence

ROOT = Path(__file__).resolve().parent.parent
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import lint_docs  # noqa: E402
import package_notices  # noqa: E402

#: Files staged beside the player and into built packages, as
#: ``(file name, environment override)`` pairs. The overrides follow the
#: ``SDL3_DLL`` pattern: when set, they name the exact DLL file to stage.
RUNTIME_ROOTS: tuple[tuple[str, str], ...] = (
    ("SDL3.dll", "SDL3_DLL"),
    ("SDL3_ttf.dll", "SDL3_TTF_DLL"),
)

#: The Linux install's roots, as ``(soname, environment override)`` pairs, the
#: ``SDL3_DLL`` pattern again: an override names the exact file (for example
#: ``/usr/local/lib/libSDL3.so.0.4.20``), which is copied under the soname.
LINUX_RUNTIME_ROOTS: tuple[tuple[str, str], ...] = (
    ("libSDL3.so.0", "SDL3_SO"),
    ("libSDL3_ttf.so.0", "SDL3_TTF_SO"),
)

#: How a staged Linux library's release is read from its file name, by soname: SDL3 and
#: SDL3_ttf build with CMake ``SOVERSION 0`` and ``VERSION 0.<minor>.<micro>``, so the file a
#: soname link resolves to is ``<soname>.<minor>.<micro>`` for release
#: ``<major>.<minor>.<micro>``. The value is the major release the soname stands for. A name
#: is only a name: where :data:`LINUX_LIBRARY_CONTENT_RELEASE` has a rule, the library's own
#: bytes decide, and a name that names a release must agree with them.
LINUX_LIBRARY_RELEASE_MAJOR: Mapping[str, str] = {
    "libSDL3.so.0": "3",
    "libSDL3_ttf.so.0": "3",
}

#: Libraries whose own bytes carry their release, by soname, as ``(pattern, description)``.
#: SDL3 compiles ``SDL_GetRevision``'s string into its read-only data: ``SDL-`` and the
#: release, then ``-`` and the git description or the source release's ``REVISION.txt``, or
#: `` (<vendor>)``, NUL-terminated (``SDL-3.4.22-4efb4a0``). The bytes are only read, never
#: run. For these the release staged is the one the content carries: none, or more than one,
#: is ``RUNTIME_LIBRARY_VERSION_UNKNOWN`` (an ``SDL_REVISION`` set by hand without the
#: ``SDL-<release>`` form is too). SDL3_ttf carries no such string (``TTF_Version`` returns a
#: constant compiled into code, and its symbol version is ``SDL3_ttf_0.0.0`` in every
#: release), so its release is read from its file name only (:data:`LINUX_LIBRARY_RELEASE_MAJOR`):
#: a file of another release renamed to the recorded one is not detected. A library with a
#: recorded ``version`` and neither rule cannot be staged: its notice would claim a release
#: nothing checked.
LINUX_LIBRARY_CONTENT_RELEASE: Mapping[str, tuple[re.Pattern[bytes], str]] = {
    "libSDL3.so.0": (
        re.compile(rb"(?<![0-9A-Za-z])SDL-([0-9]{1,4})\.([0-9]{1,4})\.([0-9]{1,4})(?=[-\0 ])"),
        "the SDL_GetRevision string, SDL-<major>.<minor>.<micro>",
    ),
}

#: What a release's ``libSDL3.so.0`` must be able to open on a user's desktop (#4055), as
#: ``(what it is for, the library SDL3 opens for it)``. SDL3 picks its video, audio and input
#: backends when it is built, from the development packages present then, and opens each
#: one's library at run time by name, so none is a ``DT_NEEDED`` entry and the runtime
#: manifest cannot show which exist: an SDL3 built on a machine without them stages and
#: audits like any other and then opens no window or plays no sound. The name SDL3 would
#: open is compiled into its data, and a backend linked directly is a ``DT_NEEDED`` string
#: instead; either way the NUL-terminated name is in the file. The bytes are only read.
LINUX_DESKTOP_BACKENDS: Mapping[str, tuple[tuple[str, str], ...]] = {
    "libSDL3.so.0": (
        ("X11 video", "libX11.so.6"),
        ("Wayland video", "libwayland-client.so.0"),
        ("Wayland window decorations", "libdecor-0.so.0"),
        ("PipeWire audio", "libpipewire-0.3.so.0"),
        ("PulseAudio audio", "libpulse.so.0"),
        ("ALSA audio", "libasound.so.2"),
        ("udev device discovery (controllers)", "libudev.so.1"),
        ("D-Bus desktop services", "libdbus-1.so.3"),
    ),
}

#: Default toolchain bin directory used when no override resolves.
DEFAULT_TOOLCHAIN_BIN = Path("C:/msys64/ucrt64/bin")

#: Environment variable naming the toolchain bin directory explicitly, the same
#: knob ``nk.ps1`` and ``tools/nk_doctor.py`` honour. ``MINGW_PREFIX`` (naming
#: the prefix rather than ``bin/``) is consulted through
#: ``package_notices.resolve_toolchain_root``.
TOOLCHAIN_BIN_ENV = "MSYS_PATH"


class StageError(RuntimeError):
    """A runtime DLL that must be staged is missing or has no licence record."""


class StagingCollisionError(StageError):
    """A runtime DLL's staging name is already a directory.

    Unlike a missing optional font closure, this damages the staging target, so
    the package build must refuse rather than fall back to the bitmap font.
    """


def default_search_dirs(env: Mapping[str, str] | None = None) -> list[Path]:
    """Directories searched for runtime DLLs: the toolchain bin directory.

    An explicit ``MSYS_PATH`` entry wins over discovery, so a non-default
    toolchain root stages without per-file overrides being set by hand.
    """
    environ = os.environ if env is None else env
    dirs: list[Path] = []
    explicit = environ.get(TOOLCHAIN_BIN_ENV, "").strip()
    if explicit:
        dirs.append(Path(explicit))
    toolchain_root = package_notices.resolve_toolchain_root()
    if toolchain_root is not None:
        discovered = toolchain_root / "bin"
        if discovered not in dirs:
            dirs.append(discovered)
    if DEFAULT_TOOLCHAIN_BIN not in dirs and DEFAULT_TOOLCHAIN_BIN.is_dir():
        dirs.append(DEFAULT_TOOLCHAIN_BIN)
    return dirs


def resolve_root_dll(
    name: str,
    override: str,
    search_dirs: Sequence[Path],
    *,
    override_env: str | None = None,
) -> Path:
    """Resolve one root DLL: explicit override first, then the search dirs."""
    if override:
        path = Path(override)
        if path.is_file():
            return path
        raise StageError(
            f"{name} override {override} does not name an existing file; "
            f"fix the override or unset it"
        )
    for directory in search_dirs:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    searched = ", ".join(str(d) for d in search_dirs) or "(no search directories)"
    override_hint = (
        f"set {override_env} to the exact file"
        if override_env
        else "use the per-file override"
    )
    raise StageError(
        f"{name} could not be resolved; {override_hint}, or set {TOOLCHAIN_BIN_ENV} "
        f"(a bin directory) or MINGW_PREFIX (a toolchain prefix) so its bin/ "
        f"directory is searched, or install it under {searched}"
    )


def _find_in_dirs(name: str, search_dirs: Sequence[Path]) -> Path | None:
    for directory in search_dirs:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    lowered = name.lower()
    for directory in search_dirs:
        if not directory.is_dir():
            continue
        try:
            for entry in directory.iterdir():
                if entry.name.lower() == lowered and entry.is_file():
                    return entry
        except OSError:
            continue
    return None


def resolve_dll_closure(
    root: Path,
    *,
    search_dirs: Sequence[Path],
    imports_of: Callable[[Path], list[str]] = package_notices.get_binary_imports,
    is_system: Callable[[str], bool] = package_notices.is_system_dll,
) -> list[Path]:
    """Mechanically resolve the DLL dependency closure of ``root``.

    Walks each binary's PE import table recursively and stops at Windows system
    DLLs (``package_notices.is_system_dll``). Returns ``[root, *dependencies]``
    with dependencies sorted by name. Raises :class:`StageError` when any
    non-system import has no file in ``search_dirs``: an incomplete closure
    cannot be shipped, and the error names every unresolved import and its
    importer.
    """
    resolved: dict[str, Path] = {root.name.lower(): root}
    pending: deque[Path] = deque([root])
    unresolved: dict[str, str] = {}
    while pending:
        current = pending.popleft()
        for imported in imports_of(current):
            key = imported.lower()
            if is_system(imported) or key in resolved or key in unresolved:
                continue
            found = _find_in_dirs(imported, search_dirs)
            if found is None:
                unresolved[key] = current.name
                continue
            resolved[key] = found
            pending.append(found)
    if unresolved:
        detail = ", ".join(
            f"{name} (imported by {importer})"
            for name, importer in sorted(unresolved.items())
        )
        searched = ", ".join(str(d) for d in search_dirs) or "(no search directories)"
        raise StageError(
            f"runtime DLL closure is incomplete: {detail}; searched {searched}"
        )
    ordered = [resolved.pop(root.name.lower())]
    return ordered + [resolved[key] for key in sorted(resolved)]


def stage_ui_font_assets(target_dir: Path, *, repo_root: Path = ROOT) -> list[str]:
    """Copy the pinned UI font bundle beside an opt-in player build."""
    source_root = player_asset_root(repo_root, target_dir) / "assets" / "fonts" / "ui"
    destination_root = target_dir / "assets" / "fonts" / "ui"
    if not source_root.is_dir():
        raise StageError(f"UI_FONT_ASSETS_MISSING: expected {source_root}")
    if destination_root.exists() and not destination_root.is_dir():
        raise StagingCollisionError(
            f"UI font staging collision: {destination_root} is not a directory"
        )
    files = sorted(path for path in source_root.rglob("*") if path.is_file())
    if not files:
        raise StageError(f"UI_FONT_ASSETS_EMPTY: no files under {source_root}")
    staged: list[str] = []
    for source in files:
        relative = source.relative_to(source_root)
        destination = destination_root / relative
        if destination.exists() and not destination.is_file():
            raise StagingCollisionError(
                f"UI font staging collision: {destination} is not a file"
            )
        try:
            destination.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)
        except OSError as exc:
            raise StageError(
                f"UI_FONT_STAGE_FAILED: could not copy {relative.as_posix()}: {exc}"
            ) from exc
        staged.append((Path("assets") / "fonts" / "ui" / relative).as_posix())
    return staged


# The launcher music's track (#2207): the player reads it from beside itself at this
# relative path (PLAYER_UI_MUSIC_TRACK in src/player/ui/player_ui_music.h).
LAUNCHER_MUSIC_TRACK = Path("assets") / "music" / "launcher" / "ChillLofi.ogg"


def player_asset_root(repo_root: Path, target: Path | None = None) -> Path:
    """The folder whose ``assets`` holds the player's fonts, music and disc list: the checkout, or for a
    release package's ``source/``, which leaves them out, the package's ``bin/`` (#5987)."""
    packaged = repo_root.parent / "bin"
    # When building bin/ itself, copying the first asset must not switch the input mid-stage.
    if (repo_root.name == "source" and (packaged / "assets").is_dir()
            and (target is None or target.resolve() != packaged.resolve())):
        return packaged
    return repo_root


def stage_launcher_music(target_dir: Path, *, repo_root: Path = ROOT) -> list[str]:
    """Copy the launcher music's track beside an opt-in player build, with its fonts."""
    source = player_asset_root(repo_root, target_dir) / LAUNCHER_MUSIC_TRACK
    destination = target_dir / LAUNCHER_MUSIC_TRACK
    if not source.is_file():
        raise StageError(f"LAUNCHER_MUSIC_MISSING: expected {source}")
    if destination.exists() and not destination.is_file():
        raise StagingCollisionError(
            f"launcher music staging collision: {destination} is not a file"
        )
    try:
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, destination)
        notice = LAUNCHER_MUSIC_TRACK.with_name("PROVENANCE.md")
        shutil.copyfile(source.with_name(notice.name), target_dir / notice)
    except OSError as exc:
        raise StageError(f"LAUNCHER_MUSIC_STAGE_FAILED: {exc}") from exc
    return [LAUNCHER_MUSIC_TRACK.as_posix(), notice.as_posix()]


def stage_redump_list(target_dir: Path, *, repo_root: Path = ROOT) -> list[str]:
    """Copy the bundled Redump PSP list (``assets/redump``) beside the player.

    The player's disc check reads ``assets/redump/redump-psp.zip`` from its own folder when
    the user has imported no list (``src/core/nk_disc_verify.h``). The folder's
    ``PROVENANCE.md`` goes with it, so the copy keeps its source and pin.
    """
    source_root = player_asset_root(repo_root, target_dir) / "assets" / "redump"
    destination_root = target_dir / "assets" / "redump"
    if not (source_root / "redump-psp.zip").is_file():
        raise StageError(f"REDUMP_LIST_MISSING: expected {source_root / 'redump-psp.zip'}")
    if destination_root.exists() and not destination_root.is_dir():
        raise StagingCollisionError(
            f"Redump list staging collision: {destination_root} is not a directory"
        )
    staged: list[str] = []
    for source in sorted(path for path in source_root.iterdir() if path.is_file()):
        destination = destination_root / source.name
        if destination.exists() and not destination.is_file():
            raise StagingCollisionError(
                f"Redump list staging collision: {destination} is not a file"
            )
        try:
            destination_root.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, destination)
        except OSError as exc:
            raise StageError(
                f"REDUMP_LIST_STAGE_FAILED: could not copy {source.name}: {exc}"
            ) from exc
        staged.append((Path("assets") / "redump" / source.name).as_posix())
    return staged


def _stage_bundled_player_data(target_dir: Path, *, repo_root: Path = ROOT) -> tuple[list[str], list[str], list[str]]:
    fonts = stage_ui_font_assets(target_dir, repo_root=repo_root)
    music = stage_launcher_music(target_dir, repo_root=repo_root)
    redump = stage_redump_list(target_dir, repo_root=repo_root)
    return fonts, music, redump


def _files_equal(first: Path, second: Path) -> bool:
    """Whether two files have identical bytes; a file that cannot be stat'ed counts as different."""
    try:
        if first.stat().st_size != second.stat().st_size:
            return False
        return filecmp.cmp(first, second, shallow=False)
    except OSError:
        return False


def _link_bin_notices(target_dir: Path) -> None:
    """Set the links before attestation. The release cannot edit bin/ later."""
    if target_dir.name == "bin":
        for name in package_notices.PROJECT_NOTICE_FILES:
            page = target_dir / name
            text = page.read_text(encoding="utf-8")
            page.write_text(lint_docs.relocate_doc_links(text, "../source"), encoding="utf-8", newline="\n")


def stage_runtime_dlls(
    target_dir: Path,
    *,
    roots: Sequence[str] | None = None,
    search_dirs: Sequence[Path] | None = None,
    env: Mapping[str, str] | None = None,
    imports_of: Callable[[Path], list[str]] = package_notices.get_binary_imports,
    is_system: Callable[[str], bool] = package_notices.is_system_dll,
    notices: bool = True,
    repo_root: Path = ROOT,
    toolchain_root: Path | None = None,
    include_ui_fonts: bool = False,
    refresh: bool = False,
    runtime_manifest: bool = False,
) -> list[str]:
    """Stage the runtime DLL roots, their resolved closure, and (optionally)
    the generated licence notices into ``target_dir``.

    ``roots`` defaults to :data:`RUNTIME_ROOTS`; ``env`` defaults to the process
    environment and supplies each root's override. A root already present in
    ``target_dir`` is kept (a package may pre-bundle it) but still contributes
    its closure. ``include_ui_fonts`` copies the project font bundle and the
    bundled Redump PSP list for the standalone player target. Returns the sorted names of every file staged.

    With ``refresh=True``, a root or closure DLL already in ``target_dir`` is
    replaced by the resolved toolchain/override file when their bytes differ
    (compared by size then SHA-256, never by modification time, because MSYS2
    package files keep upstream timestamps). Identical files are left alone.
    With ``refresh=False`` (the default) pre-bundled package DLLs are kept,
    preserving the existing package-staging behaviour.

    With ``runtime_manifest=True``, ``runtime-manifest.json`` is written last
    (after the notices, which can add toolchain DLLs), describing every
    executable and DLL then in ``target_dir``.
    """
    target_dir.mkdir(parents=True, exist_ok=True)
    with package_notices._sole_writer(target_dir.resolve()):
        return _stage_locked(target_dir, roots, search_dirs, env, imports_of, is_system, notices,
                             repo_root, toolchain_root, include_ui_fonts, refresh, runtime_manifest)


def _stage_locked(
    target_dir: Path, roots: Sequence[str] | None, search_dirs: Sequence[Path] | None,
    env: Mapping[str, str] | None, imports_of: Callable[[Path], list[str]],
    is_system: Callable[[str], bool], notices: bool, repo_root: Path, toolchain_root: Path | None,
    include_ui_fonts: bool, refresh: bool, runtime_manifest: bool,
) -> list[str]:
    names = list(roots) if roots is not None else [name for name, _ in RUNTIME_ROOTS]
    overrides = dict(RUNTIME_ROOTS)
    environ = os.environ if env is None else env
    dirs = list(search_dirs) if search_dirs is not None else default_search_dirs(environ)

    imports_cache: dict[Path, list[str]] = {}

    def cached_imports(path: Path) -> list[str]:
        resolved = path.resolve()
        if resolved not in imports_cache:
            imports_cache[resolved] = list(imports_of(path))
        return imports_cache[resolved]

    staged: set[str] = set()
    for name in names:
        existing = target_dir / name
        if existing.is_file():
            if refresh:
                root_dll = resolve_root_dll(
                    name,
                    environ.get(overrides.get(name, ""), ""),
                    dirs,
                    override_env=overrides.get(name),
                )
            else:
                root_dll = existing
        elif existing.exists() and not existing.is_file():
            raise StagingCollisionError(
                f"{name} staging collision: {existing.name} is a directory; "
                f"remove or move the directory to stage the runtime DLL"
            )
        else:
            root_dll = resolve_root_dll(
                name,
                environ.get(overrides.get(name, ""), ""),
                dirs,
                override_env=overrides.get(name),
            )
        closure = resolve_dll_closure(
            root_dll, search_dirs=dirs, imports_of=cached_imports, is_system=is_system
        )
        for source in closure:
            destination = target_dir / source.name
            if destination.exists() and not destination.is_file():
                raise StagingCollisionError(
                    f"{source.name} staging collision: {destination.name} is a directory; "
                    f"remove or move the directory to stage the runtime DLL"
                )
            if not destination.is_file() or (refresh and not _files_equal(source, destination)):
                try:
                    with tempfile.NamedTemporaryFile(dir=target_dir, suffix=".tmp", delete=False) as temp:
                        pending = Path(temp.name)
                    try:
                        shutil.copyfile(source, pending)
                        pending.replace(destination)
                    finally:
                        pending.unlink(missing_ok=True)
                except OSError as exc:
                    raise StageError(
                        f"RUNTIME_DLL_STAGE_FAILED: {source.name} -> {destination}: {exc}"
                    ) from exc
            staged.add(source.name)

    if include_ui_fonts:
        fonts, music, redump = _stage_bundled_player_data(target_dir, repo_root=repo_root)
        staged.update(fonts)
        staged.update(music)
        staged.update(redump)

    if notices:
        package_notices._generate_package_notices_locked(
            target_dir, repo_root=repo_root, toolchain_root=toolchain_root
        )
        if runtime_manifest:
            _link_bin_notices(target_dir)
    if runtime_manifest:
        write_runtime_manifest(target_dir, imports_of=cached_imports, is_system=is_system)
    return sorted(staged)


# ---- Linux shared libraries (#306) -----------------------------------------

#: Folders searched after pkg-config's ``libdir``, in order; the multiarch folder
#: (``/usr/lib/<gcc -print-multiarch>``) comes between the two groups.
_LINUX_LOCAL_LIBRARY_DIRS = (Path("/usr/local/lib"), Path("/usr/local/lib64"))
_LINUX_SYSTEM_LIBRARY_DIRS = (Path("/usr/lib64"), Path("/usr/lib"))
_DEFAULT_MULTIARCH = "x86_64-linux-gnu"


def _command_line(command: Sequence[str]) -> str:
    """The first line ``command`` prints, or "" when it is missing or fails."""
    try:
        completed = subprocess.run(list(command), capture_output=True, text=True, errors="replace",
                                   timeout=30, check=False)
    except (OSError, subprocess.SubprocessError):
        return ""
    if completed.returncode != 0:
        return ""
    lines = completed.stdout.strip().splitlines()
    return lines[0].strip() if lines else ""


def default_linux_search_dirs(run_command: Callable[[Sequence[str]], str] = _command_line) -> list[Path]:
    """Folders searched for the Linux install's shared libraries, in order.

    ``pkg-config --variable=libdir`` of ``sdl3`` and ``sdl3-ttf`` first (the build's own
    SDL3), then ``/usr/local/lib``, ``/usr/local/lib64``, the multiarch folder
    (``gcc -print-multiarch``, else ``x86_64-linux-gnu``), ``/usr/lib64`` and ``/usr/lib``.
    The loader's cache is never consulted: a library is staged from a file, not a guess.
    """
    dirs: list[Path] = []

    def add(directory: Path) -> None:
        if directory not in dirs:
            dirs.append(directory)

    for package in ("sdl3", "sdl3-ttf"):
        libdir = run_command(["pkg-config", "--variable=libdir", package])
        if libdir:
            add(Path(libdir))
    for directory in _LINUX_LOCAL_LIBRARY_DIRS:
        add(directory)
    add(Path("/usr/lib") / (run_command(["gcc", "-print-multiarch"]) or _DEFAULT_MULTIARCH))
    for directory in _LINUX_SYSTEM_LIBRARY_DIRS:
        add(directory)
    return dirs


def _find_linux_library(name: str, search_dirs: Sequence[Path]) -> Path | None:
    """The first ``<dir>/<name>`` that is a file (through links); ELF names are case-sensitive."""
    for directory in search_dirs:
        candidate = directory / name
        if candidate.is_file():
            return candidate
    return None


def _linux_library_needs(name: str, path: Path) -> tuple[str, ...]:
    """``DT_NEEDED`` of the file staged as ``name``, after checking its ``DT_SONAME`` is ``name``."""
    try:
        dynamic = package_notices.parse_elf_dynamic(path)
    except package_notices.PackageRouteError as exc:
        raise StageError(
            f"RUNTIME_LIBRARY_NOT_ELF: {name} resolved to {path}, which is not a readable ELF "
            f"shared library ({exc})"
        ) from exc
    if dynamic.soname != name:
        raise StageError(
            f"RUNTIME_LIBRARY_SONAME_MISMATCH: {path}, resolved for {name}, records the soname "
            f"{dynamic.soname!r}; the loader would not accept it under that name"
        )
    needed: tuple[str, ...] = dynamic.needed
    return needed


def _linux_real_file_name(path: Path) -> str:
    """The name of the file ``path`` resolves to through its links (the versioned file)."""
    return Path(os.path.realpath(path)).name


def linux_library_file_name_release(name: str, path: Path) -> str | None:
    """The release the name of the file ``path`` resolves to gives the library staged as
    ``name`` (:data:`LINUX_LIBRARY_RELEASE_MAJOR`), or ``None`` when that name does not carry
    one (a plain copy under the soname, or a soname with no rule)."""
    major = LINUX_LIBRARY_RELEASE_MAJOR.get(name)
    if major is None:
        return None
    match = re.fullmatch(re.escape(name) + r"\.(\d+)\.(\d+)", _linux_real_file_name(path))
    if match is None:
        return None
    return f"{major}.{match.group(1)}.{match.group(2)}"


def linux_library_content_releases(name: str, path: Path) -> tuple[str, ...] | None:
    """The distinct releases the bytes of the library staged as ``name`` carry, sorted
    (:data:`LINUX_LIBRARY_CONTENT_RELEASE`), or ``None`` for a soname with no content rule.
    The file is read, never loaded or run."""
    rule = LINUX_LIBRARY_CONTENT_RELEASE.get(name)
    if rule is None:
        return None
    pattern, _description = rule
    data = Path(path).read_bytes()
    return tuple(sorted({b".".join(match.groups()).decode("ascii") for match in pattern.finditer(data)}))


def _check_linux_library_releases(resolved: Mapping[str, Path], records: Mapping[str, Mapping[str, object]]) -> None:
    """Every staged library whose licence record names a ``version`` must be that release.

    The notices describe each library by its record (version, upstream revision, licence
    texts read at that revision); a library of another release would ship under a notice
    that names a different source. Where the library's bytes carry its release
    (:data:`LINUX_LIBRARY_CONTENT_RELEASE`, SDL3) that release decides, and a file name that
    names a release must agree with it; elsewhere (SDL3_ttf) the file name is all there is.
    Raises ``RUNTIME_LIBRARY_VERSION_UNKNOWN`` when the release cannot be read and
    ``RUNTIME_LIBRARY_VERSION_MISMATCH`` when it differs.
    """
    overrides = dict(LINUX_RUNTIME_ROOTS)
    for name in sorted(resolved):
        expected = records[name.lower()].get("version")
        if not expected:
            continue
        path = resolved[name]
        file_name = _linux_real_file_name(path)
        hint = f"set {overrides[name]} to that file, or " if name in overrides else ""
        remedy = f"{hint}install release {expected} as docs/LINUX_DEVELOPMENT.md builds it"
        named = linux_library_file_name_release(name, path)
        try:
            carried = linux_library_content_releases(name, path)
        except OSError as exc:
            raise StageError(
                f"RUNTIME_LIBRARY_VERSION_UNKNOWN: {name} resolved to {path}, which cannot be read ({exc})"
            ) from exc
        if carried is not None:
            description = LINUX_LIBRARY_CONTENT_RELEASE[name][1]
            if len(carried) != 1:
                what = "none" if not carried else "more than one (" + ", ".join(carried) + ")"
                raise StageError(
                    f"RUNTIME_LIBRARY_VERSION_UNKNOWN: {name} resolved to {path} ({file_name}), whose "
                    f"content carries {what} of {description}, so the release staged cannot be read from "
                    f"the library itself; its licence record in {package_notices.COMPONENTS_IDENTITY} "
                    f"describes {expected}, so {remedy}"
                )
            found, source = carried[0], f"read from its content ({description})"
        elif named is not None:
            found, source = named, "read from its file name"
        else:
            raise StageError(
                f"RUNTIME_LIBRARY_VERSION_UNKNOWN: {name} resolved to {path}, whose file "
                f"{file_name!r} does not name its release ({name}.<minor>.<micro>); "
                f"its licence record in {package_notices.COMPONENTS_IDENTITY} describes {expected}, "
                f"so {remedy}"
            )
        if found != expected:
            raise StageError(
                f"RUNTIME_LIBRARY_VERSION_MISMATCH: {name} resolved to {path} ({file_name}), release "
                f"{found} {source}, but its licence record in {package_notices.COMPONENTS_IDENTITY} "
                f"describes {expected}; {remedy}"
            )
        if named is not None and named != found:
            raise StageError(
                f"RUNTIME_LIBRARY_VERSION_MISMATCH: {name} resolved to {path} ({file_name}), whose file "
                f"name names release {named} but whose content carries {found}; {remedy}"
            )


def resolve_linux_closure(
    roots: Sequence[tuple[str, Path]],
    *,
    search_dirs: Sequence[Path],
    is_host: Callable[[str], bool] = package_notices.is_host_library,
) -> list[tuple[str, Path]]:
    """The ``DT_NEEDED`` closure of the ``(soname, file)`` roots, as sorted ``(soname, file)`` pairs.

    Walks each library's ``DT_NEEDED`` names recursively and stops at host libraries
    (``is_host``). A root satisfies another root's need. Every file must carry the soname it
    is staged under. Raises :class:`StageError` naming every non-host library that resolves
    to no file (``RUNTIME_LIBRARY_UNRESOLVED``) and every staged library with no licence record
    in ``assets/third_party_components.json`` (``RUNTIME_LIBRARY_LICENCE_RECORD_MISSING``):
    a half closure would fail on the user's machine instead. A library whose record names a
    ``version`` must be that release (``RUNTIME_LIBRARY_VERSION_MISMATCH``, or
    ``RUNTIME_LIBRARY_VERSION_UNKNOWN`` when it cannot be read), read from the library's bytes
    where they carry it and from its file name elsewhere, so the notices never describe a
    library other than the one staged.
    """
    resolved: dict[str, Path] = {}
    importer: dict[str, str] = {}
    pending: deque[str] = deque()
    for name, path in roots:
        if name not in resolved:
            resolved[name] = path
            pending.append(name)
    unresolved: dict[str, str] = {}
    while pending:
        current = pending.popleft()
        for needed in _linux_library_needs(current, resolved[current]):
            if is_host(needed) or needed in resolved or needed in unresolved:
                continue
            found = _find_linux_library(needed, search_dirs)
            if found is None:
                unresolved[needed] = current
                continue
            resolved[needed] = found
            importer[needed] = current
            pending.append(needed)
    if unresolved:
        detail = ", ".join(f"{name} (needed by {by})" for name, by in sorted(unresolved.items()))
        searched = ", ".join(str(d) for d in search_dirs) or "(no search directories)"
        raise StageError(
            f"RUNTIME_LIBRARY_UNRESOLVED: {detail}; searched {searched}; it is not a host library "
            f"(native.host_library_patterns), so the install cannot rely on the user's system for it"
        )
    records = package_notices.known_runtime_dlls()
    unlicensed = [name for name in sorted(resolved) if name.lower() not in records]
    if unlicensed:
        detail = ", ".join(
            f"{name} (needed by {importer[name]})" if name in importer else name for name in unlicensed
        )
        raise StageError(
            f"RUNTIME_LIBRARY_LICENCE_RECORD_MISSING: {detail} has no record in "
            f"{package_notices.COMPONENTS_IDENTITY}; record its licence before it can be staged"
        )
    _check_linux_library_releases(resolved, records)
    return sorted(resolved.items())


def stage_linux_runtime_libraries(
    target_dir: Path,
    *,
    roots: Sequence[str] | None = None,
    search_dirs: Sequence[Path] | None = None,
    env: Mapping[str, str] | None = None,
    is_host: Callable[[str], bool] = package_notices.is_host_library,
    notices: bool = True,
    repo_root: Path = ROOT,
    include_ui_fonts: bool = False,
    runtime_manifest: bool = False,
) -> list[str]:
    """Stage the Linux install's shared-library closure into ``target_dir`` (its ``bin/``).

    The Linux counterpart of :func:`stage_runtime_dlls`. ``roots`` defaults to
    :data:`LINUX_RUNTIME_ROOTS`; each resolves through its override (``SDL3_SO``,
    ``SDL3_TTF_SO``) or ``search_dirs`` (default :func:`default_linux_search_dirs`). The
    player's run path is ``$ORIGIN``, so a library in ``bin/`` is found on a machine without
    SDL3. Each library is copied as a regular file under its soname, with the bytes of the
    file its links resolve to (never a link, which an archive or a copy could drop), and a
    staged copy whose bytes differ is replaced. Host libraries (``is_host``) are never
    staged. Notices and the runtime manifest follow as on Windows. Returns the sorted
    names of every file staged.
    """
    target_dir.mkdir(parents=True, exist_ok=True)
    names = list(roots) if roots is not None else [name for name, _ in LINUX_RUNTIME_ROOTS]
    overrides = dict(LINUX_RUNTIME_ROOTS)
    environ = os.environ if env is None else env
    dirs = list(search_dirs) if search_dirs is not None else default_linux_search_dirs()
    searched = ", ".join(str(d) for d in dirs) or "(no search directories)"

    root_files: list[tuple[str, Path]] = []
    for name in names:
        override_env = overrides.get(name)
        override = environ.get(override_env, "").strip() if override_env else ""
        if override:
            path = Path(override)
            if not path.is_file():
                raise StageError(
                    f"RUNTIME_LIBRARY_UNRESOLVED: {name} override {override_env}={override} does not "
                    f"name an existing file; fix the override or unset it"
                )
        else:
            found = _find_linux_library(name, dirs)
            if found is None:
                hint = f"set {override_env} to the exact file, or " if override_env else ""
                raise StageError(
                    f"RUNTIME_LIBRARY_UNRESOLVED: {name} could not be resolved; {hint}install it "
                    f"under {searched}"
                )
            path = found
        root_files.append((name, path))

    staged: set[str] = set()
    for name, source in resolve_linux_closure(root_files, search_dirs=dirs, is_host=is_host):
        destination = target_dir / name
        if destination.is_symlink():
            destination.unlink()
        elif destination.exists() and not destination.is_file():
            raise StagingCollisionError(
                f"{name} staging collision: {destination.name} is a directory; "
                f"remove or move the directory to stage the runtime library"
            )
        if not destination.is_file() or not _files_equal(source, destination):
            try:
                shutil.copyfile(source, destination)
            except OSError as exc:
                raise StageError(f"RUNTIME_LIBRARY_STAGE_FAILED: {name} -> {destination}: {exc}") from exc
        staged.add(name)

    if include_ui_fonts:
        fonts, music, redump = _stage_bundled_player_data(target_dir, repo_root=repo_root)
        staged.update(fonts)
        staged.update(music)
        staged.update(redump)
    if notices:
        package_notices.generate_package_notices(target_dir, repo_root=repo_root)
        if runtime_manifest:
            _link_bin_notices(target_dir)
    if runtime_manifest:
        write_runtime_manifest(target_dir)
    return sorted(staged)


# ---- Runtime manifest (#324) ---------------------------------------------

#: The manifest's file name, beside the executables it describes.
RUNTIME_MANIFEST_NAME = "runtime-manifest.json"
RUNTIME_MANIFEST_FORMAT = "nakagawa-runtime-manifest"
RUNTIME_MANIFEST_SCHEMA_VERSION = 1
#: The PE binaries the manifest covers, by suffix, and the kind each is recorded as.
#: ELF files are covered by content (:func:`_runtime_kind`) with the same two kinds.
RUNTIME_BINARY_KINDS = {".exe": "executable", ".dll": "runtime-library"}
_SHA256_TEXT = re.compile(r"[0-9a-f]{64}")
_ENTRY_KEYS = {"path", "kind", "size", "sha256", "imports"}


class RuntimeManifestError(StageError):
    """The runtime manifest is missing, malformed, or does not match the folder."""


def host_resolved_libraries() -> frozenset[str]:
    """Lower-case names of the DLLs the host provides and no route ships (the Vulkan loader).

    They come from ``host_resolved_components`` in ``assets/third_party_components.json``.
    A binary may import one without the folder holding it; the manifest names each
    such import in ``host_libraries`` as a true runtime requirement of the host.
    """
    inventory = package_notices.load_component_inventory()
    return frozenset(str(record["dll"]).lower()
                     for record in inventory["native"].get("host_resolved_components", [])
                     if record.get("dll"))


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def parse_identical_requirement(text: str) -> tuple[str, Path]:
    """Split one ``--require-identical`` value, ``NAME=SOURCE``, at its first ``=``.

    ``NAME`` is a file name in the target folder, never a path, and ``SOURCE`` is the file it
    must equal. An empty half is refused: a shell substitution that failed leaves one.
    """
    name, separator, source = text.partition("=")
    if not separator or not name or not source.strip():
        raise StageError(f"STAGED_FILE_REQUIREMENT_INVALID: expected NAME=SOURCE, got {text!r}")
    if Path(name).name != name or name in (".", ".."):
        raise StageError(
            f"STAGED_FILE_REQUIREMENT_INVALID: {name!r} must be a file name in the target folder, not a path"
        )
    return name, Path(source)


def verify_staged_identical(target_dir: Path, name: str, source: Path) -> str:
    """Check that ``target_dir/name`` has the bytes of ``source``; return their SHA-256.

    The release job uses it to prove that the staged ``SDL3.dll`` is the one the locked
    toolchain install holds (#4120). Both files are read by this interpreter, so the answer
    does not depend on which ``cmp`` a runner's ``PATH`` reaches or on how that program maps
    a POSIX path. A file that cannot be read is ``STAGED_FILE_UNREADABLE``, never a
    difference and never a match; different bytes are ``STAGED_FILE_MISMATCH``.
    """
    staged = target_dir / name
    identities: list[tuple[int, str]] = []
    for role, path in (("the staged file", staged), ("its required source", source)):
        try:
            if not path.is_file():
                raise FileNotFoundError("not an existing file")
            # The size is the count of the bytes hashed, so one read decides both.
            size = 0
            digest = hashlib.sha256()
            with path.open("rb") as stream:
                for chunk in iter(lambda: stream.read(1 << 20), b""):
                    size += len(chunk)
                    digest.update(chunk)
        except OSError as exc:
            raise StageError(
                f"STAGED_FILE_UNREADABLE: {role} {path} could not be read ({type(exc).__name__}: {exc}); "
                f"{staged} was not compared with {source}"
            ) from exc
        identities.append((size, digest.hexdigest()))
    (staged_size, staged_sha256), (source_size, source_sha256) = identities
    if (staged_size, staged_sha256) != (source_size, source_sha256):
        raise StageError(
            f"STAGED_FILE_MISMATCH: {staged} ({staged_size} bytes, SHA-256 {staged_sha256}) must have the "
            f"bytes of {source} ({source_size} bytes, SHA-256 {source_sha256})"
        )
    return staged_sha256


def _is_host_import(name: str, host: frozenset[str]) -> bool:
    """A library the host provides: a recorded host-resolved DLL, or a Linux host library
    (``native.host_library_patterns``: the C library family, the GCC runtime, the Vulkan loader)."""
    return name.lower() in host or package_notices.is_host_library(name)


def _runtime_kind(path: Path) -> str | None:
    """The manifest kind of ``path``: by suffix for PE (``.exe``, ``.dll``), by content for ELF.

    An ELF file with a ``DT_SONAME`` is a runtime library and one without is an executable
    (``bin/nakagawa_player``). Anything else is not a runtime binary (``None``).
    """
    kind = RUNTIME_BINARY_KINDS.get(path.suffix.lower())
    if kind is not None:
        return kind
    if not package_notices.is_elf_file(path):
        return None
    try:
        soname = package_notices.parse_elf_dynamic(path).soname
    except package_notices.PackageRouteError as exc:
        raise RuntimeManifestError(f"RUNTIME_FILE_UNREADABLE: {path.name}: {exc}") from exc
    return "runtime-library" if soname else "executable"


#: Libraries a release never ships beside the Linux player (#5169). The Linux HTTPS transport
#: of #5102 opens the host's libcurl by name with ``dlopen``, which searches the player's
#: ``$ORIGIN`` run path, its own folder, before the system's library folders, so a copy there
#: would replace the host's TLS library with whatever that file is. Only the names a loader
#: could take for the library match (``libcurl.so``, ``libcurl.so.4``, ``libcurl.so.4.8.0``):
#: a companion such as ``libcurl.so.4.LICENSE`` is another file.
HOST_ONLY_LIBRARY = re.compile(r"libcurl(?:-gnutls)?\.so(?:\.[0-9]+)*", re.IGNORECASE)


def _runtime_binaries(target_dir: Path) -> list[Path]:
    """Every executable and runtime library directly in ``target_dir``, sorted by lower-case name.

    PE files by suffix (``.exe``, ``.dll``); ELF files (the Linux player and its shared
    libraries) by their magic, whatever their name. An entry named as a host-only library
    (:data:`HOST_ONLY_LIBRARY`) is refused whatever it holds, a link included.
    """
    if not target_dir.is_dir():
        raise RuntimeManifestError(f"RUNTIME_MANIFEST_FOLDER_MISSING: {target_dir} is not a folder")
    found: list[Path] = []
    for entry in target_dir.iterdir():
        if HOST_ONLY_LIBRARY.fullmatch(entry.name):
            raise RuntimeManifestError(
                f"RUNTIME_HOST_ONLY_LIBRARY: {entry.name} is in {target_dir}; libcurl comes from the "
                "host, and a copy beside the player is found first through its $ORIGIN run path. "
                "Remove it"
            )
        if entry.suffix.lower() not in RUNTIME_BINARY_KINDS and not package_notices.is_elf_file(entry):
            continue
        if entry.is_symlink() or not entry.is_file():
            raise RuntimeManifestError(
                f"RUNTIME_FILE_NOT_REGULAR: {entry.name} is a link or not a regular file"
            )
        found.append(entry)
    return sorted(found, key=lambda path: (path.name.lower(), path.name))


def build_runtime_manifest(
    target_dir: Path,
    *,
    imports_of: Callable[[Path], list[str]] = package_notices.get_binary_imports,
    is_system: Callable[[str], bool] = package_notices.is_system_dll,
    host_libraries: frozenset[str] | None = None,
) -> dict:
    """The runtime manifest of ``target_dir``: identity and imports of each binary in it.

    Raises :class:`RuntimeManifestError` when the folder has no executable or when
    any binary imports a non-system DLL that is not in the folder: a closure that
    would only load on a machine with a developer toolchain on ``PATH``.
    """
    binaries = _runtime_binaries(target_dir)
    kinds = {path: _runtime_kind(path) for path in binaries}
    if not any(kind == "executable" for kind in kinds.values()):
        raise RuntimeManifestError(
            f"RUNTIME_MANIFEST_NO_EXECUTABLE: {target_dir} holds no .exe and no ELF executable"
        )
    present = {path.name.lower() for path in binaries}
    host = host_resolved_libraries() if host_libraries is None else host_libraries
    files: list[dict] = []
    unresolved: list[str] = []
    required_from_host: set[str] = set()
    for path in binaries:
        imports = sorted({name for name in imports_of(path) if not is_system(name)},
                         key=lambda name: (name.lower(), name))
        for name in imports:
            if name.lower() in present:
                continue
            if _is_host_import(name, host):
                required_from_host.add(name.lower())
            else:
                unresolved.append(f"{name} (imported by {path.name})")
        files.append({
            "path": path.name,
            "kind": kinds[path],
            "size": path.stat().st_size,
            "sha256": _sha256_file(path),
            "imports": imports,
        })
    if unresolved:
        raise RuntimeManifestError(
            "RUNTIME_CLOSURE_INCOMPLETE: " + ", ".join(unresolved)
            + f" is not in {target_dir}; stage the runtime DLLs first"
        )
    return {
        "format": RUNTIME_MANIFEST_FORMAT,
        "schema_version": RUNTIME_MANIFEST_SCHEMA_VERSION,
        "files": files,
        "host_libraries": sorted(required_from_host),
    }


def _manifest_bytes(manifest: dict) -> bytes:
    return (json.dumps(manifest, indent=2, sort_keys=True, ensure_ascii=True) + "\n").encode("ascii")


def write_runtime_manifest(target_dir: Path, **resolver) -> dict:
    """Write ``runtime-manifest.json`` into ``target_dir`` and return it."""
    manifest = build_runtime_manifest(target_dir, **resolver)
    (target_dir / RUNTIME_MANIFEST_NAME).write_bytes(_manifest_bytes(manifest))
    return manifest


def _load_runtime_manifest(target_dir: Path) -> dict:
    path = target_dir / RUNTIME_MANIFEST_NAME
    if not path.is_file():
        raise RuntimeManifestError(f"RUNTIME_MANIFEST_MISSING: {RUNTIME_MANIFEST_NAME} is not in {target_dir}")

    def invalid(detail: str) -> RuntimeManifestError:
        return RuntimeManifestError(f"RUNTIME_MANIFEST_INVALID: {detail}")

    try:
        manifest = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as exc:
        raise invalid(f"{RUNTIME_MANIFEST_NAME} is not readable JSON ({exc})") from exc
    if (not isinstance(manifest, dict)
            or set(manifest) != {"format", "schema_version", "files", "host_libraries"}
            or manifest["format"] != RUNTIME_MANIFEST_FORMAT
            or manifest["schema_version"] != RUNTIME_MANIFEST_SCHEMA_VERSION
            or not isinstance(manifest["files"], list)
            or not isinstance(manifest["host_libraries"], list)
            or not all(isinstance(name, str) and name == name.lower() for name in manifest["host_libraries"])):
        raise invalid(f"not a {RUNTIME_MANIFEST_FORMAT} schema {RUNTIME_MANIFEST_SCHEMA_VERSION} record")
    seen: set[str] = set()
    for entry in manifest["files"]:
        if not isinstance(entry, dict) or set(entry) != _ENTRY_KEYS:
            raise invalid("a files entry does not have exactly path, kind, size, sha256 and imports")
        name = entry["path"]
        # PE kinds follow the suffix; an ELF name (no .exe or .dll) may record either
        # kind, which verification checks against the file's own DT_SONAME.
        plain = (isinstance(name, str) and bool(name) and Path(name).name == name and "/" not in name
                 and "\\" not in name and ":" not in name)
        suffix_kind = RUNTIME_BINARY_KINDS.get(Path(name).suffix.lower()) if plain else None
        if (not plain
                or (suffix_kind is not None and entry["kind"] != suffix_kind)
                or (suffix_kind is None and entry["kind"] not in set(RUNTIME_BINARY_KINDS.values()))):
            raise invalid(f"entry {name!r} is not a plain .exe, .dll or ELF name of its recorded kind")
        if name.lower() in seen:
            raise invalid(f"{name} is listed twice")
        seen.add(name.lower())
        if (not isinstance(entry["size"], int) or isinstance(entry["size"], bool) or entry["size"] < 0
                or not isinstance(entry["sha256"], str) or not _SHA256_TEXT.fullmatch(entry["sha256"])
                or not isinstance(entry["imports"], list)
                or not all(isinstance(item, str) and item for item in entry["imports"])):
            raise invalid(f"entry {name} has a malformed size, sha256 or imports")
    return manifest


def verify_runtime_manifest(
    target_dir: Path,
    *,
    imports_of: Callable[[Path], list[str]] | None = package_notices.get_binary_imports,
    is_system: Callable[[str], bool] = package_notices.is_system_dll,
    require_licence_records: bool = True,
    host_libraries: frozenset[str] | None = None,
) -> dict:
    """Check ``target_dir`` against its runtime manifest; return the manifest.

    Every listed binary must exist with its recorded size and SHA-256, no
    unlisted executable or DLL may be present, every recorded import must be a
    listed file or a recorded host library (``host_libraries``, only names from
    :func:`host_resolved_libraries`), and (with ``imports_of``) the recorded imports must be the
    binary's real non-system imports. With ``require_licence_records`` every
    listed DLL must also have a component in ``THIRD_PARTY_NOTICES/index.json``.
    """
    manifest = _load_runtime_manifest(target_dir)
    listed = {entry["path"].lower(): entry for entry in manifest["files"]}
    host = host_resolved_libraries() if host_libraries is None else host_libraries
    stray_host = sorted(name for name in set(manifest["host_libraries"]) if not _is_host_import(name, host))
    if stray_host:
        raise RuntimeManifestError(
            f"RUNTIME_MANIFEST_INVALID: {', '.join(stray_host)} is not a recorded host-resolved library"
        )
    for path in _runtime_binaries(target_dir):
        if path.name.lower() not in listed:
            raise RuntimeManifestError(
                f"RUNTIME_FILE_UNLISTED: {path.name} is in {target_dir} but not in {RUNTIME_MANIFEST_NAME}"
            )
    for entry in manifest["files"]:
        path = target_dir / entry["path"]
        if not path.is_file():
            raise RuntimeManifestError(f"RUNTIME_FILE_MISSING: {entry['path']}")
        if path.stat().st_size != entry["size"] or _sha256_file(path) != entry["sha256"]:
            raise RuntimeManifestError(
                f"RUNTIME_FILE_CHANGED: {entry['path']} does not match its recorded size and SHA-256"
            )
        actual_kind = _runtime_kind(path)
        if actual_kind != entry["kind"]:
            raise RuntimeManifestError(
                f"RUNTIME_MANIFEST_INVALID: {entry['path']} is recorded as {entry['kind']} "
                f"but the file is {actual_kind or 'not a runtime binary'}"
            )
        for name in entry["imports"]:
            if name.lower() not in listed and name.lower() not in manifest["host_libraries"]:
                raise RuntimeManifestError(
                    f"RUNTIME_CLOSURE_INCOMPLETE: {name} (imported by {entry['path']}) is not listed"
                )
        if imports_of is not None:
            actual = sorted({name for name in imports_of(path) if not is_system(name)},
                            key=lambda name: (name.lower(), name))
            if actual != entry["imports"]:
                raise RuntimeManifestError(
                    f"RUNTIME_IMPORTS_CHANGED: {entry['path']} imports {actual}, "
                    f"the manifest records {entry['imports']}"
                )
    if require_licence_records:
        index_path = target_dir / "THIRD_PARTY_NOTICES" / "index.json"
        try:
            index = json.loads(index_path.read_text(encoding="utf-8"))
            licensed = {str(component.get("binary", "")).lower() for component in index["components"]}
        except (OSError, UnicodeDecodeError, json.JSONDecodeError, KeyError, TypeError, AttributeError) as exc:
            raise RuntimeManifestError(
                f"RUNTIME_LICENCE_INDEX_MISSING: THIRD_PARTY_NOTICES/index.json is not readable ({exc})"
            ) from exc
        for entry in manifest["files"]:
            if entry["kind"] == "runtime-library" and entry["path"].lower() not in licensed:
                raise RuntimeManifestError(
                    f"RUNTIME_LICENCE_RECORD_MISSING: {entry['path']} has no component in "
                    "THIRD_PARTY_NOTICES/index.json"
                )
    return manifest


def missing_desktop_backends(library: Path, backends: Sequence[tuple[str, str]]) -> list[str]:
    """The entries of ``backends`` whose library name ``library``'s bytes do not carry."""
    data = library.read_bytes()
    return [f"{purpose} ({name})" for purpose, name in backends
            if b"\0" + name.encode("ascii") + b"\0" not in data]


def verify_desktop_backends(target_dir: Path) -> list[str]:
    """Refuse a staged library that lacks a backend a desktop needs; return the names checked.

    For each library of :data:`LINUX_DESKTOP_BACKENDS` in ``target_dir``: a missing file is
    ``RUNTIME_FILE_MISSING``, a backend its bytes do not name ``RUNTIME_LIBRARY_BACKEND_MISSING``.
    A release stage runs this; a development install may carry a console build of SDL3.
    """
    checked = []
    for soname, backends in LINUX_DESKTOP_BACKENDS.items():
        library = target_dir / soname
        if not library.is_file():
            raise StageError(f"RUNTIME_FILE_MISSING: {soname} is not in {target_dir}")
        missing = missing_desktop_backends(library, backends)
        if missing:
            raise StageError(
                f"RUNTIME_LIBRARY_BACKEND_MISSING: {library} was built without {', '.join(missing)}; "
                "a release needs every one of them, so build it where their development packages "
                "are installed (docs/PREVIEW_RELEASE.md, \"Linux archive\")"
            )
        checked.append(soname)
    return checked


def build_sdl_delay_library(target: Path, imports: Path) -> None:
    """Keep SDL out of the Windows loader's startup imports (#6168)."""
    symbols = subprocess.check_output(["nm", "-g", "--defined-only", "-j", imports])
    names = sorted({s for s in symbols.splitlines() if re.fullmatch(rb"SDL_\w+", s)})
    if b"SDL_Init" not in names:
        raise StageError(f"No SDL_Init in {imports}")
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
        work = Path(tmp)
        (work / "sdl.def").write_bytes(b"EXPORTS\n" + b"\n".join(names) + b"\n")
        # dlltool derives the descriptor symbol from the whole output argument.
        subprocess.run(["dlltool", "-d", "sdl.def", "-D", "SDL3.dll",
                        "--output-delaylib", "sdl.a"], cwd=work, check=True)
        # The pinned dlltool (binutils 2.47) writes .didat sections, which its ld places itself: the
        # renames find nothing there. An older one (Debian 13's MinGW) writes .idata, which GNU ld makes
        # read-only and sorts by object name: keep the names and the writable slots in one link order.
        subprocess.run(["objcopy", "--rename-section", ".idata$4=.data$nk_sdl_names",
                        "--rename-section", ".idata$5=.data$nk_sdl_slots",
                        "sdl.a", "delay.a"], cwd=work, check=True)
        (work / "delay.a").replace(target)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Stage the SDL3/SDL3_ttf runtime DLL closure and their licence "
            "notices beside a built player or package."
        )
    )
    parser.add_argument(
        "--target",
        required=True,
        type=Path,
        help="directory receiving the DLLs (the directory of build/nakagawa_player.exe)",
    )
    parser.add_argument(
        "--no-notices",
        action="store_true",
        help="copy only the DLLs; the caller generates THIRD_PARTY_NOTICES itself",
    )
    parser.add_argument(
        "--include-ui-fonts",
        action="store_true",
        help="also stage the player's bundled data beside the standalone player: the pinned "
             "UI font bundle and the Redump PSP list (assets/redump)",
    )
    parser.add_argument(
        "--refresh",
        action="store_true",
        help="replace staged DLLs whose bytes differ from the resolved toolchain copy",
    )
    manifest_mode = parser.add_mutually_exclusive_group()
    manifest_mode.add_argument(
        "--runtime-manifest",
        action="store_true",
        help=f"after staging, write {RUNTIME_MANIFEST_NAME} (size, SHA-256 and imports of "
             "every .exe and .dll in the target)",
    )
    manifest_mode.add_argument(
        "--write-runtime-manifest-only",
        action="store_true",
        help=f"stage nothing; write {RUNTIME_MANIFEST_NAME} for the files already in the target",
    )
    manifest_mode.add_argument(
        "--verify-runtime-manifest",
        action="store_true",
        help=f"stage nothing; check the target against its {RUNTIME_MANIFEST_NAME}",
    )
    manifest_mode.add_argument(
        "--verify-desktop-backends",
        action="store_true",
        help="stage nothing; check that the target's libSDL3.so.0 was built with the video, audio and "
             "controller backends a Linux desktop needs (a release stage)",
    )
    parser.add_argument(
        "--require-identical",
        action="append",
        default=[],
        metavar="NAME=SOURCE",
        help="with --verify-runtime-manifest: also fail unless the target's file NAME has the same "
             "bytes as the file SOURCE (repeatable); a file that cannot be read fails too",
    )
    parser.add_argument("--sdl-delay-lib", type=Path, metavar="IMPORTS",
                        help="build the Windows delay library at --target from libSDL3.dll.a")
    args = parser.parse_args(argv)
    if args.sdl_delay_lib:
        try:
            build_sdl_delay_library(args.target, args.sdl_delay_lib)
        except (OSError, StageError, subprocess.CalledProcessError) as exc:
            parser.error(str(exc))
        return 0
    if args.require_identical and not args.verify_runtime_manifest:
        parser.error("--require-identical is a check of --verify-runtime-manifest; it stages nothing")

    if args.verify_desktop_backends:
        try:
            checked = verify_desktop_backends(args.target)
        except (StageError, OSError) as exc:
            print(f"stage_runtime_dlls: FAIL: {exc}", file=sys.stderr)
            return 1
        print(f"stage_runtime_dlls: desktop backends present in {', '.join(checked)} in {args.target}")
        return 0

    if args.verify_runtime_manifest or args.write_runtime_manifest_only:
        try:
            if args.verify_runtime_manifest:
                manifest = verify_runtime_manifest(args.target)
                verb = "verified"
            else:
                manifest = write_runtime_manifest(args.target)
                verb = "wrote"
        except (StageError, package_notices.PackageRouteError) as exc:
            print(f"stage_runtime_dlls: FAIL: {exc}", file=sys.stderr)
            return 1
        print(f"stage_runtime_dlls: {verb} {RUNTIME_MANIFEST_NAME} for "
              f"{len(manifest['files'])} file(s) in {args.target}")
        try:
            for requirement in args.require_identical:
                name, source = parse_identical_requirement(requirement)
                sha256 = verify_staged_identical(args.target, name, source)
                print(f"stage_runtime_dlls: {name} in {args.target} has the bytes of {source} (SHA-256 {sha256})")
        except StageError as exc:
            print(f"stage_runtime_dlls: FAIL: {exc}", file=sys.stderr)
            return 1
        return 0

    if os.name != "nt":
        # POSIX hosts resolve shared libraries through the system loader. The
        # opt-in player still needs its font assets and the Redump list beside
        # the executable.
        if args.include_ui_fonts:
            try:
                fonts, _music, redump = _stage_bundled_player_data(args.target, repo_root=ROOT)
            except StageError as exc:
                print(f"stage_runtime_dlls: FAIL: {exc}", file=sys.stderr)
                return 1
            print(f"stage_runtime_dlls: staged {len(fonts)} UI font asset(s) into {args.target}")
            print(f"stage_runtime_dlls: staged the launcher music track into {args.target}")
            print(f"stage_runtime_dlls: staged the Redump list ({len(redump)} file(s)) into {args.target}")
            return 0
        print(
            "stage_runtime_dlls: non-Windows host; shared libraries resolve "
            "through the system loader, nothing to stage"
        )
        return 0

    try:
        staged = stage_runtime_dlls(
            args.target,
            notices=not args.no_notices,
            include_ui_fonts=args.include_ui_fonts,
            refresh=args.refresh,
            runtime_manifest=args.runtime_manifest,
        )
    except (StageError, package_notices.PackageRouteError) as exc:
        print(f"stage_runtime_dlls: FAIL: {exc}", file=sys.stderr)
        return 1
    font_assets = [name for name in staged if name.startswith("assets/fonts/ui/")]
    redump = [name for name in staged if name.startswith("assets/redump/")]
    dlls = [name for name in staged
            if name not in font_assets and not name.startswith("assets/music/")
            and name not in redump]
    print(
        f"stage_runtime_dlls: staged {len(dlls)} runtime DLL(s) into "
        f"{args.target}: {', '.join(dlls)}"
    )
    if font_assets:
        print(f"stage_runtime_dlls: staged {len(font_assets)} UI font asset(s) into {args.target}")
        print(f"stage_runtime_dlls: staged the launcher music track into {args.target}")
    if redump:
        print(f"stage_runtime_dlls: staged the Redump list ({len(redump)} file(s)) into {args.target}")
    if args.runtime_manifest:
        print(f"stage_runtime_dlls: wrote {RUNTIME_MANIFEST_NAME} into {args.target}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
