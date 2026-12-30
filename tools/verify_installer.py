# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Install the Windows installer into a temp folder, check it, and uninstall it (#2208, #324).

The check a built installer has to pass before it is a release asset:

1. a silent per-user install into a temp folder (no administrator);
2. every installed file equals the release package's ``SHA256SUMS.txt`` (the installer carries the
   ZIP's bytes), and nothing else but Inno's own ``unins000.*`` is there;
3. the Start-menu shortcut exists and carries the player's taskbar identity (``Nakagawa.Recomp``);
4. the uninstall entry is under HKCU only, never HKLM;
5. a silent uninstall removes the shortcut, the entry and the program, keeps a portable ``bin/data``,
   ``bin/portable.txt``, a file the person added, and the per-user data: before anything is installed the tool
   plants marker files in all five data folders under ``%LOCALAPPDATA%\\Nakagawa`` (``config``, ``data``,
   ``cache``, ``logs`` and ``saves``, plus a nested folder in ``data`` and ``saves``), creating any folder that is
   missing, checks that every marker keeps its original bytes, and at the end removes what it made;
6. an upgrade in place: it builds an older synthetic release with the pinned Inno Setup compiler (the package plus
   files a newer release dropped), installs it, adds files and changes one installed file, then runs this
   installer over it. The folder must then equal this package's ``SHA256SUMS.txt`` plus exactly the files the
   person added or changed: the dropped files and their emptied folder are gone. The upgrade and the
   following silent uninstall both keep the markers byte-identical. The uninstall keeps the person's files;
