# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Transactional preparation engine for PSP game runtime environments."""

from __future__ import annotations

from contextlib import ExitStack, contextmanager
import errno
import filecmp
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from typing import Callable, Iterator, Optional
import uuid

from . import disc_expand_tool
from .iso_inspect import (
    IsoInspectionError,
    inspect_iso,
    iso_executable_sha256,
    select_boot_executable_source,
)
from .title_registry import TitleRegistry, get_default_registry
from .types import (
    CancellationToken,
    EventSeverity,
    PreparationResult,
    PrepStage,
    ProgressEvent,
    TitleProfile,
)


MANIFEST_SCHEMA_VERSION = 1
PREP_ENGINE_VERSION = "0.3.0"

# Archive formats this Python route promotes itself. Every other format
# (notably claphanz_xb) needs the disc's archives extracted, which only the
# native player's staging transaction does; prepare_game hands those discs to
# a NativeTitleStager, or refuses before any filesystem mutation when none is
# configured.
SUPPORTED_ARCHIVE_FORMATS = frozenset({"raw"})

PLAYER_EXECUTABLE = "nakagawa_player.exe" if os.name == "nt" else "nakagawa_player"

# (percent, "files done/total") from the native staging transaction.
NativeProgress = Callable[[int, str], None]
NativeStager = Callable[[Path, str, NativeProgress], PreparationResult]

_STAGE_BOUNDARY = re.compile(r"\[(STAGE_[A-Z_]+)\]")


def player_candidates(source_root: Path) -> list[Path]:
    """Where the player sits relative to a source tree.

    A checkout builds it into ``build/``; the release layout keeps ``bin/``
    beside the ``source/`` folder that carries ``tools/``.
    """
    return [
        source_root / "build" / PLAYER_EXECUTABLE,
        source_root.parent / "bin" / PLAYER_EXECUTABLE,
    ]


def _player_fields(text: str) -> dict[str, str]:
    return dict(part.split("=", 1) for part in text.split()[1:] if "=" in part)


class NativeTitleStager:
    """Set up one disc's files through the player's staging transaction.

    Runs ``nakagawa_player --user-data-root=<root> --iso=<iso> --stage-only``:
    the same transaction the player's setup wizard runs (extract into
    ``games/.staging_<disc>``, validate, promote to ``games/<disc>``, record it
    in the library), so the command line never keeps its own copy of the
    extraction. The player's calm boundary message is passed through as the
    error message, with its ``[STAGE_...]`` code as the error code.
    """

    def __init__(
        self,
        user_data_root: Path,
        player: Optional[Path] = None,
        *,
        source_root: Optional[Path] = None,
    ) -> None:
        self.user_data_root = Path(user_data_root)
        self.player = Path(player) if player is not None else None
        self.source_root = Path(source_root) if source_root is not None else (
            Path(__file__).resolve().parents[2]
        )
        self.reused = False

    def candidates(self) -> list[Path]:
        if self.player is not None:
            return [self.player]
        return player_candidates(self.source_root)

    def __call__(self, iso: Path, disc_id: str, progress: NativeProgress) -> PreparationResult:
        candidates = self.candidates()
        player = next((path for path in candidates if path.is_file()), None)
        if player is None:
            looked = ", ".join(str(path) for path in candidates)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PLAYER_NOT_FOUND",
                error_message=(
                    "This game's data is packed in archives on the disc, and the Nakagawa "
                    "player sets those files up, but the player was not found (looked for "
                    f"{looked}). Build it with `mingw32-make player` (`make player` on "
                    "Linux), or pass --player with its location, then run prepare again."
                ),
            )
        command = [
            str(player),
            f"--user-data-root={self.user_data_root}",
            f"--iso={iso}",
            "--stage-only",
        ]
        try:
            process = subprocess.Popen(
                command,
                cwd=str(player.parent),
                stdout=subprocess.PIPE,
                stderr=subprocess.STDOUT,
                text=True,
                encoding="utf-8",
                errors="replace",
            )
        except OSError as exc:
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PLAYER_START_FAILED",
                error_message=(
                    f"The Nakagawa player at {player} could not be started ({exc}). "
                    "Rebuild it, then run prepare again."
                ),
            )

        status: Optional[str] = None
        prepared_root: Optional[Path] = None
        notes: list[str] = []
        try:
            assert process.stdout is not None
            for raw_line in process.stdout:
                line = raw_line.rstrip("\r\n")
                text = line[len("[PLAYER] "):] if line.startswith("[PLAYER] ") else line
                if text.startswith("STAGING_PROGRESS "):
                    fields = _player_fields(text)
                    try:
                        progress(int(fields.get("percent", "0")), fields.get("files", ""))
                    except ValueError:
                        pass
                elif text.startswith("STAGED_ROOT "):
                    prepared_root = Path(text[len("STAGED_ROOT "):])
                elif text.startswith("STAGING_RESULT "):
                    fields = _player_fields(text)
                    status = fields.get("status")
                    self.reused = fields.get("reused") == "1"
                elif text:
                    notes.append(text)
            returncode = process.wait()
        except BaseException:
            process.kill()
            process.wait()
            raise

        if returncode == 0 and status == "PASS" and prepared_root is not None:
            return PreparationResult(success=True, disc_id=disc_id, prepared_root=prepared_root)
        boundary = next((note for note in notes if _STAGE_BOUNDARY.search(note)), None)
        if boundary is not None:
            match = _STAGE_BOUNDARY.search(boundary)
            assert match is not None
            code = match.group(1)
            message = boundary[match.start():]
        elif status == "INCOMPLETE":
            code = "STAGE_DATA_ROOT_MISSING"
            message = next(
                (note for note in notes if "data folder" in note),
                "The game's files were set up, but its data folder is still missing.",
            )
        else:
            code = "NATIVE_STAGING_FAILED"
            detail = notes[-1] if notes else f"exit status {returncode}"
            message = (
                "The Nakagawa player could not set up this game's files. "
                f"Details: {detail}"
            )
        return PreparationResult(
            success=False, disc_id=disc_id, error_code=code, error_message=message
        )


