#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Write a portable Linux archive of a locally built native player (Experimental, #4257).

``make linux-portable`` runs this after ``make player``. It stages the player with
``tools/stage_install.py`` (the bundled ``libSDL3.so.0`` and ``libSDL3_ttf.so.0``, the UI
fonts, the notices, ``runtime-manifest.json`` and the ``source/`` export of the commit),
adds the root ``LICENSE``, ``NOTICE.md`` and ``CREDITS.md``, a ``README.txt`` and the
``nakagawa-recomp`` launcher script, and writes one ``.tar.gz`` whose entries all sit
under one folder named after it. Nothing is installed anywhere: the user unpacks the
archive into any folder and runs ``./nakagawa-recomp``.

The archive includes SDL3's headers for game builds. ``--check-bin dist/bin`` only checks a
staged x64 folder: every ELF in it has to run on Ubuntu 22.04 and Debian 12 (#5866).

The launcher checks the system before it starts the player and names what is missing:
the CPU architecture, the glibc loader and version the bundled files need (read here
with ``objdump -p``), each library ``ldd`` cannot find, and, as warnings, the Vulkan
loader and a Vulkan driver. ``./nakagawa-recomp --portable-check`` only reports;
``./nakagawa-recomp --portable-selftest`` runs the player's own headless checks
(``--version``, ``--help`` and an offscreen ``--screenshot`` of the launcher page, which
loads the bundled SDL3, SDL3_ttf and fonts) in a temporary data folder. Exit code 125
means something the archive needs is missing.

This is not the release's Linux archive: its name,
``nakagawa-recomp-portable-<commit>-linux-<arch>.tar.gz``, is one the release asset
contract refuses (``stage_install.check_release_assets``), and it carries no
independent artifact reference. The release's archive is ``stage_install.py
--portable-tar``.
"""

from __future__ import annotations

import argparse
import gzip
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
from typing import Callable

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

import nk_doctor_checks  # noqa: E402
import stage_install  # noqa: E402
import stage_runtime_dlls  # noqa: E402

#: The launcher script at the archive's top level, and the player it starts.
LAUNCHER_NAME = "nakagawa-recomp"
PLAYER_NAME = "nakagawa_player"
README_NAME = "README.txt"
#: The repository files copied to the archive's top level beside the launcher.
ROOT_FILES = ("LICENSE", "NOTICE.md", "CREDITS.md")
#: The exit code the launcher uses when something the archive needs is missing.
LAUNCHER_MISSING_EXIT = 125
#: ELF machine numbers this tool names: (uname -m, archive suffix).
ELF_MACHINES = {62: ("x86_64", "x64"), 183: ("aarch64", "arm64")}
ARCHIVE_PREFIX = "nakagawa-recomp-portable"
DEFAULT_OUT_DIR = ROOT / "build" / "linux-portable"

# Version definitions shared by Ubuntu 22.04 and Debian 12 on x86-64.
X64_LIMITS = {"GLIBC": "2.35", "GLIBCXX": "3.4.30", "CXXABI": "1.3.13", "GCC": "12.0.0"}
_HOST_VERSION = re.compile(r"\b(GLIBC|GLIBCXX|CXXABI|GCC)_([\w.]+)")


class PortableError(RuntimeError):
    """A named, fail-closed refusal (LINUX_PORTABLE_*)."""


Runner = Callable[[list[str]], "subprocess.CompletedProcess[str]"]


def _run(command: list[str]) -> subprocess.CompletedProcess[str]:
    return subprocess.run(command, capture_output=True, text=True, check=False, env={**os.environ, "LC_ALL": "C"})


def _version_key(version: str) -> tuple[int, ...]:
    return tuple(int(part) for part in version.split("."))


def elf_facts(path: Path) -> tuple[str, str, str]:
    """``(uname -m, archive arch, program interpreter)`` of a 64-bit little-endian ELF executable."""
    data = path.read_bytes()
    if len(data) < 64 or data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise PortableError(f"LINUX_PORTABLE_PLAYER_NOT_ELF: {path} is not a 64-bit little-endian ELF file")
    machine = struct.unpack_from("<H", data, 18)[0]
    if machine not in ELF_MACHINES:
        raise PortableError(f"LINUX_PORTABLE_ARCH_UNKNOWN: {path} is for ELF machine {machine}, "
                            f"not one of {sorted(ELF_MACHINES)}")
    phoff = struct.unpack_from("<Q", data, 32)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 54)
    interpreter = ""
    for index in range(phnum):
        offset = phoff + index * phentsize
        if offset + 56 > len(data):
            break
        p_type = struct.unpack_from("<I", data, offset)[0]
        if p_type == 3:  # PT_INTERP
            p_offset, = struct.unpack_from("<Q", data, offset + 8)
            p_filesz, = struct.unpack_from("<Q", data, offset + 32)
            interpreter = data[p_offset:p_offset + p_filesz].split(b"\0", 1)[0].decode("ascii", "replace")
            break
    if not interpreter.startswith("/") or any(ch in interpreter for ch in "'\"\\$`\n"):
        raise PortableError(f"LINUX_PORTABLE_PLAYER_NO_INTERPRETER: {path} names no usable program "
                            f"interpreter ({interpreter!r}); it must be a dynamically linked executable")
    uname, arch = ELF_MACHINES[machine]
    return uname, arch, interpreter


def glibc_needed(files: list[Path], run: Runner = _run, *, bin_dir: Path | None = None) -> str:
    """Read version references, including loader needs with no import in objdump -T."""
    newest = ""
    errors: list[str] = []
    for path in files:
        try:
            result = run(["objdump", "-p", str(path)])
        except OSError as exc:
            raise PortableError(f"LINUX_PORTABLE_OBJDUMP_MISSING: objdump could not run ({exc}); "
                                "install binutils") from exc
        if result.returncode != 0:
            raise PortableError(f"LINUX_PORTABLE_OBJDUMP_FAILED: objdump -p {path.name} exited "
                                f"{result.returncode}: {result.stderr.strip()}")
        name = path.relative_to(bin_dir).as_posix() if bin_dir else path.name
        needs: dict[str, str] = {}
        for family, version in _HOST_VERSION.findall(result.stdout.partition("Version References:")[2]):
            if not re.fullmatch(r"\d+(?:\.\d+)+", version):
                errors.append(f"{name}: unsupported {family}_{version}")
            elif family not in needs or _version_key(version) > _version_key(needs[family]):
                needs[family] = version
        if bin_dir is not None:
            print(f"{name}: " + " ".join(f"{key}_{needs[key]}" for key in X64_LIMITS if key in needs))
            for key, version in needs.items():
                if _version_key(version) > _version_key(X64_LIMITS[key]):
                    errors.append(f"{name} needs {key}_{version} (limit {key}_{X64_LIMITS[key]})")
        if "GLIBC" in needs and (not newest or _version_key(needs["GLIBC"]) > _version_key(newest)):
            newest = needs["GLIBC"]
    if errors:
        raise PortableError("LINUX_GLIBC_BASELINE_EXCEEDED: " + ", ".join(errors))
    if not newest:
        raise PortableError("LINUX_PORTABLE_GLIBC_UNKNOWN: no bundled file names a GLIBC_ version; "
                            "the player must be linked against glibc")
    return newest


def check_bundle(bin_dir: Path, run: Runner = _run) -> str:
    """Check the x64 player, libraries and nested showcase programs against ``X64_LIMITS``."""
    files = []
    try:
        entries, _ = stage_install._stage_tree(bin_dir)
        for name, path in entries:
            with path.open("rb") as stream:
                if stream.read(4) == b"\x7fELF":
                    files.append(path)
                elif ".so." in path.name or path.suffix == ".so":
                    raise PortableError(f"LINUX_PORTABLE_LIBRARY_NOT_ELF: {name}")
    except (stage_install.InstallError, OSError) as exc:
        raise PortableError(f"LINUX_PORTABLE_STAGE_INVALID: {exc}") from exc
    if bin_dir / PLAYER_NAME not in files:
        raise PortableError(f"LINUX_PORTABLE_PLAYER_NOT_ELF: expected {bin_dir / PLAYER_NAME}")
    return glibc_needed(files, run, bin_dir=bin_dir)


def _stage_headers(bin_dir: Path) -> None:
    """Give BUILD GAME the same SDL3 headers as the release bundle."""
    try:
        provider = nk_doctor_checks.discover_sdl3_provider()
        headers = provider.include_dir / "SDL3"
        if not (headers / "SDL.h").is_file() or not (headers / "SDL_vulkan.h").is_file():
            raise PortableError(f"LINUX_PORTABLE_HEADERS: missing SDL.h or SDL_vulkan.h in {headers}")
        if provider.import_lib.read_bytes() != (bin_dir / "libSDL3.so.0").read_bytes():
            raise PortableError("LINUX_PORTABLE_HEADERS: the SDL3 headers and staged library need the same build")
        dest = bin_dir / "include" / "SDL3"
        dest.mkdir(parents=True)
        for header in headers.glob("*.h"):
            if header.is_symlink() or not header.is_file():
                raise PortableError(f"LINUX_PORTABLE_HEADERS: expected a regular file at {header}")
            shutil.copyfile(header, dest / header.name)
    except (nk_doctor_checks.Sdl3ProviderError, OSError) as exc:
        raise PortableError(f"LINUX_PORTABLE_HEADERS: {exc}") from exc


def archive_name(commit: str, arch: str) -> str:
    """``nakagawa-recomp-portable-<12 hex>-linux-<arch>.tar.gz``."""
    if not re.fullmatch(r"[0-9a-f]{40}", commit):
        raise PortableError(f"LINUX_PORTABLE_COMMIT_INVALID: {commit!r} is not a full commit id")
    return f"{ARCHIVE_PREFIX}-{commit[:12]}-linux-{arch}{stage_install.TAR_SUFFIX}"


_LAUNCHER = r"""#!/bin/sh
# Nakagawa Recomp portable launcher (Experimental, #4257), written by tools/linux_portable.py.
#
#   ./nakagawa-recomp [player options]   check this system, then start bin/nakagawa_player
#   ./nakagawa-recomp --portable-check    only report what this system has and lacks
#   ./nakagawa-recomp --portable-selftest run the player's headless checks, then exit
#
# Exit code 125: something this archive needs is missing; each LINUX_PORTABLE_ line names it.
# Nothing is installed: the player keeps its data in the per-user folders, or beside
# itself in bin/data when bin/portable.txt exists.
set -u

NK_MACHINE='@MACHINE@'
NK_INTERPRETER='@INTERPRETER@'
NK_GLIBC_NEEDED='@GLIBC@'
NK_MISSING=@MISSING@

here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd -P) || exit "$NK_MISSING"
bin="$here/bin"
player="$bin/@PLAYER@"
failed=0
warned=0

