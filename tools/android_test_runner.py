#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Run the native CTest set, or the app itself, on an Android device over adb (#360, #4972).

CMake uses this as ``CMAKE_CROSSCOMPILING_EMULATOR`` when the top-level project is configured with
the NDK toolchain and ``NK_ANDROID_TEST_DIR`` (docs/ANDROID_DEVELOPMENT.md, "Native tests on a
device"). Every test executable CTest starts is then pushed to the device and run there, and its
exit status is the test's result, so ``ctest`` reports the device's PASS, FAIL and SKIP (exit 77)
and nothing the host did on its behalf.

The first two commands serve CTest. The other two run the app itself.

``sync``
    Copies the repository's tracked files (the same set ``git ls-files`` lists, read from the
    working tree) to ``<device dir>/src`` and creates ``<device dir>/work/build`` and an empty
    ``<device dir>/tmp``. Tests whose
    CTest working directory is the source tree read their source-owned inputs from there. CTest
    runs it first, as the setup fixture of every test.

``run``
    Pushes one executable to ``<device dir>/bin`` and runs it. The host working directory CTest
    chose maps to the device: the binary tree to ``<device dir>/work``, the source tree to
    ``<device dir>/src``. Arguments and ``NK_*``/``SR_*`` environment values that name a path in
    either tree are mapped the same way. A working directory outside both trees is refused, so
    a test never runs somewhere its inputs are not.

``app-smoke``
    Installs a debug APK, puts one source-owned game and its exported package into the app, starts
    the launcher, imports and plays the game with keys, and requires the game's first frame and a
    clean end. Each step waits for a state with a bound. A crash of either process fails it
    (docs/CI.md, "Android emulator smoke").

``picker-smoke``
    Installs the app and its test APK on a fresh emulator. The test picks the single-file export
    in Android's document picker. The launcher must play the build it unpacked.

Every CTest test runs with ``TMPDIR`` set to ``<device dir>/tmp``, so the temporary folders the
tests make (``native_test_create_root``) are inside the device directory as well; one that a failed
test leaves behind is removed by the next ``sync``.