7. the optional Desktop shortcut (#5177). A Desktop shortcut of the same name that starts another copy (made here)
   stops Setup when the task is selected, and stays byte-identical through a refused install, through an install
   without the task and through its uninstall. With the task selected and no such shortcut, the upgrade of 6 makes
   the Desktop shortcut: it starts the installed player and carries the taskbar identity, and the uninstall
   removes it.

With ``--start-disc`` (a synthetic disc image), the installed player is also started, before anything of the
person's is beside it (#5733): ``--version``, ``--help`` and ``--stage-only``, in the install folder and in a copy
of it below a name with a space and accented letters. Its environment is made from nothing, with only Windows' own
folders on ``PATH``, so a DLL missing from the package is missing there too. The copy then loses its ``SDL3.dll``
and must refuse to start by the player's own check (#6168), which shows that this check sees a failed start.
``--start-only <folder>`` runs that part alone on any folder that holds ``bin/``, such as an unzipped release: it
installs nothing and touches no user data.

WARNING: it plants and removes marker files in the real ``%LOCALAPPDATA%\\Nakagawa`` folders, and writes the real
per-user uninstall entry, Start-menu shortcut and Desktop shortcut while it runs, because the installer uses those
places and not an environment variable. The check itself only adds and removes its own files: a shortcut that appears
at one of these places while it runs, and is not its own, is left there and named. The Setup it starts, and that one's
uninstaller, are Inno's: they delete a shortcut of that name (``.lnk``, ``.pif``; Setup ``.url`` too) that appears
while they run, and the check can't prevent it. So never run it where real Nakagawa data lives: use a throwaway
Windows user account, Windows Sandbox or a virtual machine (the hosted CI job runs it on a fresh runner). If an
installer under test ever deleted that data on a silent uninstall, this check would be the one that lost it.

It refuses to run when a shortcut of the name it tests (``.lnk``, ``.pif`` or ``.url``), in the Start menu or on the
Desktop, or the installer's uninstall entry already exists, so a PC with an installed copy keeps it. Windows only;
nothing here uses the network.

    python tools/verify_installer.py --installer <setup.exe> --package-dir <unpacked ZIP> [--iscc <ISCC.exe>]
        [--start-disc <disc.iso>]
    python tools/verify_installer.py --start-only <folder holding bin/> --start-disc <disc.iso>
"""

from __future__ import annotations

import argparse
import contextlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Callable, Iterable, Iterator

TOOLS = Path(__file__).resolve().parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import build_installer  # noqa: E402
import stage_install  # noqa: E402

#: The shortcut a release installer writes (nakagawa.iss, ShortcutName): the build's display
#: name. APP_ID is the installer's AppId, and DATA_FOLDER the folder under %LOCALAPPDATA% the
#: player keeps its data in; all three are the build's identity (stage_install.APP_IDENTITY, #3395).
DEFAULT_SHORTCUT_NAME = stage_install.APP_NAME
APP_ID = stage_install.APP_IDENTITY.installer_guid
DATA_FOLDER = stage_install.APP_IDENTITY.data_folder
UNINSTALL_KEY = rf"Software\Microsoft\Windows\CurrentVersion\Uninstall\{{{APP_ID}}}_is1"
SENTINEL_NAME = "installer-verify-sentinel.txt"
SENTINEL_BYTES = b"planted by tools/verify_installer.py; safe to delete\n"
#: Inno's own files, beside the program in the install folder.
INNO_OWN_PREFIX = "unins"


def compare_installed(package_dir: Path, installed_dir: Path) -> list[str]:
    """Differences between an install folder and the package it came from; empty when they match.

    ``unins000.*`` (Inno's uninstaller and its data) is the one allowed addition."""
    sums = build_installer.read_sums(package_dir)
    problems = []
    for problem in build_installer.compare_with_sums(installed_dir, sums):
        code, _, name = problem.partition(": ")
        if code == "UNLISTED" and "/" not in name and name.startswith(INNO_OWN_PREFIX):
            continue
        problems.append(problem)
    return problems


#: What the person adds beside the program; every install, upgrade and uninstall keeps it.
PERSON_FILES = ("bin/data/save.bin", "bin/portable.txt", "notes.txt")
#: The synthetic older release of the upgrade check: the package plus files a newer release dropped.
UPGRADE_VERSION = "0.0.0-upgrade-check"
UPGRADE_EPOCH = 1_700_000_000
UPGRADE_DROPPED_FOLDER = "installer-verify-dropped"
UPGRADE_DROPPED = ("bin/installer-verify-dropped.dll", f"{UPGRADE_DROPPED_FOLDER}/nested/old.txt")
#: Installed by the older release and then changed by the person, so it is no longer what Setup installed.
UPGRADE_EDITED = "bin/installer-verify-edited.txt"


def make_older_package(package_dir: Path, older_dir: Path) -> None:
    """A copy of the package that also holds ``UPGRADE_DROPPED`` and ``UPGRADE_EDITED``, with its own manifest."""
    shutil.copytree(package_dir, older_dir)
    for name in (*UPGRADE_DROPPED, UPGRADE_EDITED):
        path = older_dir / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(f"installed by the older release: {name}\n", encoding="utf-8")
    stage_install.write_sha256sums(older_dir)


def add_person_files(dest: Path) -> None:
    """A portable data folder, the portable switch and a note, as a person would leave them beside the program."""
    for name in PERSON_FILES:
        path = dest / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b"the person's own file")


def upgrade_problems(package_dir: Path, dest: Path) -> list[str]:
    """What an upgrade over ``make_older_package``'s install got wrong; empty when it is right.

    Right is: the folder equals the new package's ``SHA256SUMS.txt`` (plus Inno's ``unins000.*``) and holds
    exactly the person's files and the installed file they changed, and the dropped files' folder is gone."""
    kept = {*PERSON_FILES, UPGRADE_EDITED}
    problems = [problem for problem in compare_installed(package_dir, dest)
                if not (problem.startswith("UNLISTED: ") and problem.removeprefix("UNLISTED: ") in kept)]
    problems += [f"REMOVED_KEPT_FILE: {name}" for name in sorted(kept) if not (dest / name).is_file()]
    if (dest / UPGRADE_DROPPED_FOLDER).exists():
        problems.append(f"LEFT_FOLDER: {UPGRADE_DROPPED_FOLDER}")
    return problems


#: Every function that starts a program, from the help of Inno Setup ``PROGRAM_START_VERSION`` (ISHelp/isxfunc.xml
#: and, for ``ExecAndGetFirstLine``, the preprocessor's ISHelp/ispp.xml). The last two start regsvr32.exe; their help
#: does not say so, Inno's source does (Projects/Src/Setup.RegDLL.pas). A new Inno Setup may add one: look again.
PROGRAM_START_VERSION = "7.1.1"
PROGRAM_START_FUNCTIONS = (
    "Exec", "ExecAsOriginalUser", "ExecWithNativeSysDir",
    "ExecAndLogOutput", "ExecAndLogOutputWithNativeSysDir",
    "ExecAndCaptureOutput", "ExecAndCaptureOutputWithNativeSysDir",
    "ShellExec", "ShellExecAsOriginalUser",
    "ExecAndGetFirstLine",
    "RegisterServer", "UnregisterServer",
)
#: A call of one of them in a lowered script. Whole names only: ``NotExec(`` and ``ExecuteStep(`` are others.
_PROGRAM_START = rf"\b({'|'.join(name.lower() for name in PROGRAM_START_FUNCTIONS)})\s*\("


def egress_findings(script_text: str) -> list[str]:
    """Names in an Inno script that reach the network. A deterministic text test, like the repo's other egress tests.

    The one COM object the script may create is Windows' local scripting shell (it reads the shortcut a
    previous install left); any other ``CreateOleObject`` could be an HTTP client and is a finding."""
    lowered = script_text.lower()
    names = ("downloadtemporaryfile", "itdownload", "itd_", "winhttp", "urlmon", "wininet",
             "downloadpage", "tdownloadwizardpage",
             "shellexec('open', 'http", 'shellexec("open", "http',
             "powershell", "pwsh", "curl", "bitsadmin", "certutil", "invoke-webrequest", "iwr ")
    findings = [f"INSTALLER_NETWORK_CALL: {name}" for name in names if name in lowered]
    for pattern, label in (
        (_PROGRAM_START, "exec_call"),
        (r"\.\s*(?:run|exec)\s*\(", "shell_run_or_exec"),
    ):
        for match in re.finditer(pattern, lowered):
            findings.append(f"INSTALLER_NETWORK_CALL: {label}({match.group(0).strip()})")
    for match in re.finditer(r"createoleobject\s*\(([^)]*)\)", lowered):
        if match.group(1).strip() != "'wscript.shell'":
            findings.append(f"INSTALLER_NETWORK_CALL: createoleobject({match.group(1).strip()})")
    # The [Code] section names no URL (the [Setup] App*URL directives are only shown text), and
    # never runs a program that downloads, whatever the call's verb.
    code = _code_section(lowered)
    for scheme in sorted(set(re.findall(r"\b(https?|ftp)://", code))):
        findings.append(f"INSTALLER_NETWORK_CALL: {scheme}:// in [Code]")
    for match in re.finditer(rf"{_PROGRAM_START}([^;]*)", code):
        tools = sorted({tool for tool in _DOWNLOAD_TOOLS if re.search(rf"\b{tool}\b", match.group(2))})
        if tools:
            findings.append(f"INSTALLER_NETWORK_CALL: {match.group(1)}({', '.join(tools)})")
    return findings


#: Programs an Exec or ShellExec could start to reach the network.
_DOWNLOAD_TOOLS = ("curl", "wget", "powershell", "pwsh", "bitsadmin", "certutil", "mshta")

_SECTION_HEADER = re.compile(r"^[ \t]*\[([a-z]+)\][ \t]*$", re.MULTILINE)


def _code_section(lowered: str) -> str:
    """The ``[Code]`` section of a lowered Inno script; a text with no section header is all code."""
    headers = list(_SECTION_HEADER.finditer(lowered))
    if not headers:
        return lowered
    return "\n".join(lowered[header.end():(headers[i + 1].start() if i + 1 < len(headers) else len(lowered))]
                     for i, header in enumerate(headers) if header.group(1) == "code")


def setup_log_reason(log: Path) -> str:
    """Why Setup stopped, from its ``/LOG=`` file: the PrepareToInstall message when there is one (Setup exit 7),
    else the log's last lines. Empty when Setup wrote no log."""
    try:
        lines = log.read_text(encoding="utf-8-sig", errors="replace").splitlines()
    except OSError:
        return ""
    prepare = [line for line in lines if "PrepareToInstall" in line]
    shown = prepare or lines[-12:]
    return f" (Setup log {log.name}: " + " | ".join(line.strip() for line in shown) + ")" if shown else ""


def _hkcu_key_exists() -> bool:
    if sys.platform != "win32":
        return False
    import winreg
    try:
        winreg.CloseKey(winreg.OpenKey(winreg.HKEY_CURRENT_USER, UNINSTALL_KEY))
        return True
    except OSError:
        return False


def _hklm_key_exists() -> bool:
    if sys.platform != "win32":
        return False
    import winreg
    for view in (winreg.KEY_WOW64_64KEY, winreg.KEY_WOW64_32KEY):
        try:
            winreg.CloseKey(winreg.OpenKey(winreg.HKEY_LOCAL_MACHINE, UNINSTALL_KEY, 0, winreg.KEY_READ | view))
            return True
        except OSError:
            continue
    return False


def _wait_for(condition: Callable[[], bool], seconds: float = 90.0) -> bool:
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if condition():
            return True
        time.sleep(0.5)
    return condition()


#: The optional task that writes the Desktop shortcut (nakagawa.iss, [Tasks]), selected on Setup's command line.
SELECT_DESKTOP_TASK = "/TASKS=desktopicon"
#: Setup's exit code when PrepareToInstall refuses (Inno Setup's help, "Setup Exit Codes").
PREPARE_REFUSED = 7


#: What Setup deletes beside a shortcut before it writes the .lnk: the same name with each of these endings (Inno's
#: Projects/Src/Setup.Install.pas, CreateAnIcon; the uninstaller deletes the first two).
SETUP_DELETES = (".lnk", ".pif", ".url")


class CheckedShortcut:
    """A shortcut's place that this check and the Setup it runs write to, with what they put there.

    A person's own shortcut can appear at the same place while the check runs, and every copy of the player has the
    same taskbar identity. So the one there is this check's only when it holds the bytes the check put or found there,
    or when it starts a program in this run's own temporary folder. In doubt it is not, and is left alone."""

    def __init__(self, path: Path, temp: Path) -> None:
        self.path = path
        self._temp = temp
        self._data: bytes | None = None

    def there(self) -> bool:
        return self.path.exists()

    def _own_bytes(self) -> bytes | None:
        """What the shortcut holds now when it is this check's, else None."""
        try:
            found = self.path.read_bytes()
            # A start of the bytes put here is this check's too: it was stopped while it wrote them.
            if self._data is not None and self._data.startswith(found):
                return found
            target = stage_install.read_shortcut_target(self.path)
            if not target or not Path(target).resolve().is_relative_to(self._temp.resolve()):
                return None
            # Reading the target takes a moment: the one looked at must still be the one there.
            return found if self.path.read_bytes() == found else None
        except (OSError, stage_install.InstallError):
            return None

    def is_ours(self) -> bool:
        return self._own_bytes() is not None

    def put(self, copy: Path) -> bytes:
        """Write a shortcut that starts ``copy``, whole or not at all, and never over another; return its bytes."""
        staged = self._temp / "shortcut" / self.path.name
        staged.parent.mkdir(exist_ok=True)
        stage_install.write_shortcut(staged, copy)
        self._data = staged.read_bytes()
        staged.unlink()
        try:
            with self.path.open("xb") as output:
                output.write(self._data)
        except FileExistsError as exc:
            self._data = None
            raise build_installer.InstallerError(
                f"INSTALLER_VERIFY_REFUSED: {self.path} appeared while the check ran and is not its own; it was left "
                "as it is") from exc
        return self._data

    def adopt(self) -> None:
        """Remember the shortcut that Setup made in the step before this."""
        self._data = self._own_bytes() or self._data

    def remove(self) -> str:
        """Remove the shortcut when it is this check's; why one is still there, or an empty text."""
        try:
            if not self.there():
                return ""
            if not self.is_ours():
                return f"{self.path} is not this check's and was left as it is"
            self.path.unlink()
        except OSError as exc:
            return f"cannot remove {self.path}: {exc}"
        self._data = None
        return ""


@contextlib.contextmanager
def _others_kept(shortcuts: Iterable[CheckedShortcut]) -> Iterator[None]:
    """Inno's uninstaller deletes the shortcuts Setup made by their names. One that is not this check's any more is
    written back. (Not one that takes the place of the check's own while the uninstaller runs.)"""
    others = {shortcut.path: shortcut.path.read_bytes() for shortcut in shortcuts
              if shortcut.there() and not shortcut.is_ours()}
    try:
        yield
    finally:
        for path, data in others.items():
            with contextlib.suppress(FileExistsError), path.open("xb") as output:
                output.write(data)


def desktop_shortcut_problem(desktop: Path, player: Path) -> str:
    """What is wrong with the Desktop shortcut Setup made for ``player``; empty when it is right."""
    if not desktop.is_file():
        return f"{desktop} was not created"
    target = stage_install.read_shortcut_target(desktop)
    try:
        ours = bool(target) and os.path.samefile(target, player)
    except OSError:
        ours = False
    if not ours:
        return f"{desktop} starts {target or 'nothing that can be read'}, not {player}"
    app_id = stage_install.read_shortcut_app_id(desktop)
    if app_id != stage_install.APP_USER_MODEL_ID:
        return f"{desktop} carries {app_id!r}, not {stage_install.APP_USER_MODEL_ID!r}"
    return ""


#: The per-user folders the uninstall opt-in may delete (assets/installer/nakagawa.iss, UserDataFolder).
USER_DATA_FOLDERS = ("config", "data", "cache", "logs", "saves")
NESTED_SENTINEL_FOLDERS = ("data", "saves")
SENTINEL_FOLDER_NAME = "installer-verify-nested"


class Sentinels:
    """Check that an upgrade or silent uninstall preserves the per-user markers byte for byte.
    Creates what is missing and removes only what it made."""

    def __init__(self, root: Path) -> None:
        self.root = root
        self.files: list[Path] = []
        self._created: list[Path] = []

    def _make_dir(self, path: Path) -> None:
        if path.is_symlink() or path.is_junction() or (path.exists() and not path.is_dir()):
            raise build_installer.InstallerError(f"INSTALLER_VERIFY_REFUSED: {path} is not a plain folder")
        if not path.exists():
            try:
                path.mkdir()
            except OSError as exc:
                raise build_installer.InstallerError(
                    f"INSTALLER_VERIFY_FAILED: cannot create {path}: {exc}"
                ) from exc
            self._created.append(path)

    def plant(self) -> None:
        if self.root.is_symlink() or self.root.is_junction() or (self.root.exists() and not self.root.is_dir()):
            raise build_installer.InstallerError(f"INSTALLER_VERIFY_REFUSED: {self.root} is not a plain folder")
        try:
            self.root.parent.mkdir(parents=True, exist_ok=True)
        except OSError as exc:
            raise build_installer.InstallerError(
                f"INSTALLER_VERIFY_FAILED: cannot create {self.root.parent}: {exc}"
            ) from exc
        self._make_dir(self.root)
        for name in USER_DATA_FOLDERS:
            folder = self.root / name
            self._make_dir(folder)
            places = [folder]
            if name in NESTED_SENTINEL_FOLDERS:
                nested = folder / SENTINEL_FOLDER_NAME
                self._make_dir(nested)
                places.append(nested)
            for place in places:
                marker = place / SENTINEL_NAME
                try:
                    marker.write_bytes(SENTINEL_BYTES)
                except OSError as exc:
                    raise build_installer.InstallerError(
                        f"INSTALLER_VERIFY_FAILED: cannot write {marker}: {exc}"
                    ) from exc
                self.files.append(marker)

    def problems(self) -> list[str]:
        """Report markers that are missing, unreadable, or no longer match the planted bytes."""
        if not self.files:
            return ["no sentinel was planted"]
        problems = []
        for path in self.files:
            try:
                with path.open("rb") as marker:
                    contents = marker.read(len(SENTINEL_BYTES) + 1)
            except FileNotFoundError:
                problems.append(f"missing marker: {path}")
            except OSError as exc:
                problems.append(f"unreadable marker: {path}: {exc}")
            else:
                if contents != SENTINEL_BYTES:
                    problems.append(f"changed marker: {path}")
        return problems

    def remove(self) -> None:
        for path in self.files:
            path.unlink(missing_ok=True)
        for path in reversed(self._created):
            try:
                path.rmdir()
            except OSError:
                pass  # something else is in it: leave it


def _hold_open(path: Path):
    """Open ``path`` the way a running program's image is open: others may read it, none may write or delete it.
    Returns a callable that releases it. Windows only."""
    if sys.platform != "win32":
        raise build_installer.InstallerError("INSTALLER_VERIFY_UNSUPPORTED: the installer runs on Windows only")
    import ctypes
    from ctypes import wintypes
    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.CreateFileW.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                                     wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    generic_read, share_read, open_existing = 0x80000000, 0x1, 3
    handle = kernel32.CreateFileW(str(path), generic_read, share_read, None, open_existing, 0, None)
    if handle in (None, wintypes.HANDLE(-1).value):
        raise build_installer.InstallerError(f"INSTALLER_VERIFY_FAILED: cannot hold {path} open")
    return lambda: kernel32.CloseHandle(handle)


#: Windows' own folders under %SystemRoot%, in Windows' order: all that is on a started player's PATH.
WINDOWS_PATH_FOLDERS = ("System32", "", "System32\\Wbem", "System32\\WindowsPowerShell\\v1.0")
#: A folder name as a person's own may be: a space and accented letters.
ACCENTED_FOLDER = "Ren\u00e9e \u00c9t\u00e9"
#: The DLL that the control takes away. The player loads it itself, names it and ends with its own exit code
#: (``NK_LAUNCH_EXIT_SDL`` in ``src/core/nk_launch.h``, #6168); Windows ends it with DLL_NOT_FOUND for any other.
CONTROL_DLL = "SDL3.dll"
CONTROL_EXIT = 10
DLL_NOT_FOUND = 0xC0000135
#: Exit codes Windows gives a program that never reached its own code, or crashed; it prints nothing for them.
WINDOWS_EXIT_MEANINGS = {
    DLL_NOT_FOUND: "STATUS_DLL_NOT_FOUND: a DLL the player needs is neither beside it nor in Windows' own folders",
    0xC0000139: "STATUS_ENTRYPOINT_NOT_FOUND: a DLL was found but lacks a function the player needs",
    0xC0000142: "STATUS_DLL_INIT_FAILED: a DLL was found but could not start",
    0xC000007B: "STATUS_INVALID_IMAGE_FORMAT: a DLL is damaged or for another kind of processor",
    0xC0000005: "STATUS_ACCESS_VIOLATION: the player crashed",
    0xC0000409: "STATUS_STACK_BUFFER_OVERRUN: the player stopped itself",
}
START_TIMEOUT = 60.0


def explain_exit(code: int) -> str:
    """An exit code in hex, with what it means when it is one of Windows' own."""
    value = code & 0xFFFFFFFF
    meaning = WINDOWS_EXIT_MEANINGS.get(value)
    return f"exit code 0x{value:08X}" + (f" ({meaning})" if meaning else "")


def windows_only_environment(system_root: str, home: Path) -> dict[str, str]:
    """A started player's whole environment: Windows' own folders on ``PATH`` and every user folder under ``home``.

    It is made from nothing, never from this process's environment less an entry, so nothing the build machine
    sets can reach the player. ``SDL_VIDEODRIVER`` is the no-window driver of the staging smoke, and with
    ``SR_WINDOW_HIDDEN`` the player prints a message instead of opening a box that nobody would close."""
    root = system_root.rstrip("\\")
    return {
        "SystemRoot": root,
        "windir": root,
        "SystemDrive": root[:2],
        "ComSpec": f"{root}\\System32\\cmd.exe",
        "PATH": ";".join(f"{root}\\{name}" if name else root for name in WINDOWS_PATH_FOLDERS),
        "PATHEXT": ".COM;.EXE;.BAT;.CMD",
        "USERPROFILE": str(home),
        "APPDATA": str(home / "AppData" / "Roaming"),
        "LOCALAPPDATA": str(home / "AppData" / "Local"),
        "TEMP": str(home / "AppData" / "Local" / "Temp"),
        "TMP": str(home / "AppData" / "Local" / "Temp"),
        "SDL_VIDEODRIVER": "offscreen",
        "SR_WINDOW_HIDDEN": "1",
    }


@contextlib.contextmanager
def _no_error_boxes():
    """Windows: a program started here that cannot load a DLL ends with its code, with no message box to wait for.

    A child process inherits the error mode; without this the box would hold it until the time limit."""
    if os.name != "nt":
        yield
        return
    import ctypes

    kernel32 = ctypes.WinDLL("kernel32")
    before = kernel32.SetErrorMode(0x0001 | 0x0002)  # SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX
    try:
        yield
    finally:
        kernel32.SetErrorMode(before)


def _start_player(folder: Path, arguments: list[str], home: Path) -> tuple[int | None, str]:
    """Start ``folder``'s player outside its folder; its exit code (None past the time limit) and its output."""
    environment = windows_only_environment(os.environ.get("SystemRoot", "C:\\Windows"), home)
    Path(environment["TEMP"]).mkdir(parents=True, exist_ok=True)
    Path(environment["APPDATA"]).mkdir(parents=True, exist_ok=True)
    try:
        with _no_error_boxes():
            done = subprocess.run([str(folder / "bin" / "nakagawa_player.exe"), *arguments], cwd=home,
                                  env=environment, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                  encoding="utf-8", errors="replace", timeout=START_TIMEOUT, check=False)
    except subprocess.TimeoutExpired:
        return None, ""
    return done.returncode, done.stdout + done.stderr


def start_problems(folder: Path, disc: Path, home: Path) -> list[str]:
    """What went wrong when ``folder``'s player was started three ways; empty when every start was right."""
    problems = []
    for arguments, expected in ((["--version"], "Nakagawa Recomp "), (["--help"], "Usage: nakagawa_player"),
                                ([f"--iso={disc}", "--stage-only"], "STAGING_RESULT status=PASS")):
        code, output = _start_player(folder, arguments, home)
        said = output.strip()[-2000:] or "no output"
        if code is None:
            problems.append(f"{arguments[-1]} in {folder} did not end in {START_TIMEOUT:.0f} s")
        elif code != 0:
            problems.append(f"{arguments[-1]} in {folder}: {explain_exit(code)}: {said}")
        elif expected not in output:
            problems.append(f"{arguments[-1]} in {folder} did not print {expected!r}: {said}")
    return problems


def check_player_starts(folder: Path, disc: Path, temp: Path) -> list[str]:
    """Start the player in ``folder`` (which holds ``bin/``) and in a copy below ``ACCENTED_FOLDER``, then prove
    that the check can fail. Return the names of the starts; raise ``InstallerError`` on the first wrong one."""
    if not disc.is_file():
        raise build_installer.InstallerError(f"INSTALLER_START_NO_DISC: {disc} does not exist")
    player = folder / "bin" / "nakagawa_player.exe"
    if not player.is_file():
        raise build_installer.InstallerError(f"INSTALLER_START_NO_PLAYER: {player} does not exist")
    # Long names: a hosted runner's TEMP is an 8.3 short one, and a person's folders are not.
    folder, disc, temp = folder.resolve(), disc.resolve(), temp.resolve()
    plain_home = temp / "start-home"
    accented = temp / ACCENTED_FOLDER
    accented_home = accented / "home"
    copy = accented / "Nakagawa Recomp"
    try:
        plain_home.mkdir()
        accented_home.mkdir(parents=True)
        shutil.copytree(folder, copy)
        accented_disc = accented / disc.name
        shutil.copy2(disc, accented_disc)
        problems = start_problems(folder, disc, plain_home) + start_problems(copy, accented_disc, accented_home)
        if problems:
            raise build_installer.InstallerError("INSTALLER_PLAYER_DOES_NOT_START: " + "; ".join(problems))
        # The control: without SDL3.dll the same start must fail, by the player's own check and with its exit
        # code. If it does not, this check can't tell a failed start and the starts above prove nothing. The
        # player looks for that file only beside itself, so the control says nothing about other folders.
        (copy / "bin" / CONTROL_DLL).rename(copy / "bin" / f"{CONTROL_DLL}.away")
        code, output = _start_player(copy, ["--version"], accented_home)
        if code != CONTROL_EXIT or CONTROL_DLL not in output:
            ended = "it did not end in time" if code is None else explain_exit(code)
            raise build_installer.InstallerError(
                f"INSTALLER_START_CONTROL_FAILED: without {CONTROL_DLL} the player must name it and end with "
                f"{explain_exit(CONTROL_EXIT)}, but: {ended}: {output.strip()[-2000:] or 'no output'}")
    finally:
        shutil.rmtree(accented, ignore_errors=True)
        shutil.rmtree(plain_home, ignore_errors=True)
    return ["installed folder", "accented folder", f"refused without {CONTROL_DLL}"]


def _cleanup_installs(folders: tuple[Path, ...], shortcuts: tuple[CheckedShortcut, ...],
                      silent_uninstall: list[str]) -> list[str]:
    """Remove what the check installed: each folder's install through its own uninstaller, and each of the
    ``shortcuts`` that is this check's. Returns one reason per step that failed or left a shortcut, so the caller
    still removes its sentinels and folders and then reports them."""
    failures: list[str] = []
    for folder in folders:
        uninstaller = folder / "unins000.exe"
        if _hkcu_key_exists() and uninstaller.is_file():
            with _others_kept(shortcuts):
                try:
                    subprocess.run([str(uninstaller), *silent_uninstall], capture_output=True, text=True, timeout=600,
                                   check=False)
                except (OSError, subprocess.SubprocessError) as exc:
                    failures.append(f"cannot run {uninstaller}: {exc}")
                _wait_for(lambda: not _hkcu_key_exists(), 60.0)
    if _hkcu_key_exists():
        failures.append(f"HKCU\\{UNINSTALL_KEY} is still there; uninstall {DEFAULT_SHORTCUT_NAME} from Settings > Apps")
    return failures + [why for why in (shortcut.remove() for shortcut in shortcuts) if why]


def _report_cleanup(failures: list[str], *, raise_error: bool) -> None:
    """Print each cleanup failure by name; with ``raise_error`` (no earlier failure in flight), fail the check."""
    for failure in failures:
        print(f"INSTALLER_VERIFY_CLEANUP_FAILED: {failure}", file=sys.stderr)
    if failures and raise_error:
        raise build_installer.InstallerError(
            f"INSTALLER_VERIFY_CLEANUP_FAILED: {len(failures)} cleanup step(s) failed: " + "; ".join(failures))


def verify_installer(installer: Path, package_dir: Path, *, shortcut_name: str = DEFAULT_SHORTCUT_NAME,
                     iscc: Path | None = None, start_disc: Path | None = None) -> dict:
    """Run the whole check; raise ``InstallerError`` on the first failure. Windows only.

    With ``start_disc`` the installed player is started too (``check_player_starts``).

    ``iscc`` is the pinned compiler for the upgrade leg's older installer (default: ``build_installer.find_iscc``)."""
    if os.name != "nt":
        raise build_installer.InstallerError("INSTALLER_VERIFY_UNSUPPORTED: the installer runs on Windows only")
    installer = installer.resolve()
    package_dir = package_dir.resolve()
    start_menu = stage_install.start_menu_folder()
    shortcut = start_menu / f"{shortcut_name}.lnk"
    desktop = stage_install.desktop_folder() / f"{shortcut_name}.lnk"
    in_the_way = [str(path) for link in (shortcut, desktop) for path in map(link.with_suffix, SETUP_DELETES)
                  if path.exists()]
    if _hkcu_key_exists():
        in_the_way.append("the installer's uninstall entry")
    if in_the_way:
        raise build_installer.InstallerError(
            f"INSTALLER_VERIFY_REFUSED: already on this device: {', '.join(in_the_way)}; the check, or the Setup it runs, "
            "would replace or remove it. Run it in a throwaway Windows user account, Windows Sandbox or a virtual "
            "machine with no installed copy")
    local = os.environ.get("LOCALAPPDATA")
    if not local:
        raise build_installer.InstallerError("INSTALLER_VERIFY_REFUSED: LOCALAPPDATA is not set")
    # Marker files in every per-user data folder (made if missing, removed after): a silent uninstall must keep
    # them all. With none planted the check would prove nothing, so that is a failure of its own.
    sentinels = Sentinels(Path(local) / DATA_FOLDER)

    def fail(code: str, why: str):
        raise build_installer.InstallerError(f"{code}: {why}")

    def install(setup: Path, folder: Path, code: str, *options: str) -> None:
        log = Path(temp) / f"setup-{code.lower()}.log"
        done = subprocess.run([str(setup), *silent_install, *options, f"/DIR={folder}", f"/LOG={log}"],
                              capture_output=True, text=True, timeout=600, check=False)
        if done.returncode != 0:
            fail(code, f"{setup.name} exited {done.returncode}: {done.stdout}{done.stderr}{setup_log_reason(log)}")

    def clear(own: CheckedShortcut) -> None:
        """Remove the shortcut the check put there, before the next step."""
        why = own.remove()
        if why:
            fail("INSTALLER_VERIFY_REFUSED", why)

    def check_other_desktop_shortcut_kept(when: str) -> None:
        if not desktop.is_file() or desktop.read_bytes() != other_desktop:
            fail("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", f"another copy's {desktop} was changed or removed by {when}")

    def check_shortcut_and_entry() -> None:
        if not shortcut.is_file():
            fail("INSTALLER_NO_SHORTCUT", f"{shortcut} was not created")
        app_id = stage_install.read_shortcut_app_id(shortcut)
        if app_id != stage_install.APP_USER_MODEL_ID:
            fail("INSTALLER_SHORTCUT_IDENTITY", f"the shortcut carries {app_id!r}, not {stage_install.APP_USER_MODEL_ID!r}")
        if not _hkcu_key_exists():
            fail("INSTALLER_NO_UNINSTALL_ENTRY", f"HKCU\\{UNINSTALL_KEY} is missing")
        if _hklm_key_exists():
            fail("INSTALLER_WROTE_HKLM", "an uninstall entry exists under HKLM: the install was not per user")
        own_shortcut.adopt()

    def uninstall(folder: Path) -> list[str]:
        """Uninstall silently and return the files left in ``folder``."""
        with _others_kept((own_shortcut, own_desktop)):
            subprocess.run([str(folder / "unins000.exe"), *silent_uninstall], capture_output=True, text=True,
                           timeout=600, check=False)
        if not _wait_for(lambda: not _hkcu_key_exists() and not shortcut.exists()):
            fail("INSTALLER_UNINSTALL_INCOMPLETE", "the uninstall entry or the shortcut is still there after 90 s")
        _wait_for(lambda: not (folder / "unins000.exe").exists(), 30.0)
        return sorted(str(path.relative_to(folder)).replace("\\", "/") for path in folder.rglob("*") if path.is_file())

    silent_install = ["/VERYSILENT", "/SUPPRESSMSGBOXES", "/CURRENTUSER", "/NORESTART", "/SP-", "/NOCANCEL"]
    silent_uninstall = ["/VERYSILENT", "/SUPPRESSMSGBOXES", "/NORESTART"]
    result: dict = {"installer": str(installer), "shortcut": str(shortcut)}
    with tempfile.TemporaryDirectory(prefix="nk-installer-verify-") as temp:
        dest = Path(temp) / "Nakagawa Recomp"
        upgraded = Path(temp) / "Nakagawa Recomp upgraded"
        own_shortcut = CheckedShortcut(shortcut, Path(temp))
        own_desktop = CheckedShortcut(desktop, Path(temp))
        # The upgrade leg's older release is built first, so a missing or unpinned compiler stops the check
        # before anything is planted or installed. It is a synthetic test package: its runtime manifest is the
        # new package's, so that check is not repeated for it.
        older_package = Path(temp) / "older-package"
        make_older_package(package_dir, older_package)
        older_setup = Path(build_installer.build_installer(
            older_package, UPGRADE_VERSION, Path(temp) / "older-setup", source_date_epoch=UPGRADE_EPOCH, iscc=iscc,
            verify_runtime=lambda _bin: None,
            extra_defines=None if shortcut_name == DEFAULT_SHORTCUT_NAME else {"ShortcutName": shortcut_name},
        )["installer"])
        completed = False
        try:
            sentinels.plant()
            # 1. A shortcut that starts another copy (what tools/stage_install.py writes) is never taken over.
            other = Path(temp) / "other-copy"
            (other / "bin").mkdir(parents=True)
            shutil.copy2(package_dir / "bin" / "nakagawa_player.exe", other / "bin" / "nakagawa_player.exe")
            foreign = own_shortcut.put(other)
            refused = subprocess.run([str(installer), *silent_install, f"/DIR={dest}"], capture_output=True,
                                     text=True, timeout=600, check=False)
            if (refused.returncode == 0 or _hkcu_key_exists() or (dest.exists() and any(dest.rglob("*")))):
                fail("INSTALLER_TOOK_OVER_SHORTCUT",
                     f"Setup exited {refused.returncode} and installed over another copy's shortcut")
            if not shortcut.is_file() or shortcut.read_bytes() != foreign:
                fail("INSTALLER_TOOK_OVER_SHORTCUT", f"{shortcut} was changed or removed by the refused install")
            clear(own_shortcut)

            # The same on the Desktop, for the optional task (#5177). Selected, Setup refuses for that reason and
            # changes nothing. The other copy's shortcut then stays through the next install and its uninstall, which
            # leave the task at its default, unchecked.
            other_desktop = own_desktop.put(other)
            log = Path(temp) / "setup-desktop-refused.log"
            refused = subprocess.run([str(installer), *silent_install, SELECT_DESKTOP_TASK, f"/DIR={dest}",
                                      f"/LOG={log}"], capture_output=True, text=True, timeout=600, check=False)
            check_other_desktop_shortcut_kept("the install that has to refuse")
            if _hkcu_key_exists() or shortcut.exists() or (dest.exists() and any(dest.rglob("*"))):
                fail("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT",
                     f"Setup exited {refused.returncode} and installed with another copy's {desktop} there")
            if refused.returncode != PREPARE_REFUSED:
                fail("INSTALLER_DESKTOP_REFUSAL_UNKNOWN",
                     f"Setup exited {refused.returncode}, not {PREPARE_REFUSED}, with another copy's {desktop} "
                     f"there{setup_log_reason(log)}")

            # 2. The install itself.
            install(installer, dest, "INSTALLER_INSTALL_FAILED")
            check_other_desktop_shortcut_kept("an install without the task")
            problems = compare_installed(package_dir, dest)
            if problems:
                fail("INSTALLER_INSTALL_DIFFERS", "; ".join(problems[:8]))
            if not (dest / "unins000.exe").is_file():
                fail("INSTALLER_NO_UNINSTALLER", f"{dest} has no unins000.exe")
            check_shortcut_and_entry()
            result["installed_files"] = len(build_installer.files_under(dest))
            # Before the person's files: bin/portable.txt would move the player's data beside it.
            if start_disc is not None:
                result["player_starts"] = check_player_starts(dest, start_disc.resolve(), Path(temp))

            # What the person owns beside the program survives the uninstall.
            add_person_files(dest)

            # 3. While the player runs (its program file is open and cannot be written), a silent uninstall stops
            #    and changes nothing: Inno's uninstaller does not close programs the way Setup does.
            player = dest / "bin" / "nakagawa_player.exe"
            release = _hold_open(player)
            try:
                blocked = subprocess.run([str(dest / "unins000.exe"), *silent_uninstall], capture_output=True,
                                         text=True, timeout=600, check=False)
            finally:
                release()
            if (blocked.returncode == 0 or not _hkcu_key_exists() or not shortcut.is_file()
                    or not player.is_file() or not (dest / "unins000.exe").is_file()):
                fail("INSTALLER_UNINSTALL_WHILE_RUNNING",
                     f"the uninstaller exited {blocked.returncode} with the player running and left a partial uninstall")

            # 4. The uninstall.
            left = uninstall(dest)
            expected = sorted(PERSON_FILES)
            if left != expected:
                fail("INSTALLER_UNINSTALL_LEFTOVER", f"left {left}, expected {expected}")
            problems = sentinels.problems()
            if problems:
                fail("INSTALLER_UNINSTALL_TOUCHED_USER_DATA", "; ".join(problems))
            result["left_after_uninstall"] = left
            check_other_desktop_shortcut_kept("the uninstall of an install without the task")
            clear(own_desktop)

            # 5. An upgrade in place: the older release, the person's files and one installed file they changed,
            #    then this installer over it. Setup removes exactly the files the older install's own
            #    SHA256SUMS.txt lists, the new one does not, and that are unchanged; nothing else. The older one
            #    makes no Desktop shortcut; this installer runs with the task selected and does, until the uninstall.
            install(older_setup, upgraded, "INSTALLER_UPGRADE_OLDER_FAILED")
            problems = compare_installed(older_package, upgraded)
            if problems:
                fail("INSTALLER_UPGRADE_OLDER_DIFFERS", "; ".join(problems[:8]))
            add_person_files(upgraded)
            (upgraded / UPGRADE_EDITED).write_text("changed by the person\n", encoding="utf-8")
            if own_desktop.is_ours():
                fail("INSTALLER_UNASKED_DESKTOP_SHORTCUT", f"{desktop} was created although the task is unchecked")
            clear(own_desktop)  # stops at one that is not the check's
            install(installer, upgraded, "INSTALLER_UPGRADE_FAILED", SELECT_DESKTOP_TASK)
            problems = upgrade_problems(package_dir, upgraded)
            if problems:
                fail("INSTALLER_UPGRADE_DIFFERS", "; ".join(problems[:8]))
            check_shortcut_and_entry()
            wrong = desktop_shortcut_problem(desktop, upgraded / "bin" / "nakagawa_player.exe")
            if wrong:
                fail("INSTALLER_DESKTOP_SHORTCUT", wrong)
            own_desktop.adopt()
            problems = sentinels.problems()
            if problems:
                fail("INSTALLER_UPGRADE_TOUCHED_USER_DATA", "; ".join(problems))
            left = uninstall(upgraded)
            if not _wait_for(lambda: not desktop.exists(), 30.0):
                if own_desktop.is_ours():
                    fail("INSTALLER_UNINSTALL_LEFT_DESKTOP_SHORTCUT", f"{desktop} is still there after the uninstall")
                clear(own_desktop)
            lost = sorted(set(PERSON_FILES) - set(left))
            if lost:
                fail("INSTALLER_UNINSTALL_LEFTOVER", f"the uninstall after the upgrade removed {lost}")
            unexpected = sorted(set(left) - {*PERSON_FILES, UPGRADE_EDITED})
            if unexpected:
                fail("INSTALLER_UNINSTALL_LEFTOVER", f"the uninstall after the upgrade left {unexpected}")
            problems = sentinels.problems()
            if problems:
                fail("INSTALLER_UNINSTALL_TOUCHED_USER_DATA", "; ".join(problems))
            result["upgrade_removed"] = list(UPGRADE_DROPPED)
            result["upgrade_kept"] = sorted({*PERSON_FILES, UPGRADE_EDITED})
            result["user_data_sentinels_kept"] = len(sentinels.files)
            result["desktop_shortcut"] = ["refused over another copy's", "another copy's kept without the task",
                                          "created with the task", "removed by the uninstall"]
            result["status"] = "PASS"
            completed = True
        finally:
            cleanup_failures: list[str] = []
            try:
                cleanup_failures = _cleanup_installs((upgraded, dest), (own_shortcut, own_desktop), silent_uninstall)
            finally:
                # Again for a second Ctrl+C in the uninstall above; what is gone by now is no work.
                for own in (own_shortcut, own_desktop):
                    own.remove()
                sentinels.remove()
                shutil.rmtree(dest, ignore_errors=True)
                shutil.rmtree(upgraded, ignore_errors=True)
            # A failure already in flight stays the result; the cleanup failures are still printed by name.
            _report_cleanup(cleanup_failures, raise_error=completed)
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0],
                                     epilog="WARNING: writes marker files into the real %LOCALAPPDATA%\\Nakagawa "
                                            "folders and the real per-user uninstall entry, Start-menu and Desktop shortcuts; "
                                            "never run it where real Nakagawa data lives. Use a throwaway Windows "
                                            "user account, Windows Sandbox or a virtual machine.")
    parser.add_argument("--installer", type=Path)
    parser.add_argument("--package-dir", type=Path)
    parser.add_argument("--shortcut-name", default=DEFAULT_SHORTCUT_NAME,
                        help="the shortcut name the installer was built with (tests build others through the API)")
    parser.add_argument("--iscc", type=Path, default=None,
                        help="the pinned ISCC.exe, for the upgrade leg's older installer (default: as build_installer)")
    parser.add_argument("--start-disc", type=Path, default=None,
                        help="also start the installed player, and stage this synthetic disc image with it")
    parser.add_argument("--start-only", type=Path, default=None, metavar="FOLDER",
                        help="only start the player in FOLDER/bin (with --start-disc); install nothing")
    args = parser.parse_args(argv)
    if args.start_only is not None:
        if args.start_disc is None or args.installer is not None or args.package_dir is not None:
            parser.error("--start-only takes --start-disc, and no --installer or --package-dir")
    else:
        needed = {"--installer": args.installer, "--package-dir": args.package_dir}
        missing = [name for name, value in needed.items() if value is None]
        if missing:
            parser.error(f"{' and '.join(missing)} missing: the whole check needs both --installer and --package-dir "
                         "(to only start a player, use --start-only with --start-disc)")
    try:
        if args.start_only is not None:
            if os.name != "nt":
                raise build_installer.InstallerError("INSTALLER_VERIFY_UNSUPPORTED: the player starts on Windows only")
            with tempfile.TemporaryDirectory(prefix="nk-player-start-") as temp:
                result = {"player_starts": check_player_starts(args.start_only.resolve(), args.start_disc.resolve(),
                                                               Path(temp)), "status": "PASS"}
        else:
            result = verify_installer(args.installer, args.package_dir, shortcut_name=args.shortcut_name,
                                      iscc=args.iscc, start_disc=args.start_disc)
    except (build_installer.InstallerError, stage_install.InstallError, subprocess.TimeoutExpired) as exc:
        print(str(exc), file=sys.stderr)
        return 1
    print(json.dumps({"event": "installer-verify", **result}, sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