say() { printf '%s\n' "$*" >&2; }
fail() { say "LINUX_PORTABLE_$1: $2"; failed=1; }
warn() { say "WARNING LINUX_PORTABLE_$1: $2"; warned=1; }

# version_ge A B: success when dotted version A is B or newer (2.4 < 2.34 < 2.100).
version_ge() {
    a=$1 b=$2
    while :; do
        case $a in *.*) ah=${a%%.*} a=${a#*.} ;; *) ah=$a a= ;; esac
        case $b in *.*) bh=${b%%.*} b=${b#*.} ;; *) bh=$b b= ;; esac
        ah=${ah%%[!0-9]*} bh=${bh%%[!0-9]*}
        ah=${ah:-0} bh=${bh:-0}
        [ "$ah" -gt "$bh" ] && return 0
        [ "$ah" -lt "$bh" ] && return 1
        [ -z "$a" ] && [ -z "$b" ] && return 0
    done
}

glibc_version() {
    v=$(getconf GNU_LIBC_VERSION 2>/dev/null) || v=
    case $v in "glibc "*) printf '%s\n' "${v#glibc }"; return 0 ;; esac
    v=$(ldd --version 2>/dev/null | sed -n '1s/.* \([0-9][0-9]*\.[0-9][0-9.]*\)$/\1/p')
    [ -n "$v" ] && printf '%s\n' "$v"
}

