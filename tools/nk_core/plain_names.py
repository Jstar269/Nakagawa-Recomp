# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Names that the build tools can read, for folders whose own names they can't.

GNU Make and binutils read names in the PC's code page, and Make passes some recipes through a batch
file, which cmd.exe reads in the console's. So ``Łukasz`` never arrives on an English PC, and ``José``
arrives as another name half way. An apostrophe or an ampersand ends a name early. An installation,
its data and the temporary folder are all below the user folder (#5618).
GCC itself, Python and the player read such names. Make splits a name at a space on every system,
so a folder that a build writes to gets another name for that too (#5707).
"""

from __future__ import annotations

import ctypes
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile


class PlainNameError(RuntimeError):
    """A folder has no name the build tools can read, and none could be made."""


#: What Make, the shell it starts and the compiler's options take for something else than a name. A
#: space is not here: most routes quote it, and one that can't asks ``PlainNames.name`` for ``no_spaces``.
_SPECIAL = frozenset("$%#&|<>^',;`()=[]{}*?")


def needs_plain_name(rendered: str) -> bool:
    """Whether a build on Windows has to call this folder or file by another name."""
    return sys.platform == "win32" and (not rendered.isascii() or not _SPECIAL.isdisjoint(rendered))


def _has_space(text: str) -> bool:
    return any(char.isspace() for char in text)


def _is_odd(part: str, no_spaces: bool) -> bool:
    """Whether this part of a path needs another name. ``no_spaces`` is for a path in a Make rule."""
    if needs_plain_name(part):
        return True
    return no_spaces and (_has_space(part) or not _SPECIAL.isdisjoint(part))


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
    ``Łukasz`` or ``O'Brien``, which it takes for a short one already, and none at all on many
    second drives and USB sticks (#5707), so that folder gets a
    junction in a new folder of ProgramData. mkdtemp gives that a random name, fails when it exists, and makes it
    with mode 0o700, which on Windows gives access to its owner, the system and administrators
    only. The junctions go when the process ends. A process that was stopped leaves its folder.
    Each folder is noted in the user's temporary folder, and the next build removes the noted ones.

    Other systems have no 8.3 names: there the folder gets a symbolic link in a new private folder of
    the temporary folder. What a stopped process leaves there goes when the system empties it.
    """

    PREFIX = "nakagawa-build-"

    def __init__(self) -> None:
        self._names: dict[str, Path] = {}
        self._folder: Path | None = None
        self._links = 0

    def name(self, path: Path, *, no_spaces: bool = False) -> Path:
        """``path`` under a plain name, itself when it has one. PlainNameError when there is none.

        With ``no_spaces``, a name that Make can also carry in a rule: without a space.

        The folder that gets the name is the last one whose own is not plain. What is below it keeps
        its place, so a tool still finds ``../include`` beside its ``bin``.
        """
        if not _is_odd(path.as_posix(), no_spaces):
            return path
        parts = Path(os.path.abspath(path)).parts
        last = max(index for index, part in enumerate(parts) if _is_odd(part, True))
        folder = Path(*parts[:last + 1])
        key = os.path.normcase(folder)
        if key not in self._names:
            short = windows_short_path(folder)
            if short is None or _is_odd(short.as_posix(), True):
                short = self._link(folder)
            self._names[key] = short
        return self._names[key].joinpath(*parts[last + 1:])

    def _link(self, path: Path) -> Path:
        """A junction to ``path`` in a new private folder, or a symbolic link outside Windows."""
        import atexit

        parent = _names_parent()
        try:
            if self._folder is None:
                if _is_odd(parent.as_posix(), True):
                    raise OSError("that folder's own name is not plain")
                for folder in left_over():
                    _remove(folder)
                self._folder = Path(tempfile.mkdtemp(prefix=f"{self.PREFIX}{os.getpid()}-", dir=parent))
                atexit.register(self.close)
                if sys.platform == "win32":
                    note = _notes() / self._folder.name
                    note.parent.mkdir(exist_ok=True)
                    note.write_text(str(self._folder), encoding="utf-8")
            # A new number each time: a link that failed may still be there.
            link = self._folder / str(self._links)
            self._links += 1
            if sys.platform == "win32":
                import _winapi

                _winapi.CreateJunction(os.path.abspath(path), str(link))
            else:
                link.symlink_to(os.path.abspath(path), target_is_directory=True)
            # A network folder, say, is accepted as a target and can't be opened.
            if not os.path.samefile(link, path):
                raise OSError("it does not lead to the folder")
        except OSError as exc:
            raise PlainNameError(
                f"The build tools can't read the folder name {str(path)!r}, and another name for it "
                f"could not be made in {parent} ({exc.strerror or exc}). Use folders with plain "
                "letters and no spaces for Nakagawa and its data (--user-data-root).") from exc
        return link

    def close(self) -> None:
        if self._folder is not None:
            _remove(self._folder)
        self._folder = None
        self._names.clear()


NAMES = PlainNames()


def _names_parent() -> Path:
    if sys.platform != "win32":
        return Path(os.path.realpath(tempfile.gettempdir()))
    return Path(os.environ.get("ProgramData") or "C:/ProgramData")


def _notes() -> Path:
    # By its own name: the temporary folder can have one of ours, which goes first.
    return Path(os.path.realpath(tempfile.gettempdir())) / "nakagawa-build-names"


def left_over() -> list[Path]:
    """The noted folders whose build has ended without removing them.

    A note counts only for a folder directly in ProgramData that has the note's own name.
    """
    folders = []
    parent = os.path.normcase(_names_parent())
    try:
        noted = sorted(_notes().iterdir())
    except OSError:
        return []
    for note in noted:
        match = re.fullmatch(rf"{PlainNames.PREFIX}([0-9]{{1,10}})-[a-z0-9_]+", note.name)
        try:
            folder = Path(note.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if match and folder.name == note.name and os.path.normcase(folder.parent) == parent and \
                int(match[1]) < 1 << 32 and \
                not _process_runs(int(match[1])):
            folders.append(folder)
    return folders


def _remove(folder: Path) -> None:
    """Remove one of our folders with its junctions, and its note once it is gone."""
    note = _notes() / folder.name
    try:
        if _is_own_folder(folder):
            for link in folder.iterdir():
                # rmdir takes the junction, and unlink the link, never what it points to.
                if link.is_junction():
                    link.rmdir()
                elif link.is_symlink():
                    link.unlink()
            folder.rmdir()
        note.unlink(missing_ok=True)
    except OSError:
        pass


def _is_own_folder(folder: Path) -> bool:
    """Whether ``folder`` is a real folder, not a link, that this user made.

    Asked of the folder itself, opened without following a link.
    """
    if sys.platform != "win32":
        try:
            details = folder.lstat()
        except OSError:
            return False
        return stat.S_ISDIR(details.st_mode) and details.st_uid == os.getuid()
    from ctypes import wintypes

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    advapi32 = ctypes.WinDLL("advapi32", use_last_error=True)
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p,
                                     wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.GetCurrentProcess.restype = wintypes.HANDLE
    kernel32.LocalFree.argtypes = [ctypes.c_void_p]
    kernel32.GetFileInformationByHandleEx.argtypes = [
        wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    advapi32.GetSecurityInfo.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.DWORD,
                                         ctypes.POINTER(ctypes.c_void_p), ctypes.c_void_p, ctypes.c_void_p,
                                         ctypes.c_void_p, ctypes.POINTER(ctypes.c_void_p)]
    advapi32.OpenProcessToken.argtypes = [wintypes.HANDLE, wintypes.DWORD, ctypes.POINTER(wintypes.HANDLE)]
    advapi32.GetTokenInformation.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD,
                                             ctypes.POINTER(wintypes.DWORD)]
    advapi32.EqualSid.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
    # READ_CONTROL | FILE_READ_ATTRIBUTES; every share; OPEN_EXISTING; backup semantics, open the link itself.
    handle = kernel32.CreateFileW(str(folder), 0x00020080, 7, None, 3, 0x02200000, None)
    if handle == wintypes.HANDLE(-1).value:
        return False
    token, descriptor, owner = wintypes.HANDLE(), ctypes.c_void_p(), ctypes.c_void_p()
    try:
        tag = (wintypes.DWORD * 2)()  # FILE_ATTRIBUTE_TAG_INFO: the attributes, the kind of link
        if not kernel32.GetFileInformationByHandleEx(handle, 9, tag, ctypes.sizeof(tag)):
            return False
        if tag[0] & 0x400 or not tag[0] & 0x10:  # REPARSE_POINT, DIRECTORY
            return False
        # SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION
        if advapi32.GetSecurityInfo(handle, 1, 1, ctypes.byref(owner), None, None, None,
                                    ctypes.byref(descriptor)) != 0:
            return False
        if not advapi32.OpenProcessToken(kernel32.GetCurrentProcess(), 8, ctypes.byref(token)):  # TOKEN_QUERY
            return False
        for kind in (1, 4):  # TokenUser, and TokenOwner, which new files get in an elevated process
            buffer, length = ctypes.create_string_buffer(256), wintypes.DWORD()
            if advapi32.GetTokenInformation(token, kind, buffer, len(buffer), ctypes.byref(length)) and \
                    advapi32.EqualSid(ctypes.c_void_p.from_buffer(buffer), owner):
                return True
        return False
    finally:
        if token:
            kernel32.CloseHandle(token)
        if descriptor:
            kernel32.LocalFree(descriptor)
        kernel32.CloseHandle(handle)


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


def name_in_use(path: Path) -> Path:
    """``path`` by the plain name that this build's environment has for it, if there is one.

    Make asks helper programs for folders, and one that resolves a folder gets its own name back.
    """
    if not needs_plain_name(path.as_posix()):
        return path
    for variable in ("PATH", *_FOLDER_VARIABLES):
        for entry in os.environ.get(variable, "").split(os.pathsep):
            if not entry or needs_plain_name(entry):
                continue
            plain, real = Path(entry), Path(os.path.realpath(entry))
            while plain != plain.parent:
                if path.is_relative_to(real):
                    named = plain / path.relative_to(real)
                    if not needs_plain_name(named.as_posix()):
                        return named
                if plain.name.lower() != real.name.lower():
                    break  # the folder that has the plain name; those above it differ
                plain, real = plain.parent, real.parent
    return path


_FOLDER_VARIABLES = ("MSYS_PATH", "VULKAN_SDK", "SDL3_DIR", "SDL3_PATH")


def use_for_tools() -> None:
    """Name the tool folders and the temporary folder so that Make and binutils can read them."""
    path = os.environ.get("PATH", "")
    # Windows' own folder for 32-bit programs has brackets on every PC, and no build tool is in it.
    programs = os.path.normcase(os.environ.get("ProgramFiles(x86)", ""))
    if needs_plain_name(path):
        folders = path.split(os.pathsep)
        for index, folder in enumerate(folders):
            if programs and (os.path.normcase(folder) + os.sep).startswith(programs + os.sep):
                continue
            if needs_plain_name(folder) and os.path.isdir(folder):
                try:
                    folders[index] = str(NAMES.name(Path(folder)))
                except PlainNameError:
                    pass  # not every folder on PATH holds a tool; a tool in this one is refused by name
        os.environ["PATH"] = os.pathsep.join(folders)
    for variable in ("TMP", "TEMP", "TMPDIR", *_FOLDER_VARIABLES):
        value = os.environ.get(variable, "")
        if needs_plain_name(value) and os.path.isdir(value):
            os.environ[variable] = str(NAMES.name(Path(value)))
    compiler = os.environ.get("CC", "")
    if os.path.isfile(compiler):
        os.environ["CC"] = program(compiler)
    # GCC resolves its own folder and hands the linker that name, unless it is told where its parts are.
    found = shutil.which(os.environ.get("CC") or "gcc")
    if found is not None and "GCC_EXEC_PREFIX" not in os.environ and needs_plain_name(os.path.realpath(found)):
        parts = Path(found).parent.parent / "lib" / "gcc"
        if parts.is_dir():
            os.environ["GCC_EXEC_PREFIX"] = parts.as_posix() + "/"


def program(command: str) -> str:
    """A program's path, by a name Make can read. A bare name is found on PATH."""
    if not needs_plain_name(command):
        return command
    return (NAMES.name(Path(command).parent) / Path(command).name).as_posix()