class PreparationOutputError(RuntimeError):
    """Staged preparation outputs failed validation before atomic promotion."""


class PreparationBusyError(RuntimeError):
    """Another preparation already holds this title's filesystem transaction."""


class PreparationRecoveryError(RuntimeError):
    """An interrupted preparation needs attention before another can proceed."""


def _plain_directory_present(path: Path) -> bool:
    """Check without following a link, including a dangling link or Windows junction."""
    try:
        mode = path.lstat().st_mode
    except FileNotFoundError:
        return False
    if not stat.S_ISDIR(mode) or getattr(path, "is_junction", lambda: False)():
        raise PreparationRecoveryError(
            f"The preparation folder {path.name} is not a plain directory. "
            "Keep it and move it aside before running preparation again."
        )
    return True


def _windows_delete_keeping_attributes(path: str) -> None:
    """Delete one name on Windows even when it is read-only, changing nothing else.

    A staged ``disc/game.iso`` is a hard link to the user's own image and shares
    its attributes, so clearing the read-only attribute to delete the link would
    change the user's file. This request removes only the one name and leaves the
    attribute alone. The handle is opened on the entry itself, never through a
    link.
    """
    if sys.platform != "win32":
        raise OSError(errno.ENOSYS, "this delete request exists only on Windows")
    import ctypes
    from ctypes import wintypes

    class _DispositionInfoEx(ctypes.Structure):
        _fields_ = [("Flags", wintypes.DWORD)]

    kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
    kernel32.CreateFileW.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
        wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE,
    ]
    kernel32.CreateFileW.restype = wintypes.HANDLE
    kernel32.SetFileInformationByHandle.argtypes = [
        wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD,
    ]
    kernel32.SetFileInformationByHandle.restype = wintypes.BOOL
    kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel32.CloseHandle.restype = wintypes.BOOL

    delete_access = 0x00010000
    share_all = 0x1 | 0x2 | 0x4
    open_existing = 3
    # FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS (the latter opens a folder).
    open_flags = 0x00200000 | 0x02000000
    handle = kernel32.CreateFileW(
        os.fspath(path), delete_access, share_all, None, open_existing, open_flags, None
    )
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        # FILE_DISPOSITION_FLAG_DELETE | _POSIX_SEMANTICS | _IGNORE_READONLY_ATTRIBUTE
        info = _DispositionInfoEx(0x1 | 0x2 | 0x10)
        file_disposition_info_ex = 21
        if not kernel32.SetFileInformationByHandle(
            handle, file_disposition_info_ex, ctypes.byref(info), ctypes.sizeof(info)
        ):
            raise ctypes.WinError(ctypes.get_last_error())
    finally:
        kernel32.CloseHandle(handle)


def _remove_read_only_entry(function: Callable[..., object], path: str, exc: BaseException) -> None:
    """``shutil.rmtree`` error hook: remove a read-only file or folder on Windows.

    Windows refuses to delete a name whose read-only attribute is set, and a
    hard-linked ``disc/game.iso`` carries the attribute of the user's image.
    Every other refusal is raised again, so the caller reports it by name.
    """
    if sys.platform != "win32" or not isinstance(exc, PermissionError):
        raise exc
    try:
        info = os.lstat(path)
    except OSError:
        raise exc from None
    plain_file = stat.S_ISREG(info.st_mode)
    plain_folder = (
        function is os.rmdir and stat.S_ISDIR(info.st_mode) and not os.path.isjunction(path)
    )
    if not (plain_file or plain_folder) or not info.st_file_attributes & stat.FILE_ATTRIBUTE_READONLY:
        raise exc
    try:
        _windows_delete_keeping_attributes(path)
        return
    except OSError as request_exc:
        # An older system or another filesystem may not offer that request.
        if plain_file and info.st_nlink > 1:
            # The attribute belongs to every name of the file, the user's image
            # included. Report it instead of changing a file outside this folder.
            raise PermissionError(
                errno.EACCES,
                "the file is read-only and shares its data with a file outside this folder "
                "(a hard link), and it could not be deleted without changing that file "
                f"({request_exc}). Clear the read-only attribute of the disc image, or "
                "delete the folder yourself",
                os.fspath(path),
            ) from request_exc
    # Only this folder names the entry, so its attribute is this folder's to change.
    # If the plain delete below is refused too, that refusal is the one reported.
    os.chmod(path, stat.S_IWRITE | stat.S_IREAD, follow_symlinks=False)
    if plain_file:
        os.unlink(path)
    else:
        os.rmdir(path)


def _remove_tree(path: Path) -> None:
    """Remove one title-owned tree. Never follows a link or junction out of it."""
    shutil.rmtree(path, onexc=_remove_read_only_entry)


def _remove_title_folder(
    path: Path,
    emit: Callable[..., None],
    *,
    stage: PrepStage = PrepStage.EXTRACTING_CONTAINERS,
    label: str = "interrupted preparation folder",
    context: str = "",
) -> None:
    """Remove one checked title-owned folder, naming a partial cleanup failure."""
    _plain_directory_present(path)
    emit(stage, f"Removing {label}", current_item=path.name, cancellable=False)
    try:
        _remove_tree(path)
    except OSError as exc:
        raise PreparationRecoveryError(
            f"{context}Could not remove {path.name}: {exc}. Keep the remaining folders, "
            "resolve the error and run preparation again."
        ) from exc
    emit(stage, f"Removed {label}", current_item=path.name, cancellable=False)


