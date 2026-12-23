# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Names that the build tools on Windows can read, for folders whose own names they can't.

GNU Make and binutils read names in the PC's code page, and Make passes some recipes through a batch
file, which cmd.exe reads in the console's. So ``Łukasz`` never arrives on an English PC, and ``José``
arrives as another name half way. An apostrophe or an ampersand ends a name early. An installation,
its data and the temporary folder are all below the user folder (#5618).
GCC itself, Python and the player read such names.
"""

from __future__ import annotations

import ctypes
import os
from pathlib import Path
import re
import sys
import tempfile


class PlainNameError(RuntimeError):
    """A folder has no name the build tools can read, and none could be made."""


#: What Make, the shell it starts and the compiler's options take for something else than a name. A
#: space is not here: each route quotes it or names the folder by its 8.3 form itself.
_SPECIAL = frozenset("$%#&|<>^',;`")


def needs_plain_name(rendered: str) -> bool:
    """Whether a build on Windows has to call this folder or file by another name."""
    return sys.platform == "win32" and (not rendered.isascii() or not _SPECIAL.isdisjoint(rendered))


def windows_short_path(path: Path) -> Path | None:
    # sys.platform, not os.name: type checkers narrow on it, so ctypes.windll needs no cast.
    if sys.platform != "win32":
        return None
    try:
        from ctypes import wintypes

        GetShortPathNameW = ctypes.windll.kernel32.GetShortPathNameW
        GetShortPathNameW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
        GetShortPathNameW.restype = wintypes.DWORD

        resolved_str = str(path.resolve())
        buf_size = 1024
        buf = ctypes.create_unicode_buffer(buf_size)
        needed = GetShortPathNameW(resolved_str, buf, buf_size)
        if needed > buf_size:
            buf = ctypes.create_unicode_buffer(needed)
            needed = GetShortPathNameW(resolved_str, buf, needed)
        if needed == 0:
            return None
        return Path(buf.value)
    except Exception:
        return None


class PlainNames:
    """Plain ASCII names for the folders a build uses (#5618).

    A folder gets its 8.3 name where that is plain. Windows makes none for a name such as
    ``Łukasz`` or ``O'Brien``, which it takes for a short one already, so that folder gets a
    junction in a new folder of ProgramData. mkdtemp gives that a random name, fails when it exists, and makes it
    with mode 0o700, which on Windows gives access to its owner, the system and administrators
    only. The junctions go when the process ends. A process that was stopped leaves its folder,
    and the next build removes it.
    """

    PREFIX = "nakagawa-build-"

    def __init__(self) -> None:
        self._names: dict[str, Path] = {}
        self._folder: Path | None = None

    def name(self, path: Path) -> Path:
        """``path`` under a plain name, itself when it has one. PlainNameError when there is none."""
        if not needs_plain_name(path.as_posix()):
            return path
        key = os.path.normcase(os.path.abspath(path))
        if key not in self._names:
            short = windows_short_path(path)
            if short is None or needs_plain_name(short.as_posix()):
                short = self._junction(path)
            self._names[key] = short
        return self._names[key]

    def _junction(self, path: Path) -> Path:
        if sys.platform != "win32":
            raise PlainNameError(f"{path} has no other name on this system")
        import _winapi
        import atexit

        parent = Path(os.environ.get("ProgramData") or "C:/ProgramData")
        try:
            if self._folder is None:
                if needs_plain_name(parent.as_posix()):
                    raise OSError("that folder's own name is not plain")
                self._remove_left_over(parent)
                self._folder = Path(tempfile.mkdtemp(prefix=f"{self.PREFIX}{os.getpid()}-", dir=parent))
                atexit.register(self.close)
            link = self._folder / str(len(self._names))
            _winapi.CreateJunction(os.path.abspath(path), str(link))
            # A network folder, say, is accepted as a target and can't be opened.
            if not os.path.samefile(link, path):
                raise OSError("it does not lead to the folder")
        except OSError as exc:
            raise PlainNameError(
                f"The build tools can't read the folder name {str(path)!r}, and another name for it "
                f"could not be made in {parent} ({exc.strerror or exc}). Use folders with plain "
                "letters for Nakagawa and its data (--user-data-root).") from exc
        return link

    @staticmethod
    def _remove(folder: Path) -> None:
        # rmdir takes the junction and never what it points to.
        try:
            for link in folder.iterdir():
                if link.is_junction():
                    link.rmdir()
            folder.rmdir()
        except OSError:
            pass

    def _remove_left_over(self, parent: Path) -> None:
        for folder in left_over(parent):
            self._remove(folder)

    def close(self) -> None:
        if self._folder is not None:
            self._remove(self._folder)
        self._folder = None
        self._names.clear()


NAMES = PlainNames()


def left_over(parent: Path) -> list[Path]:
    """The folders in ``parent`` whose build has ended without removing them."""
    folders = []
    for folder in parent.glob(f"{PlainNames.PREFIX}*-*"):
        pid = folder.name.removeprefix(PlainNames.PREFIX).partition("-")[0]
        if pid.isdigit() and not _process_runs(int(pid)):
            folders.append(folder)
    return folders


def _process_runs(pid: int) -> bool:
    if sys.platform != "win32":
        return True
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.OpenProcess.restype = ctypes.c_void_p
    handle = kernel32.OpenProcess(0x00100000, False, pid)  # SYNCHRONIZE
    if not handle:
        # 87 is ERROR_INVALID_PARAMETER: no such process. Another user's is refused with 5.
        return ctypes.get_last_error() != 87
    running = kernel32.WaitForSingleObject(ctypes.c_void_p(handle), 0) == 0x102  # WAIT_TIMEOUT
    kernel32.CloseHandle(ctypes.c_void_p(handle))
    return bool(running)


def real_names(text: str) -> str:
    """``text`` with the folders the junctions stand for, for a key that lasts longer than they do."""
    if PlainNames.PREFIX not in text:
        return text

    def target(match: re.Match[str]) -> str:
        try:
            real = os.readlink(match[0]).removeprefix("\\\\?\\")
        except OSError:
            return match[0]
        return real.replace("\\", "/") if "/" in match[0] else real

    return re.sub(rf"[A-Za-z]:[^\s\"']*?[\\/]{PlainNames.PREFIX}\d+-[^\\/\s\"']+[\\/]\d+",
                  target, text)


def use_for_tools() -> None:
    """Name the tool folders and the temporary folder so that Make and binutils can read them."""
    path = os.environ.get("PATH", "")
    if needs_plain_name(path):
        folders = path.split(os.pathsep)
        for index, folder in enumerate(folders):
            if needs_plain_name(folder) and os.path.isdir(folder):
                try:
                    folders[index] = str(NAMES.name(Path(folder)))
                except PlainNameError:
                    pass  # not every folder on PATH holds a tool; a tool in this one is refused by name
        os.environ["PATH"] = os.pathsep.join(folders)
    for variable in ("TMP", "TEMP", "TMPDIR", "MSYS_PATH"):
        value = os.environ.get(variable, "")
        if needs_plain_name(value) and os.path.isdir(value):
            os.environ[variable] = str(NAMES.name(Path(value)))
    compiler = os.environ.get("CC", "")
    if os.path.isfile(compiler):
        os.environ["CC"] = program(compiler)


def program(command: str) -> str:
    """A program's path, by a name Make can read. A bare name is found on PATH."""
    if not needs_plain_name(command):
        return command
    return (NAMES.name(Path(command).parent) / Path(command).name).as_posix()