has_library() {
    for ldconfig in ldconfig /sbin/ldconfig /usr/sbin/ldconfig; do
        if command -v "$ldconfig" >/dev/null 2>&1; then
            "$ldconfig" -p 2>/dev/null | grep -q "^[[:space:]]*$1 "
            return
        fi
    done
    for dir in /lib64 /usr/lib64 "/lib/$NK_MACHINE-linux-gnu" "/usr/lib/$NK_MACHINE-linux-gnu" \
               /usr/lib /lib /usr/local/lib; do
        [ -e "$dir/$1" ] && return 0
    done
    return 1
}

has_vulkan_driver() {
    for file in ${VK_DRIVER_FILES:-} ${VK_ICD_FILENAMES:-}; do
        [ -f "$file" ] && return 0
    done
    dirs="${XDG_CONFIG_HOME:-${HOME:-/nonexistent}/.config}:${XDG_CONFIG_DIRS:-/etc/xdg}:/etc"
    dirs="$dirs:${XDG_DATA_HOME:-${HOME:-/nonexistent}/.local/share}:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}"
    old_ifs=$IFS
    IFS=:
    for dir in $dirs; do
        for file in "$dir"/vulkan/icd.d/*.json; do
            [ -f "$file" ] && { IFS=$old_ifs; return 0; }
        done
    done
    IFS=$old_ifs
    return 1
}

check_system() {
    machine=$(uname -m 2>/dev/null) || machine=unknown
    if [ "$machine" != "$NK_MACHINE" ]; then
        fail ARCH "this archive holds a $NK_MACHINE player; this machine is $machine"
        return
    fi
    if [ ! -x "$player" ]; then
        fail PLAYER_MISSING "$player is missing or not executable; unpack the whole archive again"
        return
    fi
    if [ ! -e "$NK_INTERPRETER" ]; then
        fail GLIBC_MISSING "$NK_INTERPRETER (the glibc program loader) is missing; this system has no glibc for $NK_MACHINE, and the player needs glibc $NK_GLIBC_NEEDED or newer"
        return
    fi
    have=$(glibc_version)
    if [ -z "$have" ]; then
        warn GLIBC_UNKNOWN "could not read this system's glibc version; the player needs glibc $NK_GLIBC_NEEDED or newer"
    elif version_ge "$have" "$NK_GLIBC_NEEDED"; then
        say "OK glibc $have (needs $NK_GLIBC_NEEDED or newer)"
    else
        fail GLIBC_TOO_OLD "this system has glibc $have; the player needs glibc $NK_GLIBC_NEEDED or newer (a newer distribution, or a build made on an older one)"
    fi
    glibc_failed=$failed
    if [ "$glibc_failed" != 0 ]; then
        say "SKIP libraries: they are checked once glibc is new enough"
    elif command -v ldd >/dev/null 2>&1; then
        libraries_ok=1
        for file in "$player" "$bin"/*.so*; do
            [ -f "$file" ] || continue
            report=$(LD_LIBRARY_PATH="$bin" ldd "$file" 2>&1)
            for lib in $(printf '%s\n' "$report" | sed -n 's/^[[:space:]]*\([^[:space:]]*\) => not found.*/\1/p' | sort -u); do
                fail LIBRARY_MISSING "$lib, which bin/${file##*/} needs, is not on this system"
                libraries_ok=0
            done
            for version in $(printf '%s\n' "$report" | sed -n "s/.*version .\([^']*\)' not found.*/\\1/p" | sort -u); do
                fail LIBRARY_VERSION_MISSING "bin/${file##*/} needs $version, which this system's libraries do not provide"
                libraries_ok=0
            done
        done
        [ "$libraries_ok" = 1 ] && say "OK every library the player and bin/*.so* need is bundled or on this system"
    else
        warn LDD_MISSING "ldd was not found, so the libraries were not checked"
    fi
    if has_library libvulkan.so.1; then
        say "OK Vulkan loader libvulkan.so.1"
    else
        warn VULKAN_LOADER_MISSING "libvulkan.so.1 (the Vulkan loader) was not found; the launcher can still open, but games need it (Ubuntu and Debian: libvulkan1)"
    fi
    if has_vulkan_driver; then
        say "OK a Vulkan driver (an icd.d manifest)"
    else
        warn VULKAN_DRIVER_MISSING "no Vulkan driver (vulkan/icd.d/*.json) was found; the launcher can still open, but games need one (Ubuntu and Debian: mesa-vulkan-drivers, or your GPU vendor's driver)"
    fi
}