def _own_record(path: Path, keys: frozenset[str], disc_id: Optional[str] = None) -> bool:
    """Whether a JSON record at a name this route writes is one it wrote (for ``disc_id``).

    An empty file is what a power cut leaves of a record, and nobody loses anything with it.
    """
    try:
        info = path.lstat()
        if not stat.S_ISREG(info.st_mode):
            return False
        if info.st_size == 0:
            return True
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return False
    return (isinstance(record, dict) and keys <= record.keys()
            and (disc_id is None or record["disc_id"] == disc_id))


def _own_disc_reference(path: Path, iso: Path) -> bool:
    """Whether ``disc/game.iso`` or ``disc/iso_path.txt`` can go without losing a disc image.

    This route only ever links an image, so a ``game.iso`` that no other name shares is the
    person's own copy, or the last one left of an image they deleted elsewhere. One with the
    same bytes as ``iso`` on the same drive can go: the new install links that image instead.
    """
    try:
        info = path.lstat()
        if not stat.S_ISREG(info.st_mode):
            return False
        if os.path.normcase(path.name) == "iso_path.txt" or info.st_nlink > 1:
            return True
        if path == iso:
            return False
        return path.samefile(iso) or (info.st_dev == iso.stat().st_dev
                                      and filecmp.cmp(path, iso, shallow=False))
    except OSError:
        return False


def _persons_entries(folder: Path, disc_id: str, iso: Path) -> tuple[list[Path], list[Path]]:
    """What in one install folder this route did not make, as paths inside the folder.

    First the entries that can move to a new install, then the ones at a name this route
    itself writes, which therefore cannot.
    """
    movable: list[Path] = []
    blocked: list[Path] = []
    for entry in sorted(folder.iterdir()):
        name = os.path.normcase(entry.name)
        relative = Path(entry.name)
        if name in ("disc", "extracted"):
            try:
                _plain_directory_present(entry)
            except PreparationRecoveryError:
                blocked.append(relative)
                continue
            for child in sorted(entry.iterdir()):
                if name == "disc" and os.path.normcase(child.name) in ("game.iso", "iso_path.txt"):
                    if not _own_disc_reference(child, iso):
                        blocked.append(relative / child.name)
                else:
                    movable.append(relative / child.name)
        elif name == "manifest.json":
            if not _own_record(entry, frozenset({"disc_id", "engine_version"}), disc_id):
                blocked.append(relative)
        elif name == BUILD_RECORD_NAME:
            if not _own_record(entry, frozenset({"executable_sha256", "status"})):
                blocked.append(relative)
        else:
            movable.append(relative)
    return movable, blocked


def _named(entries: list[Path]) -> str:
    return ", ".join(entry.as_posix() for entry in entries)


def _require_replaceable(target: Path, disc_id: str, iso: Path) -> None:
    """Stop unless this route made ``target`` for this disc and can keep all else in it (#5957)."""
    movable, blocked = _persons_entries(target, disc_id, iso)
    manifest = target / "manifest.json"
    made_here = (Path(manifest.name) not in blocked and manifest.is_file()
                 and manifest.stat().st_size > 0)
    if not made_here and (movable or blocked):
        raise PreparationRecoveryError(
            f"Prepare can't tell that it made the folder {target} for this game, so it left the "
            "folder as it was. Move it somewhere else, then run prepare again."
        )
    # The disc image being prepared has to stay reachable while the folders change places.
    blocked += [entry for entry in movable if iso.is_relative_to(target / entry)]
    if blocked:
        raise PreparationRecoveryError(
            f"The folder {target} has files of yours that would be in the way: {_named(blocked)}. "
            "Nothing in it was changed. Move them somewhere else, then run prepare again."
        )


def _carry_over(
    retired: Path,
    target: Path,
    disc_id: str,
    iso: Path,
    emit: Callable[..., None],
    *,
    stage: PrepStage = PrepStage.EXTRACTING_CONTAINERS,
    context: str = "",
) -> None:
    """Move what this route did not make from a replaced folder to the install in its place.

    Called before every removal of a retired folder, so no such removal takes the person's
    saves or notes (#5957). Nothing moves unless everything can; a run killed part way is
    finished by the next one.
    """
    movable, blocked = _persons_entries(retired, disc_id, iso)
    blocked += [entry for entry in movable if os.path.lexists(target / entry)]
    if blocked:
        raise PreparationRecoveryError(
            f"{context}The older folder {retired} was kept, because it has files of yours that "
            f"are also in {target.name}: {_named(blocked)}. Move the older folder somewhere else, "
            "then run prepare again."
        )
    if not movable:
        return
    try:
        for entry in movable:
            (target / entry).parent.mkdir(exist_ok=True)
            (retired / entry).rename(target / entry)
    except OSError as exc:
        raise PreparationRecoveryError(
            f"{context}Your own files in {retired} could not all be moved to {target.name}: "
            f"{exc}. Nothing was deleted. Close any program that uses the folder, then run "
            "prepare again."
        ) from exc
    emit(stage, "Kept your own files", current_item=_named(movable), cancellable=False)


