#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Stage a runnable player install outside the build tree, with desktop and Start-menu shortcuts.

The install uses the release layout the player already searches
(``docs/PREVIEW_RELEASE.md``)::

    <dest>/bin/nakagawa_player.exe   the built player, its runtime DLL closure,
                                     licence notices and UI fonts (on Linux the
                                     player is ``bin/nakagawa_player``, beside
                                     ``libSDL3.so.0``, ``libSDL3_ttf.so.0`` and
                                     their non-host closure, which its ``$ORIGIN``
                                     run path finds; the C library, the GCC
                                     runtime and the Vulkan loader stay the host's)
    <dest>/source/                   the committed source tree (``git archive``),
                                     which carries tools/nk_cli.py, the Makefile
                                     and assets/prereq_manifest.json, so BUILD
                                     PACKAGE works from the install
    <dest>/nakagawa.ico              the app icon, assets/brand/nakagawa.ico
                                     (the one the executables carry; never a
                                     console icon)

Only a folder this tool created (it holds a ``.nakagawa-install.json`` that passes the
checks ``--uninstall`` applies) is ever replaced, so pointing ``--dest`` at an unrelated
folder fails closed. Staging again over a portable install (a ``bin/portable.txt``) moves
``bin/portable.txt`` and ``bin/data`` into the new ``bin/``, also out of a ``bin.old`` a
crashed update left, so an update never deletes the user's data. An update that cannot put
every part in place puts the old copy back whole (#5962). A folder the
Windows installer set up (it holds ``unins000.exe``) is refused for staging and for
``--uninstall`` (``INSTALL_DESTINATION_INSTALLER_OWNED``), and a shortcut that starts a
different existing copy is never replaced (``INSTALL_SHORTCUT_OTHER_COPY``, checked for
every requested shortcut before anything is staged). A
shortcut is a Windows ``.lnk`` written through ``WScript.Shell``; it starts the
player with no arguments by default, the way Explorer would start it, and
carries the player's AppUserModelID (``APP_USER_MODEL_ID``, #2006), so a pinned
shortcut, the launcher and every game it starts share one taskbar group.
``--desktop-shortcut`` puts one on the Desktop and ``--start-menu-shortcut`` one
in the user's Start menu (#2003); both may be given.
On Linux, either flag writes a per-user ``.desktop`` entry (which the desktop
shows in its application menu) and a 256 px icon under ``$XDG_DATA_HOME``
(``~/.local/share`` when unset). The marker records the paths written outside
``--dest`` in ``integration`` and keeps them across runs. Neither flag runs on its
own: the portable ZIP writes no shortcut, so a Start-menu entry needs this tool,
for example ``python tools/stage_install.py --dest <folder> --start-menu-shortcut``.

On Linux, ``--add-desktop-entry --dest <folder>`` writes the same entry for an install
that already exists and stages nothing (#4054): an unpacked release archive has no Git
checkout to stage from, so this is its step, run from the archive's own ``source/tools``.
``--remove-desktop-entry --dest <folder>`` removes the entry and icon that start that
folder's player. A restage whose player has another file name than the one this install's
recorded entry starts is refused unless a shortcut flag rewrites the entry (#3921).

The entry and its icon are written whole, as a new file that takes the name, and never
through a symbolic link: a link at either name or at a folder between the data folder and
it is refused (``INSTALL_DESKTOP_ENTRY_LINK``), and so is an existing entry this tool did
not write (``INSTALL_DESKTOP_ENTRY_NOT_OURS``) or that starts another copy that is still
there (``INSTALL_DESKTOP_ENTRY_OTHER_COPY``). A percent sign in the install folder or
the player's file name is refused (``INSTALL_DESKTOP_ENTRY_PERCENT``): GNOME drops such
an entry. Staging with a shortcut flag makes every one of these checks before it changes
anything (#5962).

``--uninstall --dest <folder>`` removes what this tool wrote and nothing else (#2003,
#324): ``bin/``, ``source/``, the icon, the marker, any half-finished ``.old`` or
``.staging-*`` copy, and the shortcuts and desktop entries the marker records. It never
reads or deletes the per-user folders: the library, saves, settings, logs, fonts and
cache live under ``%LOCALAPPDATA%\\Nakagawa`` (on Linux ``~/.local/share/Nakagawa``, or
``~/.local/share/nakagawa-recomp`` for an earlier install),
not in the install. In portable mode (a ``bin/portable.txt``) the data folder
``bin/data``, the portable marker and the install marker stay where they are, so the
user's data is never removed with the program. ``bin/data`` stays without the marker too
(#5576). A recorded shortcut or entry goes only while it starts a program in this
install's ``bin/``, whatever its name is, and the entry's icon goes with it. One that starts
another copy, or that cannot be read, is skipped and listed (#5962). So is any other file, so
an edited marker cannot make it delete one. A folder with no marker is refused. ``--dry-run`` lists what would go.

The install's ``bin/`` also carries ``runtime-manifest.json``
(``tools/stage_runtime_dlls.py``): the size, SHA-256 and imports of the player
and every DLL (on Linux, every shared library) beside it, the identity contract
the portable ZIP shares. On Linux the libraries resolve from the
``SDL3_SO``/``SDL3_TTF_SO`` overrides or the build's pkg-config ``libdir`` and the
usual library folders; a library that resolves to no file, has no licence record
or is not the release its record describes fails the staging by name.

``--portable-zip`` writes the release's portable ZIP from an already staged
folder (``docs/PREVIEW_RELEASE.md``) so the same commit and inputs give the same
bytes (#324): ``SHA256SUMS.txt`` is rewritten over every file in ordinal path
order, the runtime manifest in ``bin/`` is verified, and the archive stores its
entries sorted by path, all dated ``SOURCE_DATE_EPOCH`` (the source commit's
time unless set), with fixed permissions, no extra fields and no comment.
Links, absolute or parent-relative names and Git metadata (a `.git` entry,
which the source export rewrites on every run) are refused.
The ZIP of a stage that carries the build tools (``prereqs/bundle-inventory.txt``)
holds most of ``source/`` and ``prereqs/`` in two ZIPs of their own, ``source.zip``
and ``prereqs/build-tools.zip``, so that unpacking the download takes seconds
(#4266). ``prereqs/unpack-list.txt`` names every file of the two folders with its
size and SHA-256: the player unpacks them once, when a build first needs them, and
checks each file against it. What the library reads, the licence texts and every
page a reader can open, with all it links, stay outside. The stage itself stays
whole; the installer is built from it.

``--portable-tar`` writes the Linux archive (``nakagawa-recomp-<version>-linux-x64.tar.gz``)
from a stage made on Linux, with the same checks, reference audit and record (#306):
one top-level folder named after the archive, a PAX entry for every folder and
file in ordinal path order, owner 0 with no user or group name, every time
``SOURCE_DATE_EPOCH``, mode 0755 for folders and for files with an execute bit
in the stage (0644 otherwise), and gzip with no file name and time 0. A host
that does not record the execute bit (Windows) refuses rather than guess.

Usage::

    python tools/stage_install.py --dest "<install folder>" --desktop-shortcut --start-menu-shortcut
    python tools/stage_install.py --portable-zip <out.zip> --zip-stage <staged folder> --artifact-reference <pins>
    python tools/stage_install.py --portable-tar <out.tar.gz> --archive-stage <staged folder> --artifact-reference <pins>
    python tools/stage_install.py --scan-package <package> --original-bytes <disc image or module folder>
    python tools/stage_install.py --check-assets <release folder, or file names>

``--original-bytes`` (repeatable) makes either archive writer compare every file of the
finished archive with a game's own files and refuse one that shares a run of 64 or more
bytes (``ORIGINAL_BYTES_FOUND``, #3907). Filler and public tables do not count, and simple
data, such as a mask or a flat picture, counts only when there is enough of it: "Scan for original game bytes" in
``docs/PREVIEW_RELEASE.md`` has the exact limits. Without the option the printed event says
``"original_bytes_scan": "NOT_RUN"``.
``--scan-package`` runs the same scan on a package that already exists. The inputs are
private: they are read here and never named, copied or sent.

``--check-assets`` checks the names of a release's files against the one-archive-
per-platform contract in ``docs/PREVIEW_RELEASE.md`` (#1876).
"""

from __future__ import annotations

import argparse
from array import array
from datetime import datetime, timezone
import gzip
import hashlib
import io
import itertools
import json
import contextlib
import functools
import heapq
import math
import mmap
import os
from pathlib import Path, PurePosixPath
import shutil
import re
import secrets
import stat
import string
import struct
import subprocess
import sys
import tempfile
import tarfile
import time
from typing import Callable, Iterable, Iterator, NamedTuple, NoReturn, Sequence
import zipfile
import zlib

ROOT = Path(__file__).resolve().parents[1]
if str(ROOT / "tools") not in sys.path:
    sys.path.insert(0, str(ROOT / "tools"))

import build_profile  # noqa: E402
import lint_docs  # noqa: E402
import make_app_icon  # noqa: E402
from nk_core.package_cache import sha256_file, source_build_identity  # noqa: E402
from nk_powershell import powershell_env, powershell_exe  # noqa: E402
import package_notices  # noqa: E402
import publish_audit  # noqa: E402
import stage_runtime_dlls  # noqa: E402

IS_WINDOWS = os.name == "nt"
MARKER = ".nakagawa-install.json"
SCHEMA_VERSION = 2
#: The player's identity (#2006, #3395): the values the launcher and the game window compile
#: (NK_APP_NAME, NK_APP_USER_MODEL_ID and NK_APP_DESKTOP_ID in src/core/nk_platform.h), read
#: from that header by tools/build_profile.py. A renamed build names itself with NK_APP_NAME
#: and NK_APP_ID in the environment, which the Makefile exports to its recipes; staging one
#: without them would write Nakagawa Recomp's shortcut for another program's windows.
try:
    APP_IDENTITY = build_profile.app_identity_from_env()
except build_profile.AppIdentityError as _identity_error:
    raise SystemExit(f"stage_install: {_identity_error}") from None
APP_NAME = APP_IDENTITY.name
#: What the messages call the program: "Nakagawa" in a default build, the display name in a
#: renamed one (build_profile.app_prose_name).
APP_PROSE_NAME = build_profile.app_prose_name(APP_IDENTITY)
SHORTCUT_NAME = f"{APP_NAME}.lnk"
APP_USER_MODEL_ID = APP_IDENTITY.user_model_id
APP_DESKTOP_ID = APP_IDENTITY.desktop_id
DESKTOP_ENTRY_NAME = f"{APP_DESKTOP_ID}.desktop"
DESKTOP_ICON_NAME = f"{APP_DESKTOP_ID}.png"
DEFAULT_ARGUMENTS = ""


class InstallError(RuntimeError):
    """A named, fail-closed install boundary."""


def default_player_path(windows: bool = IS_WINDOWS) -> Path:
    """The player build's output on the given host, under ``build/``."""
    return ROOT / "build" / ("nakagawa_player.exe" if windows else "nakagawa_player")


def _build_hint() -> str:
    return "`mingw32-make player`" if IS_WINDOWS else "`make player`"


def _platform_name() -> str:
    return "windows" if IS_WINDOWS else sys.platform


def app_icon() -> bytes:
    """The committed app icon, the one the player executable carries."""
    returned: bytes = (ROOT / make_app_icon.OUTPUT).read_bytes()
    return returned


_GIT_FAILED = "INSTALL_SOURCE_EXPORT_FAILED"


def _git(repo: Path, *arguments: str, binary: bool = False):
    try:
        result = subprocess.run(["git", "-C", str(repo), *arguments], capture_output=True,
                                check=False)
    except OSError as exc:  # git missing or not runnable: a FAIL line, not a traceback
        raise InstallError(f"{_GIT_FAILED}: git {arguments[0]} could not run: {exc}") from exc
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", "replace").strip()
        raise InstallError(f"{_GIT_FAILED}: git {arguments[0]} failed: {detail}")
    return result.stdout if binary else result.stdout.decode("utf-8", "replace").strip()


def export_source(repo: Path, destination: Path, revision: str = "HEAD") -> str:
    """Extract the committed tree at ``revision`` into ``destination``; return its SHA."""
    commit = _git(repo, "rev-parse", "--verify", f"{revision}^{{commit}}")
    archive = _git(repo, "archive", "--format=tar", commit, binary=True)
    destination.mkdir(parents=True, exist_ok=False)
    with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as tar:
        tar.extractall(destination, filter="data")
    if not (destination / "tools" / "nk_cli.py").is_file():
        raise InstallError("INSTALL_SOURCE_EXPORT_FAILED: the export has no tools/nk_cli.py")
    returned: str = commit
    return returned


#: The player's fonts, music and disc list, by file type. A package holds each once, in ``bin/assets``, where a
#: build from its ``source/`` finds them too (mk/housekeeping.mk). Their licences and other texts stay in both.
ASSET_ONCE_SUFFIXES = (".ogg", ".ttf", ".zip")


def assets_held_twice(layout: Path) -> list[Path]:
    """The asset files of a layout's ``source/`` that its ``bin/assets`` holds too."""
    return [layout / "source" / shipped.relative_to(layout / "bin")
            for shipped in sorted((layout / "bin" / "assets").rglob("*"))
            if shipped.suffix in ASSET_ONCE_SUFFIXES
            and (layout / "source" / shipped.relative_to(layout / "bin")).is_file()]


def keep_assets_once(layout: Path) -> int:
    """Take each of them that is the same file, byte for byte, out of ``source/`` (#5987); return how many."""
    same = [copy for copy in assets_held_twice(layout)
            if sha256_file(copy) == sha256_file(layout / "bin" / copy.relative_to(layout / "source"))]
    for copy in same:
        copy.unlink()
    return len(same)


PLAYER_BUILD_BUILT_FOR = "BUILT_FOR"
PLAYER_BUILD_BUILT_FOR_OTHER = "BUILT_FOR_OTHER"
PLAYER_BUILD_UNKNOWN = "UNKNOWN"
#: Stamp file mk/pipeline.mk writes beside the player:
#: ``$(BUILD_ROOT)/.player-identity-<commit|none>-<epoch|none>``.
_PLAYER_IDENTITY_STAMP = re.compile(r"\.player-identity-([0-9a-fA-F]{7,64}|none)-(none|[0-9]+)")


class PlayerBuildIdentity(NamedTuple):
    """What the player build folder's identity stamps say about ``expected_commit``."""

    status: str
    commit: str | None = None


def _commits_match(left: str, right: str) -> bool:
    left_norm = left.strip().lower()
    right_norm = right.strip().lower()
    if not left_norm or not right_norm:
        return False
    return left_norm.startswith(right_norm) or right_norm.startswith(left_norm)


def player_build_identity(player: Path, expected_commit: str) -> PlayerBuildIdentity:
    """Compare ``player``'s Makefile identity stamp(s) against ``expected_commit``.

    Reads ``.player-identity-<commit|none>-<epoch|none>`` files in ``player.parent``
    (written by ``mk/pipeline.mk``):
    - ``BUILT_FOR``: the newest stamp not newer than ``player`` names ``expected_commit``
      (compared by prefix).
    - ``BUILT_FOR_OTHER``: the newest stamp not newer than ``player`` names a different
      commit (returned as ``commit``), or every commit-bearing stamp beside ``player`` is
      newer than ``player`` (the rebuild did not finish; ``commit`` is ``None``).
    - ``UNKNOWN``: no commit-bearing stamp beside ``player`` (for example, a ``--player``
      outside a Make build folder, a CMake build, or a ``none`` no-commit build).
    """
    expected = expected_commit.strip().lower()
    if not expected:
        return PlayerBuildIdentity(PLAYER_BUILD_UNKNOWN, None)
    try:
        exe_mtime_ns = player.stat().st_mtime_ns
        with os.scandir(player.parent) as scanner:
            entries = list(scanner)
    except OSError:
        return PlayerBuildIdentity(PLAYER_BUILD_UNKNOWN, None)
    not_newer: list[tuple[int, str, str | None]] = []
    newer_with_commit = False
    for entry in entries:
        match = _PLAYER_IDENTITY_STAMP.fullmatch(entry.name)
        if not match:
            continue
        try:
            if not entry.is_file(follow_symlinks=False):
                continue
            stamp_mtime_ns = entry.stat(follow_symlinks=False).st_mtime_ns
        except OSError:
            continue
        raw_commit = match.group(1).lower()
        stamp_commit = None if raw_commit == "none" else raw_commit
        if stamp_mtime_ns <= exe_mtime_ns:
            not_newer.append((stamp_mtime_ns, entry.name, stamp_commit))
        elif stamp_commit is not None:
            newer_with_commit = True
    if not_newer:
        max_mtime = max(item[0] for item in not_newer)
        latest = sorted(item for item in not_newer if item[0] == max_mtime)
        commits = [item[2] for item in latest if item[2] is not None]
        if not commits:
            return PlayerBuildIdentity(PLAYER_BUILD_UNKNOWN, None)
        for commit in commits:
            if not _commits_match(commit, expected):
                return PlayerBuildIdentity(PLAYER_BUILD_BUILT_FOR_OTHER, commit)
        return PlayerBuildIdentity(PLAYER_BUILD_BUILT_FOR, commits[0])
    if newer_with_commit:
        return PlayerBuildIdentity(PLAYER_BUILD_BUILT_FOR_OTHER, None)
    return PlayerBuildIdentity(PLAYER_BUILD_UNKNOWN, None)


#: Inno Setup's uninstaller and its data, written beside the program by the Windows installer (#2208).
INSTALLER_UNINSTALL_FILES = ("unins000.exe", "unins000.dat")


def _check_not_installer_owned(dest: Path) -> None:
    """Refuse a folder the Windows installer set up. Staging into it or uninstalling it from here would leave
    Setup's uninstaller and its Apps & features entry pointing at a different program, or at nothing."""
    if any((dest / name).exists() for name in INSTALLER_UNINSTALL_FILES):
        raise InstallError(
            f"INSTALL_DESTINATION_INSTALLER_OWNED: {dest} was set up by the Windows installer (Setup.exe), "
            "which has its own uninstall in Apps & features; two uninstallers must never share a folder. "
            "Choose another folder")


def _check_destination(dest: Path) -> None:
    if dest.exists() and not dest.is_dir():
        raise InstallError(f"INSTALL_DESTINATION_INVALID: {dest} is not a folder")
    _check_not_installer_owned(dest)
    if dest.is_dir() and any(dest.iterdir()) and not (dest / MARKER).is_file():
        raise InstallError(
            f"INSTALL_DESTINATION_NOT_OWNED: {dest} already holds files this tool did not "
            "create; choose an empty or new folder"
        )
    if dest.is_dir() and (dest / MARKER).is_file():
        # A file of that name is not proof by itself: staging replaces bin/ and source/, so
        # the marker must pass the checks uninstall applies before anything is renamed.
        _read_marker(dest)
    try:
        dest.resolve().relative_to(ROOT.resolve())
    except ValueError:
        return
    raise InstallError("INSTALL_DESTINATION_INVALID: the install must be outside the source tree")


class _MoveFailed(Exception):
    """A rename of an update failed; the text says which one."""


def _move(source: Path, target: Path, what: str, moves: list[tuple[Path, Path]]) -> None:
    """Rename ``source`` to ``target`` and note it in ``moves``, so that it can be undone."""
    try:
        source.rename(target)
    except OSError as exc:
        raise _MoveFailed(f"{what} ({exc})") from exc
    moves.append((source, target))


def _carry_entries(old: Path, final: Path, carry: tuple[str, ...], moves: list[tuple[Path, Path]]) -> None:
    """Move each ``carry`` entry of ``old`` into ``final``. One both hold is refused untouched."""
    for name in carry:
        source = old / name
        if not (source.exists() or source.is_symlink()):
            continue
        target = final / name
        if target.exists() or target.is_symlink():
            raise InstallError(
                f"INSTALL_PORTABLE_DATA_CONFLICT: both {source} and {target} exist; a crashed update "
                "left two copies of the portable data. Keep the one you want, move the other out of "
                "the install, and run the install again")
        _move(source, target, f"{name} could not be moved into the new {final.name} folder", moves)


def _old_name(final: Path) -> Path:
    return final.with_name(final.name + ".old")


def _discard_old(old: Path, carry: tuple[str, ...] | None) -> None:
    if carry is None:
        old.unlink()
    else:
        shutil.rmtree(old)


def _recover_leftover(final: Path, carry: tuple[str, ...] | None) -> None:
    """Deal with the ``.old`` copy a crashed update left, so that its name is free."""
    old = _old_name(final)
    if not old.exists() and not old.is_symlink():
        return
    try:
        if final.exists() or final.is_symlink():
            if carry:
                _carry_entries(old, final, carry, [])
            try:
                _discard_old(old, carry)
            except OSError as exc:
                raise _MoveFailed(f"{old} could not be removed ({exc})") from exc
        else:
            # The update stopped between its renames: the leftover is the only copy.
            _move(old, final, f"{old} could not be renamed to {final.name}", [])
    except _MoveFailed as exc:
        raise InstallError(f"INSTALL_IN_USE: {exc}; close the player and run the install again") from exc


def _undo_swaps(swapped: list[tuple[Path, list[tuple[Path, Path]]]]) -> list[tuple[Path, OSError]]:
    """Undo the renames in reverse order and return the entries that stay changed.

    A folder's first rename that fails ends its undo: the user's data may still be in the new folder,
    which must then not go back to the staging folder, where it would be deleted."""
    stuck = []
    for final, moves in reversed(swapped):
        for source, target in reversed(moves):
            try:
                target.rename(source)
            except OSError as exc:
                stuck.append((final, exc))
                break
    return stuck


def _replace_owned(entries: list[tuple[Path, Path, tuple[str, ...] | None]], marker: tuple[Path, Path]) -> None:
    """Put a freshly staged copy in place, whole or not at all (#5962).

    ``entries`` are (staged, final, carry), with None for a single file. The portable marker and data
    folder in ``bin/`` belong to the user and move from the replaced folder into the new one. A leftover
    ``.old`` folder from a crashed update hands its entries on the same way, so an update never deletes
    them. Keep all old entries until the final atomic replacement of the install marker."""
    for _staged, final, carry in entries:
        _recover_leftover(final, carry)
    had_old = any(final.exists() for _staged, final, _carry in entries)
    files = {final for _, final, carry in entries if carry is None}
    swapped: list[tuple[Path, list[tuple[Path, Path]]]] = []
    try:
        for staged, final, carry in entries:
            moves: list[tuple[Path, Path]] = []
            swapped.append((final, moves))
            if final.is_symlink() or (final.is_file() if final in files else final.exists()):
                _move(final, _old_name(final), f"{final} could not be replaced", moves)
            name = final.name if carry is None else f"{final.name} folder"
            _move(staged, final, f"the new {name} could not be moved into place", moves)
        for (_staged, final, carry), (_final, moves) in zip(entries, swapped, strict=True):
            if carry:
                _carry_entries(_old_name(final), final, carry, moves)
        try:
            os.replace(*marker)
        except OSError as exc:
            raise _MoveFailed(f"the new {marker[1].name} could not be moved into place ({exc})") from exc
    except BaseException as exc:
        stuck = _undo_swaps(swapped)
        if stuck:
            details = []
            for final, undo in stuck:
                old = _old_name(final)
                detail = (f"{final} could not be replaced ({undo})." if final in files else
                          f"The {final.name} folder could not be put back ({undo}).")
                if old.exists() or old.is_symlink():
                    detail += f" The old one is in {old}."
                    if final not in files and not final.exists():
                        detail += f" You can also rename that folder to {final.name}."
                details.append(detail)
            raise InstallError(f"INSTALL_OLD_COPY_MOVED: {str(exc) or type(exc).__name__}. Close the player and run the "
                               f"install again. {' '.join(details)}") from exc
        if isinstance(exc, _MoveFailed):
            still = "The old one is still there. " if had_old else ""
            raise InstallError(f"INSTALL_IN_USE: {exc}. {still}Close the player and run the install again") from exc
        raise
    for _staged, final, carry in entries:
        old = _old_name(final)
        if old.exists() or old.is_symlink():
            try:
                _discard_old(old, carry)
            except OSError as exc:
                # The new copy is complete, so this is no failure.
                print(f"stage_install: WARNING: {old} could not be removed ({exc}); the next install or "
                      "--uninstall removes it", file=sys.stderr)


def stage_install(dest: Path, player: Path, *, repo: Path = ROOT,
                  revision: str = "HEAD", stage_dlls=None,
                  allow_player_source_mismatch: bool = False) -> dict:
    """Stage bin/, source/ and the icon under ``dest``; return the install record."""
    dest = dest.resolve()
    player = player.resolve()
    if not player.is_file():
        raise InstallError(
            f"INSTALL_PLAYER_MISSING: {player} was not found; build it with {_build_hint()}"
        )
    _check_destination(dest)
    commit = _git(repo, "rev-parse", "--verify", f"{revision}^{{commit}}")
    identity = player_build_identity(player, commit)
    if identity.status == PLAYER_BUILD_BUILT_FOR_OTHER:
        if identity.commit is not None:
            detail = (
                f"{player} was built from commit {identity.commit}, not {commit}; "
                f"rebuild it with {_build_hint()} or pass --allow-player-source-mismatch"
            )
        else:
            detail = (
                f"{player} is older than the build identity stamp in {player.parent}, "
                f"so it was not built for {commit} (a rebuild did not finish); "
                f"rebuild it with {_build_hint()} or pass --allow-player-source-mismatch"
            )
        if not allow_player_source_mismatch:
            raise InstallError(f"INSTALL_PLAYER_SOURCE_MISMATCH: {detail}")
        print(f"stage_install: WARNING: INSTALL_PLAYER_SOURCE_MISMATCH: {detail}", file=sys.stderr)
    elif identity.status == PLAYER_BUILD_UNKNOWN:
        print(
            f"stage_install: WARNING: could not verify which commit {player} was built from "
            f"(no build identity stamp in {player.parent}); continuing against source {commit}",
            file=sys.stderr,
        )
    dest.mkdir(parents=True, exist_ok=True)
    # Shortcuts an earlier staging wrote stay recorded: staging again replaces bin/ and
    # source/, not the shortcuts outside dest.
    integration = _recorded_integration(dest)
    stage = dest / f".staging-{os.getpid()}"
    if stage.exists():
        shutil.rmtree(stage)
    stage.mkdir()
    try:
        bin_dir = stage / "bin"
        bin_dir.mkdir()
        shutil.copy2(player, bin_dir / player.name)
        # The PE DLL closure exists only for Windows; an injected stager still runs (tests).
        if IS_WINDOWS or stage_dlls is not None:
            stager = stage_dlls or (lambda target: stage_runtime_dlls.stage_runtime_dlls(
                target, include_ui_fonts=True, refresh=True, repo_root=repo,
                runtime_manifest=True))
            try:
                staged = stager(bin_dir)
            except stage_runtime_dlls.StageError as exc:
                raise InstallError(f"INSTALL_RUNTIME_STAGE_FAILED: {exc}") from exc
            runtime_stage = "STAGED"
        else:
            # The ELF closure (#306): libSDL3.so.0 and libSDL3_ttf.so.0 beside the player,
            # whose run path is $ORIGIN, so the install starts on a machine without SDL3.
            # The UI fonts, the launcher music and the Redump list go with them, the
            # licence notices and the runtime manifest last.
            try:
                staged = stage_runtime_dlls.stage_linux_runtime_libraries(
                    bin_dir, include_ui_fonts=True, repo_root=repo, runtime_manifest=True)
            except (stage_runtime_dlls.StageError, package_notices.PackageRouteError) as exc:
                raise InstallError(f"INSTALL_RUNTIME_STAGE_FAILED: {exc}") from exc
            runtime_stage = "STAGED"
        commit = export_source(repo, stage / "source", commit)
        keep_assets_once(stage)
        (stage / "nakagawa.ico").write_bytes(app_icon())
        record = {
            "schema_version": SCHEMA_VERSION,
            "source_commit": commit,
            "player_commit": identity.commit,
            "platform": _platform_name(),
            "player": f"bin/{player.name}",
            "runtime_stage": runtime_stage,
            "runtime_files": sorted(staged),
            "integration": integration,
            "staged_at": datetime.now(timezone.utc).replace(microsecond=0).isoformat(),
        }
        if not (dest / MARKER).is_file():
            # A first install is marked before its swaps: one that is stopped between them leaves
            # bin/ without source/, and only a marked folder can be staged again or uninstalled.
            _write_marker(dest, record)
        _write_marker(stage, record)
        # The marker is last: it names the player, so it changes only together with bin/.
        _replace_owned([(bin_dir, dest / "bin", (PORTABLE_DATA_LEAF, PORTABLE_MARKER)),
                        (stage / "source", dest / "source", ()),
                        (stage / "nakagawa.ico", dest / "nakagawa.ico", None)],
                       (stage / MARKER, dest / MARKER))
    except BaseException:
        # Whatever holds a staged file may also stop its removal; that must not replace the error that
        # says what happened. --uninstall removes a .staging-* folder that stays.
        shutil.rmtree(stage, ignore_errors=True)
        raise
    shutil.rmtree(stage)
    return record


def _write_marker(dest: Path, record: dict) -> None:
    (dest / MARKER).write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")


def _recorded_integration(dest: Path) -> list[str]:
    """The paths an earlier run recorded in ``dest``'s marker, or [] without a readable one."""
    try:
        record = json.loads((dest / MARKER).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return []
    paths = record.get("integration") if isinstance(record, dict) else None
    return [str(path) for path in paths] if isinstance(paths, list) else []


def record_integration(dest: Path, paths) -> None:
    """Add the paths a shortcut wrote outside ``dest`` to the install marker, keeping the
    ones recorded before. ``--uninstall`` reads the list back and removes those files."""
    marker = dest.resolve() / MARKER
    record = json.loads(marker.read_text(encoding="utf-8"))
    kept = [str(path) for path in record.get("integration", [])]
    for path in paths:
        if str(path) not in kept:
            kept.append(str(path))
    record["integration"] = kept
    _write_marker(dest.resolve(), record)


def xdg_data_home() -> Path:
    """``$XDG_DATA_HOME``, or ``~/.local/share`` when it is unset or not an absolute path."""
    value = os.environ.get("XDG_DATA_HOME", "")
    if value and Path(value).is_absolute():
        return Path(value)
    return Path.home() / ".local" / "share"


def _exec_quote(value: str) -> str:
    """Quote one ``Exec=`` word as the Desktop Entry spec requires; ``%`` becomes ``%%``."""
    escaped = (value.replace("\\", "\\\\").replace('"', '\\"')
               .replace("`", "\\`").replace("$", "\\$"))
    return '"' + escaped.replace("%", "%%") + '"'


def _entry_string(value: str) -> str:
    """Escape one value of type ``string`` as the Desktop Entry spec requires (#3925).

    A reader turns ``\\\\`` into a backslash and ``\\s``, ``\\t`` into a space and a tab, and
    drops the spaces around a value. So a backslash is doubled (in ``Exec`` on top of the
    doubling :func:`_exec_quote` did for the command line: the two rules are separate layers),
    a tab is written ``\\t``, and a space at either end ``\\s``. Line breaks and other control
    characters never reach here (:func:`check_desktop_entry_values`).
    """
    escaped = value.replace("\\", "\\\\").replace("\t", "\\t")
    if escaped.startswith(" "):
        escaped = "\\s" + escaped[1:]
    if escaped.endswith(" "):
        escaped = escaped[:-1] + "\\s"
    return escaped


def check_desktop_entry_values(**values: str) -> None:
    """Refuse a value the desktop entry cannot hold: a line break or another control character.

    Each entry key is one line, and no escape survives in ``Exec`` for a line break, so such a
    value would end the key early and leave a broken entry behind a successful install. The
    spec gives no escape for the other control characters (a tab has one), and a desktop that
    reads one in ``Exec`` or ``TryExec`` does not start the player.
    """
    for name, value in values.items():
        if "\n" in value or "\r" in value:
            raise InstallError(
                f"INSTALL_DESKTOP_ENTRY_LINE_BREAK: the {name} {value!r} contains a line break, "
                "which a desktop entry cannot hold; choose a name without one"
            )
        if any((ord(char) < 0x20 and char != "\t") or ord(char) == 0x7F for char in value):
            raise InstallError(
                f"INSTALL_DESKTOP_ENTRY_CONTROL_CHARACTER: the {name} {value!r} contains a control "
                "character, which a desktop entry cannot hold; choose a name without one"
            )


def check_desktop_entry_command(**values: str) -> None:
    """Refuse a percent sign in the path of the player.

    The specification writes one as ``%%`` in ``Exec``, and this tool did. GLib 2.80 (Ubuntu
    24.04) looks the program up before it reads ``%%`` back, finds no such file and drops the
    whole entry, so the install would report success and the desktop would show nothing. A
    percent sign in the player's own arguments is a field code and is the caller's to write.
    """
    for name, value in values.items():
        if "%" in value:
            raise InstallError(
                f"INSTALL_DESKTOP_ENTRY_PERCENT: the {name} {value!r} contains a percent sign, and "
                "GNOME does not start a desktop entry whose program path has one; move the install "
                "to a folder without one"
            )


def _refuse_entry_links(base: Path, target: Path) -> None:
    """Refuse a symbolic link at ``target`` or at any folder between ``base`` and it.

    The entry and the icon are written under the user's data folder. A link at either file,
    or at a folder on the way to it, would send the write (or the removal) to a file of
    another program somewhere else. ``base`` itself is the user's to place where they like.
    """
    current = target
    while current != base and current != current.parent:
        if current.is_symlink():
            raise InstallError(
                f"INSTALL_DESKTOP_ENTRY_LINK: {current} is a symbolic link, so writing "
                f"{target} could change a file somewhere else; nothing was written. Remove the "
                "link, or keep the entry you have"
            )
        current = current.parent


#: Whether this host can open a folder relative to another one, never through a link, and make,
#: replace and remove names relative to it (POSIX). Without it the entry is written by path.
#: ``os.supports_dir_fd`` lists ``os.rename`` for the call ``os.replace`` makes too.
ENTRY_FOLDER_HANDLES = (hasattr(os, "O_DIRECTORY") and hasattr(os, "O_NOFOLLOW")
                        and {os.open, os.mkdir, os.rename, os.unlink, os.stat} <= os.supports_dir_fd)


def _open_entry_folder(base: Path, folder: Path) -> int:
    """Open ``folder`` under ``base`` one name at a time, making the folders that are missing.

    Each name is opened relative to the folder opened before it and never through a link, so a
    folder swapped for a link after ``_refuse_entry_links`` looked at it is refused, not
    followed (#4348). ``base`` itself is opened as it is, a link included, as the check allows.
    """
    cloexec = getattr(os, "O_CLOEXEC", 0)
    base.mkdir(parents=True, exist_ok=True)
    handle = os.open(base, os.O_RDONLY | os.O_DIRECTORY | cloexec)
    try:
        for name in folder.relative_to(base).parts:
            with contextlib.suppress(FileExistsError):
                os.mkdir(name, dir_fd=handle)
            try:
                child = os.open(name, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | cloexec, dir_fd=handle)
            except OSError:
                if stat.S_ISLNK(os.stat(name, dir_fd=handle, follow_symlinks=False).st_mode):
                    raise InstallError(
                        f"INSTALL_DESKTOP_ENTRY_LINK: a folder on the way to {folder} became a "
                        f"symbolic link ({name}) while the entry was being written; nothing was "
                        "written. Remove the link and try again"
                    ) from None
                raise
            os.close(handle)
            handle = child
    except BaseException:
        os.close(handle)
        raise
    return handle


def _write_entry_file(base: Path, target: Path, data: bytes) -> None:
    """Write ``target`` whole or not at all, never through a link.

    The bytes go to a new file in the same folder, which then takes the target's name:
    a reader sees the old file or the new one, and a link that appears at the name in
    between is replaced as a name, not followed. Where the host allows it, the folder is
    opened once and the file is made and renamed in that open folder, so the folder that was
    checked is the folder that is written (#4348); elsewhere the steps go by path.
    """
    _refuse_entry_links(base, target)
    if not ENTRY_FOLDER_HANDLES:
        target.parent.mkdir(parents=True, exist_ok=True)
        handle, name = tempfile.mkstemp(prefix=f".{target.name}.", suffix=".tmp", dir=target.parent)
        try:
            with os.fdopen(handle, "wb") as stream:
                stream.write(data)
            os.chmod(name, 0o644)
            os.replace(name, target)
        except BaseException:
            with contextlib.suppress(OSError):
                os.unlink(name)
            raise
        return
    folder = _open_entry_folder(base, target.parent)
    try:
        temporary = f".{target.name}.{secrets.token_hex(8)}.tmp"
        handle = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW
                         | getattr(os, "O_CLOEXEC", 0), 0o600, dir_fd=folder)
        try:
            with os.fdopen(handle, "wb") as stream:
                stream.write(data)
                os.fchmod(stream.fileno(), 0o644)
            os.replace(temporary, target.name, src_dir_fd=folder, dst_dir_fd=folder)
        except BaseException:
            with contextlib.suppress(OSError):
                os.unlink(temporary, dir_fd=folder)
            raise
    finally:
        os.close(folder)


def _in_this_bin(program: Path, dest: Path) -> bool:
    """Whether ``program`` is a file of ``dest/bin``, which is what makes a shortcut or an entry this
    copy's. The file's name doesn't count: a player can have any (#5962)."""
    return os.path.normcase(os.path.realpath(program.parent)) == os.path.normcase(os.path.realpath(dest / "bin"))


def check_desktop_entry(dest: Path, arguments: str, player_name: str) -> None:
    """Refuse everything :func:`write_desktop_entry` would refuse, and change nothing.

    The existing entry is replaced only when it starts this copy, or when this tool wrote it for a
    copy that is gone, as after its folder was moved.
    """
    dest = dest.resolve()
    data = xdg_data_home()
    entry, icon = desktop_entry_paths()
    check_desktop_entry_values(**{"install folder": str(dest), "player name": player_name,
                                  "player arguments": arguments, "data folder": str(data)})
    check_desktop_entry_command(**{"install folder": str(dest), "player name": player_name})
    _refuse_entry_links(data, entry)
    _refuse_entry_links(data, icon)
    if not entry.exists():
        return
    current = desktop_entry_player(entry)
    if current is not None and _in_this_bin(current, dest):
        return
    # Every release of this tool wrote the player's folder as Path. Without it the entry is the user's own, and
    # the advice to remove another copy's entry would delete it.
    if current is None or _desktop_entry_value(entry, "Path") != str(current.parent):
        raise InstallError(
            f"INSTALL_DESKTOP_ENTRY_NOT_OURS: {entry} is a menu entry this tool did not write. "
            "Nothing was changed. Move or rename that file, then try again"
        )
    if current.is_file():
        raise InstallError(
            f"INSTALL_DESKTOP_ENTRY_OTHER_COPY: {entry} starts {current}, another copy that is "
            "still there; remove that copy's entry first (--remove-desktop-entry with its folder "
            "as --dest)"
        )


def write_desktop_entry(dest: Path, arguments: str = DEFAULT_ARGUMENTS,
                        player_name: str = "nakagawa_player") -> list[Path]:
    """Write the per-user application entry and its 256 px icon; return both paths."""
    dest = dest.resolve()
    data = xdg_data_home()
    entry, icon = desktop_entry_paths()
    player = dest / "bin" / player_name
    # Every refusal before either write, so a refused icon leaves no new entry behind.
    check_desktop_entry(dest, arguments, player_name)
    command = _exec_quote(str(player)) + (f" {arguments.strip()}" if arguments.strip() else "")
    lines = [
        "[Desktop Entry]",
        "Type=Application",
        f"Name={_entry_string(APP_NAME)}",
        f"Comment={_entry_string(APP_NAME + ' player')}",
        f"Exec={_entry_string(command)}",
        f"TryExec={_entry_string(str(player))}",
        f"Path={_entry_string(str(dest / 'bin'))}",
        f"Icon={_entry_string(str(icon))}",
        f"StartupWMClass={_entry_string(APP_DESKTOP_ID)}",
        "Terminal=false",
        "Categories=Game;",
        "",
    ]
    _write_entry_file(data, icon, make_app_icon.png_image(app_icon(), 256))
    _write_entry_file(data, entry, "\n".join(lines).encode("utf-8"))
    return [entry, icon]


def _entry_string_value(raw: str) -> str:
    r"""Read back one desktop entry value of type string: ``\\`` is a backslash, ``\s`` a space,
    ``\t`` a tab; the spaces around the value are not part of it."""
    raw = raw.strip(" ")
    out, index = [], 0
    while index < len(raw):
        char = raw[index]
        if char == "\\" and index + 1 < len(raw) and raw[index + 1] in "\\st":
            index += 1
            char = {"\\": "\\", "s": " ", "t": "\t"}[raw[index]]
        out.append(char)
        index += 1
    return "".join(out)


def _desktop_entry_value(entry: Path, key: str) -> str | None:
    """The first ``key`` of an entry, read back through its escapes, or None without one."""
    try:
        lines = entry.read_text(encoding="utf-8").split("\n")
    except (OSError, UnicodeDecodeError):
        return None
    for line in lines:
        if line.startswith(f"{key}="):
            return _entry_string_value(line.removeprefix(f"{key}="))
    return None


def desktop_entry_player(entry: Path) -> Path | None:
    """The player file a written entry starts (its ``TryExec``), or None when it names none.

    This tool writes the whole path. A name without a folder is looked up in ``$PATH``, so an entry
    that has one is somebody else's (#5962)."""
    value = _desktop_entry_value(entry, "TryExec")
    return Path(value) if value and Path(value).is_absolute() else None


def desktop_entry_paths() -> tuple[Path, Path]:
    """Where the per-user application entry and its icon live."""
    data = xdg_data_home()
    return (data / "applications" / DESKTOP_ENTRY_NAME,
            data / "icons" / "hicolor" / "256x256" / "apps" / DESKTOP_ICON_NAME)


def add_desktop_entry(dest: Path, arguments: str = DEFAULT_ARGUMENTS,
                      player_name: str = "nakagawa_player") -> list[Path]:
    """Write the application entry for an install that already exists; return its two paths (#4054).

    ``dest`` is a folder that holds ``bin/<player_name>``: an unpacked release archive, or an
    install staged earlier. Nothing is staged and Git is not used, so this works from the
    archive's own ``source/tools``. The entry of another copy whose player still exists is
    never taken over (``INSTALL_DESKTOP_ENTRY_OTHER_COPY``); one whose player is gone, as
    after the folder was moved, is replaced. An install with a marker records the entry, so
    ``--uninstall`` removes it.
    """
    dest = dest.resolve()
    player = dest / "bin" / player_name
    if not player.is_file():
        raise InstallError(
            f"INSTALL_PLAYER_MISSING: {player} was not found; --dest names the folder that "
            "holds bin/, such as the unpacked release archive"
        )
    paths = write_desktop_entry(dest, arguments, player_name)
    if (dest / MARKER).is_file():
        record_integration(dest, paths)
    return paths


def remove_desktop_entry(dest: Path) -> list[Path]:
    """Remove the application entry and icon that start ``dest``'s player; return what was removed.

    No entry is nothing to do. An entry that starts a player outside ``dest/bin`` belongs to
    another copy and is refused (``INSTALL_DESKTOP_ENTRY_NOT_THIS_COPY``). An install with a
    marker forgets the two paths.
    """
    dest = dest.resolve()
    entry, icon = desktop_entry_paths()
    if not entry.is_file() and not entry.is_symlink():
        return []
    data = xdg_data_home()
    for path in (entry, icon):
        # A link at a folder on the way would remove a file somewhere else. A link at the
        # name itself is only ever unlinked, which leaves its target alone.
        _refuse_entry_links(data, path.parent)
    current = desktop_entry_player(entry)
    if current is None or current.parent != dest / "bin":
        raise InstallError(
            f"INSTALL_DESKTOP_ENTRY_NOT_THIS_COPY: {entry} starts "
            f"{current if current is not None else 'no player this tool can read'}, not a player in "
            f"{dest / 'bin'}; nothing was removed"
        )
    removed = []
    for path in (entry, icon):
        if path.is_file() or path.is_symlink():
            path.unlink()
            removed.append(path)
    marker = dest / MARKER
    if marker.is_file():
        try:
            record = json.loads(marker.read_text(encoding="utf-8"))
        except ValueError:
            record = None
        if isinstance(record, dict) and isinstance(record.get("integration"), list):
            gone = {str(entry), str(icon)}
            record["integration"] = [item for item in record["integration"] if str(item) not in gone]
            _write_marker(dest, record)
    return removed


def check_recorded_desktop_entry(dest: Path, player_name: str) -> None:
    """Refuse a restage that would leave this install's own entry starting a removed file (#3921).

    Staging replaces ``bin/``. When the install recorded a desktop entry and the new player has
    another file name, the entry would keep an ``Exec`` and ``TryExec`` of a file that is gone
    while the install reports success. ``INSTALL_DESKTOP_ENTRY_STALE`` says to pass the shortcut
    flag, which rewrites the entry for the new name.
    """
    dest = dest.resolve()
    entry, _icon = desktop_entry_paths()
    if str(entry) not in _recorded_integration(dest) or not entry.is_file():
        return
    current = desktop_entry_player(entry)
    player = dest / "bin" / player_name
    if current is not None and current.parent == dest / "bin" and current != player:
        raise InstallError(
            f"INSTALL_DESKTOP_ENTRY_STALE: this install's desktop entry {entry} starts {current}, "
            f"and staging {player_name} would remove that file; run the same command with "
            "--desktop-shortcut so the entry is rewritten"
        )


#: PowerShell writes redirected output in the console's OEM code page, which neither Python's
#: ANSI page nor UTF-8 decodes: a user folder with an accented letter came back garbled.
#: Every script here first switches its output to UTF-8, the encoding it is then read in.
_UTF8_OUTPUT = "[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "


def _run_powershell(script: str, code: str, env=None) -> subprocess.CompletedProcess[str]:
    """Run one PowerShell script with UTF-8 output; its stdout and stderr come back as text.

    The bytes are decoded here, not by ``subprocess``: on Windows its reader thread swallows a
    decoding error and leaves the output ``None``. Output that is not UTF-8 raises ``code``."""
    result = subprocess.run(
        [powershell_exe(), "-NoProfile", "-NonInteractive", "-Command", _UTF8_OUTPUT + script],
        capture_output=True, env=powershell_env(env), check=False)
    try:
        stdout = result.stdout.decode("utf-8")
        stderr = result.stderr.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise InstallError(f"{code}: PowerShell's output is not UTF-8 ({exc})") from exc
    return subprocess.CompletedProcess(result.args, result.returncode, stdout, stderr)


def _special_folder(name: str, code: str) -> Path:
    result = _run_powershell(f"[Environment]::GetFolderPath('{name}')", code)
    folder = result.stdout.strip()
    if result.returncode != 0 or not folder:
        raise InstallError(f"{code}: Windows did not report a {name} folder")
    return Path(folder)


def desktop_folder() -> Path:
    """The signed-in user's Desktop folder, wherever Windows has redirected it."""
    return _special_folder("Desktop", "INSTALL_DESKTOP_UNKNOWN")


def start_menu_folder() -> Path:
    """The signed-in user's Start menu Programs folder, where a shortcut shows in Start."""
    return _special_folder("Programs", "INSTALL_START_MENU_UNKNOWN")


# WScript.Shell cannot set a shortcut's AppUserModelID, so the shortcut's property store
# (System.AppUserModel.ID, PKEY {9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3},5) is written through
# SHGetPropertyStoreFromParsingName. Each PowerShell process that writes or reads a shortcut's
# AppUserModelID compiles it again (Add-Type).
_APP_ID_CSHARP = r"""
using System;
using System.Runtime.InteropServices;
public static class NkShortcutAppId {
    [StructLayout(LayoutKind.Sequential, Pack = 4)]
    public struct PropertyKey { public Guid fmtid; public uint pid; }
    [StructLayout(LayoutKind.Explicit, Size = 24)]
    public struct PropVariant { [FieldOffset(0)] public ushort vt; [FieldOffset(8)] public IntPtr p; }
    [ComImport, Guid("886D8EEB-8CF2-4446-8D02-CDBA1DBDCF99"),
     InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface IPropertyStore {
        void GetCount(out uint count);
        void GetAt(uint index, out PropertyKey key);
        void GetValue(ref PropertyKey key, out PropVariant value);
        void SetValue(ref PropertyKey key, ref PropVariant value);
        void Commit();
    }
    [DllImport("shell32.dll", CharSet = CharSet.Unicode, PreserveSig = false)]
    static extern void SHGetPropertyStoreFromParsingName(string path, IntPtr bindContext,
        int flags, ref Guid iid, out IPropertyStore store);
    [DllImport("ole32.dll", PreserveSig = false)]
    static extern void PropVariantClear(ref PropVariant value);
    const ushort VT_LPWSTR = 31;
    static PropertyKey AppIdKey() {
        PropertyKey key;
        key.fmtid = new Guid("9F4C2855-9F79-4B39-A8D0-E1D42DE1D5F3");
        key.pid = 5;
        return key;
    }
    static IPropertyStore Open(string path, int flags) {
        Guid iid = typeof(IPropertyStore).GUID;
        IPropertyStore store;
        SHGetPropertyStoreFromParsingName(path, IntPtr.Zero, flags, ref iid, out store);
        return store;
    }
    public static void Set(string path, string id) {
        IPropertyStore store = Open(path, 2);  // GPS_READWRITE
        try {
            PropertyKey key = AppIdKey();
            PropVariant value = new PropVariant();
            value.vt = VT_LPWSTR;
            value.p = Marshal.StringToCoTaskMemUni(id);
            try { store.SetValue(ref key, ref value); store.Commit(); }
            finally { Marshal.FreeCoTaskMem(value.p); }
        } finally { Marshal.ReleaseComObject(store); }
    }
    public static string Get(string path) {
        IPropertyStore store = Open(path, 0);  // GPS_DEFAULT
        try {
            PropertyKey key = AppIdKey();
            PropVariant value;
            store.GetValue(ref key, out value);
            try { return value.vt == VT_LPWSTR ? Marshal.PtrToStringUni(value.p) : ""; }
            finally { PropVariantClear(ref value); }
        } finally { Marshal.ReleaseComObject(store); }
    }
}
"""

_SHORTCUT_SCRIPT = (
    "$ErrorActionPreference = 'Stop'; "
    "$s = (New-Object -ComObject WScript.Shell).CreateShortcut($env:NK_LNK); "
    "$s.TargetPath = $env:NK_TARGET; $s.Arguments = $env:NK_ARGS; "
    "$s.WorkingDirectory = $env:NK_WORKDIR; $s.IconLocation = $env:NK_ICON + ',0'; "
    "$s.Description = $env:NK_SHORTCUT_DESCRIPTION; $s.Save(); "
    "Add-Type -TypeDefinition $env:NK_APP_ID_CS; "
    "[NkShortcutAppId]::Set($env:NK_LNK, $env:NK_APP_ID)"
)

_READ_APP_ID_SCRIPT = (
    "$ErrorActionPreference = 'Stop'; "
    "Add-Type -TypeDefinition $env:NK_APP_ID_CS; "
    "[NkShortcutAppId]::Get($env:NK_LNK)"
)


def _shell_path(path: Path) -> str:
    """A path as the Windows shell parses it. MSYS2's Python joins with '/', and
    SHGetPropertyStoreFromParsingName refuses those (E_INVALIDARG)."""
    return str(path).replace("/", "\\")


def read_shortcut_app_id(shortcut: Path) -> str:
    """The AppUserModelID a .lnk carries, or "" when it has none (Windows only)."""
    if not IS_WINDOWS:
        raise InstallError("INSTALL_SHORTCUT_UNSUPPORTED: shortcuts are read on Windows only")
    environment = {**os.environ, "NK_LNK": _shell_path(shortcut), "NK_APP_ID_CS": _APP_ID_CSHARP}
    result = _run_powershell(_READ_APP_ID_SCRIPT, "INSTALL_SHORTCUT_UNREADABLE", environment)
    if result.returncode != 0:
        raise InstallError(
            f"INSTALL_SHORTCUT_UNREADABLE: {shortcut}: {result.stderr.strip()}")
    return result.stdout.strip()


_READ_TARGET_SCRIPT = (
    "$ErrorActionPreference = 'Stop'; "
    "(New-Object -ComObject WScript.Shell).CreateShortcut($env:NK_LNK).TargetPath"
)


def read_shortcut_target(shortcut: Path) -> str:
    """The program a .lnk starts, or "" when it cannot be read (Windows only)."""
    if not IS_WINDOWS:
        raise InstallError("INSTALL_SHORTCUT_UNSUPPORTED: shortcuts are read on Windows only")
    result = _run_powershell(_READ_TARGET_SCRIPT, "INSTALL_SHORTCUT_UNREADABLE",
                             {**os.environ, "NK_LNK": _shell_path(shortcut)})
    return result.stdout.strip() if result.returncode == 0 else ""


def _check_shortcut_not_another_copys(shortcut: Path, dest: Path) -> None:
    """Refuse to replace the shortcut of a different, existing copy (the Windows installer writes the same
    name with the same taskbar identity, so replacing it would break that copy's shortcut). One that cannot be
    read may be the user's own and is refused too (#5962). The same copy's, and a stale shortcut whose program
    is gone, are replaced."""
    if not shortcut.is_file():
        return
    target = read_shortcut_target(shortcut)
    if not target:
        raise InstallError(
            f"INSTALL_SHORTCUT_UNREADABLE: could not read what {shortcut} starts. Nothing was changed. "
            "Move or rename that file, then try again")
    existing = Path(target)
    if existing.is_file() and not _in_this_bin(existing, dest):
        raise InstallError(
            f"INSTALL_SHORTCUT_OTHER_COPY: {shortcut} already starts another copy of {APP_PROSE_NAME} ({existing}); "
            "writing it here would replace that copy's shortcut. Uninstall or delete that copy and its "
            "shortcut first, or choose another shortcut with --shortcut")


def check_recorded_shortcuts(dest: Path, player_name: str, rewritten: list[Path]) -> None:
    """:func:`check_recorded_desktop_entry` for Windows: refuse a restage that would leave a recorded
    shortcut starting a removed file. ``rewritten`` are the shortcuts this run writes anew."""
    dest = dest.resolve()
    for shortcut in map(Path, _recorded_integration(dest)):
        if shortcut in rewritten or shortcut.suffix.lower() != ".lnk" or not shortcut.is_file():
            continue
        target = read_shortcut_target(shortcut)
        current = Path(target)
        if (target and current.is_file() and _in_this_bin(current, dest)
                and os.path.normcase(current.name) != os.path.normcase(player_name)):
            raise InstallError(
                f"INSTALL_SHORTCUT_STALE: {shortcut} starts {current}, and staging {player_name} would "
                "remove that file. Delete the shortcut, or run the same command with the option that "
                "writes it (--desktop-shortcut, --start-menu-shortcut or --shortcut)")


def shortcut_values(shortcut: Path, dest: Path, arguments: str, player_name: str) -> dict[str, str]:
    """What ``_SHORTCUT_SCRIPT`` writes into the .lnk, as its environment variables."""
    return {
        "NK_LNK": _shell_path(shortcut),
        "NK_TARGET": str(dest / "bin" / player_name),
        "NK_ARGS": arguments,
        "NK_WORKDIR": str(dest / "bin"),
        "NK_ICON": str(dest / "nakagawa.ico"),
        "NK_APP_ID": APP_USER_MODEL_ID,
        "NK_SHORTCUT_DESCRIPTION": APP_NAME,
        "NK_APP_ID_CS": _APP_ID_CSHARP,
    }


def write_shortcut(shortcut: Path, dest: Path, arguments: str = DEFAULT_ARGUMENTS,
                   player_name: str = "nakagawa_player.exe") -> None:
    """Write a .lnk that starts bin/<player_name> the way Explorer does, with the
    player's AppUserModelID. Refuses to replace another copy's shortcut."""
    if not IS_WINDOWS:
        raise InstallError("INSTALL_SHORTCUT_UNSUPPORTED: shortcuts are written on Windows only")
    dest = dest.resolve()
    _check_shortcut_not_another_copys(shortcut, dest)
    environment = {**os.environ, **shortcut_values(shortcut, dest, arguments, player_name)}
    result = _run_powershell(_SHORTCUT_SCRIPT, "INSTALL_SHORTCUT_FAILED", environment)
    if result.returncode != 0 or not shortcut.is_file():
        raise InstallError(
            f"INSTALL_SHORTCUT_FAILED: {shortcut} was not written: {result.stderr.strip()}")


# ---- Reproducible portable ZIP (#324) --------------------------------------

SUMS_NAME = "SHA256SUMS.txt"
RUNTIME_MANIFEST_PATH = f"bin/{stage_runtime_dlls.RUNTIME_MANIFEST_NAME}"
#: The earliest and latest times a ZIP (MS-DOS) timestamp can hold, in UTC.
ZIP_EPOCH_MIN = 315532800        # 1980-01-01T00:00:00Z
ZIP_EPOCH_MAX = 4354819198       # 2107-12-31T23:59:58Z
ZIP_FILE_MODE = 0o100644
ZIP_DIR_MODE = 0o040755
ZIP_COMPRESS_LEVEL = 9
_MSDOS_DIRECTORY = 0x10
#: The Linux archive (#306): its suffix, entry modes and gzip level.
TAR_SUFFIX = ".tar.gz"
TAR_DIR_MODE = 0o755
TAR_EXEC_MODE = 0o755
TAR_FILE_MODE = 0o644
TAR_COMPRESS_LEVEL = 9


def resolve_source_date_epoch(explicit: str | None = None, *, repo: Path = ROOT,
                              revision: str = "HEAD", env=None) -> int:
    """The archive time: ``explicit``, else ``$SOURCE_DATE_EPOCH``, else the commit's time.

    The value is a decimal Unix time (reproducible-builds.org); anything else is
    refused rather than replaced by the clock.
    """
    environ = os.environ if env is None else env
    value = explicit if explicit is not None else environ.get("SOURCE_DATE_EPOCH", "")
    origin = "--source-date-epoch" if explicit is not None else "SOURCE_DATE_EPOCH"
    if not value:
        value = _git(repo, "log", "-1", "--format=%ct", f"{revision}^{{commit}}")
        origin = f"the commit time of {revision}"
    value = value.strip()
    if not value.isdigit() or not value.isascii():
        raise InstallError(f"PORTABLE_EPOCH_INVALID: {origin} is not a decimal Unix time: {value!r}")
    return int(value)


def _zip_date_time(epoch: int) -> tuple[int, int, int, int, int, int]:
    return time.gmtime(min(max(epoch, ZIP_EPOCH_MIN), ZIP_EPOCH_MAX))[:6]


def _check_entry_name(relative: str) -> str:
    path = PurePosixPath(relative)
    if (not relative or path.is_absolute() or any(part in ("", ".", "..") for part in path.parts)
            or "\\" in relative or ":" in relative or "\0" in relative):
        raise InstallError(f"PORTABLE_STAGE_NAME_INVALID: {relative!r} cannot be a ZIP entry name")
    return relative


def _stage_tree(stage: Path) -> tuple[list[tuple[str, Path]], list[str]]:
    """Regular files and empty folders under ``stage``, by relative POSIX name.

    A symbolic link or junction anywhere in the stage is refused: a ZIP made on
    Windows cannot carry one, and following it would package bytes from outside.
    """
    files: list[tuple[str, Path]] = []
    empty: list[str] = []
    pending = [(stage, "")]
    while pending:
        folder, prefix = pending.pop()
        children = 0
        with os.scandir(folder) as entries:
            for entry in entries:
                children += 1
                relative = _check_entry_name(prefix + entry.name)
                if entry.name == ".git":
                    raise InstallError(
                        f"PORTABLE_STAGE_GIT_METADATA: {relative} is Git metadata, which differs on every "
                        "export (commit time, index timestamps); delete it from the stage before archiving")
                path = Path(entry.path)
                if entry.is_symlink() or path.is_junction():
                    raise InstallError(f"PORTABLE_STAGE_LINK: {relative} is a link; stage real files")
                if entry.is_dir(follow_symlinks=False):
                    pending.append((path, relative + "/"))
                elif entry.is_file(follow_symlinks=False):
                    files.append((relative, path))
                else:
                    raise InstallError(f"PORTABLE_STAGE_SPECIAL_FILE: {relative} is not a regular file")
        if children == 0 and prefix:
            empty.append(prefix)
    order = lambda name: name.encode("utf-8")  # noqa: E731 - one ordinal byte order everywhere
    return sorted(files, key=lambda item: order(item[0])), sorted(empty, key=order)


#: The file that says a stage carries the build tools, so its ZIP holds them and the source tree packed (#4266).
BUNDLE_INVENTORY = "prereqs/bundle-inventory.txt"
#: What the player itself reads in the two folders before a build unpacks them: the library's enhancements, and the
#: tool list and licence texts the Third-party notices page shows. The documentation is for a reader to open, and so is
#: every licence text of the source tree; prereqs/notices/ has those of the build tools.
_UNPACKED_FOLDERS = ("source/docs/", "source/assets/enhancements/", "source/third_party/licenses/", "prereqs/notices/")
_UNPACKED_FILES = ("source/assets/prereq_manifest.json", "prereqs/installed.json")
_LICENCE_TEXT = re.compile(r"source/(?:.*[/.-])?(?:copying|licen[cs]e|notice|copyright|ofl)(?:\.(?:txt|md))?", re.IGNORECASE)
_PAGE_SUFFIXES = (".md", ".html")


def files_outside_the_packs(stage: Path, names: Iterable[str]) -> set[str]:
    """Which of a layout's files stay unpacked in its Windows ZIP (#4266).

    Everything but ``source/`` and ``prereqs/``, what the player reads there itself, the licence texts, and each file a
    page that stays out links, as well as the files directly in a folder it links: no link of a page a reader can open
    leads nowhere.
    """
    names = set(names)
    packs = tuple(publish_audit.ARTIFACT_PACKS.values())
    outside = {name for name in names if not name.startswith(packs) or name.startswith(_UNPACKED_FOLDERS)
               or name in _UNPACKED_FILES or _LICENCE_TEXT.fullmatch(name)}
    # The notices are other projects' pages: they stay whole, and what they link is their own.
    pages = [name for name in outside if name.endswith(_PAGE_SUFFIXES) and not name.startswith("prereqs/")]
    while pages:
        for target in lint_docs.linked_files(stage / pages.pop()):
            if not target.is_relative_to(stage):
                continue
            linked = target.relative_to(stage).as_posix()
            added = ({linked} if linked in names else {name for name in names if name.rpartition("/")[0] == linked}) - outside
            outside |= added
            pages += [name for name in added if name.endswith(_PAGE_SUFFIXES)]
    return outside


def _packed_zip(files: Sequence[tuple[str, Path]], date_time) -> bytes:
    """A ZIP of ``files`` under their names, with the entry form of the release ZIP."""
    packed = io.BytesIO()
    with zipfile.ZipFile(packed, "w") as archive:
        for name, path in files:
            archive.writestr(_zip_info(name, date_time, directory=False), path.read_bytes())
    return packed.getvalue()


def _packed_contents(stage: Path, files: Sequence[tuple[str, Path]], date_time) -> dict[str, Path | bytes]:
    """What the ZIP of a stage that carries the build tools holds (#4266): the files that stay outside, the two
    archives with the others, the unpack list, and a ``SHA256SUMS.txt`` over all of these."""
    pins = {name: publish_audit.ArtifactPin("", path.stat().st_size, sha256_file(path)) for name, path in files
            if name != SUMS_NAME}
    outside = files_outside_the_packs(stage, pins)
    own = {pack: _packed_zip([(name, path) for name, path in files if name.startswith(folder) and name not in outside],
                             date_time)
           for pack, folder in publish_audit.ARTIFACT_PACKS.items()}
    own[publish_audit.ARTIFACT_UNPACK_LIST] = publish_audit.artifact_unpack_list(
        pins, source_build_identity(stage / "source"))
    held = {name: pins[name] for name in outside}
    held.update((name, publish_audit.artifact_pin(name, data)) for name, data in own.items())
    own[SUMS_NAME] = publish_audit.artifact_sums(held)
    return {name: path for name, path in files if name in outside} | own


def write_sha256sums(stage: Path) -> int:
    """Rewrite ``SHA256SUMS.txt`` over every other file in ordinal path order; return the count."""
    files, _ = _stage_tree(stage)
    lines = [f"{sha256_file(path)}  {relative}\n" for relative, path in files if relative != SUMS_NAME]
    (stage / SUMS_NAME).write_bytes("".join(lines).encode("utf-8"))
    return len(lines)


def _zip_info(name: str, date_time, *, directory: bool, size: int = 0) -> zipfile.ZipInfo:
    info = zipfile.ZipInfo(name, date_time)
    info.create_system = 3
    if directory:
        info.external_attr = (ZIP_DIR_MODE << 16) | _MSDOS_DIRECTORY
        info.compress_type = zipfile.ZIP_STORED
    else:
        info.external_attr = ZIP_FILE_MODE << 16
        info.compress_type = zipfile.ZIP_DEFLATED
        info.compress_level = ZIP_COMPRESS_LEVEL
        # Known before the write, so the Zip64 decision depends on the size alone.
        info.file_size = size
    return info


# ---- Original game bytes in a finished package (#3907) ----------------------

#: A package file that shares a run of this many identical bytes with an original input is refused.
ORIGINAL_RUN_BYTES = 64
#: The unit both sides are compared in. Any 64-byte run holds a whole 32-byte block of the package
#: file at a multiple of 32, wherever the run starts in either file, so no alignment hides one.
_ORIGINAL_BLOCK = ORIGINAL_RUN_BYTES // 2
#: Data of few byte values has no 64 telling bytes in a row, so a long shared stretch is judged as a
#: whole. A stretch of ``ORIGINAL_LONG_RUN_BYTES`` holds this window, whole, on one side or the other
#: of every block in it.
ORIGINAL_LONG_RUN_BYTES = 1024
_ORIGINAL_LONG_WINDOW = ORIGINAL_LONG_RUN_BYTES // 2
#: What such a stretch must still need after deflate, its plain parts (``_is_regular``) left out.
_ORIGINAL_LONG_DEFLATED = 128
#: Pictures and maps of flat areas are plain nearly everywhere, and what they say is where each area
#: ends. Wider windows beside a block join such data across its flat parts. What no other rule reports
#: of a file is then judged together: this many bytes, whose outline needs this many after deflate.
_ORIGINAL_WINDOWS = (_ORIGINAL_LONG_WINDOW, 8 * _ORIGINAL_LONG_WINDOW, 64 * _ORIGINAL_LONG_WINDOW)
_ORIGINAL_TOGETHER_BYTES = 4096
_ORIGINAL_TOGETHER_DEFLATED = 400
#: How much of the package is indexed at a time (about 2 GB of memory at the peak, more when
#: most of it is masks or pictures of few values), and how much of an original is compared with that
#: index in one step.
_ORIGINAL_BATCH_BYTES = 256 << 20
_ORIGINAL_STEP_BYTES = 1 << 20
#: How many shared blocks of the package are compared byte by byte at a time (4 MB of it, about 1 GB
#: of memory). The scan stops after a group that holds original bytes, so a package full of them
#: is refused without the memory or the time to list them all.
_ORIGINAL_GROUP_BLOCKS = 1 << 17
#: A compressed disc image shares no run with what it holds, so scanning one would prove nothing.
_COMPRESSED_DISC_MAGIC = (b"CISO", b"ZISO", b"JISO", b"DAX\0", b"MComprHD")
_COMPRESSED_FILE_MAGIC = (b"PK\x03\x04", b"7z\xbc\xaf\x27\x1c", b"Rar!", b"\x1f\x8b", b"\xfd7zXZ", b"\x28\xb5\x2f\xfd")
#: An encrypted module, and the outer header some disc libraries carry in front of one.
_ENCRYPTED_MODULE_MAGIC = (b"~PSP", b"~SCE")
_ELF_MAGIC = b"\x7fELF"


def _scaled_pi(bits: int) -> int:
    """pi * 2**bits, rounded down, by Machin's formula."""
    def arctan_inverse(value: int) -> int:
        term = total = (1 << (bits + 32)) // value
        for divisor in itertools.count(3, 2):
            term //= -value * value
            if term in (0, -1):
                return total
            total += term // divisor
        raise AssertionError("unreachable")
    return 4 * (4 * arctan_inverse(5) - arctan_inverse(239)) >> 32


def _prime_root_fractions(count: int, bits: int) -> list[int]:
    """The first ``bits`` bits of the fractions of the cube roots of the first ``count`` primes."""
    primes: list[int] = []
    for number in itertools.count(2):
        if len(primes) == count:
            break
        if all(number % prime for prime in primes):
            primes.append(number)
    words = []
    for prime in primes:
        root, scaled = 0, prime << (3 * bits)  # the cube root of prime * 2**(3 * bits), rounded down
        for bit in reversed(range(bits + 4)):
            if (root | 1 << bit) ** 3 <= scaled:
                root |= 1 << bit
        words.append(root & ((1 << bits) - 1))
    return words


def _reversed_bits(value: int, bits: int) -> int:
    return sum((value >> bit & 1) << (bits - 1 - bit) for bit in range(bits))


def _deflate_tables() -> dict[str, bytes]:
    """The tables of RFC 1951 that the scan has reported, in the form in which zlib keeps them."""
    length_extra = [0] * 8 + [extra for extra in range(1, 6) for _ in range(4)] + [0]
    length_base = [3 + sum(1 << extra for extra in length_extra[:code]) for code in range(28)] + [258]
    distance_extra = [0] * 4 + [extra for extra in range(1, 14) for _ in range(2)]
    distance_base = [1 + sum(1 << extra for extra in distance_extra[:code]) for code in range(30)]
    # Section 3.2.6: the fixed code of every literal and length, as (bits, first code) of its range.
    fixed = [(bits, first + symbol - start) for start, end, bits, first in (
        (0, 144, 8, 0x30), (144, 256, 9, 0x190), (256, 280, 7, 0), (280, 288, 8, 0xC0)) for symbol in range(start, end)]
    # inffixed.h: what the next 9 (5) bits decode to, as operation, code bits and value.
    literals = [(0, symbol) for symbol in range(256)] + [(96, 0)]
    literals += [(16 + extra, base) for extra, base in zip(length_extra, length_base, strict=True)] + [(64, 0)] * 2
    lengths = [b""] * 512
    for (bits, code), (operation, value) in zip(fixed, literals, strict=True):
        for index in range(_reversed_bits(code, bits), 512, 1 << bits):
            lengths[index] = struct.pack("<BBH", operation, bits, value)
    distances = [(16 + extra, base) for extra, base in zip(distance_extra, distance_base, strict=True)] + [(64, 0)] * 2
    decoded = [struct.pack("<BBH", distances[code][0], 5, distances[code][1])
               for code in (_reversed_bits(index, 5) for index in range(32))]
    return {
        "RFC 1951, inflate's fixed literal and length table (zlib's inffixed.h, lenfix)": b"".join(lengths),
        "RFC 1951, inflate's fixed distance table (zlib's inffixed.h, distfix)": b"".join(decoded),
        "RFC 1951, deflate's fixed literal and length codes (zlib's trees.h, static_ltree)":
            b"".join(struct.pack("<2H", _reversed_bits(code, bits), bits) for bits, code in fixed),
        "RFC 1951, deflate's fixed distance codes (zlib's trees.h, static_dtree)":
            b"".join(struct.pack("<2H", _reversed_bits(code, 5), 5) for code in range(30)),
        "RFC 1951, length bases (zlib's inftrees.c, lbase)": struct.pack("<31H", *length_base, 0, 0),
        "RFC 1951, distance bases (zlib's inftrees.c, dbase)": struct.pack("<32H", *distance_base, 0, 0),
    }


def _aes_tables() -> dict[str, bytes]:
    """The tables of AES's public C implementation (rijndael-alg-fst.c, kept in OpenBSD's rijndael.c), as a
    little-endian machine holds them, computed from FIPS 197."""

    def times(left: int, right: int) -> int:  # section 4.2, multiplication of two bytes
        product = 0
        for _bit in range(8):
            product ^= left if right & 1 else 0
            left = left << 1 ^ (0x11B if left & 0x80 else 0)
            right >>= 1
        return product
    powers = [1]  # of 3, which reaches every byte but 0
    while len(powers) < 255:
        powers.append(times(powers[-1], 3))
    inverses = [0] + [powers[-powers.index(value) % 255] for value in range(1, 256)]
    box = []  # section 5.1.1: each bit of the inverse and the four after it, and 0x63
    for inverse in inverses:
        turned = inverse * 0x101
        box.append((turned ^ turned >> 4 ^ turned >> 5 ^ turned >> 6 ^ turned >> 7) & 0xFF ^ 0x63)
    inverse_box = [box.index(value) for value in range(256)]
    tables = {}
    for name, substitute, factors in (("Te", box, (2, 1, 1, 3)), ("Td", inverse_box, (14, 9, 13, 11))):
        columns = [bytes(times(value, factor) for factor in factors) for value in substitute]
        for turn in range(4):
            tables[f"AES {name}{turn} (FIPS 197; rijndael-alg-fst.c)"] = b"".join(
                (column[4 - turn:] + column[:4 - turn])[::-1] for column in columns)
        tables[f"AES {name}4 (FIPS 197; rijndael-alg-fst.c)"] = b"".join(bytes([value] * 4) for value in substitute)
    return tables


def _library_texts() -> dict[str, bytes]:
    """Groups a linker may keep in whole or in part, with four-byte alignment."""

    def laid_out(*texts: str) -> bytes:  # each with its zero byte, the next one at a multiple of four
        return b"".join(text.encode("ascii") + bytes(4 - len(text) % 4) for text in texts)
    traits = "std::char_traits<char>"
    return {
        "messages of the C++ runtime's last handler (GNU libstdc++, vterminate.cc)":
            laid_out("terminate called recursively\n", "terminate called after throwing an instance of '"),
        "short names and full names of the standard strings and streams (GNU libiberty, cp-demangle.c)":
            laid_out("std::string", f"std::basic_string<char, {traits}, std::allocator<char> >",
                     *(text for name in ("istream", "ostream", "iostream")
                       for text in (f"std::{name}", f"std::basic_{name}<char, {traits} >"))),
        "messages of inflate for a damaged block (zlib, inflate.c)":
            laid_out("invalid block type", "invalid stored block lengths", "too many length or distance symbols",
                     "invalid code lengths set", "invalid bit length repeat"),
    }


def _public_tables() -> dict[str, bytes]:
    """The reviewed exceptions of the original bytes scan, by their public source.

    C runtimes and common libraries carry these tables, so a game and this package can both hold one.
    Each is computed from its definition or written from that source, never copied from a game. Add one only
    when the scan has reported it and a public source defines every byte of it.
    """
    crc = list(range(256))
    for _bit in range(8):
        crc = [value >> 1 ^ (0xEDB88320 if value & 1 else 0) for value in crc]
    slices = [crc]  # slices[k][n] is the CRC of byte n with k zero bytes after it
    for _slice in range(7):
        slices.append([crc[value & 0xFF] ^ value >> 8 for value in slices[-1]])
    forward = [value << 24 for value in range(256)]
    for _bit in range(8):
        forward = [(value << 1 ^ (0x04C11DB7 if value >> 31 else 0)) & 0xFFFFFFFF for value in forward]
    # The diagonals of an 8 by 8 block from the first coefficient to the last, every other one upwards.
    zigzag = sorted(range(64), key=lambda at: (at // 8 + at % 8, at % 8 if (at // 8 + at % 8) % 2 == 0 else at // 8))
    places = [zigzag.index(at) for at in range(64)]
    pi_words = _scaled_pi(32 * 1042) & ((1 << 32 * 1042) - 1)
    two_over_pi = (2 << 3200) // _scaled_pi(1600)  # 2/pi * 2**1600
    half_pi = _scaled_pi(1599)  # pi/2 * 2**1600
    multiples = [n * math.pi / 2 for n in range(1, 33)]
    floats = struct.unpack("<32I", struct.pack("<32f", *multiples))
    doubles = struct.unpack("<64I", struct.pack("<32d", *multiples))
    sections = ("sceStub.text", "lib.ent.top", "lib.ent", "rel.lib.ent", "lib.ent.btm", "lib.stub.top", "lib.stub",
                "rel.lib.stub", "lib.stub.btm", "rodata.sceModuleInfo", "rel.rodata.sceModuleInfo",
                "rodata.sceResident", "rel.rodata.sceResident", "rodata.sceNid", "rodata")
    return {
        "powers of ten, 1e0 to 1e22 (David M. Gay's dtoa.c, tens)":
            struct.pack("<23d", *(float(10 ** power) for power in range(23))),
        "powers of ten in newlib's order (mprec.c, __mprec_tinytens, __mprec_bigtens and __mprec_tens)":
            struct.pack("<35d", *(float(f"1e{power}") for power in (
                -16, -32, -64, -128, -256, 16, 32, 64, 128, 256, *range(25)))),
        "the three constants of dtoa's first estimate, after 1.5 (David M. Gay's dtoa.c)":
            struct.pack("<4d", 1.5, 0.289529654602168, 0.1760912590558, 0.301029995663981),
        **{f"CRC-32, reflected polynomial 0xEDB88320 (ISO 3309, RFC 1952 section 8), {count} zero byte(s) after each":
           struct.pack("<256I", *table) for count, table in enumerate(slices)},
        "CRC-32, polynomial 0x04C11DB7 from the top bit (ISO 13818-1 annex A; bzip2 and Ogg)":
            struct.pack("<256I", *forward),
        "SHA-256 K (FIPS 180-4 section 4.2.2)": struct.pack("<64I", *_prime_root_fractions(64, 32)),
        "SHA-512 K (FIPS 180-4 section 4.2.3)": struct.pack("<80Q", *_prime_root_fractions(80, 64)),
        "Blowfish P and S: the fraction of pi (Schneier 1993)":
            struct.pack("<1042I", *(pi_words >> 32 * (1041 - word) & 0xFFFFFFFF for word in range(1042))),
        "base64 alphabet (RFC 4648 section 4)":
            (string.ascii_uppercase + string.ascii_lowercase + string.digits + "+/").encode("ascii"),
        "the bits of every byte reversed": bytes(_reversed_bits(value, 8) for value in range(256)),
        "masks of 0 to 32 low bits": struct.pack("<33I", *((1 << bits) - 1 for bits in range(33))),
        "zigzag order of an 8 by 8 block (ITU-T T.81 figure A.6)": bytes(zigzag),
        "places of an 8 by 8 block in the zigzag order (ITU-T T.81 figure A.6)": bytes(places),
        **_deflate_tables(),
        **_aes_tables(),
        "MD5 T[1] to T[64] (RFC 1321 section 3.4)":
            struct.pack("<64I", *(int(abs(math.sin(n)) * 2 ** 32) for n in range(1, 65))),
        "2/pi in 24-bit digits (Sun fdlibm e_rem_pio2.c, two_over_pi)":
            struct.pack("<66I", *(two_over_pi >> (1600 - 24 * n) & 0xFFFFFF for n in range(1, 67))),
        "multiples of pi/2 as rounded floats (fdlibm's float port ef_rem_pio2.c, npio2_hw)":
            struct.pack("<32I", *(bits & 0xFFFFFF00 for bits in floats)),
        "2/pi in 8-bit digits (fdlibm's float port ef_rem_pio2.c, two_over_pi)":
            struct.pack("<198I", *(two_over_pi >> (1600 - 8 * n) & 0xFF for n in range(1, 199))),
        "multiples of pi/2, the high words of doubles (Sun fdlibm e_rem_pio2.c, npio2_hw)":
            struct.pack("<32I", *doubles[1::2]),
        "pi/2 in 24-bit pieces (Sun fdlibm k_rem_pio2.c, PIo2)":
            struct.pack("<8d", *(math.ldexp(half_pi >> (1577 - 24 * n) & 0xFFFFFF, -23 - 24 * n) for n in range(8))),
        "pio2_1, pio2_1t, pio2_2, pio2_2t, invpio2, half, pio2_3 and pio2_3t (Sun fdlibm e_rem_pio2.c)":
            struct.pack("<8Q", 0x3FF921FB54400000, 0x3DD0B4611A626331, 0x3DD0B4611A600000, 0x3BA3198A2E037073,
                        0x3FE45F306DC9C883, 0x3FE0000000000000, 0x3BA3198A2E000000, 0x397B839A252049C1),
        "ivln2, two53, L6 to L1, 3, cp_h, cp and cp_l (Sun fdlibm e_pow.c)":
            struct.pack("<12Q", 0x3FF71547652B82FE, 0x4340000000000000, 0x3FCA7E284A454EEF, 0x3FCD864A93C9DB65,
                        0x3FD17460A91D4101, 0x3FD55555518F264D, 0x3FDB6DB6DB6FABFF, 0x3FE3333333333303,
                        0x4008000000000000, 0x3FEEC709E0000000, 0x3FEEC709DC3A03FD, 0xBE3E2FE0145B01F5),
        "section names of a PSP module (PSPSDK's linkfile.prx)":
            b"".join(b"." + name.encode("ascii") + b"\0" for name in sections),
        "AES round constants (FIPS 197 section 5.2, rijndael-alg-fst.c, rcon)":
            struct.pack("<10I", *(x << 24 for x in (1, 2, 4, 8, 16, 32, 64, 128, 0x1B, 0x36))),
        **_library_texts(),
    }


@functools.cache
def _public_values() -> re.Pattern[bytes]:
    """Match complete tables and independently linked, zero-padded strings."""
    groups = _library_texts()
    values = [table for name, table in _public_tables().items() if name not in groups]
    for group in groups.values():
        values.extend(re.findall(rb"[^\0]+\0+", group))
    return re.compile(b"|".join(map(re.escape, sorted(values, key=len, reverse=True))))


@functools.cache
def _public_blocks() -> frozenset[bytes]:
    """Every 32 bytes in a row of the public tables. The scan looks for them even when they look like filler."""
    return frozenset(table[at:at + _ORIGINAL_BLOCK] for table in _public_tables().values()
                     for at in range(len(table) - _ORIGINAL_BLOCK + 1))


def _is_filler(block: bytes) -> bool:
    """Whether a 32-byte block is padding that unrelated files share: fewer than 8 different byte
    values, a pattern repeated every 16 bytes or less, or one constant step from byte to byte."""
    different = len(set(block))
    if different < 8:
        return True
    if different <= 16:
        return any(block[period:] == block[:-period] for period in range(8, 17))
    return different == len(block) and len({(b - a) & 0xFF for a, b in zip(block, block[1:], strict=False)}) == 1


def _has_constant_step(block: bytes) -> bool:
    """Whether 32 bytes are 16-, 32- or 64-bit numbers of either byte order with one constant step."""
    for order in "<>":
        for code, bits in (("16H", 16), ("8I", 32), ("4Q", 64)):
            numbers = struct.unpack(order + code, block)
            step = numbers[1] - numbers[0]
            if all((b - a - step) % (1 << bits) == 0 for a, b in itertools.pairwise(numbers)):
                return True
    return False


def _is_regular(block: bytes) -> bool:
    """Whether 32 bytes are one pattern repeated every 16 bytes or less, or have one constant step."""
    return (any(block[period:] == block[:-period] for period in range(9, 17))  # 9 to 16 hold a multiple of 1 to 8
            or len({(b - a) & 0xFF for a, b in itertools.pairwise(block)}) == 1
            or _has_constant_step(block))


def _skip_block(block: bytes) -> bool:
    # In particular the first blocks of dtoa's powers of ten can look like padding.
    return _is_filler(block) and block not in _public_blocks()


def _is_common(block: bytes) -> bool:
    return _is_filler(block) or block.count(0) >= 24 or _has_constant_step(block)


def _own_bytes(run: bytes) -> bytes:
    """What a shared run holds beside public data, joined: neither part of a whole public value nor of 32
    bytes in a row from a public table. A linker keeps any part of a group of texts, and two files often
    share a few bytes of padding beside a table. Flat and stepped blocks stay, for the rules about those."""
    public = bytearray(len(run))
    for match in _public_values().finditer(run):
        public[match.start():match.end()] = b"\1" * (match.end() - match.start())
    for at in range(len(run) - _ORIGINAL_BLOCK + 1):
        block = run[at:at + _ORIGINAL_BLOCK]
        if block in _public_blocks() and not _is_regular(block):
            public[at:at + _ORIGINAL_BLOCK] = b"\1" * _ORIGINAL_BLOCK
    return bytes(itertools.compress(run, (not known for known in public)))


def _holds_original_run(run: bytes) -> bool:
    """Whether a shared run is a piece of an original: ``ORIGINAL_RUN_BYTES`` in a row outside its common
    stretches. Beside public data half as many are enough, with the pieces on both sides of it joined, so
    that a table or a text between two pieces hides neither."""
    if len(run) < ORIGINAL_RUN_BYTES:
        return False
    own = _own_bytes(run)
    limit = ORIGINAL_RUN_BYTES if len(own) == len(run) else _ORIGINAL_BLOCK
    start = 0
    for at in range(len(own) - _ORIGINAL_BLOCK + 1):
        if at - start >= limit:
            return True  # no later stretch reaches back to the bytes before ``at``
        if _is_common(own[at:at + _ORIGINAL_BLOCK]):
            start = at + _ORIGINAL_BLOCK
    return len(own) - start >= limit


def _long_run_outline(run: bytes) -> bytes | None:
    """None when a long ``run`` says something by itself, however few byte values it has: what is left of
    it outside its plain parts still needs ``_ORIGINAL_LONG_DEFLATED`` bytes after deflate.

    Otherwise its outline, for ``_say_enough_together``: that rest, and of every regular part the first 16
    bytes and the length. A whole ramp is one short entry there, a flat picture one for each edge.
    """
    rest, outline = bytearray(), bytearray()
    kept, enough = 0, 4096  # everything before ``kept`` is in ``rest`` or plain
    first = last = -_ORIGINAL_BLOCK  # where the first and the latest block of the current regular part begin
    for at in range(len(run) - _ORIGINAL_BLOCK + 1):
        if _is_regular(run[at:at + _ORIGINAL_BLOCK]):
            rest += run[kept:at]
            outline += run[kept:at]
            kept = at + _ORIGINAL_BLOCK
            if at - last > 8:  # a number ramp is regular only where a whole number begins
                outline += (last - first).to_bytes(4, "little") + run[at:at + _ORIGINAL_BLOCK // 2]
                first = at
            last = at
        elif at - kept >= _ORIGINAL_BLOCK:  # no later plain block reaches back to these bytes
            rest += run[kept:at]
            outline += run[kept:at]
            kept = at
        if len(rest) >= enough:
            if len(zlib.compress(rest, 9)) >= _ORIGINAL_LONG_DEFLATED:
                return None
            enough *= 2
    if len(zlib.compress(rest + run[kept:], 9)) >= _ORIGINAL_LONG_DEFLATED:
        return None
    return bytes(outline + (last - first).to_bytes(4, "little") + run[kept:])


def _say_enough_together(simple: dict[_OriginalRun, bytes]) -> bool:
    """Whether the simple shared runs of one file, given with their outlines, say something together.
    Runs with the same outline count once."""
    once = {outline: run.length for run, outline in simple.items()}
    return (sum(once.values()) >= _ORIGINAL_TOGETHER_BYTES
            and len(zlib.compress(b"".join(once), 9)) >= _ORIGINAL_TOGETHER_DEFLATED)


#: The whole note that the player keeps beside a copy it decrypted (#5583): the SHA-256 of the disc's file
#: and of the copy.
_DECRYPTED_COPY_NOTE = re.compile(rb"sha256:([0-9a-f]{64}) sha256:([0-9a-f]{64})\n")
_DECRYPTED_COPY_NOTE_BYTES = 144


def _decrypted_copy_source(path: Path) -> str | None:
    """The SHA-256 of the disc's file in the note beside a decrypted copy, or None when a file is no such
    note or that copy is not the one it names.

    Only then is its content known without trusting its name: the copy itself is an original input.
    """
    copy = path.with_suffix("")
    if path.suffix != ".source" or any(file.is_symlink() or not file.is_file() for file in (path, copy)):
        return None
    with path.open("rb") as stream:
        note = _DECRYPTED_COPY_NOTE.fullmatch(stream.read(_DECRYPTED_COPY_NOTE_BYTES + 1))
    if note is None or note[2].decode("ascii") != sha256_file(copy):
        return None
    return note[1].decode("ascii")


def _is_project_record(path: Path) -> bool:
    """Whether a file is one of this project's own records, which a title's folder keeps beside its modules:
    a JSON record, or the note beside a decrypted copy. A release carries that copy's checksum too, in an
    enhancement declaration."""
    if _decrypted_copy_source(path) is not None:
        return True
    if path.suffix.lower() != ".json":
        return False
    try:
        record = json.loads(path.read_bytes())
    except (ValueError, RecursionError):
        return False
    return isinstance(record, dict) and type(record.get("schema_version")) is int


def _encrypted_module(path: Path) -> tuple[bytes, set[int]] | None:
    """The module name in the ``~PSP`` header of an encrypted module, also behind a ``~SCE`` header (whose
    second word is its own size), and the sizes its decrypted file may have, or None without such a header.

    Those are the module's size in the header and, unless the data is compressed (bit 0 at 0x06), the size of
    the encrypted data at 0xB0: a decryptor writes that much (``finish_cmd1`` in src/core/nk_psp_prx.c)."""
    with path.open("rb") as stream:
        header = stream.read(0xB4)
        if header.startswith(b"~SCE") and len(header) >= 8:
            stream.seek(int.from_bytes(header[4:8], "little"))
            header = stream.read(0xB4)
    if len(header) < 0x30 or not header.startswith(b"~PSP"):
        return None
    sizes = {int.from_bytes(header[0x28:0x2C], "little")}
    if len(header) == 0xB4 and not header[0x06] & 1:
        sizes.add(int.from_bytes(header[0xB0:0xB4], "little"))
    return header[0x0A:0x26].split(b"\0")[0], sizes


def _without_decrypted(encrypted: list[Path], decrypted: list[Path]) -> list[int]:
    """The places in ``encrypted`` (from 1) of the modules that no file of ``decrypted`` is.

    A decrypted module has a size that the encrypted header gives and holds the module's name, or the
    note beside it names the encrypted file by its checksum. A file too short to be scanned is none.
    """
    decrypted = [path for path in decrypted if path.stat().st_size >= ORIGINAL_RUN_BYTES]
    by_size: dict[int, list[Path]] = {}
    for path in decrypted:
        by_size.setdefault(path.stat().st_size, []).append(path)
    noted = {_decrypted_copy_source(path.with_name(f"{path.name}.source")) for path in decrypted}
    missing = []
    for place, path in enumerate(encrypted, 1):
        name, sizes = _encrypted_module(path) or (b"", set())
        if not (name and any(name + b"\0" in other.read_bytes() for size in sizes for other in by_size.get(size, ()))
                or sha256_file(path) in noted):
            missing.append(place)
    return missing


def original_input_files(inputs: Sequence[Path]) -> list[tuple[int, Path]]:
    """Every file of the original inputs with the number of the input it belongs to.

    An input is an uncompressed disc image, a decrypted module or a folder of them, in which this
    project's own records (``_is_project_record``) are left out: they are not the game's. A folder may keep an encrypted
    module only beside its decrypted one. The inputs are private, so a
    refusal names one by its place on the command line, never by its path.
    """
    found: list[tuple[int, Path]] = []
    for number, given in enumerate(inputs, 1):
        files: list[Path] = []
        refused: tuple[bytes, ...] = _COMPRESSED_DISC_MAGIC
        try:
            if Path(given).is_dir():
                def stop(error: OSError) -> NoReturn:
                    raise error
                for folder, folders, names in os.walk(given, onerror=stop):
                    if any((Path(folder) / name).is_symlink() or (Path(folder) / name).is_junction()
                           for name in folders):
                        raise InstallError(f"ORIGINAL_BYTES_INPUT_LINK: original input {number} holds a link to a "
                                           "folder, which would be left out; give that folder itself")
                    files += [Path(folder) / name for name in names]
                files = [path for path in files if not _is_project_record(path)]
            else:
                files = [Path(given)]
                refused += _COMPRESSED_FILE_MAGIC
            files.sort()
            encrypted: list[Path] = []
            decrypted: list[Path] = []
            for path in files:
                with path.open("rb") as stream:
                    magic = stream.read(8)
                if magic.startswith(refused):
                    raise InstallError(f"ORIGINAL_BYTES_INPUT_COMPRESSED: original input {number} is or holds a "
                                       "compressed image; give the plain disc image")
                if magic.startswith(_ENCRYPTED_MODULE_MAGIC):
                    encrypted.append(path)
                elif magic.startswith(_ELF_MAGIC):
                    decrypted.append(path)
            # A title's folder may keep each encrypted file beside its decrypted one.
            missing = _without_decrypted(encrypted, decrypted)
            if missing:
                raise InstallError(
                    f"ORIGINAL_BYTES_INPUT_ENCRYPTED: original input {number} holds {len(missing)} encrypted "
                    f"module(s) without the decrypted one (number {', '.join(map(str, missing))} of its "
                    f"{len(encrypted)} encrypted file(s), sorted by path); give every module decrypted")
            files = [path for path in files if path.stat().st_size >= ORIGINAL_RUN_BYTES]
        except OSError as exc:
            raise InstallError(f"ORIGINAL_BYTES_INPUT_UNREADABLE: original input {number} "
                               f"({type(exc).__name__})") from exc
        if not files:
            raise InstallError(f"ORIGINAL_BYTES_INPUT_EMPTY: original input {number} holds no file of "
                               f"{ORIGINAL_RUN_BYTES} bytes or more")
        found += [(number, path) for path in files]
    return found


def _packed_files(archive: zipfile.ZipFile) -> Iterator[tuple[str, bytes]]:
    for info in archive.infolist():
        if not info.is_dir():
            yield info.filename, archive.read(info)


def _with_packed_files(files: Iterable[tuple[str, bytes]]) -> Iterator[tuple[str, bytes]]:
    """``files``, and after each archive of the packed Windows ZIP (#4266) the files inside it."""
    for name, data in files:
        yield name, data
        if name in publish_audit.ARTIFACT_PACKS:
            with zipfile.ZipFile(io.BytesIO(data)) as inner:
                yield from _packed_files(inner)


def _package_files(package: Path) -> Iterator[tuple[str, bytes]]:
    """Each file of a package folder, ZIP, APK or ``.tar.gz``, by its name in the package."""
    if package.is_dir():
        yield from _with_packed_files((name, path.read_bytes()) for name, path in _stage_tree(package)[0])
    elif zipfile.is_zipfile(package):
        with zipfile.ZipFile(package) as archive:
            yield from _with_packed_files(_packed_files(archive))
    else:
        with tarfile.open(package, mode="r:gz") as tar:
            for member in tar:
                if member.isdir():
                    continue
                stream = tar.extractfile(member) if member.isreg() else None
                if stream is None:
                    raise InstallError(f"ORIGINAL_BYTES_PACKAGE_UNREADABLE: {member.name!r} is not a regular file")
                yield member.name, stream.read()


def _outside_zip_entries(package: Path) -> Iterator[tuple[str, bytes]]:
    """Each stretch of a ZIP or APK that is no entry's data, by its offset in the archive: bytes before
    the first entry or between two, headers, a folder entry's data, a signing block and the comment."""
    if package.is_dir() or not zipfile.is_zipfile(package):
        return
    with zipfile.ZipFile(package) as archive, package.open("rb") as stream:
        spans = []
        for info in archive.infolist():
            if not info.is_dir():
                stream.seek(info.header_offset + 26)  # the lengths of the local header's name and extra field
                start = info.header_offset + 30 + sum(struct.unpack("<2H", stream.read(4)))
                spans.append((start, start + info.compress_size))
        size, at = package.stat().st_size, 0
        for start, end in [*sorted(spans), (size, size)]:
            if start - at >= ORIGINAL_RUN_BYTES:
                stream.seek(at)
                yield f"(archive bytes outside the entries, from {at})", stream.read(start - at)
            at = max(at, end)


class _OriginalRun(NamedTuple):
    name: str
    offset: int
    length: int
    number: int


def _long_starts(size: int, at: int) -> list[int]:
    """Where the long windows that end and that start with the block at ``at`` begin, if they fit in ``size``."""
    return [start for start in (at + _ORIGINAL_BLOCK - _ORIGINAL_LONG_WINDOW, at)
            if 0 <= start <= size - _ORIGINAL_LONG_WINDOW]


def _windows(data: bytes | mmap.mmap, at: int,
             known: Callable[[int | bytes], object]) -> Iterator[tuple[int, int, int | bytes]]:
    """Every window around the block at ``at`` as (start, length, key) whose key is ``known``: the long
    ones on each side, by their hash and only while the next shorter one is known, and unless the block
    is filler each one of ``ORIGINAL_RUN_BYTES`` that holds it."""
    for before in (True, False):
        for length in _ORIGINAL_WINDOWS:
            start = at + _ORIGINAL_BLOCK - length if before else at
            if start < 0 or start + length > len(data):
                break
            key = hash(data[start:start + length])
            if not known(key):
                break
            yield start, length, key
    if not _skip_block(data[at:at + _ORIGINAL_BLOCK]):
        for start in range(max(0, at - _ORIGINAL_BLOCK), min(at, len(data) - ORIGINAL_RUN_BYTES) + 1):
            window = data[start:start + ORIGINAL_RUN_BYTES]
            if known(window):
                yield start, ORIGINAL_RUN_BYTES, window


def _flat_edges(data: bytes, plain: set[bytes]) -> Iterator[int]:
    """Where a 32-byte piece begins that holds the end of one plain part and the start of another, when
    both blocks beside that edge are plain. Without it, flat areas in whole blocks have nothing to look up."""
    parts = struct.unpack_from(f"{_ORIGINAL_BLOCK}s" * (len(data) // _ORIGINAL_BLOCK), data)
    half = _ORIGINAL_BLOCK // 2
    for place, (left, right) in enumerate(itertools.pairwise(parts)):
        if (left != right or left[:half] != left[half:]) and left in plain and right in plain:
            if not _is_regular(left[half:] + right[:half]):
                yield place * _ORIGINAL_BLOCK + half


def _original_runs(batch: list[tuple[str, bytes]],
                   originals: list[tuple[int, Path]]) -> tuple[list[_OriginalRun], bool]:
    """Every run of ``batch`` that holds original bytes, and whether that is all of them."""
    blocks: set[bytes] = set()
    for _name, data in batch:
        blocks.update(struct.unpack_from(f"{_ORIGINAL_BLOCK}s" * (len(data) // _ORIGINAL_BLOCK), data))
    plain = {block for block in blocks if _skip_block(block) and _is_regular(block)}
    few = {block for block in blocks if _skip_block(block) and block not in plain}
    blocks = {block for block in blocks if not _skip_block(block)}
    # A block of few byte values is in every picture and table. It counts only with a long window beside it.
    beside = {hash(data[start:start + _ORIGINAL_LONG_WINDOW]) for _name, data in batch
              for at in range(0, len(data) - _ORIGINAL_BLOCK + 1, _ORIGINAL_BLOCK)
              if data[at:at + _ORIGINAL_BLOCK] in few for start in _long_starts(len(data), at)}
    edges = [list(_flat_edges(data, plain)) for _name, data in batch]
    for (_name, data), places_here in zip(batch, edges, strict=True):
        for at in places_here:
            few.add(data[at:at + _ORIGINAL_BLOCK])
            beside.update(hash(data[start:start + _ORIGINAL_LONG_WINDOW]) for start in _long_starts(len(data), at))
    shared: set[bytes] = set()
    places: list[tuple[int, Path, array[int]]] = []  # where each original holds a shared block
    layouts: dict[int, struct.Struct] = {}
    for number, path in originals:
        found = array("Q")
        with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as original:
            for step in range(0, len(original), _ORIGINAL_STEP_BYTES):
                for start in range(step, step + _ORIGINAL_BLOCK):
                    count = min(_ORIGINAL_STEP_BYTES, len(original) - start) // _ORIGINAL_BLOCK
                    if count <= 0:
                        break
                    if count not in layouts:
                        layouts[count] = struct.Struct(f"{_ORIGINAL_BLOCK}s" * count)
                    window = layouts[count].unpack_from(original, start)
                    if not blocks.isdisjoint(window):
                        shared.update(blocks.intersection(window))
                        found.extend(itertools.compress(itertools.count(start, _ORIGINAL_BLOCK),
                                                        map(blocks.__contains__, window)))
                    if beside and not few.isdisjoint(window):
                        for at in itertools.compress(itertools.count(start, _ORIGINAL_BLOCK),
                                                     map(few.__contains__, window)):
                            if any(hash(original[left:left + _ORIGINAL_LONG_WINDOW]) in beside
                                   for left in _long_starts(len(original), at)):
                                shared.add(original[at:at + _ORIGINAL_BLOCK])
                                found.append(at)
        if found:
            places.append((number, path, found))
    del blocks, plain, few, beside
    spots = ((name, data, at) for (name, data), places_here in zip(batch, edges, strict=True)
             for at in heapq.merge(range(0, len(data) - _ORIGINAL_BLOCK + 1, _ORIGINAL_BLOCK), places_here)
             if data[at:at + _ORIGINAL_BLOCK] in shared)
    group = list(itertools.islice(spots, _ORIGINAL_GROUP_BLOCKS))
    while group:
        runs = _group_runs(group, places)
        group = list(itertools.islice(spots, _ORIGINAL_GROUP_BLOCKS))
        if runs:
            return runs, not group
    return [], True


def _group_runs(group: list[tuple[str, bytes, int]],
                places: list[tuple[int, Path, array[int]]]) -> list[_OriginalRun]:
    """The runs around one group of shared blocks.

    Every window around those blocks (``_windows``) is looked up once from each side. The cost grows with
    the two sides added, not multiplied, however often one block repeats in both.
    """
    blocks = {data[at:at + _ORIGINAL_BLOCK] for _name, data, at in group}
    windows = {key: 0 for _name, data, at in group for _start, _length, key in _windows(data, at, lambda _key: True)}
    for number, path, found in places:
        with path.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as original:
            for at in found:
                if original[at:at + _ORIGINAL_BLOCK] not in blocks:
                    continue
                for _start, _length, key in _windows(original, at, windows.__contains__):
                    windows[key] = windows[key] or number
    runs: list[_OriginalRun] = []
    for _file, spots in itertools.groupby(group, key=lambda spot: id(spot[1])):
        places_here = list(spots)
        name, data, _at = places_here[0]
        shared = {(start, length, windows[key]) for _name, _data, at in places_here
                  for start, length, key in _windows(data, at, windows.__getitem__)}
        found_here: list[_OriginalRun] = []
        for start, length, number in sorted(shared):
            # Windows that touch or overlap are listed as one run, wherever each lies in the originals.
            last = found_here[-1] if found_here else None
            if last is not None and start <= last.offset + last.length:
                found_here[-1] = last._replace(length=max(last.length, start + length - last.offset))
            else:
                found_here.append(_OriginalRun(name, start, length, number))
        simple: dict[_OriginalRun, bytes] = {}
        for run in found_here:
            content = data[run.offset:run.offset + run.length]
            if _holds_original_run(content):
                runs.append(run)
            elif len(own := _own_bytes(content)) >= _ORIGINAL_LONG_WINDOW:
                outline = _long_run_outline(own)
                if outline is None:
                    runs.append(run)
                else:
                    simple[run] = outline
        if _say_enough_together(simple):
            runs += simple
    return runs


def scan_original_bytes(package: Path, originals: list[tuple[int, Path]]) -> int:
    """Refuse ``package`` when a file in it holds a run of an original's bytes; return the files scanned.

    ``originals`` comes from ``original_input_files``. Every shared run of ``ORIGINAL_RUN_BYTES`` or more
    counts when that many bytes in a row are left outside filler and constant steps (``_is_common``).
    Beside public data (``_public_tables``) 32 bytes are enough (``_holds_original_run``). A
    long shared stretch also counts as a whole, however few byte values it has (``_long_run_outline``),
    and simple stretches of one file count together (``_say_enough_together``). A file is compared as the
    package stores it: what a compressed or encrypted file inside the package holds is not seen. The two
    archives of the packed Windows ZIP are the exception (``_with_packed_files``): their files are scanned
    too. Other public code or data that a game also carries is a hit like any other. The refusal lists each
    run by the package's own file name, offset and length, and nothing of an original.
    """
    if not originals:
        raise InstallError("ORIGINAL_BYTES_INPUT_EMPTY: no original input was given")
    runs: list[_OriginalRun] = []
    complete = True
    batch: list[tuple[str, bytes]] = []
    files = pending = 0

    def compare() -> None:
        nonlocal complete
        found, all_found = _original_runs(batch, originals)
        runs.extend(found)
        complete = complete and all_found

    try:
        entries = ((True, *entry) for entry in _package_files(package))
        outside = ((False, *entry) for entry in _outside_zip_entries(package))
        for is_file, name, data in itertools.chain(entries, outside):
            files += is_file
            if batch and pending + len(data) > _ORIGINAL_BATCH_BYTES:
                compare()
                batch, pending = [], 0
                if not complete:
                    break
            batch.append((name, data))
            pending += len(data)
        if complete:
            compare()
    except (OSError, EOFError, RuntimeError, ValueError, zipfile.BadZipFile, tarfile.TarError, zlib.error) as exc:
        if isinstance(exc, InstallError):
            raise
        raise InstallError(f"ORIGINAL_BYTES_SCAN_UNREADABLE: the package or an original input could not be read "
                           f"({type(exc).__name__})") from exc
    if not files:
        raise InstallError("ORIGINAL_BYTES_PACKAGE_EMPTY: the package holds no file")
    if runs:
        listed = "".join(f"\n  {run.name!r} at offset {run.offset}, {run.length} bytes (original input {run.number})"
                         for run in runs)
        more = "" if complete else ("\n  The list ends here: the package shares too much with the originals to "
                                    "compare the rest.")
        raise InstallError(f"ORIGINAL_BYTES_FOUND: {len({run.name for run in runs})} package file(s) hold a run of "
                           f"{ORIGINAL_RUN_BYTES} or more original bytes:{listed}{more}")
    return files


#: The attested toolchain record the release recipe copies to the stage root; its
#: ``candidate.commit`` is the source commit the package was built from (#324).
TOOLCHAIN_RECORD = "toolchain.json"
#: A full commit id: SHA-1 (40 hex digits) or SHA-256 (64), as tools/record_toolchain.py records it.
_COMMIT_SHA = re.compile(r"[0-9a-f]{40}(?:[0-9a-f]{24})?")
#: The ``--record`` file of a portable ZIP: what a release dry run compares (#324).
PORTABLE_RECORD_FORMAT = "nakagawa-portable-zip-record"
PORTABLE_TAR_RECORD_FORMAT = "nakagawa-portable-tar-record"
PORTABLE_RECORD_SCHEMA_VERSION = 1


def staged_source_commit(stage: Path) -> str:
    """The source commit the stage's ``toolchain.json`` names (``candidate.commit``)."""
    try:
        record = json.loads((Path(stage) / TOOLCHAIN_RECORD).read_text(encoding="utf-8"))
        commit = record["candidate"]["commit"]
    except (OSError, UnicodeDecodeError, json.JSONDecodeError, KeyError, TypeError) as exc:
        raise InstallError(
            f"PORTABLE_SOURCE_COMMIT_MISSING: the stage's {TOOLCHAIN_RECORD} names no candidate "
            f"commit ({type(exc).__name__}: {exc})"
        ) from exc
    if not isinstance(commit, str) or not _COMMIT_SHA.fullmatch(commit):
        raise InstallError(
            f"PORTABLE_SOURCE_COMMIT_MISSING: the stage's {TOOLCHAIN_RECORD} candidate commit "
            f"{commit!r} is not a full lower-case commit id (40 or 64 hex digits)"
        )
    return commit


def write_portable_zip(stage: Path, zip_path: Path, *, source_date_epoch: int,
                       verify_runtime=None, expected_commit: str | None = None,
                       artifact_reference: Path | None = None, approved_bundle: Path | None = None,
                       approved_prereqs: Path | None = None, attested_bundle: Path | None = None,
                       original_bytes: Sequence[Path] = ()) -> dict:
    """Write ``stage`` as a byte-reproducible ZIP at ``zip_path``; return its summary.

    ``SHA256SUMS.txt`` is rewritten first and ``bin/runtime-manifest.json`` is
    verified (``verify_runtime`` replaces that check; tests pass their own).
    Entries carry no root folder, the layout ``ZipFile.CreateFromDirectory``
    produced for v0.0.1: one per file and one per empty folder. A stage that
    carries the build tools is written packed (``_packed_contents``, #4266). The summary
    names the source commit from the stage's ``toolchain.json``, which must be
    ``expected_commit`` when that is given. The closed ZIP must match the
    independently approved reference before it is promoted, and hold no run of
    bytes from the ``original_bytes`` inputs when any are given.
    """
    prepared = _prepare_portable(stage, zip_path, "ZIP", verify_runtime=verify_runtime,
                                 expected_commit=expected_commit, artifact_reference=artifact_reference,
                                 approved_bundle=approved_bundle, approved_prereqs=approved_prereqs,
                                 attested_bundle=attested_bundle, original_bytes=original_bytes)
    stage, zip_path, partial = prepared.stage, prepared.out, prepared.partial
    write_sha256sums(stage)
    files, empty = _stage_tree(stage)
    date_time = _zip_date_time(source_date_epoch)
    held: dict[str, Path | bytes] = dict(files)
    if (stage / BUNDLE_INVENTORY).is_file():
        held = _packed_contents(stage, files, date_time)
    entries: list[tuple[str, Path | bytes | None]] = [*held.items(), *((name, None) for name in empty)]
    entries.sort(key=lambda item: item[0].encode("utf-8"))
    zip_path.parent.mkdir(parents=True, exist_ok=True)
    total = 0
    try:
        with zipfile.ZipFile(partial, "w", allowZip64=True) as archive:
            for name, content in entries:
                if content is None:
                    archive.writestr(_zip_info(name, date_time, directory=True), b"")
                    continue
                size = len(content) if isinstance(content, bytes) else content.stat().st_size
                info = _zip_info(name, date_time, directory=False, size=size)
                if name in publish_audit.ARTIFACT_PACKS:
                    info.compress_type = zipfile.ZIP_STORED  # its files are compressed already
                with (io.BytesIO(content) if isinstance(content, bytes) else content.open("rb")) as source, \
                        archive.open(info, "w") as output:
                    shutil.copyfileobj(source, output, 1 << 20)
                total += size
        _audit_and_promote(partial, zip_path, prepared)
    finally:
        partial.unlink(missing_ok=True)
    return {
        "zip": str(zip_path),
        "zip_bytes": zip_path.stat().st_size,
        **_portable_summary(held[SUMS_NAME], zip_path, len(held), empty, total, source_date_epoch,
                            prepared.source_commit),
    }


class _PortableInputs(NamedTuple):
    stage: Path
    out: Path
    partial: Path
    reference: publish_audit.ArtifactReference
    source_commit: str
    originals: list[tuple[int, Path]]


def _prepare_portable(stage: Path, out: Path, kind: str, *, verify_runtime, expected_commit: str | None,
                      artifact_reference: Path | None, approved_bundle: Path | None,
                      approved_prereqs: Path | None, attested_bundle: Path | None,
                      original_bytes: Sequence[Path]) -> _PortableInputs:
    """The checks a portable ZIP and the Linux archive share, before anything is written.

    ``kind`` (``ZIP`` or ``TAR``) names the output in the refusal codes. The stage must
    name its source commit (``expected_commit`` when given), pass the runtime check and
    match an independent reference that lies outside the stage and the output.
    """
    stage = Path(stage).resolve()
    out = Path(out).resolve()
    label = "ZIP" if kind == "ZIP" else "archive"
    if not stage.is_dir():
        raise InstallError(f"PORTABLE_STAGE_MISSING: {stage} is not a folder")
    if out.exists():
        raise InstallError(f"PORTABLE_{kind}_EXISTS: {out} already exists; write a new file")
    if out.is_relative_to(stage):
        raise InstallError(f"PORTABLE_{kind}_INSIDE_STAGE: write the {label} outside the staged folder")
    source_commit = staged_source_commit(stage)
    if expected_commit is not None and source_commit != expected_commit:
        raise InstallError(
            f"PORTABLE_SOURCE_COMMIT_MISMATCH: the stage was built from {source_commit}, "
            f"not from {expected_commit}"
        )
    bin_dir = stage / "bin"
    try:
        if verify_runtime is None:
            stage_runtime_dlls.verify_runtime_manifest(bin_dir)
        else:
            verify_runtime(bin_dir)
    except stage_runtime_dlls.StageError as exc:
        raise InstallError(f"PORTABLE_RUNTIME_UNVERIFIED: {exc}") from exc
    if twice := assets_held_twice(stage):
        raise InstallError(f"PORTABLE_ASSET_TWICE: bin/ holds {twice[0].relative_to(stage).as_posix()} too; "
                           "--assets-once leaves it out of source/ when it is the same file")
    if artifact_reference is None:
        raise InstallError("PORTABLE_ARTIFACT_REFERENCE_REQUIRED: supply an independent release reference")
    partial = out.with_name(out.name + ".part")
    try:
        for approved in (artifact_reference, approved_bundle, approved_prereqs, attested_bundle):
            if approved is not None:
                for candidate in (stage, out, partial):
                    publish_audit.require_separate_artifact_paths(candidate, approved)
        reference = publish_audit.load_artifact_reference(artifact_reference, approved_bundle=approved_bundle,
                                                          approved_prereqs=approved_prereqs, attested_bundle=attested_bundle)
    except publish_audit.ArtifactAuditError as exc:
        raise InstallError(f"PORTABLE_ARTIFACT_UNVERIFIED: {exc}") from exc
    if reference.source_commit != source_commit:
        raise InstallError("PORTABLE_ARTIFACT_REFERENCE_COMMIT: the reference and stage identify different commits")
    return _PortableInputs(stage, out, partial, reference, source_commit, original_input_files(original_bytes))


def _audit_and_promote(partial: Path, out: Path, prepared: _PortableInputs, tar_root: str | None = None) -> None:
    """Audit the closed archive against the reference, scan it for original bytes, then give it its final name."""
    try:
        if tar_root is None:
            publish_audit.audit_artifact(partial, prepared.reference)
        else:
            publish_audit.audit_artifact(partial, prepared.reference, tar_root=tar_root)
    except publish_audit.ArtifactAuditError as exc:
        raise InstallError(f"PORTABLE_ARTIFACT_UNVERIFIED: {exc}") from exc
    if prepared.originals:
        scan_original_bytes(partial, prepared.originals)
    os.replace(partial, out)


def _portable_summary(sums: Path | bytes, out: Path, files: int, empty: list, total: int,
                      source_date_epoch: int, source_commit: str) -> dict:
    return {
        "sha256": sha256_file(out),
        "files": files,
        "empty_folders": len(empty),
        "unpacked_bytes": total,
        "source_date_epoch": source_date_epoch,
        "source_commit": source_commit,
        "sha256sums_sha256": hashlib.sha256(sums).hexdigest() if isinstance(sums, bytes) else sha256_file(sums),
        "zlib": zlib.ZLIB_RUNTIME_VERSION,
    }


def _host_execute_bit(path: Path) -> bool:
    return bool(path.stat().st_mode & 0o111)


def _execute_bit_reader() -> Callable[[Path], bool]:
    """How the Linux archive learns which staged files are programs (mode 0755).

    Windows keeps no execute bit, and guessing from a name would ship a program that
    does not start, or a data file that does, so a Windows host is refused.
    """
    if IS_WINDOWS:
        raise InstallError("PORTABLE_TAR_MODE_UNKNOWN: this host does not record which files are "
                           "executable; stage and write the Linux archive on Linux")
    return _host_execute_bit


def _tar_root_name(tar_path: Path) -> str:
    name = tar_path.name
    if not name.endswith(TAR_SUFFIX) or name == TAR_SUFFIX:
        raise InstallError(f"PORTABLE_TAR_NAME: {name!r} does not end in {TAR_SUFFIX}; the archive's "
                           "one top-level folder is named after it")
    try:
        return _check_entry_name(name.removesuffix(TAR_SUFFIX))
    except InstallError as exc:
        raise InstallError(f"PORTABLE_TAR_NAME: {name!r} cannot name the archive's top-level folder") from exc


def _tar_info(name: str, epoch: int, *, mode: int, size: int | None) -> tarfile.TarInfo:
    info = tarfile.TarInfo(name)
    info.type = tarfile.DIRTYPE if size is None else tarfile.REGTYPE
    info.size = size or 0
    info.mode = mode
    info.mtime = epoch
    info.uid = info.gid = 0
    info.uname = info.gname = ""
    return info


def write_portable_tar(stage: Path, tar_path: Path, *, source_date_epoch: int,
                       verify_runtime=None, executable: Callable[[Path], bool] | None = None,
                       expected_commit: str | None = None, artifact_reference: Path | None = None,
                       approved_bundle: Path | None = None, approved_prereqs: Path | None = None,
                       attested_bundle: Path | None = None, original_bytes: Sequence[Path] = ()) -> dict:
    """Write ``stage`` as the byte-reproducible Linux archive at ``tar_path``; return its summary.

    The checks, ``SHA256SUMS.txt``, the reference audit and the original-bytes scan are the portable ZIP's. Every
    entry sits under one folder named after the archive (``<name>.tar.gz`` holds
    ``<name>/``) and every folder has its own entry. ``executable`` says whether a
    staged file is a program (mode 0755); by default it reads the stage's execute bits,
    and a host without them is refused (``PORTABLE_TAR_MODE_UNKNOWN``).
    """
    requested = Path(tar_path).name
    root = _tar_root_name(Path(tar_path))
    if executable is None:
        executable = _execute_bit_reader()
    prepared = _prepare_portable(stage, tar_path, "TAR", verify_runtime=verify_runtime,
                                 expected_commit=expected_commit, artifact_reference=artifact_reference,
                                 approved_bundle=approved_bundle, approved_prereqs=approved_prereqs,
                                 attested_bundle=attested_bundle, original_bytes=original_bytes)
    stage, tar_path, partial = prepared.stage, prepared.out, prepared.partial
    if tar_path.name != requested:
        # The folder is named after the file the archive lands in, which a link would rename.
        raise InstallError(f"PORTABLE_TAR_ALIAS: {requested!r} is a link to {tar_path.name!r}; write the "
                           "archive under its own name")
    write_sha256sums(stage)
    files, empty = _stage_tree(stage)
    folders = {name.removesuffix("/") for name in empty}
    for name in [*(name for name, _ in files), *folders]:
        parts = name.split("/")
        folders.update("/".join(parts[:count]) for count in range(1, len(parts)))
    entries: list[tuple[str, Path | None]] = [(f"{root}/{name}", None) for name in folders]
    entries += [(f"{root}/{name}", path) for name, path in files]
    entries.append((root, None))
    # Ordinal order of the stored names, where a folder's name ends in "/".
    entries.sort(key=lambda item: (item[0] + ("/" if item[1] is None else "")).encode("utf-8"))
    tar_path.parent.mkdir(parents=True, exist_ok=True)
    total = 0
    programs = 0
    try:
        with partial.open("wb") as raw, \
                gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=TAR_COMPRESS_LEVEL,
                              mtime=0) as compressed, \
                tarfile.TarFile(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as archive:
            for name, path in entries:
                if path is None:
                    archive.addfile(_tar_info(name, source_date_epoch, mode=TAR_DIR_MODE, size=None))
                    continue
                size = path.stat().st_size
                program = executable(path)
                programs += program
                info = _tar_info(name, source_date_epoch, mode=TAR_EXEC_MODE if program else TAR_FILE_MODE,
                                 size=size)
                with path.open("rb") as source:
                    archive.addfile(info, source)
                total += size
        _audit_and_promote(partial, tar_path, prepared, tar_root=root)
    finally:
        partial.unlink(missing_ok=True)
    return {
        "tar": str(tar_path),
        "tar_bytes": tar_path.stat().st_size,
        "root_folder": root,
        "executable_files": programs,
        **_portable_summary(stage / SUMS_NAME, tar_path, len(files), empty, total, source_date_epoch,
                            prepared.source_commit),
    }


def _portable_record(summary: dict, key: str, record_format: str) -> bytes:
    record = {name: value for name, value in summary.items() if name != key}
    record.update({
        "format": record_format,
        "schema_version": PORTABLE_RECORD_SCHEMA_VERSION,
        f"{key}_name": Path(summary[key]).name,
    })
    return (json.dumps(record, indent=2, sort_keys=True, ensure_ascii=True) + "\n").encode("ascii")


def portable_zip_record(summary: dict) -> bytes:
    """The ``--record`` bytes of a portable ZIP summary: no local path, so two builds compare.

    It names the ZIP by file name with its size and SHA-256, the source commit, the
    SHA-256 of ``SHA256SUMS.txt`` (which covers every other file), the entry time and
    the zlib that deflated it. Two builds of one package give the same bytes.
    """
    return _portable_record(summary, "zip", PORTABLE_RECORD_FORMAT)


def portable_tar_record(summary: dict) -> bytes:
    """The ``--record`` bytes of a Linux archive summary, the ZIP record's counterpart (``tar_name``)."""
    return _portable_record(summary, "tar", PORTABLE_TAR_RECORD_FORMAT)


def resolve_commit(revision: str, *, repo: Path = ROOT) -> str:
    """The full commit id ``revision`` names in ``repo`` (this tool's own checkout by default)."""
    try:
        return str(_git(repo, "rev-parse", "--verify", f"{revision}^{{commit}}"))
    except InstallError as exc:
        detail = str(exc).removeprefix(f"{_GIT_FAILED}: ")
        raise InstallError(f"PORTABLE_REVISION_UNRESOLVED: {revision!r} names no commit in {repo}: "
                           f"{detail}") from exc


def _check_record_path(record: Path, zip_path: Path, stage: Path, *verification_inputs: Path | None,
                       kind: str = "ZIP") -> Path:
    """Keep a new record outside the stage, the archive (``kind`` ZIP or TAR) and all verification inputs."""
    record = Path(record).resolve()
    zip_path = Path(zip_path).resolve()
    if record.is_relative_to(zip_path) or zip_path.is_relative_to(record):
        raise InstallError(f"PORTABLE_RECORD_IS_{kind}: --record and --portable-{kind.lower()} name the same "
                           "path, or one lies inside the other")
    if record.is_relative_to(Path(stage).resolve()):
        raise InstallError("PORTABLE_RECORD_INSIDE_STAGE: write the record outside the staged folder; "
                           "SHA256SUMS.txt would not list it")
    for verification_input in verification_inputs:
        if verification_input is not None:
            try:
                publish_audit.require_separate_artifact_paths(record, verification_input)
            except publish_audit.ArtifactAuditError as exc:
                raise InstallError("PORTABLE_RECORD_OVERLAPS_REFERENCE: write the record outside "
                                   "all artifact verification inputs") from exc
    if record.exists():
        raise InstallError(f"PORTABLE_RECORD_EXISTS: {record} already exists; write a new file")
    return record


_VERSION = r"\d+\.\d+\.\d+(?:-[0-9A-Za-z.]+)?"
_PLAYER_ZIP = re.compile(rf"nakagawa-recomp-({_VERSION})-(windows-x64)\.zip")
_PLAYER_TAR = re.compile(rf"nakagawa-recomp-({_VERSION})-(linux-x64)\.tar\.gz")
_PLAYER_APK = re.compile(rf"nakagawa-recomp-({_VERSION})-(android-arm64)\.apk")
_SOURCE_ZIP = re.compile(rf"nakagawa-recomp-({_VERSION})-prerequisite-sources\.zip")
# The Windows installer (#2208): a second file for the platform that sits beside the ZIP, never in place of it.
_SETUP_EXE = re.compile(rf"nakagawa-recomp-({_VERSION})-(windows-x64)-setup\.exe")
# What a catalogue launcher drops before it ranks archives: checksum, signature, source and
# debug files. Every released file that is not the player archive carries one of these words.
_AUXILIARY_TOKENS = ("sha256", "checksum", ".minisig", ".sig", ".asc", "source", "src", "debug", "symbols",
                     ".pdb", "sbom")
_ARCHIVE_SUFFIXES = (".zip", ".7z", ".tar", ".tar.gz", ".tgz", ".tar.xz", ".tar.zst", ".exe", ".msi", ".dmg",
                     ".appimage", ".deb", ".rpm")


#: The pages the Windows ZIP carries in its own ``docs/`` folder, beside the release notes. Player
#: text (``src/ui/nk_ui_text.h``) that names ``docs/<page>`` sends the reader here, so each page it
#: names is listed; every other page is only under ``source/docs/``.
RELEASE_DOCS = ("PREVIEW_RELEASE.md", "SETUP.md", "SMOKE_TEST.md", "FAILURE_CODES.md", "COMPATIBILITY.md")


def _leave_out_unshown_media(source: Path, pages: list[Path]) -> list[str]:
    """Remove the pictures and clips in ``source``'s docs/media that none of ``pages`` links or shows (#5987).

    They are the project website's, which has its own copies. Returns the names removed.
    """
    shown = {path for page in pages for path in lint_docs.linked_files(page)}
    media = source / "docs" / "media"
    unshown = sorted(path for path in media.rglob("*") if path.is_file() and path not in shown)
    for path in unshown:
        path.unlink()
    return [path.relative_to(media).as_posix() for path in unshown]


def stage_release_docs(layout: Path, version: str) -> list[str]:
    """Stage a release archive's reader pages and check their links before either layout is sealed.

    Returns the files of source/docs/media left out because no page in the layout shows them.
    """
    if not re.fullmatch(_VERSION, version):
        raise InstallError(f"Invalid release version: {version}")
    layout = layout.resolve()
    _stage_tree(layout)  # Refuse links, junctions and leftover export metadata before writing.
    source = layout / "source"
    docs = layout / "docs"
    docs.mkdir(exist_ok=True)
    notes = f"RELEASE_NOTES_v{version}.md"
    for name in (*RELEASE_DOCS, notes):
        shutil.copyfile(source / "docs" / name, docs / name)
    copies = [*layout.glob("*.md"), *docs.rglob("*.md")]
    for page in copies:
        prefix = Path(os.path.relpath(source / page.parent.relative_to(layout), page.parent)).as_posix()
        text = page.read_text(encoding="utf-8")
        linked = lint_docs.relocate_doc_links(text, prefix, keep_local=page.parent)
        if linked != text:
            page.write_text(linked, encoding="utf-8", newline="\n")
    # The approved bundle's notices are already attested. Never edit them here.
    pages = [*copies, *(layout / "bin").glob("*.md"), *source.rglob("*.md")]
    left_out = _leave_out_unshown_media(source, [*pages, *source.rglob("*.html")])
    for page in pages:
        root = source if page.is_relative_to(source) else layout
        problems = lint_docs.lint_doc_links_and_topology(page, root)
        if problems:
            raise InstallError("\n".join(problems))
    linux = (layout / "bin/nakagawa_player").is_file()
    path = f"docs/{notes}" if linux else f"docs\\{notes}"
    archive, player = ("tar.gz", "nakagawa_player") if linux else ("ZIP", "nakagawa_player.exe")
    (layout / "START HERE.txt").write_text(
        f"Nakagawa Recomp {version}\n\n"
        f"To check your download, open {path}.\n"
        f"Extract the whole {archive} into a new folder.\n"
        f"Open the bin folder and run {player}.\n"
        "To play a PSP game, you need your own copy.\n",
        encoding="utf-8", newline="\r\n",
    )
    return left_out


def is_auxiliary_asset(name: str) -> bool:
    """True when a name filter that skips checksum, signature, source and debug files drops ``name``."""
    lowered = name.lower()
    return any(token in lowered for token in _AUXILIARY_TOKENS)


def check_release_assets(names) -> list[str]:
    """Return the problems with a release's file names; empty when the contract holds (#1876).

    One ``nakagawa-recomp-<version>-windows-x64.zip`` and optionally one
    ``nakagawa-recomp-<version>-linux-x64.tar.gz`` and one ``nakagawa-recomp-<version>-android-arm64.apk``,
    each with its ``.sha256`` (and optionally that
    file's ``.minisig`` and post-quantum ``.minisig2``); the prerequisite source archive with its
    ``.sha256``; optionally the platform's installer ``nakagawa-recomp-<version>-windows-x64-setup.exe``
    with its ``.sha256`` (and optionally ``.minisig``), only beside that platform's ZIP; one version
    throughout; and nothing else a launcher's name filter would keep as a second candidate.

    The installer is not a name a filter drops. A launcher ranks the archive formats it can install and
    puts a ZIP ahead of an ``.exe`` (Quiver Launcher's ``FORMATS``: ``.zip`` first, ``.exe`` near the
    end), so the ZIP stays the one candidate and the installer is for people on the release page.
    """
    # Two explicit paths can supply different APKs with the same basename.
    # Keep each APK for the platform count, preserving desktop name deduplication.
    apks: list[str] = []
    others: set[str] = set()
    for name in names:
        if _PLAYER_APK.fullmatch(name):
            apks.append(name)
        else:
            others.add(name)
    names = sorted([*others, *apks])
    problems: list[str] = []
    players: dict[str, list[str]] = {}
    setups: list[re.Match[str]] = []
    versions: set[str] = set()
    for name in names:
        player = _PLAYER_ZIP.fullmatch(name) or _PLAYER_TAR.fullmatch(name) or _PLAYER_APK.fullmatch(name)
        source = _SOURCE_ZIP.fullmatch(name)
        setup = _SETUP_EXE.fullmatch(name)
        if player:
            players.setdefault(player[2], []).append(name)
        if setup:
            setups.append(setup)
        matched = player or source or setup
        if matched:
            versions.add(matched[1])
            continue
        checked = re.fullmatch(r"(nakagawa-recomp-.+\.(?:zip|exe|tar\.gz|apk))\.sha256(\.minisig2?)?", name)
        if checked and any(pattern.fullmatch(checked[1]) for pattern in
                           (_PLAYER_ZIP, _PLAYER_TAR, _PLAYER_APK, _SOURCE_ZIP, _SETUP_EXE)):
            # A signature signs the checksum file, so it needs the checksum and the archive both.
            needed = [checked[1]] + ([f"{checked[1]}.sha256"] if checked[2] else [])
            problems += [f"ASSET_ORPHAN: {name} has no {other}" for other in needed if other not in names]
        elif name.lower().endswith(_ARCHIVE_SUFFIXES) and not is_auxiliary_asset(name):
            problems.append(f"ASSET_SECOND_ARCHIVE: {name} would compete with the player archive; name it "
                            "nakagawa-recomp-<version>-windows-x64.zip or nakagawa-recomp-<version>-linux-x64.tar.gz, "
                            "or name it as a source, checksum or debug file")
        else:
            problems.append(f"ASSET_NAME_UNKNOWN: {name} is not a name the release contract lists")
    if "windows-x64" not in players:
        problems.append("ASSET_PLAYER_MISSING: no nakagawa-recomp-<version>-windows-x64.zip")
    for platform, found in players.items():
        if len(found) > 1:
            problems.append(f"ASSET_PLATFORM_DUPLICATE: {platform} has {len(found)} archives: {', '.join(found)}")
        for archive in found:
            if f"{archive}.sha256" not in names:
                problems.append(f"ASSET_CHECKSUM_MISSING: {archive}.sha256")
    for setup in setups:
        installer = setup.group(0)
        zips = [_PLAYER_ZIP.fullmatch(archive) for archive in players.get(setup[2], [])]
        if not any(found and found[1] == setup[1] for found in zips):
            problems.append(f"ASSET_INSTALLER_WITHOUT_ZIP: {installer} needs {setup[2]} ZIP of the same version "
                            "beside it; the installer is never the only download")
        if f"{installer}.sha256" not in names:
            problems.append(f"ASSET_CHECKSUM_MISSING: {installer}.sha256")
    sources = [name for name in names if _SOURCE_ZIP.fullmatch(name)]
    if not sources:
        problems.append("ASSET_SOURCE_MISSING: no nakagawa-recomp-<version>-prerequisite-sources.zip; the ZIP "
                        "bundles prerequisites and is published only with their source archive")
    elif len(sources) > 1:
        problems.append(f"ASSET_SOURCE_DUPLICATE: {', '.join(sources)}")
    problems += [f"ASSET_CHECKSUM_MISSING: {name}.sha256" for name in sources if f"{name}.sha256" not in names]
    if len(versions) > 1:
        problems.append(f"ASSET_VERSION_MIXED: {', '.join(sorted(versions))}")
    kept = [name for name in names if not is_auxiliary_asset(name) and name.lower().endswith(_ARCHIVE_SUFFIXES)
            and not _SETUP_EXE.fullmatch(name)]
    # The desktop catalogue ranks archives. Obtainium selects the APK separately.
    desktop = [n for platform, found in players.items() if platform != "android-arm64" for n in found]
    if sorted(kept) != sorted(desktop):
        problems.append("ASSET_FILTER_MISMATCH: a name filter that drops checksum, signature, source and debug "
                        f"files would leave {kept}, not the player archives")
    return problems


#: What this tool writes directly under ``dest`` (besides the marker). ``--uninstall`` removes
#: these and nothing else, so a file the user put beside them survives.
OWNED_ENTRIES = ("bin", "source", "nakagawa.ico")
#: In portable mode these stay in ``bin/`` (``NK_PORTABLE_MARKER`` and ``NK_PORTABLE_DATA_LEAF``
#: in src/core/nk_portable.h): the marker the user created and their data folder.
PORTABLE_MARKER = "portable.txt"
PORTABLE_DATA_LEAF = "data"


def _remove_path(path: Path) -> None:
    """Delete a file, link or folder tree; a link is unlinked, never followed."""
    try:
        if path.is_junction():
            os.rmdir(path)  # removes the junction itself; its target is never entered
        elif path.is_symlink() or path.is_file():
            path.unlink()
        elif path.is_dir():
            shutil.rmtree(path)
    except OSError as exc:
        raise InstallError(
            f"UNINSTALL_IN_USE: {path} could not be removed ({exc}); close the player and run "
            "the uninstall again") from exc


#: The keys every marker this tool wrote has (``stage_install`` writes more; they are checked
#: when present).
MARKER_REQUIRED_KEYS = ("schema_version", "source_commit", "platform", "player")


def _plain_name(value) -> bool:
    """A single file name: no folder part, no drive, no ``.`` or ``..``."""
    return (isinstance(value, str) and value not in ("", ".", "..")
            and not any(char in value for char in '/\\:\0'))


def _runtime_file_path(value: object) -> bool:
    """A ``runtime_files`` entry as ``stage_install`` records it: a file's path under ``bin/``, plain names
    joined by ``/`` (``SDL3.dll``, ``assets/redump/redump-psp.zip``). An absolute path, a drive or any other
    colon, a backslash, a NUL and an empty, ``.`` or ``..`` segment are all refused."""
    return isinstance(value, str) and all(_plain_name(segment) for segment in value.split("/"))


def _read_marker(dest: Path) -> dict:
    """The marker of ``dest`` once it passes the checks that make it this tool's own.

    A file named ``.nakagawa-install.json`` is not proof by itself: any folder can hold one.
    It must be a JSON object with the keys ``stage_install`` writes, and every path it lists
    must stay inside ``dest``. Anything else raises ``INSTALL_MARKER_INVALID`` and nothing
    has been touched."""
    marker = dest / MARKER

    def refuse(why: str) -> NoReturn:
        raise InstallError(
            f"INSTALL_MARKER_INVALID: {marker} {why}, so this tool will not trust it; nothing "
            "was removed. If it is not yours, delete the folder by hand")

    try:
        record = json.loads(marker.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        refuse(f"cannot be read as JSON ({exc})")
    if not isinstance(record, dict):
        refuse("is not a JSON object")
    missing = [key for key in MARKER_REQUIRED_KEYS if key not in record]
    if missing:
        refuse(f"lacks {', '.join(missing)}")
    version = record["schema_version"]
    if not isinstance(version, int) or isinstance(version, bool) or not 1 <= version <= SCHEMA_VERSION:
        refuse(f"has schema_version {version!r}, not 1 to {SCHEMA_VERSION}")
    player = record["player"]
    if not (isinstance(player, str) and player.startswith("bin/") and _plain_name(player[4:])):
        refuse(f"lists the player {player!r}, not bin/<file name>")
    files = record.get("runtime_files", [])
    if not isinstance(files, list):
        refuse("has runtime_files that is not a list")
    unsafe = [name for name in files if not _runtime_file_path(name)]
    if unsafe:
        refuse(f"lists the runtime file {unsafe[0]!r}, not a relative path of plain names inside bin/")
    integration = record.get("integration", [])
    if not isinstance(integration, list) or not all(isinstance(path, str) for path in integration):
        refuse("lists an integration entry that is not a path")
    root = dest.resolve()
    for relative in [player, *(f"bin/{name}" for name in files)]:
        try:
            (root / relative).resolve().relative_to(root)
        except ValueError:
            refuse(f"lists {relative}, which resolves outside {root}")
    return record


def _check_uninstall_destination(dest: Path) -> None:
    """Refuse a folder no install of this tool would be in: a drive root, the home folder, or
    a folder holding the home folder."""
    home = Path.home().resolve()
    if dest.parent == dest or dest == home or dest in home.parents:
        raise InstallError(
            f"UNINSTALL_DESTINATION_REFUSED: {dest} is a drive root or holds the home folder; "
            "name the folder the install was staged into")


def _starts_this_install(path: Path, dest: Path) -> bool:
    """Whether a recorded shortcut or entry starts a program in ``dest/bin``: the one proof that it is
    this copy's. Another copy installed later may have written its own under the same name (#5962)."""
    if path.suffix.lower() == ".lnk":
        target = read_shortcut_target(path) if IS_WINDOWS else ""
        return bool(target) and _in_this_bin(Path(target), dest)
    if path.suffix == ".desktop":
        player = desktop_entry_player(path)
        return player is not None and _in_this_bin(player, dest)
    return False


def _icon_of_this_install(path: Path, dest: Path) -> bool:
    """Whether a recorded path is the icon of an entry that starts this copy, or this tool's icon with no
    entry left to use it. Every copy's entry names the same icon file."""
    if path.suffix != ".png" or path.parts[-5:-1] != ("icons", "hicolor", "256x256", "apps"):
        return False
    entry = path.parents[4] / "applications" / f"{path.stem}.desktop"
    if entry.exists() or entry.is_symlink():
        return _starts_this_install(entry, dest)
    return path.name == DESKTOP_ICON_NAME


def plan_uninstall(dest: Path) -> dict:
    """What ``uninstall`` would remove and keep, without touching anything.

    Raises ``INSTALL_DESTINATION_NOT_OWNED`` for a folder without this tool's marker and
    ``INSTALL_MARKER_INVALID`` for one whose marker is not what ``stage_install`` writes."""
    dest = dest.resolve()
    _check_uninstall_destination(dest)
    _check_not_installer_owned(dest)
    if not (dest / MARKER).is_file():
        raise InstallError(
            f"INSTALL_DESTINATION_NOT_OWNED: {dest} has no {MARKER}, so this tool did not "
            "create it; remove an unpacked portable ZIP by deleting its folder")
    record = _read_marker(dest)
    remove: list[Path] = []
    keep: list[Path] = []
    # Use the host's name comparison for paths the player opens by their lowercase names.
    portable_names = (PORTABLE_DATA_LEAF, PORTABLE_MARKER)
    portable = False
    for name in OWNED_ENTRIES:
        entry = dest / name
        if not (entry.exists() or entry.is_symlink()):
            continue
        inner = (sorted(entry.iterdir()) if name == "bin" and entry.is_dir() and not entry.is_symlink()
                 and not entry.is_junction() else [])
        if any(os.path.normcase(child.name) in portable_names for child in inner):
            # Portable mode: the program goes, the user's data and their marker stay. The data stays
            # without the marker too: the guide says to set it aside to leave that mode (#5576).
            portable = True
            for child in inner:
                if os.path.normcase(child.name) in portable_names:
                    keep.append(child)
                else:
                    remove.append(child)
        else:
            remove.append(entry)
    leftovers = {f"{name}.old" for name in OWNED_ENTRIES}
    for child in sorted(dest.iterdir()):
        # A junction is not is_symlink() on Windows; it is listed itself and removed as a link,
        # never searched for portable data that would be another folder's files.
        if (child.name == "bin.old" and child.is_dir() and not child.is_symlink()
                and not child.is_junction()):
            # A crashed update can leave the previous bin/, with the user's portable data in it.
            inner = sorted(child.iterdir())
            if any(os.path.normcase(item.name) in portable_names for item in inner):
                for item in inner:
                    (keep if os.path.normcase(item.name) in portable_names else remove).append(item)
            else:
                remove.append(child)
        elif child.name.startswith(".staging-") or child.name in leftovers:
            remove.append(child)
    integration: list[Path] = []
    skipped: list[str] = []
    for recorded in record.get("integration", []):
        path = Path(recorded)
        if not path.is_absolute() or path.is_dir() or path.is_symlink():
            skipped.append(recorded)
        elif not path.exists():
            continue  # deleted by hand
        elif _starts_this_install(path, dest) or _icon_of_this_install(path, dest):
            integration.append(path)
        else:
            skipped.append(recorded)
    return {"dest": dest, "remove": remove, "keep": keep, "integration": integration,
            "skipped_integration": skipped, "portable": portable}


def uninstall(dest: Path, *, dry_run: bool = False) -> dict:
    """Remove an install this tool made; the module docstring says exactly what goes."""
    plan = plan_uninstall(dest)
    dest = plan["dest"]
    left_in_folder: list[str] = []
    if not dry_run:
        # The install first: if it is in use the shortcuts stay, still recorded, and a second
        # run finishes. The marker goes last so a half-done uninstall can be run again.
        for path in plan["remove"]:
            _remove_path(path)
        for path in plan["integration"]:
            _remove_path(path)
        if plan["keep"]:
            # The user's portable data lives here, so the install marker stays with it.
            left_in_folder = sorted(child.name for child in dest.iterdir())
        else:
            (dest / MARKER).unlink()
            left_in_folder = sorted(child.name for child in dest.iterdir())
            if not left_in_folder:
                dest.rmdir()
    return {"dest": str(dest), "dry_run": dry_run,
            "removed": [str(path) for path in plan["remove"]],
            "removed_integration": [str(path) for path in plan["integration"]],
            "skipped_integration": plan["skipped_integration"],
            "kept": [str(path) for path in plan["keep"]],
            "left_in_folder": left_in_folder}


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    parser.add_argument("--dest", type=Path,
                        help="install folder outside the source tree")
    parser.add_argument("--stage-release-docs", nargs=2, metavar=("LAYOUT", "VERSION"),
                        help="stage the release notes, leave out the docs/media files no packaged page shows, "
                             "and check the packaged pages offline")
    parser.add_argument("--assets-once", type=Path, metavar="LAYOUT",
                        help="instead of installing, take the fonts, the music and the disc list out of a release "
                             "layout's source/, where its bin/assets holds the same files")
    parser.add_argument("--portable-zip", type=Path,
                        help="instead of installing, write this reproducible portable ZIP from "
                             "--zip-stage")
    parser.add_argument("--portable-tar", type=Path,
                        help="instead of installing, write this reproducible Linux archive "
                             "(<name>.tar.gz, one top-level <name>/ folder) from --archive-stage")
    parser.add_argument("--check-assets", nargs="+", metavar="PATH",
                        help="check a release folder's file names (or the file names given) against the "
                             "one-archive-per-platform contract")
    parser.add_argument("--zip-stage", "--archive-stage", dest="zip_stage", type=Path,
                        help="the staged release folder --portable-zip or --portable-tar archives")
    parser.add_argument("--artifact-reference", type=Path,
                        help="independently approved pin JSON or verified layout for --portable-zip "
                             "or --portable-tar")
    parser.add_argument("--approved-bundle", type=Path,
                        help="separately verified candidate bundle for a layout reference")
    parser.add_argument("--attested-bundle", type=Path,
                        help="separately verified pre-sign bundle for a signed layout reference")
    parser.add_argument("--approved-prereqs", type=Path,
                        help="separately reconstructed pinned prerequisites for a layout reference")
    parser.add_argument("--original-bytes", action="append", type=Path, metavar="PATH", default=[],
                        help="with --portable-zip, --portable-tar or --scan-package: an uncompressed disc image, a "
                             "decrypted module or a folder of them, on this device only; a package file that shares "
                             f"{ORIGINAL_RUN_BYTES} or more bytes in a row with one is refused, filler and public tables "
                             f"left out; simple data, such as masks and flat pictures, counts only when there "
                             "is enough of it (limits: docs/PREVIEW_RELEASE.md; repeat for each input)")
    parser.add_argument("--scan-package", type=Path, metavar="PACKAGE",
                        help="instead of installing, scan a finished package (a folder, .zip, .apk or .tar.gz) for "
                             "bytes of the --original-bytes inputs")
    parser.add_argument("--record", type=Path,
                        help="with --portable-zip or --portable-tar, also write the archive's record (file "
                             "name, size, SHA-256, source commit) to this new file, the evidence a release "
                             "dry run compares")
    parser.add_argument("--source-date-epoch",
                        help="archive entry time as a Unix time (default: $SOURCE_DATE_EPOCH, else "
                             "the commit time of --revision)")
    default_player = default_player_path(IS_WINDOWS)
    parser.add_argument("--player", type=Path, default=default_player,
                        help=f"built player executable (default: build/{default_player.name})")
    parser.add_argument("--revision", default="HEAD",
                        help="committed revision exported as source/; with --portable-zip or --portable-tar, "
                             "the commit the stage's toolchain.json must name (default: HEAD)")
    parser.add_argument("--allow-player-source-mismatch", action="store_true",
                        help="warn instead of stopping when the player executable's build identity "
                             "stamp does not match the source commit being exported")
    parser.add_argument("--desktop-shortcut", action="store_true",
                        help=f"also write '{SHORTCUT_NAME}' on the Desktop (Windows), or a "
                             f"'{DESKTOP_ENTRY_NAME}' entry (Linux)")
    parser.add_argument("--start-menu-shortcut", action="store_true",
                        help=f"also write '{SHORTCUT_NAME}' in the Start menu (Windows); on Linux "
                             f"the same '{DESKTOP_ENTRY_NAME}' entry, which is the application menu")
    parser.add_argument("--shortcut", type=Path,
                        help="write the Windows shortcut at this exact .lnk path instead")
    parser.add_argument("--arguments", default=DEFAULT_ARGUMENTS,
                        help="player arguments in the shortcut (default: none)")
    parser.add_argument("--add-desktop-entry", action="store_true",
                        help=f"Linux: stage nothing; write the '{DESKTOP_ENTRY_NAME}' entry for the install "
                             "that is already in --dest, such as an unpacked release archive (--player "
                             "gives the player's file name, --arguments its arguments)")
    parser.add_argument("--remove-desktop-entry", action="store_true",
                        help=f"Linux: stage nothing; remove the '{DESKTOP_ENTRY_NAME}' entry and icon that "
                             "start the player in --dest")
    parser.add_argument("--uninstall", action="store_true",
                        help="remove the install in --dest and the shortcuts and desktop entries "
                             "it recorded; never the per-user data folders")
    parser.add_argument("--dry-run", action="store_true",
                        help="with --uninstall, list what would be removed and remove nothing")
    args = parser.parse_args(argv)
    if args.stage_release_docs is not None:
        if len(sys.argv[1:] if argv is None else argv) != 3:
            parser.error("--stage-release-docs takes only the layout and release version")
        layout, version = args.stage_release_docs
        try:
            for name in stage_release_docs(Path(layout), version):
                print(f"stage_install: left out source/docs/media/{name}; no page in the package shows it")
        except (InstallError, OSError, UnicodeError) as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.assets_once is not None:
        if len(sys.argv[1:] if argv is None else argv) != 2:
            parser.error("--assets-once takes only the layout")
        try:
            print(f"stage_install: {keep_assets_once(args.assets_once.resolve())} second copies left out of source/")
        except (InstallError, OSError) as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.portable_zip is not None and args.portable_tar is not None:
        parser.error("--portable-zip and --portable-tar write one archive each; run the tool once per archive")
    archive = args.portable_zip if args.portable_zip is not None else args.portable_tar
    if args.record is not None and archive is None:
        parser.error("--record goes with --portable-zip or --portable-tar")
    if archive is None and any(path is not None for path in
                               (args.artifact_reference, args.approved_bundle, args.approved_prereqs,
                                args.attested_bundle)):
        parser.error("release reference options go with --portable-zip or --portable-tar")
    if args.original_bytes and archive is None and args.scan_package is None:
        parser.error("--original-bytes goes with --portable-zip, --portable-tar or --scan-package")
    if args.scan_package is not None:
        given = [item.split("=", 1)[0] for item in (sys.argv[1:] if argv is None else argv) if item.startswith("--")]
        if not args.original_bytes or not {"--scan-package", "--original-bytes"}.issuperset(given):
            parser.error("--scan-package needs --original-bytes and goes with no other option")
        try:
            files = scan_original_bytes(args.scan_package, original_input_files(args.original_bytes))
        except InstallError as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        print(f"stage_install: original bytes scan: PASS ({files} package files)")
        return 0
    if args.dry_run and not args.uninstall:
        parser.error("--dry-run goes with --uninstall")
    if args.add_desktop_entry or args.remove_desktop_entry:
        flag = "--add-desktop-entry" if args.add_desktop_entry else "--remove-desktop-entry"
        if (args.add_desktop_entry and args.remove_desktop_entry) or args.dest is None or args.uninstall \
                or archive is not None or args.zip_stage is not None or args.check_assets is not None \
                or args.desktop_shortcut or args.start_menu_shortcut or args.shortcut is not None:
            parser.error(f"{flag} needs --dest and stages nothing: it goes with no other mode or shortcut flag")
        try:
            if IS_WINDOWS:
                raise InstallError(f"INSTALL_DESKTOP_ENTRY_UNSUPPORTED: {flag} writes a Linux desktop "
                                   "entry; on Windows use --desktop-shortcut or --start-menu-shortcut")
            if args.add_desktop_entry:
                entry, _icon = add_desktop_entry(args.dest, args.arguments, args.player.name)
                print(f"stage_install: desktop entry {entry}")
            else:
                removed = remove_desktop_entry(args.dest)
                for path in removed:
                    print(f"stage_install: removed {path}")
                if not removed:
                    print("stage_install: no desktop entry to remove")
        except InstallError as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        return 0
    if args.uninstall:
        if args.dest is None or archive is not None or args.zip_stage is not None:
            parser.error("--uninstall needs --dest and cannot be combined with --portable-zip or --portable-tar")
        try:
            summary = uninstall(args.dest, dry_run=args.dry_run)
        except InstallError as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        print(json.dumps({"event": "uninstall", **summary}, sort_keys=True))
        return 0
    if args.check_assets is not None:
        paths = [Path(item) for item in args.check_assets]
        if len(paths) == 1 and paths[0].is_dir():
            names = [child.name for child in paths[0].iterdir()]
        else:
            names = [item.name for item in paths]
        problems = check_release_assets(names)
        for problem in problems:
            print(f"stage_install: FAIL: {problem}", file=sys.stderr)
        return 1 if problems else 0
    if archive is not None or args.zip_stage is not None:
        if archive is None or args.zip_stage is None or args.dest is not None:
            parser.error("--portable-zip (or --portable-tar) and --zip-stage (or --archive-stage) go together, "
                         "without --dest")
        tar = args.portable_tar is not None
        kind, label, key = ("TAR", "archive", "tar") if tar else ("ZIP", "ZIP", "zip")
        try:
            if tar:
                _tar_root_name(archive)  # a misnamed archive is refused before anything else is checked
            record_path = (None if args.record is None
                           else _check_record_path(args.record, archive, args.zip_stage,
                                                   args.artifact_reference, args.approved_bundle,
                                                   args.approved_prereqs, args.attested_bundle, kind=kind))
            expected_commit = resolve_commit(args.revision)
            epoch = resolve_source_date_epoch(args.source_date_epoch, revision=args.revision)
            writer = write_portable_tar if tar else write_portable_zip
            summary = writer(args.zip_stage, archive, source_date_epoch=epoch,
                             expected_commit=expected_commit, artifact_reference=args.artifact_reference,
                             approved_bundle=args.approved_bundle, approved_prereqs=args.approved_prereqs,
                             attested_bundle=args.attested_bundle, original_bytes=args.original_bytes)
            if record_path is not None:
                try:
                    record_path.parent.mkdir(parents=True, exist_ok=True)
                    with record_path.open("xb") as output:
                        output.write(portable_tar_record(summary) if tar else portable_zip_record(summary))
                except OSError as exc:
                    raise InstallError(f"PORTABLE_RECORD_UNWRITTEN: {args.record}: {exc}; the {label} "
                                       f"{summary[key]} was written, its record was not") from exc
        except InstallError as exc:
            print(f"stage_install: FAIL: {exc}", file=sys.stderr)
            return 1
        # Only in this event: the record two builds compare must not depend on who held a game.
        scan = "PASS" if args.original_bytes else "NOT_RUN"
        print(json.dumps({"event": f"portable-{key}", "original_bytes_scan": scan, **summary}, sort_keys=True))
        return 0
    if args.dest is None:
        parser.error("--dest is required unless --portable-zip or --portable-tar is given")
    try:
        if args.shortcut is not None and not IS_WINDOWS:
            raise InstallError("INSTALL_SHORTCUT_UNSUPPORTED: --shortcut writes a Windows .lnk; "
                               "on Linux use --desktop-shortcut")
        shortcuts: list[Path] = []
        player_name = args.player.resolve().name  # the staged name, which follows a link
        if IS_WINDOWS:
            if args.shortcut is not None:
                # Absolute, as uninstall accepts only an absolute recorded path.
                shortcuts.append(args.shortcut.absolute())
            else:
                if args.desktop_shortcut:
                    shortcuts.append(desktop_folder() / SHORTCUT_NAME)
                if args.start_menu_shortcut:
                    shortcuts.append(start_menu_folder() / SHORTCUT_NAME)
            # Every requested shortcut is checked before anything is staged or written, so a refusal leaves
            # nothing half done.
            for shortcut in shortcuts:
                _check_shortcut_not_another_copys(shortcut, args.dest.resolve())
            check_recorded_shortcuts(args.dest, player_name, shortcuts)
        elif args.desktop_shortcut or args.start_menu_shortcut:
            # Before staging, so an entry that is refused leaves nothing half done.
            check_desktop_entry(args.dest, args.arguments, player_name)
        else:
            check_recorded_desktop_entry(args.dest, player_name)
        record = stage_install(
            args.dest, args.player, revision=args.revision,
            allow_player_source_mismatch=args.allow_player_source_mismatch,
        )
        print(f"stage_install: staged {record['player']} and source {record['source_commit'][:12]} "
              f"into {args.dest.resolve()}")
        if not IS_WINDOWS:
            if args.desktop_shortcut or args.start_menu_shortcut:
                entry, icon = write_desktop_entry(args.dest, args.arguments, player_name)
                record_integration(args.dest, [entry, icon])
                print(f"stage_install: desktop entry {entry}")
        else:
            for shortcut in shortcuts:
                write_shortcut(shortcut, args.dest, args.arguments, player_name)
                # Recorded as each is written, so --uninstall removes it even if a later one fails.
                record_integration(args.dest, [shortcut])
                print(f"stage_install: shortcut {shortcut}")
    except InstallError as exc:
        print(f"stage_install: FAIL: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