selftest() {
    work=$(mktemp -d "${TMPDIR:-/tmp}/nakagawa-selftest.XXXXXX") || { say "LINUX_PORTABLE_SELFTEST: FAIL (no temporary folder)"; return 1; }
    trap 'rm -rf "$work"' EXIT
    result=0
    run() {
        XDG_CONFIG_HOME="$work/xdg-config" XDG_DATA_HOME="$work/xdg-data" XDG_CACHE_HOME="$work/xdg-cache" \
        XDG_STATE_HOME="$work/xdg-state" SDL_VIDEODRIVER=offscreen SDL_AUDIODRIVER=dummy \
            "$player" "$@" >"$work/out.txt" 2>&1
    }
    if run --version && grep -q '^Nakagawa Recomp ' "$work/out.txt"; then
        say "PASS --version: $(head -n 1 "$work/out.txt")"
    else
        say "FAIL --version:"; cat "$work/out.txt" >&2; result=1
    fi
    if run --help && grep -q '^Usage: nakagawa_player' "$work/out.txt"; then
        say "PASS --help"
    else
        say "FAIL --help:"; cat "$work/out.txt" >&2; result=1
    fi
    if run --user-data-root "$work/data" --screenshot "$work/page.bmp" &&
            [ "$(head -c 2 "$work/page.bmp" 2>/dev/null)" = BM ]; then
        say "PASS --screenshot: the launcher page was drawn offscreen with the bundled SDL3, SDL3_ttf and fonts"
    else
        say "FAIL --screenshot:"; cat "$work/out.txt" >&2; result=1
    fi
    if [ "$result" = 0 ]; then
        say "LINUX_PORTABLE_SELFTEST: PASS"
    else
        say "LINUX_PORTABLE_SELFTEST: FAIL"
    fi
    return "$result"
}