def _recover_interrupted_preparation(
    games_root: Path,
    disc_id: str,
    iso: Path,
    emit: Callable[..., None],
    incomplete_reason: Callable[[Path], Optional[str]],
) -> list[Path]:
    """Recover under the title lock, before a new staging tree is created.

    The lock now spans staging as well as promotion: an unlocked title cannot
    have a live staging tree from another current preparer. Only the immediate
    children named by this Python route are candidates, never the native
    stager's ``.staging_<disc>`` or another title's folders. Timestamp-only
    retirees from before the unique retirement suffix are also recoverable.

    A retired folder can hold the user's previous install. It is deleted only
    while the title folder passes the output check (``incomplete_reason`` returns
    ``None``), after ``_carry_over`` moved the person's own files there. Otherwise it
    is kept, named, and returned so the caller can remove it once a new, checked
    install is in place. A title folder that ``_require_replaceable`` refuses stops
    the preparation before anything beside it changes.
    """
    target = games_root / disc_id
    installed = _plain_directory_present(target)
    retired_pattern = re.compile(rf"{re.escape(disc_id)}\.retired-[0-9]+(?:-[0-9a-f]{{8}})?")
    staging_pattern = re.compile(rf"\.staging_{re.escape(disc_id)}_[a-z0-9_]+")
    entries = sorted(games_root.iterdir())
    retired = [path for path in entries if retired_pattern.fullmatch(path.name)]
    staging = [path for path in entries if staging_pattern.fullmatch(path.name)]
    # Inspect the whole candidate set before changing any of it. A linked or
    # unexpected entry must not turn recovery into deletion outside this root.
    for path in retired + staging:
        _plain_directory_present(path)
    if installed:
        _require_replaceable(target, disc_id, iso)
    if not installed and len(retired) > 1:
        names = ", ".join(path.name for path in retired)
        raise PreparationRecoveryError(
            f"There is no installed {disc_id}, and more than one retired folder remains: "
            f"{names}. Nothing was removed. Keep these folders and choose which one "
            "to restore before preparing again."
        )
    if not installed and retired:
        previous = retired.pop()
        emit(PrepStage.EXTRACTING_CONTAINERS, "Restoring interrupted preparation",
             current_item=previous.name, message=f"Restoring it to {disc_id}.",
             cancellable=False)
        try:
            previous.rename(target)
        except OSError as exc:
            raise PreparationRecoveryError(
                f"Could not restore {previous.name} to {disc_id}: {exc}. "
                "Keep the remaining folders, resolve the error and run preparation again."
            ) from exc
        emit(PrepStage.EXTRACTING_CONTAINERS, "Restored interrupted preparation",
             current_item=previous.name, message=f"The previous install is back at {disc_id}.",
             cancellable=False)
        _require_replaceable(target, disc_id, iso)
    # Restore first. If cleanup, staging, validation or cancellation then fails,
    # the previous install is already back at the normal title path. An abandoned
    # staging folder never held an install, so it goes whatever the title folder is.
    for path in staging:
        _remove_title_folder(path, emit)
    if not retired:
        return []
    reason = incomplete_reason(target)
    if reason is not None:
        for path in retired:
            emit(PrepStage.EXTRACTING_CONTAINERS, "Keeping retired folder",
                 current_item=path.name,
                 message=(f"{disc_id} is not a complete install ({reason}), so {path.name} "
                          "is kept until a new install is in place."),
                 severity=EventSeverity.WARN, cancellable=False)
        return retired
    for path in retired:
        _carry_over(path, target, disc_id, iso, emit)
        _remove_title_folder(path, emit)
    return []


def _reported_install_folder(requested_root: Path, games_root: Path, disc_id: str) -> Path:
    """The folder a successful preparation reports for ``disc_id``.

    The whole transaction ran in ``games_root``, the games folder resolved once at
    the start. The caller's own spelling (``requested_root``, possibly a link or
    junction) is reported only while it still reaches that very install, so a
    caller that kept it sees nothing change. If the link was pointed elsewhere
    meanwhile, or its target is gone, the real folder is reported instead.

    The chosen folder and its manifest are checked before they are returned. If
    either is missing (the install was removed or moved after promotion), this
    raises ``PreparationOutputError`` so the caller gets the named failure rather
    than a success that points at nothing.
    """
    real = games_root / disc_id
    named = requested_root / disc_id
    chosen = real
    try:
        if os.path.samefile(named, real):
            chosen = named
    except OSError:
        pass
    if not chosen.is_dir() or not (chosen / "manifest.json").is_file():
        raise PreparationOutputError(
            f"The new {disc_id} install is no longer at its folder (its folder or manifest "
            "is missing), so no ready result is reported. Run preparation again."
        )
    return chosen


@contextmanager
def _promotion_lock(games_root: Path, disc_id: str) -> Iterator[Path]:
    """Hold a non-blocking OS-level promotion lock for ``disc_id`` in ``games_root``.

    The lock file is left in place on release so another writer cannot lock a
    newly created file while a holder still owns the old one; the OS releases
    the lock automatically if the holding process terminates unexpectedly.
    """
    lock_path = games_root / f".promote_{disc_id}.lock"
    if lock_path.is_symlink() or getattr(lock_path, "is_junction", lambda: False)():
        raise ValueError(
            f"The promotion lock file for {disc_id} is a link; refusing to follow it."
        )
    with lock_path.open("a+b") as handle:
        handle.seek(0, os.SEEK_END)
        if handle.tell() == 0:
            handle.write(b"\0")
            handle.flush()
        if sys.platform == "win32":
            import msvcrt

            handle.seek(0)
            try:
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
            except OSError as exc:
                if exc.errno in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):
                    raise PreparationBusyError(
                        f"Another preparation is already setting up files for {disc_id}. Try again when it finishes."
                    ) from exc
                raise
            try:
                yield lock_path
            finally:
                handle.seek(0)
                try:
                    msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
                except OSError:
                    pass
        else:
            import fcntl

            try:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            except OSError as exc:
                if exc.errno in (errno.EACCES, errno.EAGAIN, errno.EWOULDBLOCK):
                    raise PreparationBusyError(
                        f"Another preparation is already setting up files for {disc_id}. Try again when it finishes."
                    ) from exc
                raise
            try:
                yield lock_path
            finally:
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)


#: The file in the per-title folder that records which build of the executable
#: was imported and what that means for it (#2140).
BUILD_RECORD_NAME = "build.json"