adb comes from ``NK_ADB`` or ``PATH``; pick the device with adb's own ``ANDROID_SERIAL``. The
device directory must be under ``/data/local/tmp``, the shell user's scratch area: ``sync`` and
``run`` write nothing else on the device. ``app-smoke`` installs the app and writes only its own
folders and, for a moment, one beside them that shows what rights adb's folders get. It refuses a
device that already has the app, so it never touches a user's data. The
device needs USB debugging; the tool asks for no root and changes no setting. This is test tooling only: it never runs in the player or the runtime.
"""

from __future__ import annotations

import argparse
import hashlib
import io
import json
import os
from pathlib import Path, PurePosixPath
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import time
from typing import Callable, NoReturn

DEVICE_SCRATCH_ROOT = PurePosixPath("/data/local/tmp")
ENV_PREFIXES = ("NK_", "SR_")
# Variables that configure this tool, not the test, stay on the host.
HOST_ONLY_ENV = {"NK_ADB"}


class RunnerError(Exception):
    """A refusal or adb failure; the message names what to fix."""


def adb_command() -> list[str]:
    adb = os.environ.get("NK_ADB") or shutil.which("adb")
    if not adb:
        raise RunnerError("adb not found: put platform-tools on PATH or set NK_ADB")
    return [adb]


def checked_device_dir(value: str) -> PurePosixPath:
    path = PurePosixPath(value)
    if (not path.is_absolute() or ".." in path.parts
            or DEVICE_SCRATCH_ROOT not in path.parents):
        raise RunnerError(f"device dir must be a folder under {DEVICE_SCRATCH_ROOT}: {value}")
    return path


class PathMap:
    """Maps host paths in the binary and source trees to their device copies.

    The binary tree is checked first because a build directory may sit inside the source tree.
    Whether a path is in a tree follows the host's rule (case-insensitive on Windows), but the
    part below the tree root keeps the case it was given: the device's file system is
    case-sensitive and holds the files under their real names.
    """

    def __init__(self, device_dir: PurePosixPath, source_root: str, binary_root: str) -> None:
        self.roots = [
            (os.path.abspath(binary_root), device_dir / "work"),
            (os.path.abspath(source_root), device_dir / "src"),
        ]

    def map(self, host_path: str) -> PurePosixPath | None:
        candidate = os.path.abspath(host_path)
        for root, device_root in self.roots:
            try:
                common = os.path.commonpath([root, candidate])
            except ValueError:  # another drive
                continue
            if os.path.normcase(common) != os.path.normcase(root):
                continue
            # relpath compares components by the host's rule and keeps the candidate's own.
            # The tree root itself is "." and has no parts.
            return device_root.joinpath(*Path(os.path.relpath(candidate, root)).parts)
        return None

    def map_value(self, value: str) -> str:
        """Maps a value that is an absolute host path in a tree; anything else is unchanged."""
        if not value or not os.path.isabs(value):
            return value
        mapped = self.map(value)
        return str(mapped) if mapped is not None else value


def adb_shell(adb: list[str], script: str) -> int:
    return subprocess.run([*adb, "shell", script], check=False).returncode


def adb_checked(adb: list[str], *args: str) -> None:
    proc = subprocess.run([*adb, *args], check=False, capture_output=True, text=True)
    if proc.returncode != 0:
        detail = (proc.stderr or proc.stdout).strip()
        raise RunnerError(f"adb {' '.join(args[:2])} failed ({proc.returncode}): {detail}")


def tracked_files(source_root: Path) -> list[str]:
    proc = subprocess.run(["git", "-C", str(source_root), "ls-files", "-z"], check=False,
                          capture_output=True)
    if proc.returncode != 0:
        raise RunnerError("git ls-files failed: sync needs the repository's git checkout")
    return [name for name in proc.stdout.decode("utf-8").split("\0") if name]


def build_source_tar(source_root: Path, names: list[str]) -> bytes:
    buffer = io.BytesIO()
    with tarfile.open(fileobj=buffer, mode="w", format=tarfile.PAX_FORMAT) as tar:
        for name in names:
            path = source_root / name
            # A tracked file deleted in the working tree is absent from the copy, as on the host.
            if path.is_file():
                tar.add(path, arcname=name, recursive=False)
    return buffer.getvalue()


def cmd_sync(args: argparse.Namespace) -> int:
    device_dir = checked_device_dir(args.device_dir)
    source_root = Path(args.source_root)
    adb = adb_command()
    names = tracked_files(source_root)
    payload = build_source_tar(source_root, names)
    remote_tar = device_dir / "src.tar"
    src = device_dir / "src"
    adb_checked(adb, "shell", f"mkdir -p {shlex.quote(str(device_dir))}")
    with tempfile.TemporaryDirectory() as tmp:
        local_tar = Path(tmp) / "src.tar"
        local_tar.write_bytes(payload)
        adb_checked(adb, "push", str(local_tar), str(remote_tar))
    script = " && ".join([
        f"rm -rf {shlex.quote(str(src))} {shlex.quote(str(device_dir / 'tmp'))}",
        f"mkdir -p {shlex.quote(str(src))} {shlex.quote(str(device_dir / 'work' / 'build'))}"
        f" {shlex.quote(str(device_dir / 'bin'))} {shlex.quote(str(device_dir / 'tmp'))}",
        f"tar -xf {shlex.quote(str(remote_tar))} -C {shlex.quote(str(src))}",
        f"rm -f {shlex.quote(str(remote_tar))}",
    ])
    rc = adb_shell(adb, script)
    if rc != 0:
        raise RunnerError(f"unpacking the source copy on the device failed ({rc})")
    print(f"android-test-runner: synced {len(names)} tracked files to {src}")
    return 0


def device_environment(device_dir: PurePosixPath, path_map: PathMap,
                       environ: dict[str, str]) -> list[str]:
    # TMPDIR always comes from the device folder, never from the host.
    assignments = [f"TMPDIR={shlex.quote(str(device_dir / 'tmp'))}"]
    for key in sorted(environ):
        if key in HOST_ONLY_ENV or not key.startswith(ENV_PREFIXES):
            continue
        assignments.append(f"{key}={shlex.quote(path_map.map_value(environ[key]))}")
    return assignments


def remote_run_script(device_dir: PurePosixPath, path_map: PathMap, cwd: str, exe_name: str,
                      argv: list[str], environ: dict[str, str]) -> str:
    device_cwd = path_map.map(cwd)
    if device_cwd is None:
        raise RunnerError(f"working directory {cwd} is outside the source and binary trees")
    exe = device_dir / "bin" / exe_name
    command = [str(exe), *(path_map.map_value(arg) for arg in argv)]
    env = device_environment(device_dir, path_map, environ)
    run = " ".join(["env", *env, *map(shlex.quote, command)])
    return (f"mkdir -p {shlex.quote(str(device_cwd))} && cd {shlex.quote(str(device_cwd))}"
            f" && {run}")


def cmd_run(args: argparse.Namespace) -> int:
    device_dir = checked_device_dir(args.device_dir)
    if not args.command:
        raise RunnerError("run needs an executable")
    host_exe = Path(args.command[0])
    if not host_exe.is_file():
        raise RunnerError(f"no such executable: {host_exe}")
    path_map = PathMap(device_dir, args.source_root, args.binary_root)
    adb = adb_command()
    remote_exe = device_dir / "bin" / host_exe.name
    adb_checked(adb, "push", str(host_exe), str(remote_exe))
    adb_checked(adb, "shell", f"chmod 755 {shlex.quote(str(remote_exe))}")
    script = remote_run_script(device_dir, path_map, os.getcwd(), host_exe.name, args.command[1:],
                               dict(os.environ))
    sys.stdout.flush()
    return adb_shell(adb, script)


# ---- app-smoke: the app itself on an emulator (#4972) ------------------------------------------

APP_NAMESPACE = "io.github.jstar269.nakagawa"
APP_ID = APP_NAMESPACE + (".nightly" if os.environ.get("NK_ANDROID_NIGHTLY") == "1" else "")
LAUNCHER = f"{APP_ID}/{APP_NAMESPACE}.LauncherActivity"
# The app's files folder and its external folder on the primary user, as the app names them.
APP_FILES = PurePosixPath(f"/data/user/0/{APP_ID}/files")
APP_EXTERNAL = PurePosixPath(f"/sdcard/Android/data/{APP_ID}/files")
# The player's data folder below APP_FILES (NakagawaHost.dataDir), and the payload folder for it.
PLAYER_FOLDER = "Nakagawa"
INBOX_FOLDER = "package-import"
SMOKE_RECORD = "smoke.json"
# What the app writes to the system log, each held to its source by tools/test_android_build.py.
LOG_TAGS = ("nakagawa", "nakagawa-title")
PLAYER_LINE = "[PLAYER] "
ANSWER_LINE = "[PLAYER] ADD_BUILD_ANSWERED add="
START_LINE = "[PLAYER] ANDROID_START page="
GAME_LINE = "[PLAYER] ANDROID_GAME disc_id="
PAGE_LINE = "[PLAYER] ANDROID_GAME_PAGE disc_id="
QUESTION_LINE = "[PLAYER] ADD_BUILD_ASKED disc_id="
TITLE_START_LINE = "TITLE_START library="
EXIT_LINE = "[PLAYER] Game process exited with code "
FIRST_FRAME = re.compile(r"BOOT_EVENT phase=first_frame source="
                         r"(?:gpu presented=1|cpu nonzero_pixels=[1-9][0-9]* total_pixels=[0-9]+)")
# Lines that end the smoke at once: the runtime's named stop, and a title that did not start.
STOP_LINES = ("BOOT_EVENT phase=stop ", "SEMANTIC_BOUNDARY: ", "TITLE_LIBRARY_LOAD_FAILED ",
              "TITLE_ACTIVITY refused ", "TITLE_MAIN_NOT_RUN ", "BUNDLED_FILES_UNPACK_FAILED ")
# What the launcher calls the page it opens on, when that is not the library.
START_PAGES = {"setup": "the first-run setup is open", "welcome": "the welcome page is open",
               "nickname_question": "the nickname question is open",
               "update_question": "the question about newer versions is open"}
# Seconds each state may take. The boot and the app's first start (which unpacks its files) are slow
# under software rendering; the others are far above what a working app needs. Together they stay
# under the limit of the job's step (.github/workflows/ci.yml).
BOOT_SECONDS = 600
START_SECONDS = 180
PRESS_SECONDS = 15
PAGE_SECONDS = 60
PICTURE_SECONDS = 20
IMPORT_SECONDS = 180
FRAME_SECONDS = 180
END_SECONDS = 120
POLL_SECONDS = 1.0
ADB_SECONDS = 120
INSTALL_SECONDS = 300


def write_smoke_payload(out: Path, user_root: Path, export: Path, iso: Path, disc_id: str) -> None:
    """The folder ``app-smoke`` puts into the app, from a PC data folder and the export that Build
    for Android wrote for one of its games: ``Nakagawa/`` (the game in the library, its profile and
    disc image, the data folder its title names, and settings in which every question of a first
    start is answered, the one about newer versions with No) and
    ``package-import/`` (the export's two folders, as its user copies them)."""
    player = out / PLAYER_FOLDER
    (player / "config").mkdir(parents=True)
    shutil.copyfile(iso, player / "game.iso")
    library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
    library["games"] = [dict(game, iso_path=str(APP_FILES / PLAYER_FOLDER / "game.iso"))
                        for game in library["games"] if game["disc_id"] == disc_id]
    if len(library["games"]) != 1:
        raise RunnerError(f"{user_root} does not hold {disc_id} once")
    (player / "library.json").write_text(json.dumps(library), encoding="utf-8")
    (player / "config" / "settings.json").write_text(
        json.dumps({"schema_version": 2, "nickname_asked": True, "update_question_asked": True,
                    "online_play_update_question_asked": True}), encoding="utf-8")
    shutil.copytree(user_root / "experimental" / disc_id, player / "experimental" / disc_id)
    # The launcher starts no game without the data folder that its title names. A PC finds the test
    # title's in the checkout; the app looks in its own data folder. A file, because only files travel.
    title = json.loads((export / "packages" / disc_id / "title-manifest.json").read_text(encoding="utf-8"))
    if data_root := title["filesystem"].get("data_root"):
        (player / data_root).mkdir(parents=True)
        (player / data_root / "README.txt").write_text("The test game's data folder.\n", encoding="utf-8")
    for folder in ("packages", "title-input-identities"):
        shutil.copytree(export / folder / disc_id, out / INBOX_FOLDER / folder / disc_id)
    archive = export / f"{disc_id}.nkandroid"
    shutil.copyfile(archive, out / archive.name)
    (out / SMOKE_RECORD).write_text(json.dumps({"disc_id": disc_id}), encoding="utf-8")


def say(text: str) -> None:
    print(f"android-app-smoke: {text}", flush=True)


def flat_picture(raw: bytes) -> bool:
    """Whether a raw ``screencap`` (width, height, format and colour space, then RGBA rows) shows one
    colour only in its middle half, where no system bar is. A malformed picture is refused."""
    if len(raw) < 16:
        raise RunnerError(f"the screen capture holds {len(raw)} bytes")
    width, height = struct.unpack_from("<II", raw)
    if width < 4 or height < 4 or len(raw) != 16 + width * height * 4:
        raise RunnerError(f"the screen capture is not {width}x{height} RGBA: {len(raw)} bytes")
    seen: set[bytes] = set()
    for y in range(height // 4, height * 3 // 4, max(1, height // 90)):
        row = raw[16 + (y * width + width // 4) * 4: 16 + (y * width + width * 3 // 4) * 4]
        seen.update(row[i:i + 3] for i in range(0, len(row), 4))
        if len(seen) > 1:
            return False
    return True


class AppSmoke:
    """One run of the app on a device that does not have it yet."""

    def __init__(self, adb: list[str], artifacts: Path) -> None:
        self.adb = adb
        self.artifacts = artifacts
        self.launcher_pid = ""
        self.pictures = 0

    # -- adb ------------------------------------------------------------------------------------

    def call(self, *args: str, data: bytes | None = None, timeout: float = ADB_SECONDS,
             check: bool = True) -> bytes:
        try:
            proc = subprocess.run([*self.adb, *args], check=False, capture_output=True, input=data,
                                  timeout=timeout)
        except subprocess.TimeoutExpired as exc:
            raise RunnerError(f"adb {' '.join(args[:3])} gave no answer in {timeout:.0f} s") from exc
        if check and proc.returncode != 0:
            detail = (proc.stderr or proc.stdout).decode("utf-8", "replace").strip()
            raise RunnerError(f"adb {' '.join(args[:3])} failed ({proc.returncode}): {detail}")
        return proc.stdout

    def shell(self, command: str, *, check: bool = True) -> str:
        return self.call("shell", command, check=check).decode("utf-8", "replace").replace("\r\n", "\n")

    def log(self) -> str:
        """The app's own lines since the smoke cleared the log."""
        return self.call("logcat", "-d", "-v", "threadtime", "-b", "main",
                         "-s", *(f"{tag}:V" for tag in LOG_TAGS)).decode("utf-8", "replace")

    # -- states ---------------------------------------------------------------------------------

    def wait(self, what: str, probe: Callable[[], bool], seconds: float) -> None:
        if not self.reached(probe, seconds):
            raise RunnerError(f"no {what} within {seconds:.0f} s")

    def reached(self, probe: Callable[[], bool], seconds: float) -> bool:
        """Whether the state comes in time: probed at once, and again until the bound."""
        deadline = time.monotonic() + seconds
        while not probe():
            if time.monotonic() >= deadline:
                return False
            time.sleep(POLL_SECONDS)
        return True

    def check_alive(self) -> None:
        """Fails on a crash or a hang of either process, and on a launcher that ended."""
        crash = self.call("logcat", "-d", "-b", "crash").decode("utf-8", "replace")
        if APP_ID in crash:
            raise RunnerError(f"the app crashed:\n{crash.strip()}")
        hangs = self.call("logcat", "-d", "-b", "system", "-s", "ActivityManager:E").decode("utf-8", "replace")
        if f"ANR in {APP_ID}" in hangs:
            raise RunnerError(f"the app stopped answering:\n{hangs.strip()}")
        if self.launcher_pid:
            now = self.shell(f"pidof {APP_ID}", check=False).split()
            if self.launcher_pid not in now:
                raise RunnerError(f"the launcher process {self.launcher_pid} ended")

    def app_log(self) -> str:
        """The app's log, once nothing in it or in the system's says that the run failed."""
        self.check_alive()
        log = self.log()
        for line in log.splitlines():
            if any(stop in line for stop in STOP_LINES):
                raise RunnerError(f"the app stopped by name: {line.strip()}")
        return log

    def booted(self) -> bool:
        try:
            return (self.shell("getprop sys.boot_completed", check=False).strip() == "1"
                    and "package:android" in self.shell("pm list packages android", check=False).split())
        except RunnerError:   # adb gave no answer while the device starts
            return False

    # -- steps ----------------------------------------------------------------------------------

    def screen(self, name: str) -> None:
        """Keeps the screen as <name>.png beside the logs."""
        (self.artifacts / f"{name}.png").write_bytes(
            self.call("exec-out", "screencap", "-p", timeout=PICTURE_SECONDS))

    def step(self, name: str) -> None:
        """Keeps the screen as it is after a step, numbered in the steps' order. A picture is
        evidence: one that fails is named and doesn't end the run."""
        self.pictures += 1
        try:
            self.screen(f"{self.pictures:02d}-{name}")
        except (RunnerError, OSError) as exc:
            say(f"no picture {self.pictures:02d}-{name}: {exc}")

    def key(self, name: str) -> None:
        self.shell(f"input keyevent KEYCODE_{name}")

    def install(self, apk: Path) -> None:
        self.wait("started Android", self.booted, BOOT_SECONDS)
        abis = self.shell("getprop ro.product.cpu.abilist").strip()
        say(f"Android {self.shell('getprop ro.build.version.release').strip()}, "
            f"image {self.shell('getprop ro.build.fingerprint').strip()}, runs {abis}")
        if "arm64-v8a" not in abis.split(","):
            raise RunnerError(f"this device runs {abis}, not the APK's arm64-v8a")
        if {f"package:{APP_ID}", f"package:{APP_ID}.test"}.intersection(
                self.shell(f"pm list packages {APP_ID}").split()):
            raise RunnerError(f"{APP_ID} is already installed: the smoke runs only where it can lose nothing")
        self.call("install", str(apk), timeout=INSTALL_SECONDS)

    def add_game(self, payload: Path) -> None:
        """The game into the app's private folder as the app's user (run-as, which a debuggable APK
        allows)."""
        files = sorted(path for path in (payload / PLAYER_FOLDER).rglob("*") if path.is_file())
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            for path in files:
                tar.add(path, arcname=path.relative_to(payload).as_posix(), recursive=False)
        self.shell(f"run-as {APP_ID} mkdir -p files")
        # adb shell, not exec-in: exec-in returns once its input is sent, before tar has written it all,
        # and reports no status. Each file is read back all the same.
        self.call("shell", f"run-as {APP_ID} tar -xf - -C files", data=buffer.getvalue())
        for path in files:
            name = path.relative_to(payload).as_posix()
            found = self.shell(f"run-as {APP_ID} sha256sum {shlex.quote('files/' + name)}", check=False).split()
            if not found or found[0] != hashlib.sha256(path.read_bytes()).hexdigest():
                raise RunnerError(f"{name} did not reach the app's folder whole")

    def add_build(self, payload: Path) -> None:
        """The game's export into the folder a PC copies one to. The app has to have made that folder:
        one that adb makes before the app's first start can stay closed to the app."""
        inbox = APP_EXTERNAL / INBOX_FOLDER
        if self.shell(f"ls -d {inbox}", check=False).strip() != str(inbox):
            raise RunnerError(f"the app did not make its folder {inbox}")
        for folder in ("packages", "title-input-identities"):
            self.shell(f"mkdir -p {inbox / folder}")
            for source in sorted((payload / INBOX_FOLDER / folder).iterdir()):
                self.call("push", str(source), f"{inbox / folder}/")

    def start_launcher(self) -> None:
        """Starts the launcher and waits until it says that its first frame is drawn."""
        for buffer in ("main", "system", "crash"):
            self.call("logcat", "-b", buffer, "-c")
        started = self.shell(f"am start -W -n {LAUNCHER}")
        if "Error" in started:
            raise RunnerError(f"the launcher did not start: {started.strip()}")
        if not self.reached(lambda: START_LINE in self.app_log(), START_SECONDS):
            raise RunnerError(f"no {'first frame' if PLAYER_LINE in self.log() else 'line'} of the launcher "
                              f"within {START_SECONDS} s")
        self.launcher_pid = (self.shell(f"pidof {APP_ID}", check=False).split() or [""])[0]
        if not self.launcher_pid:
            raise RunnerError("the launcher has no process")

    def stop_launcher(self) -> None:
        self.check_alive()
        self.launcher_pid = ""
        self.shell(f"am force-stop {APP_ID}")
        self.wait("end of the launcher", lambda: not self.shell(f"pidof {APP_ID}", check=False).split(), PRESS_SECONDS)

    def check_library(self, disc_id: str) -> str:
        """The launcher is in its library and the game is there, before any key. Returns what the
        launcher says about the game's build."""
        page = self.app_log().split(START_LINE, 1)[1].split(maxsplit=1)[0]
        if page != "library":
            raise RunnerError(START_PAGES.get(page, f"the launcher opened on another page than the library ({page})"))
        entry = f"{GAME_LINE}{disc_id} build="
        if not self.reached(lambda: entry in self.app_log(), PRESS_SECONDS):
            raise RunnerError(f"the game isn't in the library: the launcher does not name {disc_id}")
        return self.app_log().split(entry, 1)[1].split(maxsplit=1)[0]

    def page_build(self, disc_id: str) -> str:
        """What the open page of the game last said about its build, or nothing while it isn't open."""
        lines = self.app_log().split(f"{PAGE_LINE}{disc_id} build=")
        return lines[-1].split(maxsplit=1)[0] if len(lines) > 1 else ""

    def press_enter(self, name: str, done: Callable[[], bool], failure: str) -> None:
        """Enter until the launcher logs what it leads to, with a picture after each press. Another
        window over the launcher, such as a system dialog, is closed first."""
        deadline = time.monotonic() + PAGE_SECONDS
        while not done():
            if time.monotonic() >= deadline:
                raise RunnerError(failure)
            focus = re.search(r"mCurrentFocus=Window\{[^}]* ([^ }]+)\}", self.shell("dumpsys window"))
            covered = focus is not None and focus.group(1) != LAUNCHER
            self.key("BACK" if covered else "ENTER")
            self.reached(done, PRESS_SECONDS)
            self.step("closed-a-window" if covered else name)

    def import_and_play(self, disc_id: str) -> None:
        """Enter opens the library's only game, then asks whether to add its build; the question
        starts on Cancel, so Tab and Enter answer Add. Enter is pressed on the page only while the
        page offers the build: on any other page it would open the game's saves."""
        self.wait("drawn launcher (the screen has one colour)", lambda: not flat_picture(
            self.call("exec-out", "screencap")), PRESS_SECONDS)
        self.step("library")
        say("the launcher drew its library with the game and its build")
        self.press_enter("game-page", lambda: self.page_build(disc_id) != "", "the game's page did not open")
        if not self.reached(lambda: self.page_build(disc_id) == "offered", PAGE_SECONDS):
            raise RunnerError(f"the game's page does not offer the build ({self.page_build(disc_id)})")
        question = QUESTION_LINE + disc_id
        self.press_enter("question", lambda: question in self.app_log(), "the launcher never asked to add the build")
        answered = cancelled = 0
        deadline = time.monotonic() + IMPORT_SECONDS
        while TITLE_START_LINE not in (log := self.app_log()):
            if time.monotonic() >= deadline:
                raise RunnerError("the launcher did not start the game: " + (
                    "Add was chosen, and its last screen says why" if f"{ANSWER_LINE}1" in log
                    else "the build was not added"))
            if (asked := log.count(question)) > answered:
                answered = asked
                time.sleep(POLL_SECONDS)   # the question is drawn in the frame after its line
                self.key("TAB")
                self.step("add-chosen")
                self.key("ENTER")
            elif (refused := log.count(f"{ANSWER_LINE}0")) > cancelled:
                cancelled = refused   # the Tab came too early, and Enter chose Cancel: ask again
                self.key("ENTER")
            time.sleep(POLL_SECONDS)
        self.step("import")
        say("the launcher imported the build and starts the game")

    def see_the_game(self) -> None:
        self.wait("first frame of the game", lambda: FIRST_FRAME.search(self.app_log()) is not None,
                  FRAME_SECONDS)
        say("the game drew its first frame")
        self.wait("end of the game in the launcher's log", lambda: EXIT_LINE in self.app_log(), END_SECONDS)
        code = self.app_log().split(EXIT_LINE, 1)[1].split(maxsplit=1)[0]
        if code != "0":
            raise RunnerError(f"the game ended with code {code}")
        self.check_alive()
        say("PASS: the game ended by itself with code 0 and the launcher runs on")

    def pick_build(self, test: Path, archive: Path) -> None:
        """Only the test provider gets the file. Each instrumentation run starts a fresh launcher
        process with the same library. am can exit zero after a failed test."""
        package = APP_ID + ".test"
        self.call("install", "-t", str(test), timeout=INSTALL_SECONDS)
        self.shell(f"run-as {package} mkdir -p files")
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w", format=tarfile.USTAR_FORMAT) as tar:
            tar.add(archive, arcname="game.nkandroid")
        self.call("shell", f"run-as {package} tar -xf - -C files", data=buffer.getvalue())
        for case in ("cancel", "unreadable", "revoked", "add"):
            self.call("logcat", "-b", "main", "-c")
            say(f"picker: {case}")
            result = self.call("shell", f"am instrument -w -e scenario {case} {package}/{APP_NAMESPACE}.PickerTest",
                               timeout=START_SECONDS + IMPORT_SECONDS).decode("utf-8", "replace")
            (self.artifacts / f"{case}.txt").write_text(result, encoding="utf-8")
            self.step(case)
            self.app_log()
            self.keep_log(f"logcat-{case}")
            lines = result.splitlines()
            taken = [line.split("=", 1)[1] for line in lines if line.startswith("INSTRUMENTATION_RESULT: repeated=")]
            if any(taken):
                say(f"picker: {case}: a window in front took the key of {taken[0]}; pressed again")
            if (f"INSTRUMENTATION_RESULT: passed={case}" not in lines or
                    lines[-1] != "INSTRUMENTATION_CODE: -1"):
                raise RunnerError(f"picker {case} failed: {result.strip()}")

    def run(self, apk: Path, payload: Path, test: Path | None = None) -> None:
        disc_id = json.loads((payload / SMOKE_RECORD).read_text(encoding="utf-8"))["disc_id"]
        archive = payload / f"{disc_id}.nkandroid"
        if test and (not test.is_file() or not archive.is_file()):
            raise RunnerError("picker-smoke needs the test APK and the .nkandroid export")
        self.install(apk)
        self.add_game(payload)
        if test:
            self.pick_build(test, archive)
        else:
            self.copy_build(payload, disc_id)
        self.start_launcher()
        if (build := self.check_library(disc_id)) != "ready":
            raise RunnerError(f"the app cannot use the build that was copied to it: {build}")
        self.import_and_play(disc_id)
        self.see_the_game()

    def copy_build(self, payload: Path, disc_id: str) -> None:
        self.start_launcher()
        self.check_library(disc_id)
        self.step("first-start")
        self.stop_launcher()
        self.keep_rights(payload)
        self.add_build(payload)
        self.keep_folders("folders-copied")
        self.keep_log("logcat-first")   # the next start clears it

    def keep_evidence(self) -> list[str]:
        """Writes the whole system log, the app's folders and the screen beside each other, as far as
        the device still answers, and returns the log's lines."""
        lines = self.keep_log("logcat")
        self.keep_folders("folders")
        try:
            self.screen("last-screen")
        except (RunnerError, OSError) as exc:
            print(f"android-app-smoke: evidence is missing: {exc}", file=sys.stderr)
        return lines

    def keep_log(self, name: str) -> list[str]:
        try:
            data = self.call("logcat", "-d", "-v", "threadtime", "-b", "main,system,crash")
            (self.artifacts / f"{name}.txt").write_bytes(data)
        except (RunnerError, OSError) as exc:
            print(f"android-app-smoke: evidence is missing: {exc}", file=sys.stderr)
            return []
        return data.decode("utf-8", "replace").splitlines()

    def keep_folders(self, name: str, before: str = "") -> None:
        """The app's folders with their owners and rights, as adb and as the app's user see them."""
        inbox = APP_EXTERNAL / INBOX_FOLDER
        try:
            listed = self.shell(f"{before}ls -lnR {APP_EXTERNAL} 2>&1; echo as the app:; run-as {APP_ID} ls -lnR {inbox} "
                                f"files/{PLAYER_FOLDER} 2>&1", check=False)
            (self.artifacts / f"{name}.txt").write_text(listed, encoding="utf-8")
        except (RunnerError, OSError) as exc:
            print(f"android-app-smoke: evidence is missing: {exc}", file=sys.stderr)

    def keep_rights(self, payload: Path) -> None:
        """What rights a folder gets that adb makes for an app before its first start, tried with an
        app that doesn't exist, and how this Android serves the shared storage. It shows whether
        such a folder is closed to its app."""
        probe = APP_EXTERNAL.parent.parent / f"{APP_ID}.smokeprobe"
        try:
            self.shell(f"mkdir -p {probe}/files/made", check=False)
            self.call("push", str(payload / SMOKE_RECORD), f"{probe}/files/made/", check=False)
        except RunnerError as exc:
            print(f"android-app-smoke: evidence is missing: {exc}", file=sys.stderr)
        self.keep_folders("folders-first", f"getprop ro.fuse.bpf.is_running; mount | grep emulated; "
                          f"ls -lnR {probe} 2>&1; rm -r {probe}; ")


def smoke_failed(smoke: AppSmoke, reason: RunnerError) -> NoReturn:
    """Prints the last lines that concern the app, then fails with the reason, the last thing read."""
    lines = smoke.keep_evidence()
    # adbd repeats each question the smoke asks, with the app's name in it.
    ours = [line for line in lines if re.search(r"nakagawa|AndroidRuntime|DEBUG  |libc    |SDL", line)
            and not re.search(r" adbd +: |Unable to set property", line)]
    print("\n".join(["android-app-smoke: the last log lines about the app:", *ours[-120:]]), file=sys.stderr)
    raise reason


def cmd_app_smoke(args: argparse.Namespace) -> int:
    apk, payload, artifacts = Path(args.apk), Path(args.payload), Path(args.artifacts)
    if not apk.is_file():
        raise RunnerError(f"no such APK: {apk}")
    if not (payload / SMOKE_RECORD).is_file():
        raise RunnerError(f"{payload} is no smoke payload: it holds no {SMOKE_RECORD}")
    artifacts.mkdir(parents=True, exist_ok=True)
    smoke = AppSmoke(adb_command(), artifacts)
    try:
        smoke.run(apk, payload, args.test_apk)
    except RunnerError as exc:
        smoke_failed(smoke, exc)
    smoke.keep_evidence()
    return 0


def parse_args(argv: list[str]) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = parser.add_subparsers(dest="cmd", required=True)
    sync = sub.add_parser("sync", help="copy the tracked source tree to the device")
    sync.add_argument("--device-dir", required=True)
    sync.add_argument("--source-root", required=True)
    run = sub.add_parser("run", help="push and run one test executable on the device")
    run.add_argument("--device-dir", required=True)
    run.add_argument("--source-root", required=True)
    run.add_argument("--binary-root", required=True)
    run.add_argument("command", nargs=argparse.REMAINDER)
    app = sub.add_parser("app-smoke", help="import a game from the inbox and play it")
    app.set_defaults(test_apk=None)
    picker = sub.add_parser("picker-smoke", help="pick the export in DocumentsUI and play it")
    picker.add_argument("--test-apk", type=Path, required=True)
    for smoke in (app, picker):
        smoke.add_argument("--apk", required=True)
        smoke.add_argument("--payload", required=True, help="the folder write_smoke_payload wrote")
        smoke.add_argument("--artifacts", required=True, help="where the log and the screens are kept")
    args = parser.parse_args(argv)
    if args.cmd == "run" and args.command[:1] == ["--"]:
        args.command = args.command[1:]
    return args


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    try:
        return {"sync": cmd_sync, "run": cmd_run, "app-smoke": cmd_app_smoke,
                "picker-smoke": cmd_app_smoke}[args.cmd](args)
    except RunnerError as exc:
        print(f"android-test-runner: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