case ${1:-} in
    --portable-check)
        check_system
        [ "$failed" = 0 ] || exit "$NK_MISSING"
        [ "$warned" = 0 ] && say "LINUX_PORTABLE_CHECK: PASS" || say "LINUX_PORTABLE_CHECK: PASS with warnings"
        exit 0
        ;;
    --portable-selftest)
        check_system
        [ "$failed" = 0 ] || exit "$NK_MISSING"
        selftest
        exit $?
        ;;
esac

check_system >/dev/null 2>&1
if [ "$failed" != 0 ]; then
    failed=0 warned=0
    check_system
    say "Nakagawa Recomp cannot start on this system: the lines above name what is missing."
    exit "$NK_MISSING"
fi
exec "$player" "$@"
"""


_README = """Nakagawa Recomp, portable Linux archive (Experimental, #4257)
Built from commit {commit}. Needs: Linux on {machine}, glibc {glibc} or newer.

Start the player:            ./{launcher}
Check this system only:      ./{launcher} --portable-check
Run the headless self-test:  ./{launcher} --portable-selftest

Nothing is installed. The player keeps its library, settings and saves in your
per-user folders (~/.local/share/Nakagawa); create an empty bin/portable.txt to keep
them in bin/data instead. Delete this folder to remove the program.

Games use Vulkan: install your distribution's Vulkan loader and driver (Ubuntu and
Debian: libvulkan1 and mesa-vulkan-drivers). To build a game, install GCC 4.9 or
newer, GNU Make 4.0 or newer, Vulkan headers and CPython 3.14 or 3.15.
See source/docs/SETUP.md for the steps.