def identify_build(profile: TitleProfile, executable_name: Optional[str], executable_sha256: Optional[str]) -> dict:
    """Name the build against ``profile.builds``; see identify_build_in."""
    return identify_build_in(profile.builds, executable_name, executable_sha256)


def identify_build_in(builds, executable_name: Optional[str], executable_sha256: Optional[str]) -> dict:
    """Name the executable build a copy holds against the builds its title records (#2140).

    ``status`` is one of:

    * ``supported`` or ``experimental``: the digest is in the title's list;
    * ``known-bad``: the digest is listed as a build that must not be imported;
    * ``unlisted``: the title lists builds and this copy matches none of them, or
      the image holds no executable to hash. The copy imports as experimental and
      the title's runtime bindings, which are addresses inside one exact
      executable, are not applied to it;
    * ``untracked``: the title records no builds, so the copy is neither
      confirmed nor questioned and behaves as it did before builds were recorded.

    A digest is not game data, so it may appear in the record and in messages.
    """
    listed = [dict(build) for build in builds]
    build: dict = {
        "executable": executable_name or "",
        "executable_sha256": executable_sha256 or "",
        "status": "untracked",
        "label": "",
        "reason": "",
        "bindings_applied": True,
        "supported_builds": [b["label"] for b in listed if b["status"] == "supported"],
    }
    if not listed:
        return build
    match = next((b for b in listed if executable_sha256 and b["executable_sha256"] == executable_sha256), None)
    if match is None:
        build["status"] = "unlisted"
        build["bindings_applied"] = False
        return build
    build["status"] = match["status"]
    build["label"] = match["label"]
    build["reason"] = match.get("reason", "")
    return build


def known_bad_build_message(title_name: str, build: dict) -> str:
    return (
        f"This copy of {title_name} holds a build Nakagawa refuses"
        f" ({build['label']}): {build['reason']}"
    )


def unlisted_build_message(title_name: str, build: dict) -> str:
    """The sentence for an executable the title does not list; it never cites a retail game's bytes."""
    supported = build["supported_builds"]
    if build["executable_sha256"]:
        found = f"This copy's executable (SHA-256 {build['executable_sha256'][:16]}...) is not a build"
    else:
        found = "This copy has no executable that can be identified, so it is not a build"
    known = (
        " The supported build is: " + "; ".join(supported) + "."
        if len(supported) == 1
        else " The supported builds are: " + "; ".join(supported) + "." if supported else ""
    )
    return (
        f"{found} Nakagawa has recorded for {title_name}. It is imported as experimental, "
        f"and the title's recorded runtime bindings are not applied to it.{known}"
    )


def _unlisted_build_message(profile: TitleProfile, build: dict) -> str:
    return unlisted_build_message(profile.name, build)


def _write_build_record(directory: Path, build: dict) -> None:
    """Write the per-title build record atomically."""
    target = directory / BUILD_RECORD_NAME
    payload = json.dumps(build, indent=2, sort_keys=True) + "\n"
    fd, tmp_name = tempfile.mkstemp(
        dir=directory, prefix=f"{BUILD_RECORD_NAME}.", suffix=".tmp"
    )
    temporary = Path(tmp_name)
    try:
        try:
            stream = os.fdopen(fd, "w", encoding="utf-8")
        except BaseException:
            os.close(fd)
            raise
        with stream:
            stream.write(payload)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, target)
    except BaseException:
        temporary.unlink(missing_ok=True)
        raise


