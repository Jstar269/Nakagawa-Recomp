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
   following silent uninstall both keep the markers byte-identical. The uninstall keeps the person's files.

With ``--start-disc`` (a synthetic disc image), the installed player is also started, before anything of the
person's is beside it (#5733): ``--version``, ``--help`` and ``--stage-only``, in the install folder and in a copy
of it below a name with a space and accented letters. Its environment is made from nothing, with only Windows' own
folders on ``PATH``, so a DLL missing from the package is missing there too. The copy then loses its ``SDL3.dll``
and must fail to start, which proves that no other folder supplies one. ``--start-only <folder>`` runs that part
alone on any folder that holds ``bin/``, such as an unzipped release: it installs nothing and touches no user data.

WARNING: it plants and removes marker files in the real ``%LOCALAPPDATA%\\Nakagawa`` folders, and writes the real
per-user uninstall entry and Start-menu shortcut while it runs, because the installer uses those places and not an
environment variable. It only adds and removes its own files, but never run it where real Nakagawa data lives: use
a throwaway Windows user account, Windows Sandbox or a virtual machine (the hosted CI job runs it on a fresh
runner). If an installer under test ever deleted that data on a silent uninstall, this check would be the one that
lost it.

It refuses to run when a shortcut of the name it tests or the installer's uninstall entry already exists, so a PC
with an installed copy keeps it. Windows only; nothing here uses the network.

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
from typing import Callable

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
        (r"\b(?:exec|shellexec|shellexecasoriginaluser)\s*\(", "exec_call"),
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
    for match in re.finditer(r"\b((?:shell)?exec(?:asoriginaluser)?)\s*\(([^;]*)", code):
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
#: The DLL the player imports that the control takes away.
CONTROL_DLL = "SDL3.dll"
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
    sets can reach the player. ``SDL_VIDEODRIVER`` is the no-window driver of the staging smoke."""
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
        # The control: without one DLL the same start must fail, for that reason. If it does not, the player
        # finds that DLL outside its folder and the starts above prove nothing about the package.
        (copy / "bin" / CONTROL_DLL).rename(copy / "bin" / f"{CONTROL_DLL}.away")
        code, _ = _start_player(copy, ["--version"], accented_home)
        if code is None or code & 0xFFFFFFFF != DLL_NOT_FOUND:
            ended = "it did not end in time" if code is None else explain_exit(code)
            raise build_installer.InstallerError(
                f"INSTALLER_START_CONTROL_FAILED: without {CONTROL_DLL} the player must end with "
                f"{explain_exit(DLL_NOT_FOUND)}, but: {ended}")
    finally:
        shutil.rmtree(accented, ignore_errors=True)
        shutil.rmtree(plain_home, ignore_errors=True)
    return ["installed folder", "accented folder", f"refused without {CONTROL_DLL}"]


def _cleanup_installs(folders: tuple[Path, ...], shortcut: Path, silent_uninstall: list[str]) -> list[str]:
    """Remove what the check installed: each folder's install through its own uninstaller, and the Start-menu
    shortcut when it is the one this check made. Returns one reason per step that failed, so the caller still
    removes its sentinels and folders and then reports them."""
    failures: list[str] = []
    for folder in folders:
        uninstaller = folder / "unins000.exe"
        if _hkcu_key_exists() and uninstaller.is_file():
            try:
                subprocess.run([str(uninstaller), *silent_uninstall], capture_output=True, text=True, timeout=600,
                               check=False)
            except (OSError, subprocess.SubprocessError) as exc:
                failures.append(f"cannot run {uninstaller}: {exc}")
            _wait_for(lambda: not _hkcu_key_exists(), 60.0)
    if _hkcu_key_exists():
        failures.append(f"HKCU\\{UNINSTALL_KEY} is still there; uninstall {DEFAULT_SHORTCUT_NAME} from Settings > Apps")
    try:
        if shortcut.is_file() and stage_install.read_shortcut_app_id(shortcut) == stage_install.APP_USER_MODEL_ID:
            shortcut.unlink()  # the one this check made (the check refused to start with one present)
    except (OSError, stage_install.InstallError) as exc:
        failures.append(f"cannot remove {shortcut}: {exc}")
    return failures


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
    if shortcut.exists() or _hkcu_key_exists():
        raise build_installer.InstallerError(
            f"INSTALLER_VERIFY_REFUSED: {shortcut} or the installer's uninstall entry already exists on this "
            "PC; the check would replace and then remove it. Run it in a throwaway Windows user account, "
            "Windows Sandbox or a virtual machine with no installed copy")
    local = os.environ.get("LOCALAPPDATA")
    if not local:
        raise build_installer.InstallerError("INSTALLER_VERIFY_REFUSED: LOCALAPPDATA is not set")
    # Marker files in every per-user data folder (made if missing, removed after): a silent uninstall must keep
    # them all. With none planted the check would prove nothing, so that is a failure of its own.
    sentinels = Sentinels(Path(local) / DATA_FOLDER)

    def fail(code: str, why: str):
        raise build_installer.InstallerError(f"{code}: {why}")

    def install(setup: Path, folder: Path, code: str) -> None:
        log = Path(temp) / f"setup-{code.lower()}.log"
        done = subprocess.run([str(setup), *silent_install, f"/DIR={folder}", f"/LOG={log}"], capture_output=True,
                              text=True, timeout=600, check=False)
        if done.returncode != 0:
            fail(code, f"{setup.name} exited {done.returncode}: {done.stdout}{done.stderr}{setup_log_reason(log)}")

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

    def uninstall(folder: Path) -> list[str]:
        """Uninstall silently and return the files left in ``folder``."""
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
            stage_install.write_shortcut(shortcut, other)
            foreign = shortcut.read_bytes()
            refused = subprocess.run([str(installer), *silent_install, f"/DIR={dest}"], capture_output=True,
                                     text=True, timeout=600, check=False)
            if (refused.returncode == 0 or _hkcu_key_exists() or (dest.exists() and any(dest.rglob("*")))):
                fail("INSTALLER_TOOK_OVER_SHORTCUT",
                     f"Setup exited {refused.returncode} and installed over another copy's shortcut")
            if not shortcut.is_file() or shortcut.read_bytes() != foreign:
                fail("INSTALLER_TOOK_OVER_SHORTCUT", f"{shortcut} was changed or removed by the refused install")
            shortcut.unlink()

            # 2. The install itself.
            install(installer, dest, "INSTALLER_INSTALL_FAILED")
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

            # 5. An upgrade in place: the older release, the person's files and one installed file they changed,
            #    then this installer over it. Setup removes exactly the files the older install's own
            #    SHA256SUMS.txt lists, the new one does not, and that are unchanged; nothing else.
            install(older_setup, upgraded, "INSTALLER_UPGRADE_OLDER_FAILED")
            problems = compare_installed(older_package, upgraded)
            if problems:
                fail("INSTALLER_UPGRADE_OLDER_DIFFERS", "; ".join(problems[:8]))
            add_person_files(upgraded)
            (upgraded / UPGRADE_EDITED).write_text("changed by the person\n", encoding="utf-8")
            install(installer, upgraded, "INSTALLER_UPGRADE_FAILED")
            problems = upgrade_problems(package_dir, upgraded)
            if problems:
                fail("INSTALLER_UPGRADE_DIFFERS", "; ".join(problems[:8]))
            check_shortcut_and_entry()
            problems = sentinels.problems()
            if problems:
                fail("INSTALLER_UPGRADE_TOUCHED_USER_DATA", "; ".join(problems))
            left = uninstall(upgraded)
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
            result["status"] = "PASS"
            completed = True
        finally:
            cleanup_failures: list[str] = []
            try:
                cleanup_failures = _cleanup_installs((upgraded, dest), shortcut, silent_uninstall)
            finally:
                sentinels.remove()
                shutil.rmtree(dest, ignore_errors=True)
                shutil.rmtree(upgraded, ignore_errors=True)
            # A failure already in flight stays the result; the cleanup failures are still printed by name.
            _report_cleanup(cleanup_failures, raise_error=completed)
    return result


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n", 1)[0],
                                     epilog="WARNING: writes marker files into the real %LOCALAPPDATA%\\Nakagawa "
                                            "folders and the real per-user uninstall entry and Start-menu shortcut; "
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
    elif args.installer is None or args.package_dir is None:
        parser.error("--installer and --package-dir are required")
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