LICENSE, NOTICE.md and CREDITS.md are the project's; bin/THIRD_PARTY_NOTICES holds
the bundled libraries' notices and source/ holds the source of this commit.
SHA256SUMS.txt lists every other file's SHA-256.
"""


def launcher_script(*, machine: str, interpreter: str, glibc: str) -> str:
    """The launcher text for a player of ``machine`` that needs ``interpreter`` and ``glibc``."""
    for label, value in (("machine", machine), ("interpreter", interpreter), ("glibc", glibc)):
        if not value or any(ch in value for ch in "'\"\\$`\n"):
            raise PortableError(f"LINUX_PORTABLE_LAUNCHER_VALUE: {label} {value!r} cannot be written into the launcher")
    return (_LAUNCHER.replace("@MACHINE@", machine).replace("@INTERPRETER@", interpreter)
            .replace("@GLIBC@", glibc).replace("@MISSING@", str(LAUNCHER_MISSING_EXIT))
            .replace("@PLAYER@", PLAYER_NAME))


def _write_tar(stage: Path, partial: Path, root: str, epoch: int) -> tuple[int, int]:
    """Write ``stage`` under ``root/`` as a reproducible gzip tar; return (files, unpacked bytes)."""
    files, empty = stage_install._stage_tree(stage)
    folders = {name.removesuffix("/") for name in empty}
    for name, _ in files:
        parts = name.split("/")
        folders.update("/".join(parts[:count]) for count in range(1, len(parts)))
    entries: list[tuple[str, Path | None]] = [(f"{root}/{name}", None) for name in folders]
    entries += [(f"{root}/{name}", path) for name, path in files]
    entries.append((root, None))
    entries.sort(key=lambda item: (item[0] + ("/" if item[1] is None else "")).encode("utf-8"))
    total = 0
    with partial.open("wb") as raw, \
            gzip.GzipFile(filename="", mode="wb", fileobj=raw, compresslevel=stage_install.TAR_COMPRESS_LEVEL,
                          mtime=0) as compressed, \
            tarfile.TarFile(fileobj=compressed, mode="w", format=tarfile.PAX_FORMAT) as archive:
        for name, path in entries:
            if path is None:
                archive.addfile(stage_install._tar_info(name, epoch, mode=stage_install.TAR_DIR_MODE, size=None))
                continue
            size = path.stat().st_size
            mode = stage_install.TAR_EXEC_MODE if path.stat().st_mode & 0o111 else stage_install.TAR_FILE_MODE
            with path.open("rb") as source:
                archive.addfile(stage_install._tar_info(name, epoch, mode=mode, size=size), source)
            total += size
    return len(files), total


def build_portable(player: Path, out_dir: Path, *, repo: Path = ROOT,
                   stage: Callable[..., dict] = stage_install.stage_install,
                   verify_runtime: Callable[[Path], object] | None = stage_runtime_dlls.verify_runtime_manifest,
                   run: Runner = _run, source_date_epoch: str | None = None,
                   is_windows: bool = stage_install.IS_WINDOWS) -> dict:
    """Stage ``player`` and write the portable archive into ``out_dir``; return its summary."""
    if is_windows:
        raise PortableError("LINUX_PORTABLE_HOST: build the Linux archive on Linux; this host keeps no execute bits")
    player = Path(player).resolve()
    if not player.is_file():
        raise PortableError(f"LINUX_PORTABLE_PLAYER_MISSING: {player} was not found; build it with `make player`")
    machine, arch, interpreter = elf_facts(player)
    out_dir = Path(out_dir).resolve()
    work = Path(tempfile.mkdtemp(prefix="nk-linux-portable-"))
    try:
        dest = work / "install"
        try:
            record = stage(dest, player, repo=repo)
        except stage_install.InstallError as exc:
            raise PortableError(f"LINUX_PORTABLE_STAGE_FAILED: {exc}") from exc
        (dest / stage_install.MARKER).unlink(missing_ok=True)
        bin_dir = dest / "bin"
        if verify_runtime is not None:
            try:
                verify_runtime(bin_dir)
            except stage_runtime_dlls.StageError as exc:
                raise PortableError(f"LINUX_PORTABLE_RUNTIME_UNVERIFIED: {exc}") from exc
        commit = str(record.get("source_commit", ""))
        for name in ROOT_FILES:
            source = repo / name
            if not source.is_file():
                raise PortableError(f"LINUX_PORTABLE_ROOT_FILE_MISSING: {name} is not in {repo}")
            shutil.copyfile(source, dest / name)
        elves = [path for path in sorted(bin_dir.iterdir())
                 if path.is_file() and (path.name == player.name or ".so" in path.name)]
        glibc = glibc_needed(elves, run)
        _stage_headers(bin_dir)
        launcher = dest / LAUNCHER_NAME
        launcher.write_text(launcher_script(machine=machine, interpreter=interpreter, glibc=glibc),
                            encoding="utf-8", newline="\n")
        launcher.chmod(0o755)
        (dest / README_NAME).write_text(
            _README.format(commit=commit, machine=machine, glibc=glibc, launcher=LAUNCHER_NAME),
            encoding="utf-8", newline="\n")
        stage_install.write_sha256sums(dest)
        try:
            epoch = stage_install.resolve_source_date_epoch(source_date_epoch, repo=repo, revision=commit)
        except stage_install.InstallError as exc:
            raise PortableError(f"LINUX_PORTABLE_EPOCH: {exc}") from exc
        name = archive_name(commit, arch)
        out_dir.mkdir(parents=True, exist_ok=True)
        out = out_dir / name
        partial = out_dir / f".{name}.part"
        try:
            count, total = _write_tar(dest, partial, name.removesuffix(stage_install.TAR_SUFFIX), epoch)
            os.replace(partial, out)
        except stage_install.InstallError as exc:
            raise PortableError(f"LINUX_PORTABLE_STAGE_INVALID: {exc}") from exc
        finally:
            partial.unlink(missing_ok=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    return {
        "archive": str(out),
        "sha256": stage_install.sha256_file(out),
        "bytes": out.stat().st_size,
        "files": count,
        "unpacked_bytes": total,
        "source_commit": commit,
        "source_date_epoch": epoch,
        "machine": machine,
        "glibc_needed": glibc,
        "launcher": LAUNCHER_NAME,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0])
    parser.add_argument("--check-bin", type=Path, help="only check a staged Linux x64 bin folder")
    parser.add_argument("--player", type=Path, default=stage_install.default_player_path(False),
                        help="the built player (default: build/nakagawa_player)")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR,
                        help="the folder the archive is written to (default: build/linux-portable)")
    parser.add_argument("--source-date-epoch", default=None,
                        help="the entries' time (default: $SOURCE_DATE_EPOCH, else the commit's time)")
    args = parser.parse_args(argv)
    try:
        if args.check_bin is not None:
            check_bundle(args.check_bin)
            return 0
        summary = build_portable(args.player, args.out_dir, source_date_epoch=args.source_date_epoch)
    except PortableError as exc:
        print(f"linux_portable: FAIL {exc}", file=sys.stderr)
        return 1
    print(json.dumps(summary, indent=2, sort_keys=True))
    print(f"LINUX_PORTABLE: PASS {summary['archive']} (glibc {summary['glibc_needed']} or newer; "
          f"unpack it and run ./{LAUNCHER_NAME} --portable-selftest)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