class PreparationEngine:
    """Coordinates transactional preparation of game assets and runtime configuration."""

    def __init__(
        self,
        base_dir: Path,
        registry: Optional[TitleRegistry] = None,
        native_stager: Optional[NativeStager] = None,
    ) -> None:
        # No working-directory default: the caller names the per-user data root.
        self.base_dir = Path(base_dir).resolve()
        self.registry = registry or get_default_registry()
        self.native_stager = native_stager

    @staticmethod
    def _validate_staged_outputs(
        staging_dir: Path,
        source_iso: Path,
        profile: TitleProfile,
        disc_id: str,
    ) -> None:
        """Refuse promotion unless every required staged output is present.

        A parsed manifest alone is not evidence of preparation (#374): the
        disc tree, an ISO reference that resolves to the inspected source,
        and a manifest attributable to this disc/profile/source must all be
        verified on disk before atomic promotion.
        """
        disc_dir = staging_dir / "disc"
        if not disc_dir.is_dir():
            raise PreparationOutputError("staged disc directory is missing")

        game_iso = disc_dir / "game.iso"
        iso_pointer = disc_dir / "iso_path.txt"
        references_source = False
        if game_iso.exists():
            try:
                references_source = game_iso.samefile(source_iso)
            except OSError:
                references_source = False
        if not references_source and iso_pointer.is_file():
            try:
                pointed = Path(iso_pointer.read_text(encoding="utf-8").strip())
                references_source = pointed.resolve() == source_iso
            except (OSError, ValueError):
                references_source = False
        if not references_source:
            raise PreparationOutputError(
                "staged ISO reference does not resolve to the inspected source image"
            )

        manifest_path = staging_dir / "manifest.json"
        try:
            with open(manifest_path, "r", encoding="utf-8") as f:
                staged = json.load(f)
        except (OSError, ValueError) as exc:
            # ValueError covers both malformed JSON and bytes that are not UTF-8.
            raise PreparationOutputError(f"staged manifest is unreadable: {exc}") from exc
        if not isinstance(staged, dict):
            raise PreparationOutputError("staged manifest is not a JSON object")

        if staged.get("schema_version") != MANIFEST_SCHEMA_VERSION:
            raise PreparationOutputError("staged manifest schema_version mismatch")
        if staged.get("disc_id") != disc_id:
            raise PreparationOutputError("staged manifest disc_id is not attributable to this disc")
        if staged.get("title_id") != profile.id:
            raise PreparationOutputError("staged manifest title_id does not match the profile")
        if staged.get("archive_format") not in SUPPORTED_ARCHIVE_FORMATS:
            raise PreparationOutputError("staged manifest archive_format is not supported")
        if staged.get("iso_path") != str(source_iso):
            raise PreparationOutputError("staged manifest iso_path does not match the source image")
        try:
            staged_size = staged.get("iso_size")
            actual_size = source_iso.stat().st_size
        except OSError as exc:
            raise PreparationOutputError(f"cannot stat source image: {exc}") from exc
        if staged_size != actual_size:
            raise PreparationOutputError("staged manifest iso_size does not match the source image")

    def _prepare_with_native_staging(
        self,
        iso: Path,
        disc_id: str,
        profile: TitleProfile,
        destination_root: Optional[Path],
        emit: Callable[..., None],
        start_time: float,
        build: dict,
    ) -> PreparationResult:
        def refuse(code: str, message: str) -> PreparationResult:
            emit(PrepStage.FAILED, message, severity=EventSeverity.ERROR)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code=code,
                error_message=message,
                build=build,
            )

        if self.native_stager is None:
            return refuse(
                "PREPARATION_ROUTE_UNSUPPORTED",
                f"This game's data is packed in '{profile.archive_format}' archives on the "
                "disc. Only the Nakagawa player's staging can set those files up, and none "
                "was provided to this preparation. Run `python tools/nk_cli.py prepare` "
                "with the player built, or add the disc in the player.",
            )
        if destination_root is not None:
            return refuse(
                "PREPARATION_DESTINATION_UNSUPPORTED",
                "This game's files are set up inside Nakagawa's data folder, where the "
                "player and Play find them, so --dest cannot place them elsewhere. Leave "
                "out --dest, or choose another data folder with --user-data-root.",
            )

        operation = "Setting up the game's files"
        emit(PrepStage.EXTRACTING_ARCHIVES, operation, completed=0, total=100,
             unit="percent", message="A large disc can take a few minutes.",
             cancellable=False)

        def on_progress(percent: int, files: str) -> None:
            emit(PrepStage.EXTRACTING_ARCHIVES, operation,
                 completed=max(0, min(percent, 100)), total=100, unit="percent",
                 current_item=files, message=f"{files} files" if files else "",
                 cancellable=False)

        result = self.native_stager(iso, disc_id, on_progress)
        result.build = build
        if result.success and result.prepared_root is not None and result.prepared_root.is_dir():
            # The lock sits beside the folder the record is written in; in the standard layout that is the games
            # root, the same lock file stage 5 takes.
            try:
                with _promotion_lock(result.prepared_root.parent, disc_id):
                    _write_build_record(result.prepared_root, build)
            except PreparationBusyError as exc:
                return refuse("PREPARATION_BUSY", str(exc))
        result.elapsed_ms = int((time.monotonic() - start_time) * 1000)
        if result.success:
            emit(PrepStage.READY, "The game's files are in place.", completed=100,
                 total=100, unit="percent")
        else:
            emit(PrepStage.FAILED,
                 result.error_message or "Setting up the game's files failed.",
                 severity=EventSeverity.ERROR)
        return result

    def prepare_game(
        self,
        iso_path: Path | str,
        on_progress: Optional[Callable[[ProgressEvent], None]] = None,
        token: Optional[CancellationToken] = None,
        destination_root: Optional[Path] = None,
    ) -> PreparationResult:
        start_time = time.monotonic()
        iso = Path(iso_path).resolve()
        cancel_token = token or CancellationToken()

        def emit(
            stage: PrepStage,
            operation: str,
            completed: int = 0,
            total: int = 0,
            unit: str = "items",
            current_item: str = "",
            message: str = "",
            severity: EventSeverity = EventSeverity.INFO,
            cancellable: bool = True,
        ) -> None:
            if on_progress:
                elapsed_ms = int((time.monotonic() - start_time) * 1000)
                event = ProgressEvent(
                    stage=stage,
                    operation=operation,
                    completed=completed,
                    total=total,
                    unit=unit,
                    current_item=current_item,
                    elapsed_ms=elapsed_ms,
                    message=message,
                    severity=severity,
                    cancellable=cancellable,
                )
                on_progress(event)

        staging_dir: Optional[Path] = None
        transaction = ExitStack()
        disc_id = "UNKNOWN"

        def discard_staging() -> str:
            """Remove this run's unpromoted staging folder; say so when it stays."""
            if staging_dir is None or not staging_dir.exists():
                return ""
            try:
                _remove_tree(staging_dir)
            except OSError as exc:
                note = (
                    f" The staging folder {staging_dir.name} could not be removed ({exc}); "
                    "the next preparation removes it or names it again."
                )
                emit(PrepStage.FAILED, "Staging folder left in place",
                     current_item=staging_dir.name, message=note.strip(),
                     severity=EventSeverity.WARN, cancellable=False)
                return note
            return ""
        try:
            # Stage 1: Inspect ISO
            emit(PrepStage.INSPECTING_ISO, "Inspecting disc image", completed=0, total=100)
            cancel_token.check()

            if disc_expand_tool.compressed_format(iso) is not None:
                try:
                    iso = disc_expand_tool.ensure_plain_iso(iso, self.base_dir)
                except disc_expand_tool.DiscImageRefused as exc:
                    raise IsoInspectionError(str(exc), boundary_code=exc.code) from exc
                except (OSError, RuntimeError) as exc:
                    raise IsoInspectionError(
                        f"The compressed disc image could not be expanded: {exc}"
                    ) from exc

            try:
                iso_meta = inspect_iso(iso, self.registry, user_data_root=self.base_dir)
            except IsoInspectionError as exc:
                if exc.boundary_code is None:
                    raise
                emit(PrepStage.FAILED, str(exc), severity=EventSeverity.ERROR)
                return PreparationResult(
                    success=False,
                    disc_id=disc_id,
                    error_code=exc.boundary_code,
                    error_message=str(exc),
                )
            if iso_meta.qualification_error:
                emit(
                    PrepStage.FAILED,
                    iso_meta.qualification_error,
                    severity=EventSeverity.ERROR,
                )
                return PreparationResult(
                    success=False,
                    disc_id=iso_meta.disc_id,
                    error_code="ISO_UNQUALIFIED_REVISION",
                    error_message=iso_meta.qualification_error,
                )
            if not iso_meta.is_supported or not iso_meta.matched_profile:
                message = (
                    f"Title with disc ID '{iso_meta.disc_id}' is not currently supported."
                )
                emit(PrepStage.FAILED, message, severity=EventSeverity.ERROR)
                return PreparationResult(
                    success=False,
                    disc_id=iso_meta.disc_id,
                    error_code="ISO_UNSUPPORTED_TITLE",
                    error_message=message,
                )

            profile = iso_meta.matched_profile
            boot_executable_source = select_boot_executable_source(iso)
            build = identify_build(
                profile,
                boot_executable_source,
                iso_executable_sha256(iso, boot_executable_source) if boot_executable_source else None,
            )
            if build["status"] == "known-bad":
                message = known_bad_build_message(profile.name, build)
                emit(PrepStage.FAILED, message, severity=EventSeverity.ERROR)
                return PreparationResult(
                    success=False,
                    disc_id=iso_meta.disc_id,
                    error_code="BUILD_KNOWN_BAD",
                    error_message=message,
                    build=build,
                )
            if build["status"] == "unlisted":
                emit(
                    PrepStage.INSPECTING_ISO,
                    "Unlisted executable build",
                    completed=100,
                    total=100,
                    message=_unlisted_build_message(profile, build),
                    severity=EventSeverity.WARN,
                )
            emit(
                PrepStage.INSPECTING_ISO,
                f"Identified {profile.name} ({iso_meta.disc_id})",
                completed=100,
                total=100,
            )

            # Determine destination.
            #
            # A profile with compatible_revisions matches through any of its
            # disc IDs, but this always used profile.disc_ids[0]. Two compatible
            # revisions therefore installed over each other in one directory and
            # both recorded the primary ID, losing the identity actually read
            # from the disc and potentially replacing the wrong revision. Keep
            # the inspected ID.
            #
            # The ID comes from the disc's own PARAM.SFO, so it is untrusted
            # input and becomes a directory name below. Accepting only an ID the
            # matched profile already declares keeps it to a known-good set,
            # which is also what makes traversal impossible here.
            inspected_disc_id = (iso_meta.disc_id or "").strip()
            disc_id = inspected_disc_id if inspected_disc_id in profile.disc_ids else profile.disc_ids[0]

            # Route gate: a disc whose data ships in archives is set up by the
            # native staging transaction, never by a Python copy of it. Without
            # a stager the route refuses before any filesystem mutation.
            if profile.archive_format not in SUPPORTED_ARCHIVE_FORMATS:
                return self._prepare_with_native_staging(
                    iso, disc_id, profile, destination_root, emit, start_time, build
                )

            requested_root = destination_root or (self.base_dir / "games")

            # A one-second timestamp is not a unique name. Two preparations of
            # the same disc started within the same second computed the same
            # staging path, and the second one deleted the first one's live
            # staging tree before both interleaved writes into it. mkdtemp
            # creates the directory atomically and fails rather than colliding,
            # so concurrent preparations cannot share one.
            requested_root.mkdir(parents=True, exist_ok=True)
            # The games folder itself may be a link or junction (a library kept on
            # another drive). Resolve it once: the lock, recovery and every rename
            # and removal below then work in that one real folder, whatever happens
            # to the link meanwhile. Links inside it are still refused.
            games_root = requested_root.resolve(strict=True)
            target_dir = games_root / disc_id

            def incomplete_reason(folder: Path) -> Optional[str]:
                """Why ``folder`` is not a complete install of this disc, or ``None``."""
                try:
                    self._validate_staged_outputs(folder, iso, profile, disc_id)
                except PreparationOutputError as exc:
                    return str(exc)
                return None

            # Recovery must not mistake another run's live staging for leftovers.
            # Keep this lock through staging, promotion and exception cleanup; the
            # OS releases it even when the preparer is killed (#3778).
            transaction.enter_context(_promotion_lock(games_root, disc_id))
            kept_retired = _recover_interrupted_preparation(
                games_root, disc_id, iso, emit, incomplete_reason
            )
            staging_dir = Path(
                tempfile.mkdtemp(prefix=f".staging_{disc_id}_", dir=games_root)
            )

            cancel_token.check()

            # Stage 2: Prepare Directory Structure & ISO reference
            emit(PrepStage.EXTRACTING_CONTAINERS, "Creating container layout", completed=1, total=5)
            disc_dir = staging_dir / "disc"
            disc_dir.mkdir(parents=True, exist_ok=True)

            # Store safe relative or canonical pointer to ISO
            iso_copy_link = disc_dir / "game.iso"
            try:
                # Prefer symlink / hardlink where supported to avoid multi-GB duplicate copies
                os.link(iso, iso_copy_link)
            except (AttributeError, OSError):
                # If hardlinking fails across drives, write location pointer
                with open(disc_dir / "iso_path.txt", "w", encoding="utf-8") as f:
                    f.write(str(iso))

            cancel_token.check()

            # Stage 3: no Python-side XB archive staging. Only "raw" reaches
            # this point (route-gated above); the empty extracted/ tree is
            # retained as the runtime's expected data-root layout.
            (staging_dir / "extracted").mkdir(parents=True, exist_ok=True)

            cancel_token.check()

            # Stage 4: Verification
            emit(PrepStage.VERIFYING_OUTPUT, "Verifying preparation manifest", completed=4, total=5)
            manifest = {
                "schema_version": MANIFEST_SCHEMA_VERSION,
                "engine_version": PREP_ENGINE_VERSION,
                "title_id": profile.id,
                "game_name": profile.game_name or profile.id,
                "disc_id": disc_id,
                "title_name": profile.name,
                "iso_path": str(iso),
                "iso_size": iso_meta.size_bytes,
                "created_at": time.time(),
                "runtime_profile": profile.runtime_profile,
                "archive_format": profile.archive_format,
                "save_namespace": profile.save_namespace,
                "boot_executable": boot_executable_source or "",
            }
            manifest_path = staging_dir / "manifest.json"
            with open(manifest_path, "w", encoding="utf-8") as f:
                json.dump(manifest, f, indent=2)
            _write_build_record(staging_dir, build)

            cancel_token.check()

            # A parsed manifest is not sufficient evidence of preparation
            # (#374). Verify the required staged outputs before promotion.
            self._validate_staged_outputs(staging_dir, iso, profile, disc_id)

            cancel_token.check()

            # Stage 5: Atomic Promotion (still holding the title lock).
            emit(PrepStage.READY, "Promoting staged game data", completed=5, total=5)
            # Keep any previous preparation until the new one is in place. A
            # failed rename rolls back now; a killed process is recovered by the
            # next run before it stages anything.
            retired_dir: Optional[Path] = None
            if target_dir.exists():
                retired_dir = target_dir.with_name(
                    f"{target_dir.name}.retired-{int(time.time())}-{uuid.uuid4().hex[:8]}"
                )
                target_dir.rename(retired_dir)
            try:
                staging_dir.rename(target_dir)
            except OSError as exc:
                if retired_dir is None:
                    raise
                if os.path.lexists(target_dir):
                    raise PreparationRecoveryError(
                        f"Could not move the new files into {disc_id}: {exc}. Something else "
                        f"created {disc_id} meanwhile, so the previous install was not moved "
                        f"back: it is kept in {retired_dir.name}. Nothing was removed. Check "
                        f"the folder {disc_id}, then run preparation again."
                    ) from exc
                try:
                    retired_dir.rename(target_dir)
                except OSError as rollback_exc:
                    raise PreparationRecoveryError(
                        f"Could not move the new files into {disc_id} ({exc}), and the "
                        f"previous install could not be moved back from {retired_dir.name} "
                        f"({rollback_exc}). It is kept there, and nothing was removed. "
                        "Resolve the error and run preparation again to restore it."
                    ) from rollback_exc
                raise
            # A retired folder is deleted only here and in recovery, and only while
            # the title folder passes the output check.
            # The folder just replaced comes first: its saves are the current ones.
            leftovers = ([retired_dir] if retired_dir is not None else []) + kept_retired
            if leftovers:
                reason = incomplete_reason(target_dir)
                if reason is not None:
                    names = ", ".join(path.name for path in leftovers)
                    raise PreparationRecoveryError(
                        f"The new {disc_id} folder did not pass the output check after it "
                        f"was moved into place ({reason}). Nothing was removed: {names} "
                        "is kept. Resolve the error and run preparation again."
                    )
                in_place = f"The new {disc_id} install is in place. "
                for path in leftovers:
                    _carry_over(path, target_dir, disc_id, iso, emit,
                                stage=PrepStage.READY, context=in_place)
                    _remove_title_folder(
                        path, emit, stage=PrepStage.READY, context=in_place,
                        label=("replaced install folder" if path == retired_dir
                               else "interrupted preparation folder"),
                    )

            emit(PrepStage.READY, "Preparation complete! Ready to play.", completed=5, total=5)

            # Decided last, after the completion callback and every other step
            # that can change where the install is reachable, and verified: a
            # path that does not exist is never reported as a success.
            installed_root = _reported_install_folder(requested_root, games_root, disc_id)
            final_manifest = installed_root / "manifest.json"
            elapsed_ms = int((time.monotonic() - start_time) * 1000)

            return PreparationResult(
                success=True,
                disc_id=disc_id,
                # The caller's spelling while it still reaches this install, else the real folder.
                prepared_root=installed_root,
                manifest_path=final_manifest,
                elapsed_ms=elapsed_ms,
                build=build,
            )

        except InterruptedError:
            leftover = discard_staging()
            emit(PrepStage.CANCELLED, "Preparation cancelled by user", severity=EventSeverity.WARN)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PREPARATION_CANCELLED",
                error_message="Preparation was cancelled by user." + leftover,
            )
        except PreparationBusyError as exc:
            leftover = discard_staging()
            emit(PrepStage.FAILED, str(exc), severity=EventSeverity.ERROR)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PREPARATION_BUSY",
                error_message=str(exc) + leftover,
            )
        except PreparationRecoveryError as exc:
            leftover = discard_staging()
            emit(PrepStage.FAILED, str(exc), severity=EventSeverity.ERROR)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PREPARATION_RECOVERY_REQUIRED",
                error_message=str(exc) + leftover,
            )
        except PreparationOutputError as exc:
            leftover = discard_staging()
            emit(PrepStage.FAILED, f"Preparation failed: {exc}", severity=EventSeverity.ERROR)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PREPARATION_OUTPUT_INVALID",
                error_message=str(exc) + leftover,
            )
        except Exception as exc:
            leftover = discard_staging()
            emit(PrepStage.FAILED, f"Preparation failed: {exc}", severity=EventSeverity.ERROR)
            return PreparationResult(
                success=False,
                disc_id=disc_id,
                error_code="PREPARATION_FAILED",
                error_message=str(exc) + leftover,
            )
        finally:
            transaction.close()
