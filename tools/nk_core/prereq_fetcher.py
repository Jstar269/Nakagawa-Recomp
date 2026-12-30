# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Fetch and install pinned build prerequisites into per-user application data."""

from __future__ import annotations

import argparse
import contextlib
import errno
from fnmatch import fnmatchcase
from functools import lru_cache
import hashlib
import io
import json
import lzma
import os
from pathlib import Path, PurePosixPath
import posixpath
import re
import shutil
import sys
import tarfile
import tempfile
import time
from typing import Any, Callable, Collection, Generator, IO, Iterable
from urllib.parse import urljoin, urlsplit
import zipfile


class PrerequisiteFetchError(RuntimeError):
    """A prerequisite could not be fetched or safely installed."""


ProgressCallback = Callable[[str, int, int], None]
CancelCheck = Callable[[], bool]
REPOSITORY_ROOT = Path(__file__).resolve().parents[2]
CHUNK_SIZE = 64 * 1024
# Where a tool's old files wait while its new ones move in. Short: package_builder_path_problem
# (src/player/package_builder.c) counts the longest name of a download by .staging, not by this.
MERGE_BACKUP_PREFIX = ".old-"
LEFT_BACKUPS = (MERGE_BACKUP_PREFIX + "*", ".prereq-merge-backup-*")  # the second: before #6050
CANCEL_POLL_SECONDS = 0.1  # how long a download that waits on the network takes to see a cancel


# The data folder layout of a Linux or macOS install (#324). src/core/nk_data_migrate.h has the rule,
# what "exists" means, and the table of cases that tools/test_prereq_fetcher.py shares with the
# player's test; src/core/nk_platform_posix.c is the player's side of it.
_PATH_LIMIT = 512  # NK_MAX_PATH: the player cannot name a folder whose path is this long
_LAYOUT_DECISIONS: dict[tuple[str, ...], tuple[bool, str]] = {}


def _named(path: str) -> str:
    return path if len(os.fsencode(path)) < _PATH_LIMIT else ""


def _layout_folders(old: bool, platform: str) -> tuple[str, str, str]:
    """The (config, data, saves) folders of one layout as the player names them; "" for none.

    The old layout reads HOME and the XDG variables exactly as the player did before #324. The new
    one ignores a relative XDG value, as the XDG Base Directory specification says.
    """
    home = os.environ.get("HOME")
    if platform == "darwin":
        if home is None or (not old and not home):
            return ("", "", "")
        root = home + ("/Library/Application Support/NakagawaRecomp" if old
                       else "/Library/Application Support/Nakagawa")
        return (_named(root + "/config"), _named(root + "/data"), _named(root + "/saves"))
    if old:
        config_home = os.environ.get("XDG_CONFIG_HOME")
        data_home = os.environ.get("XDG_DATA_HOME")
        config = (config_home + "/nakagawa-recomp" if config_home
                  else home + "/.config/nakagawa-recomp" if home else "")
        data = (data_home + "/nakagawa-recomp" if data_home
                else home + "/.local/share/nakagawa-recomp" if home else "")
        return (_named(config), _named(data), _named(data + "/saves") if data else "")
    data_home = os.environ.get("XDG_DATA_HOME", "")
    if data_home and os.path.isabs(data_home):  # a leading "/" on POSIX, where the rule runs
        base = data_home.rstrip("/") or "/"
    elif home:
        base = home + "/.local/share"
    else:
        return ("", "", "")
    if len(os.fsencode(base)) >= _PATH_LIMIT:
        return ("", "", "")
    root = base + "/Nakagawa"
    return (_named(root + "/config"), _named(root + "/data"), _named(root + "/saves"))


def _exists(folders: tuple[str, str, str]) -> bool:
    """A layout's settings, data or saves folder is present, by lstat (nk_data_migrate.h): an empty
    folder or a dangling link counts, and nothing inside is read."""
    return any(folder and os.path.lexists(folder) for folder in folders)


def _old_layout_in_use(platform: str, notice: bool) -> bool:
    """The player's rule: the old layout when it exists, else the new one. Decided once per process
    for the same HOME and XDG variables, as in the player; nothing is recorded on disk."""
    key = (platform,) + tuple(
        "-" if value is None else "=" + value
        for value in (os.environ.get(name) for name in ("HOME", "XDG_DATA_HOME", "XDG_CONFIG_HOME"))
    )
    if key not in _LAYOUT_DECISIONS:
        old = _layout_folders(True, platform)
        new = _layout_folders(False, platform)
        use_old = _exists(old)
        message = ""
        if use_old and old[1] and new[1] and _exists(new):
            message = (f"Nakagawa uses your old data folder, {old[1]}. There's also a new one, {Path(new[1]).parent}. "
                       'To switch, see "Switching to the new data folder" in docs/SETUP.md.')
        _LAYOUT_DECISIONS[key] = use_old, message
    use_old, message = _LAYOUT_DECISIONS[key]
    if notice and message:
        print(message, file=sys.stderr)
        _LAYOUT_DECISIONS[key] = use_old, ""
    return use_old


def _data_root_before_324() -> Path:
    """The old layout's data folder, as the player names it. Like the player, which never read the
    password database, the tools name none without HOME or XDG_DATA_HOME: the old layout can be in
    use through XDG_CONFIG_HOME alone, and then there is no data folder (DATA_DIR_UNAVAILABLE)."""
    data = _layout_folders(True, sys.platform)[1]
    if not data:
        raise PrerequisiteFetchError(
            "DATA_DIR_UNAVAILABLE: set HOME to locate per-user data." if sys.platform == "darwin"
            else "DATA_DIR_UNAVAILABLE: set XDG_DATA_HOME or HOME to locate per-user data."
        )
    return Path(data)


def default_data_root(*, notice: bool = False) -> Path:
    """Return the player's per-user data root; never place downloads by an ISO."""
    if os.name == "nt":
        base = os.environ.get("LOCALAPPDATA") or os.environ.get("APPDATA")
        if not base:
            raise PrerequisiteFetchError(
                "DATA_DIR_UNAVAILABLE: set LOCALAPPDATA or APPDATA; USERPROFILE alone "
                "does not identify an application-data directory."
            )
        return Path(base) / "Nakagawa" / "data"
    if _old_layout_in_use(sys.platform, notice):
        return _data_root_before_324()
    data = _layout_folders(False, sys.platform)[1]
    if not data:
        raise PrerequisiteFetchError(
            "DATA_DIR_UNAVAILABLE: set HOME to locate per-user data." if sys.platform == "darwin"
            else "DATA_DIR_UNAVAILABLE: set XDG_DATA_HOME (an absolute path) or HOME to locate "
            "per-user data."
        )
    return Path(data)


_WINDOWS_DEVICE_NAMES = frozenset(
    {"CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$"}
    | {f"{stem}{digit}" for stem in ("COM", "LPT") for digit in "123456789¹²³"}
)


def _windows_unsafe_part(part: str) -> bool:
    """A name part Windows would not store as written.

    ``:`` makes ``a/D:evil.dll`` drive-relative (outside the install folder) or names an
    alternate data stream; a trailing dot or space is dropped, so ``a.`` lands on ``a``; a
    device name (``NUL``, ``com1.txt``) opens the device. The rules match the player's ZIP
    reader (``nk_zip_check_name`` in ``src/core/nk_zip.c``) and refuse what
    ``tools/stage_install.py`` refuses for its own entry names (``:``, ``\\``, NUL).
    """
    if any(ord(char) < 0x20 or char in '<>:"|?*' for char in part):
        return True
    if part[-1] in ". ":
        return True
    return part.split(".", 1)[0].rstrip(" ").upper() in _WINDOWS_DEVICE_NAMES


def _safe_relative_path(value: object) -> PurePosixPath:
    if not isinstance(value, str) or not value or "\\" in value:
        raise PrerequisiteFetchError("MANIFEST_INVALID: archive path is empty or malformed.")
    path = PurePosixPath(value)
    if path.is_absolute() or any(part in {"", ".", ".."} for part in path.parts):
        raise PrerequisiteFetchError("ARCHIVE_PATH_REJECTED: archive member escapes its install directory.")
    if any(_windows_unsafe_part(part) for part in path.parts):
        raise PrerequisiteFetchError(
            "ARCHIVE_PATH_REJECTED: archive member name is not a plain Windows file name "
            "(drive or stream colon, reserved character, trailing dot or space, or device name)."
        )
    return path


def _validated_item(item: dict, *, allow_http: bool) -> tuple[str, int, str, set[str]]:
    try:
        item_id = item["id"]
        size = item["size_bytes"]
        raw_digest = item["sha256"]
        url = item["url"]
        hosts = {host.lower().rstrip(".") for host in item["allowed_hosts"]}
    except (KeyError, AttributeError, TypeError) as exc:
        raise PrerequisiteFetchError("MANIFEST_INVALID: prerequisite fields are missing.") from exc
    if not isinstance(item_id, str) or not item_id or any(ch not in "abcdefghijklmnopqrstuvwxyz0123456789-._+" for ch in item_id):
        raise PrerequisiteFetchError("MANIFEST_INVALID: prerequisite ID is unsafe.")
    if not isinstance(size, int) or size <= 0:
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} has no positive byte size.")
    if not isinstance(raw_digest, str):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} has no SHA-256 digest.")
    digest = raw_digest.lower()
    if len(digest) != 64 or any(ch not in "0123456789abcdef" for ch in digest):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} has no SHA-256 digest.")
    parsed = urlsplit(url)
    if parsed.scheme not in ({"https", "http"} if allow_http else {"https"}) or not parsed.hostname:
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} must use an allowed HTTPS URL.")
    if parsed.hostname.lower().rstrip(".") not in hosts:
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} URL host is not in its allow-list.")
    if not hosts:
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item_id} has an empty host allow-list.")
    return url, size, digest, hosts


def _allow_listed_opener(hosts: set[str], *, allow_http: bool,
                         cancelled: CancelCheck | None = None):
    # urllib.request pulls in http.client and the email parser, about 0.7 s of
    # interpreter start-up on every CLI invocation. Only a real download needs
    # it, so the import is deferred to here and never runs on the cached path.
    from urllib.request import HTTPRedirectHandler, build_opener

    class _AllowListedRedirects(HTTPRedirectHandler):
        def __init__(self, hosts: set[str], *, allow_http: bool) -> None:
            super().__init__()
            self.hosts = hosts
            self.allow_http = allow_http

        def redirect_request(self, req, fp, code, msg, headers, newurl):
            _check_download_cancel(cancelled)
            _refuse_when_offline()
            old = urlsplit(req.full_url)
            target = urlsplit(urljoin(req.full_url, newurl))
            host = (target.hostname or "").lower().rstrip(".")
            allowed_schemes = {"https", "http"} if self.allow_http else {"https"}
            if target.scheme not in allowed_schemes or host not in self.hosts:
                raise PrerequisiteFetchError(
                    f"REDIRECT_REJECTED: {req.full_url} redirected outside its HTTPS host allow-list."
                )
            if old.scheme == "https" and target.scheme != "https":
                raise PrerequisiteFetchError("REDIRECT_REJECTED: HTTPS downgrade redirects are not allowed.")
            next_request = super().redirect_request(req, fp, code, msg, headers, target.geturl())
            _check_download_cancel(cancelled)
            _refuse_when_offline()
            return next_request

        def https_request(self, req):
            # urllib can consume a redirect response body after redirect_request returns.
            _check_download_cancel(cancelled)
            _refuse_when_offline()
            return req

        http_request = https_request

    return build_opener(_AllowListedRedirects(hosts, allow_http=allow_http))


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(CHUNK_SIZE):
            digest.update(block)
    return digest.hexdigest()


def _install_write_error(error: OSError) -> PrerequisiteFetchError:
    if error.errno == errno.ENOSPC:
        return PrerequisiteFetchError(
            "DISK_FULL: per-user storage ran out of space while writing a verified prerequisite."
        )
    return PrerequisiteFetchError(
        "INSTALL_WRITE_FAILED: verified prerequisite data could not be written locally."
    )


def _refuse_when_offline() -> None:
    """The launcher's Go offline (#4959): its file is there, as nk_offline() looks for it in the games."""
    name = os.environ.get("SR_OFFLINE_FILE", "")
    if not name:
        return
    try:
        os.lstat(name)
    except (FileNotFoundError, NotADirectoryError):
        return
    except (OSError, ValueError):
        pass
    raise PrerequisiteFetchError("OFFLINE_OR_NETWORK_ERROR: Go offline is on")


def _check_download_cancel(cancelled: CancelCheck | None) -> None:
    if cancelled and cancelled():
        raise PrerequisiteFetchError("INSTALL_CANCELLED: download cancelled by the user.")


def _response_blocks(opener, request, cancelled: CancelCheck | None) -> Generator[Any, None, None]:
    """One request: yields the answer's headers, then its body in blocks.

    The network calls run on a daemon thread, because a name lookup, a connection or a read can
    wait its whole 30 seconds with nothing to interrupt it (#5665). This side asks for a cancel
    every CANCEL_POLL_SECONDS and leaves the thread behind: it holds no file, passes nothing on
    once ``abandoned`` is set, and does not keep the process from ending. What the thread raises
    is raised here.
    """
    import queue
    import threading

    # Bounded, so a fast server never gets far ahead of the disk.
    ready: queue.Queue[tuple[str, Any]] = queue.Queue(maxsize=4)
    abandoned = threading.Event()

    def hand_over(kind: str, value: Any) -> bool:
        while not abandoned.is_set():
            try:
                ready.put((kind, value), timeout=CANCEL_POLL_SECONDS)
                return True
            except queue.Full:
                continue
        return False

    def transfer() -> None:
        try:
            # Go offline (#4959) is asked before the connection and before every read, so no more
            # is read once it is on.
            _check_download_cancel(cancelled)
            _refuse_when_offline()
            with opener.open(request, timeout=30) as response:
                if not hand_over("data", response.headers):
                    return
                while True:
                    _check_download_cancel(cancelled)
                    _refuse_when_offline()
                    block = response.read(CHUNK_SIZE)
                    if not block:
                        break
                    if not hand_over("data", block):
                        return
            hand_over("end", None)
        except BaseException as exc:  # raised again by the reader, whatever it is
            hand_over("error", exc)

    threading.Thread(target=transfer, name="prerequisite-download", daemon=True).start()
    try:
        while True:
            _check_download_cancel(cancelled)
            _refuse_when_offline()  # a read that waits ends for the caller too
            try:
                kind, value = ready.get(timeout=CANCEL_POLL_SECONDS)
            except queue.Empty:
                continue
            if kind == "error":
                raise value
            if kind == "end":
                return
            yield value
    finally:
        abandoned.set()


def download_verified_item(
    item: dict,
    destination: Path,
    *,
    progress: ProgressCallback | None = None,
    retries: int = 3,
    allow_http: bool = False,
    cancelled: CancelCheck | None = None,
) -> Path:
    """Download an item to a same-directory .part, verify it, then atomically keep it.

    ``cancelled`` is asked before each try and while one waits on the network; a cancel raises
    INSTALL_CANCELLED and removes only this download's .part. An interrupted process may
    leave its private partial; a later download never touches another download's partial.
    """
    url, expected_size, expected_hash, hosts = _validated_item(item, allow_http=allow_http)
    if retries < 1:
        raise ValueError("retries must be positive")
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    partial = destination.with_name(f".{os.urandom(16).hex()}.part")
    host = urlsplit(url).hostname or "unknown host"

    if destination.is_file():
        if destination.stat().st_size == expected_size and _sha256_file(destination) == expected_hash:
            if progress:
                progress(item["id"], expected_size, expected_size)
            return destination
        destination.unlink()

    _refuse_when_offline()

    from http.client import HTTPException
    from urllib.error import HTTPError, URLError
    from urllib.request import Request

    opener = _allow_listed_opener(hosts, allow_http=allow_http, cancelled=cancelled)
    last_error: Exception | None = None
    for attempt in range(1, retries + 1):
        _check_download_cancel(cancelled)
        partial.unlink(missing_ok=True)
        digest = hashlib.sha256()
        received = 0
        request = Request(url, headers={"Accept-Encoding": "identity", "User-Agent": "NakagawaRecomp/PrerequisiteFetcher"})
        # Closed on every way out, so no try leaves its thread working for nobody.
        blocks = _response_blocks(opener, request, cancelled)
        try:
            with contextlib.closing(blocks):
                response_length = next(blocks).get("Content-Length")
                if response_length is not None:
                    try:
                        declared_size = int(response_length)
                    except ValueError as exc:
                        raise PrerequisiteFetchError(
                            f"SIZE_MISMATCH: {item['id']} response has an invalid Content-Length."
                        ) from exc
                    if declared_size != expected_size:
                        raise PrerequisiteFetchError(
                            f"SIZE_MISMATCH: {item['id']} declared {declared_size} bytes, expected {expected_size}."
                        )
                try:
                    output = partial.open("xb")
                except OSError as exc:
                    raise _install_write_error(exc) from exc
                try:
                    for block in blocks:
                        received += len(block)
                        if received > expected_size:
                            raise PrerequisiteFetchError(
                                f"SIZE_MISMATCH: {item['id']} exceeded {expected_size} bytes."
                            )
                        try:
                            output.write(block)
                        except OSError as exc:
                            raise _install_write_error(exc) from exc
                        digest.update(block)
                        if progress:
                            try:
                                progress(item["id"], received, expected_size)
                            except OSError as exc:
                                raise _install_write_error(exc) from exc
                    try:
                        output.flush()
                        os.fsync(output.fileno())
                    except OSError as exc:
                        raise _install_write_error(exc) from exc
                finally:
                    try:
                        output.close()
                    except OSError as exc:
                        raise _install_write_error(exc) from exc
            if received != expected_size:
                raise ConnectionError(f"interrupted after {received} of {expected_size} bytes")
            if digest.hexdigest() != expected_hash:
                raise PrerequisiteFetchError(f"HASH_MISMATCH: SHA-256 verification failed for {item['id']}.")
            try:
                os.replace(partial, destination)
            except OSError as exc:
                raise _install_write_error(exc) from exc
            return destination
        except PrerequisiteFetchError:
            partial.unlink(missing_ok=True)
            raise
        except (HTTPError, URLError, TimeoutError, OSError, ConnectionError, HTTPException) as exc:
            partial.unlink(missing_ok=True)
            last_error = exc
            if attempt == retries:
                break
    detail = str(last_error) if last_error else "unknown network error"
    raise PrerequisiteFetchError(
        f"OFFLINE_OR_NETWORK_ERROR: could not download {item['id']} from {host} after {retries} safe attempts; "
        f"check the connection and retry. {detail}"
    ) from last_error


# A licence or copying file anywhere in a package: COPYING, LICENSE, LICENCE, NOTICE or
# COPYRIGHT, alone or with a dotted suffix such as COPYING.LESSER or LICENSE.txt. Some
# packages keep these only in share/doc (MSYS2 mpfr's COPYING.LESSER), which a release
# bundle strips (#1285).
_NOTICE_NAME = re.compile(r"(?:copying|licen[cs]e|notice|copyright)(?:\.[a-z0-9][a-z0-9._-]*)?", re.IGNORECASE)


def _is_notice_member(archive_member: str) -> bool:
    normalized = archive_member.replace("\\", "/")
    return ("/share/licenses/" in f"/{normalized.lower()}"
            or _NOTICE_NAME.fullmatch(PurePosixPath(normalized).name) is not None)


def _copy_notices(item_id: str, archive_member: str, source: Path, notices_root: Path) -> str | None:
    normalized = archive_member.replace("\\", "/")
    if not _is_notice_member(normalized):
        return None
    relative = _safe_relative_path(normalized)
    target = notices_root / item_id / Path(*relative.parts)
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, target)
    return target.as_posix()


def _copy_checked(source, destination, cancelled: CancelCheck | None) -> None:
    while block := source.read(CHUNK_SIZE):
        if cancelled and cancelled():
            raise PrerequisiteFetchError("INSTALL_CANCELLED: extraction cancelled by the user.")
        destination.write(block)


def _extract_zip(item: dict, archive: Path, target: Path, notices_root: Path,
                 cancelled: CancelCheck | None = None) -> list[str]:
    notices: list[str] = []
    with zipfile.ZipFile(archive) as package:
        for info in package.infolist():
            if cancelled and cancelled():
                raise PrerequisiteFetchError("INSTALL_CANCELLED: extraction cancelled by the user.")
            if info.is_dir():
                continue
            relative = _safe_relative_path(info.filename)
            mode = info.external_attr >> 16
            if mode & 0o170000 == 0o120000:
                raise PrerequisiteFetchError("ARCHIVE_LINK_REJECTED: zip symlinks are not installed.")
            output = target.joinpath(*relative.parts)
            output.parent.mkdir(parents=True, exist_ok=True)
            with package.open(info) as source, output.open("wb") as destination:
                _copy_checked(source, destination, cancelled)
            notice = _copy_notices(item["id"], info.filename, output, notices_root)
            if notice:
                notices.append(notice)
    return notices


def _folded(path: PurePosixPath) -> tuple[str, ...]:
    """A member path as Windows compares names: ignoring letter case."""
    return tuple(part.casefold() for part in path.parts)


_LINK_LOOPS_BACK = ("ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                    "or a folder above it.")
_LINK_ESCAPES = "ARCHIVE_LINK_REJECTED: package link escapes its install directory."
_HARD_LINK_TO_FOLDER = "ARCHIVE_LINK_REJECTED: package hard link names a folder."
_LINK_TAKES_A_PLACE = ("ARCHIVE_LINK_REJECTED: package link has the same name as another member, or another "
                       "member is inside it.")
# ERROR_CANT_RESOLVE_FILENAME: Windows' answer to opening a path through a symlink loop.
_WINDOWS_CANT_RESOLVE_FILENAME = 1921


def _host_link_text(text: str) -> str:
    """A symlink's target spelled with the host's separators (#3979).

    A Python whose separator is "/" (MSYS2's) makes a relative target with "/", and Windows
    then fails to stat a loop made of such links with ERROR_INVALID_NAME (123), not the
    ERROR_CANT_RESOLVE_FILENAME (1921) that ``_refuse_symlink_loops`` looks for, so the loop
    would be installed. Native Windows spells the target with "\\" already.
    """
    return text.replace("/", "\\") if os.name == "nt" else text


def _refuse_symlink_loops(made: list[Path]) -> None:
    """Refuse the archive when a symlink it made cannot be followed because it loops.

    ``_check_resolved_link`` resolves each target before its link is made, but on Windows a
    non-strict ``resolve()`` stops reading links at the first missing part, so a cycle such as
    ``a/l1`` to ``l2/x``, ``a/l2`` to ``l3``, ``a/l3`` to ``l1``, or a link to its own 8.3 alias,
    can pass it. With every link made the loop is complete, and following it fails. The links
    are removed before the refusal, so no loop is left behind. A dangling target fails with
    "not found" instead and keeps its handling.
    """
    for path in made:
        try:
            os.stat(path)
        except OSError as exc:
            if exc.errno == errno.ELOOP or getattr(exc, "winerror", None) == _WINDOWS_CANT_RESOLVE_FILENAME:
                for link in made:
                    if link.is_symlink():
                        link.unlink()
                raise PrerequisiteFetchError(_LINK_LOOPS_BACK) from None


def _check_tar_link_layout(members: list[tuple[tarfile.TarInfo, PurePosixPath]]) -> None:
    """Refuse links that tar's order of members would make something else (#3746).

    Links are made after every file and folder, so no member is written through one. A link
    with another member's name, or with a member inside it, would therefore be merged with that
    member's folder or overwrite it with the link's target. A hard link names a file:
    ``os.link`` cannot link a folder, and copying it instead duplicates the folder.
    """
    counts: dict[tuple[str, ...], int] = {}
    links: set[tuple[str, ...]] = set()
    folders: set[tuple[str, ...]] = set()
    for member, relative in members:
        key = _folded(relative)
        counts[key] = counts.get(key, 0) + 1
        if member.issym() or member.islnk():
            links.add(key)
        if member.isdir():
            folders.add(key)
        folders.update(_folded(parent) for parent in relative.parents)
    for member, relative in members:
        key = _folded(relative)
        if (key in links and counts[key] > 1) or any(_folded(parent) in links for parent in relative.parents):
            raise PrerequisiteFetchError(_LINK_TAKES_A_PLACE)
        if member.islnk() and _folded(PurePosixPath(member.linkname)) in folders:
            raise PrerequisiteFetchError(_HARD_LINK_TO_FOLDER)


def _check_resolved_link(member: tarfile.TarInfo, source: Path, destination: Path, root: Path) -> None:
    """Resolve a link's target through the links already made, before the link is made or copied.

    The names were checked one by one; a chain of them can still lead back: a hard link to
    ``a/s``, where ``a/s`` is a link to ``a/b``, names the folder that holds ``a/b/h``, and
    ``a/l1`` to ``l2/x`` with ``a/l2`` to ``l1`` puts ``a/l2`` inside itself. Links are made after
    every member, so a path that already exists is another member's: on Windows a name can reach
    it that the folded names do not match, such as the 8.3 alias ``LONGFO~1``.
    """
    if os.path.lexists(destination):
        raise PrerequisiteFetchError(_LINK_TAKES_A_PLACE)
    try:
        resolved_root = root.resolve()
        resolved = source.resolve()
        place = destination.parent.resolve() / destination.name
    except (OSError, RuntimeError) as exc:
        raise PrerequisiteFetchError(_LINK_LOOPS_BACK) from exc
    if resolved != resolved_root and resolved_root not in resolved.parents:
        raise PrerequisiteFetchError(_LINK_ESCAPES)
    if resolved == place or resolved in place.parents or place in resolved.parents:
        raise PrerequisiteFetchError(_LINK_LOOPS_BACK)
    if member.islnk() and resolved.is_dir():
        raise PrerequisiteFetchError(_HARD_LINK_TO_FOLDER)


def _extract_tar(item: dict, archive: Path, target: Path, notices_root: Path,
                 cancelled: CancelCheck | None = None) -> list[str]:
    notices: list[str] = []
    try:
        package = tarfile.open(archive, mode="r:*")
    except (tarfile.TarError, OSError, ImportError) as exc:
        raise PrerequisiteFetchError(
            f"ARCHIVE_UNSUPPORTED: Python 3.14 or 3.15 with zstd support is required for {item['id']}."
        ) from exc
    with package:
        members = package.getmembers()
        safe_members: list[tuple[tarfile.TarInfo, PurePosixPath]] = []
        for member in members:
            relative = _safe_relative_path(member.name.rstrip("/"))
            if member.isdev() or member.isfifo():
                raise PrerequisiteFetchError("ARCHIVE_SPECIAL_FILE_REJECTED: package contains a device or FIFO.")
            if member.issym() or member.islnk():
                link_value = member.linkname
                link = PurePosixPath(link_value)
                if link.is_absolute() or "\\" in link_value:
                    raise PrerequisiteFetchError("ARCHIVE_LINK_REJECTED: package link is absolute or malformed.")
                # The target is joined onto the install folder exactly like a member name, so it
                # follows the same Windows name rule (a ``D:`` part would leave the folder).
                if any(_windows_unsafe_part(part) for part in link.parts if part not in {".", ".."}):
                    raise PrerequisiteFetchError(
                        "ARCHIVE_LINK_REJECTED: package link target is not a plain Windows file name "
                        "(drive or stream colon, reserved character, trailing dot or space, or device name)."
                    )
                combined = relative.parent.joinpath(link) if member.issym() else link
                if any(part == ".." for part in combined.parts):
                    raise PrerequisiteFetchError(_LINK_ESCAPES)
                # "." or an empty target names the link's own folder, which the fallback below
                # copied into itself; a hard link may name any folder above it, and a target
                # inside the link (``a/l`` to ``l/x``) makes a loop (#3746).
                folded_target, folded_link = _folded(combined), _folded(relative)
                if folded_target[:len(folded_link)] == folded_link or folded_target in {
                        _folded(parent) for parent in relative.parents}:
                    raise PrerequisiteFetchError(_LINK_LOOPS_BACK)
            safe_members.append((member, relative))
        _check_tar_link_layout(safe_members)

        links: list[tuple[tarfile.TarInfo, PurePosixPath]] = []
        for member, relative in safe_members:
            if cancelled and cancelled():
                raise PrerequisiteFetchError("INSTALL_CANCELLED: extraction cancelled by the user.")
            destination = target.joinpath(*relative.parts)
            if member.isdir():
                destination.mkdir(parents=True, exist_ok=True)
            elif member.isfile():
                destination.parent.mkdir(parents=True, exist_ok=True)
                source = package.extractfile(member)
                if source is None:
                    raise PrerequisiteFetchError("ARCHIVE_INVALID: a regular file has no payload.")
                with source, destination.open("wb") as output:
                    _copy_checked(source, output, cancelled)
                notice = _copy_notices(item["id"], member.name, destination, notices_root)
                if notice:
                    notices.append(notice)
            elif member.issym() or member.islnk():
                links.append((member, relative))

        pending_links = links
        while pending_links:
            deferred: list[tuple[tarfile.TarInfo, PurePosixPath]] = []
            made_progress = False
            for member, relative in pending_links:
                if cancelled and cancelled():
                    raise PrerequisiteFetchError("INSTALL_CANCELLED: extraction cancelled by the user.")
                destination = target.joinpath(*relative.parts)
                link = PurePosixPath(member.linkname)
                source_path = target.joinpath(
                    *(relative.parent.joinpath(link).parts if member.issym() else link.parts)
                )
                destination.parent.mkdir(parents=True, exist_ok=True)
                _check_resolved_link(member, source_path, destination, target)
                try:
                    if member.issym():
                        os.symlink(_host_link_text(os.path.relpath(source_path, destination.parent)),
                                   destination, target_is_directory=source_path.is_dir())
                    else:
                        os.link(source_path, destination)
                    made_progress = True
                except (OSError, NotImplementedError):
                    if source_path.is_file():
                        with source_path.open("rb") as source, destination.open("wb") as output:
                            _copy_checked(source, output, cancelled)
                        made_progress = True
                    elif source_path.is_dir():
                        shutil.copytree(source_path, destination, dirs_exist_ok=True)
                        made_progress = True
                    else:
                        deferred.append((member, relative))
            if deferred and not made_progress:
                raise PrerequisiteFetchError(
                    "ARCHIVE_LINK_UNRESOLVED: package link target is missing."
                ) from None
            pending_links = deferred
        _refuse_symlink_loops([target.joinpath(*relative.parts) for _member, relative in links
                               if target.joinpath(*relative.parts).is_symlink()])
    return notices


def _merge_staged_tree(source: Path, target: Path) -> None:
    """Move one fully extracted artifact into its shared install prefix."""
    paths = sorted(source.rglob("*"), key=lambda value: len(value.parts))
    for path in paths:
        relative = path.relative_to(source)
        destination = target / relative
        if path.is_dir() and not path.is_symlink():
            if destination.exists() and not destination.is_dir():
                raise PrerequisiteFetchError(
                    "INSTALL_PATH_CONFLICT: an installed file conflicts with an artifact directory."
                )
            continue
        if destination.exists() and destination.is_dir() and not destination.is_symlink():
            raise PrerequisiteFetchError(
                "INSTALL_PATH_CONFLICT: an installed directory conflicts with an artifact file."
            )

    target.mkdir(parents=True, exist_ok=True)
    backups: list[tuple[Path, Path]] = []
    installed: list[Path] = []
    created_directories: list[Path] = []

    def ensure_parent(directory: Path) -> None:
        missing: list[Path] = []
        current = directory
        while current != target and not current.exists():
            missing.append(current)
            current = current.parent
        directory.mkdir(parents=True, exist_ok=True)
        created_directories.extend(missing)

    with tempfile.TemporaryDirectory(prefix=MERGE_BACKUP_PREFIX, dir=target.parent) as backup_name:
        backup_root = Path(backup_name)
        try:
            for path in paths:
                relative = path.relative_to(source)
                destination = target / relative
                if path.is_dir() and not path.is_symlink():
                    ensure_parent(destination)
                    destination.mkdir(exist_ok=True)
                    continue
                ensure_parent(destination.parent)
                if destination.exists() or destination.is_symlink():
                    backup = backup_root / relative
                    backup.parent.mkdir(parents=True, exist_ok=True)
                    os.replace(destination, backup)
                    backups.append((backup, destination))
                os.replace(path, destination)
                installed.append(destination)
        except OSError:
            for destination in reversed(installed):
                if destination.is_dir() and not destination.is_symlink():
                    shutil.rmtree(destination)
                else:
                    destination.unlink(missing_ok=True)
            for backup, destination in reversed(backups):
                if backup.exists() or backup.is_symlink():
                    destination.parent.mkdir(parents=True, exist_ok=True)
                    os.replace(backup, destination)
            for directory in reversed(created_directories):
                try:
                    directory.rmdir()
                except OSError:
                    pass
            raise


def _is_running_executable(path: Path) -> bool:
    """Return whether this process is running from the supplied executable path."""
    try:
        return Path(sys.executable).resolve(strict=False) == path.resolve(strict=False)
    except (OSError, RuntimeError):
        return False


def _write_install_record(path: Path, record: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile("w", encoding="utf-8", dir=path.parent, delete=False) as stream:
        temporary = Path(stream.name)
        json.dump(record, stream, ensure_ascii=False, indent=2)
        stream.write("\n")
        stream.flush()
        os.fsync(stream.fileno())
    os.replace(temporary, path)


def _outside_repository(path: Path, what: str) -> Path:
    path = Path(path).resolve(strict=False)
    if path == REPOSITORY_ROOT or REPOSITORY_ROOT in path.parents:
        raise PrerequisiteFetchError(f"INSTALL_ROOT_REJECTED: {what} cannot be stored in the repository.")
    return path


@contextlib.contextmanager
def _install_root_lock(install_root: Path, cancelled: Callable[[], bool] | None = None):
    """Keep staging cleanup, merging and record writes in order across programs.

    A wait for another program's install ends as INSTALL_CANCELLED once *cancelled* says so."""
    install_root.mkdir(parents=True, exist_ok=True)
    lock_path = install_root / ".install.lock"
    if lock_path.is_symlink() or getattr(lock_path, "is_junction", lambda: False)():
        raise PrerequisiteFetchError("INSTALL_WRITE_FAILED: install lock is a link.")
    with lock_path.open("a+b") as handle:
        if sys.platform == "win32":
            import msvcrt

            handle.seek(0, os.SEEK_END)
            if handle.tell() == 0:
                handle.write(b"\0")
                handle.flush()

            def take() -> None:
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)

            def release() -> None:
                handle.seek(0)
                msvcrt.locking(handle.fileno(), msvcrt.LK_UNLCK, 1)
        else:
            import fcntl

            def take() -> None:
                fcntl.flock(handle.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)

            def release() -> None:
                fcntl.flock(handle.fileno(), fcntl.LOCK_UN)

        while True:
            _check_download_cancel(cancelled)
            try:
                take()
                break
            except OSError as exc:
                if exc.errno not in {errno.EACCES, errno.EAGAIN, errno.EDEADLK}:
                    raise
                time.sleep(CANCEL_POLL_SECONDS)
        try:
            yield
        finally:
            release()


def install_items(
    manifest: dict,
    data_root: Path,
    *,
    progress: ProgressCallback | None = None,
    retries: int = 3,
    allow_http: bool = False,
    cancelled: CancelCheck | None = None,
) -> dict:
    """Install all ready artifacts beneath app data and atomically record verified versions."""
    if not isinstance(manifest, dict) or not isinstance(manifest.get("artifacts"), list):
        raise PrerequisiteFetchError("MANIFEST_INVALID: artifacts must be a list.")
    install_root = _outside_repository(data_root, "prerequisites") / "prerequisites"
    with _install_root_lock(install_root, cancelled):
        return _install_artifacts(
            manifest, install_root, install_root / "downloads",
            progress=progress, retries=retries, allow_http=allow_http, cancelled=cancelled,
            record_each=True,
        )


# The files pacman keeps in its own database rather than installing: an MSYS2 package
# carries them at its archive root. Unpacking without pacman must not leave them in the
# shared prefix, where each package would overwrite the previous one's (#3450).
PACKAGE_METADATA_MEMBERS = (".PKGINFO", ".BUILDINFO", ".MTREE", ".INSTALL")


def _package_record(item: dict, payload: Path) -> dict | None:
    """Record an unpacked MSYS2 package's own name and version and the DLLs it installed.

    The pinned toolchain is unpacked without pacman, so it has no pacman database for
    tools/package_notices.py to read a copied DLL's package version from (#3450). This
    takes the name and version from the package's ``.PKGINFO`` (the same values pacman
    would record), refuses a package that is not the pinned one, and records the SHA-256
    of every ``.dll`` it installs, keyed by its path under the msys64 prefix, so a DLL is
    tied to the package that installed it by its bytes. pacman's metadata files are
    removed from the payload. Returns None for an archive with no ``.PKGINFO``.
    """
    pkginfo = payload / ".PKGINFO"
    record: dict | None = None
    if pkginfo.is_file() and not pkginfo.is_symlink():
        values: dict[str, str] = {}
        for line in pkginfo.read_text(encoding="utf-8", errors="replace").splitlines():
            key, separator, value = line.partition(" = ")
            if separator and not key.startswith("#") and key.strip() not in values:
                values[key.strip()] = value.strip()
        name, version = values.get("pkgname", ""), values.get("pkgver", "")
        expected = (item.get("name", item["id"]), item["version"])
        if (name, version) != expected:
            raise PrerequisiteFetchError(
                f"PACKAGE_METADATA_MISMATCH: {item['id']} unpacked as {name or '?'} "
                f"{version or '?'}, not the pinned {expected[0]} {expected[1]}."
            )
        dlls: dict[str, str] = {}
        for directory, dirnames, filenames in os.walk(payload):
            dirnames.sort()
            for filename in sorted(filenames):
                path = Path(directory) / filename
                if filename.lower().endswith(".dll") and path.is_file():
                    dlls[path.relative_to(payload).as_posix()] = _sha256_file(path)
        record = {"name": name, "version": version, "dlls": dlls}
    for member in PACKAGE_METADATA_MEMBERS:
        metadata = payload / member
        if metadata.is_file() or metadata.is_symlink():
            metadata.unlink()
    return record


#: The kinds of payload file whose size the per-user record keeps: the player's check of
#: the build tools (src/player/package_builder.c, prerequisite_files) reads the DLLs a
#: package record lists, the programs a C build runs and the notices.
CHECKED_FILE_SUFFIXES = (".dll", ".exe")


def _checked_file_sizes(payload: Path, prefix: str) -> dict[str, int]:
    """The byte size of every DLL and program in an unpacked payload, keyed by its path
    under the install root (``prefix`` is ``msys64`` or ``python``), so the check can
    find a file cut short without hashing it (#5224)."""
    sizes: dict[str, int] = {}
    for directory, dirnames, filenames in os.walk(payload):
        dirnames.sort()
        for filename in sorted(filenames):
            path = Path(directory) / filename
            if filename.lower().endswith(CHECKED_FILE_SUFFIXES) and not path.is_symlink() and path.is_file():
                sizes[f"{prefix}/{path.relative_to(payload).as_posix()}"] = path.stat().st_size
    return sizes


def _install_artifacts(
    manifest: dict,
    install_root: Path,
    downloads_root: Path,
    *,
    progress: ProgressCallback | None,
    retries: int,
    allow_http: bool,
    cancelled: CancelCheck | None,
    record_each: bool,
) -> dict:
    """Download, verify and unpack every ready artifact into install_root's layout.

    record_each rewrites install_root/installed.json after every artifact, so an
    interrupted per-user install still lists what it finished, and records the size of
    each file the player's check reads (``_checked_file_sizes``). A release bundle keeps
    its sizes in its own inventory instead.
    """
    binary_root = install_root / "msys64"
    python_root = install_root / "python"
    notices_root = install_root / "notices"
    staging_root = install_root / ".staging"
    records: dict[str, dict] = {}

    # What an install that was killed had unpacked. Every file is unpacked again below, from the
    # archives that were already checked, so nothing here is needed.
    for leftover in (staging_root, *(path for name in LEFT_BACKUPS for path in install_root.glob(name))):
        shutil.rmtree(leftover, ignore_errors=True)
    if record_each:
        # Earlier fetchers used filename.part. Current downloads own hidden random names,
        # so this removes only abandoned legacy partials while the install lock is held.
        for leftover in downloads_root.glob("*/*.part"):
            if not leftover.name.startswith("."):
                leftover.unlink(missing_ok=True)

    for item in manifest["artifacts"]:
        if item.get("status", "ready") != "ready":
            continue
        _check_download_cancel(cancelled)
        filename = item.get("filename")
        if not isinstance(filename, str) or Path(filename).name != filename or filename in {".", ".."}:
            raise PrerequisiteFetchError("MANIFEST_INVALID: artifact filename must be a simple file name.")
        archive = download_verified_item(
            item, downloads_root / item["id"] / filename,
            progress=progress, retries=retries, allow_http=allow_http, cancelled=cancelled,
        )
        format_name = item.get("archive_format", "none")
        install_subdir = item.get("install_subdir", "msys64")
        target_root = python_root if install_subdir == "python" else binary_root
        running_bootstrap_python = (
            item.get("id") == "cpython-embed-amd64"
            and install_subdir == "python"
            and _is_running_executable(python_root / "python.exe")
        )
        staging_root.mkdir(parents=True, exist_ok=True)
        # Short names: Windows may allow only 259 characters, and one of GCC's headers has 110 below here.
        with tempfile.TemporaryDirectory(prefix="", dir=staging_root) as payload, \
                tempfile.TemporaryDirectory(prefix="", dir=staging_root) as notices:
            staged_payload, staged_notices = Path(payload), Path(notices)
            if format_name == "zip":
                notice_paths = _extract_zip(item, archive, staged_payload,
                                            staged_notices, cancelled)
            elif format_name in {"tar.gz", "tar.zst"}:
                notice_paths = _extract_tar(item, archive, staged_payload,
                                            staged_notices, cancelled)
            elif format_name == "none":
                notice_paths = []
            else:
                raise PrerequisiteFetchError(f"MANIFEST_INVALID: unsupported archive format {format_name!r}.")
            if cancelled and cancelled():
                raise PrerequisiteFetchError("INSTALL_CANCELLED: extraction cancelled by the user.")
            package = (_package_record(item, staged_payload)
                       if format_name in {"tar.gz", "tar.zst"} else None)
            # The native player has already hash-verified and installed this archive
            # before launching its embedded Python. Replacing that running executable
            # or its loaded OpenSSL DLLs fails on Windows, so verify the cached archive
            # and refresh notices without moving its payload over the live runtime.
            file_sizes = (_checked_file_sizes(staged_payload,
                                              target_root.relative_to(install_root).as_posix())
                          if record_each else None)
            if not running_bootstrap_python:
                _merge_staged_tree(staged_payload, target_root)
            _merge_staged_tree(staged_notices, notices_root)
            # Record where each notice lives after the merge, relative to the install
            # root: the staging folder is gone, and a bundle must not carry the
            # packaging machine's paths.
            notice_paths = sorted(
                "notices/" + Path(notice).relative_to(staged_notices).as_posix()
                for notice in notice_paths
            )
        records[item["id"]] = {
            "version": item["version"],
            "size_bytes": item["size_bytes"],
            "sha256": item["sha256"],
            "url": item["url"],
            "license": item["license"],
            "archive": (archive.relative_to(install_root).as_posix()
                        if install_root in archive.parents else archive.name),
            "notices": notice_paths,
        }
        if package is not None:
            records[item["id"]]["package"] = package
        if file_sizes is not None:
            for notice in notice_paths:
                file_sizes[notice] = (install_root / notice).stat().st_size
            records[item["id"]]["file_sizes"] = dict(sorted(file_sizes.items()))
        if record_each:
            _write_install_record(install_root / "installed.json", {
                "schema_version": 1,
                "installed": records,
            })
    if cancelled and cancelled():
        raise PrerequisiteFetchError("INSTALL_CANCELLED: installation cancelled by the user.")
    return records


# ---- Release bundle (#1285) -------------------------------------------------
# A release zip carries the same tree a per-user install creates, in prereqs/
# beside bin/ and source/, so BUILD PACKAGE needs no download. The native player
# (src/player/package_builder.c) checks installed.json against the pinned manifest
# and every inventory line's presence and size; this module also checks contents.

BUNDLE_RECORD = "installed.json"
BUNDLE_INVENTORY = "bundle-inventory.txt"
BUNDLE_TREES = ("msys64", "notices", "python")
#: The import libraries every game build links (#5997), as files in lib/. The first row is the title's own link
#: line (mk/), the second what makes in-game text (the SDL3_ttf probe in mk/build_common.mk) and the programs
#: nk_cli.py compiles for itself, the third what GCC adds to each link, the last what a link that loads SDL3
#: late needs (#6168). A test holds the list against those link lines: one library too few stops every game build.
BUNDLE_LIBRARIES = (
    "libSDL3.dll.a", "libvulkan-1.dll.a", "libmfplat.a", "libgdi32.a", "libole32.a", "libshell32.a", "libuuid.a",
    "libwinmm.a", "libws2_32.a",
    "libSDL3_ttf.dll.a", "libwinhttp.a", "libbcrypt.a", "libm.a",
    "libmingw32.a", "libmingwex.a", "libmsvcrt.a", "libkernel32.a", "libpthread.dll.a", "libadvapi32.a", "libuser32.a",
    "libdelayimp.a",
)
#: What BUILD GAME needs from the bundle, "*" for GCC's version; a bundle without one of them is refused.
#: It runs the programs in bin/. GCC runs its own cc1 and collect2, and as and ld from its target
#: folder, and refuses to link without the linker plugin, which nothing here uses otherwise.
BUNDLE_REQUIRED_FILES = (
    "python/python.exe",
    "msys64/ucrt64/bin/gcc.exe",
    "msys64/ucrt64/bin/mingw32-make.exe",
    "msys64/ucrt64/bin/objdump.exe",
    "msys64/ucrt64/bin/windres.exe",
    # These make the library that loads SDL3 late (#6168). dlltool runs as, which it finds beside itself.
    "msys64/ucrt64/bin/as.exe",
    "msys64/ucrt64/bin/dlltool.exe",
    "msys64/ucrt64/bin/nm.exe",
    "msys64/ucrt64/bin/objcopy.exe",
    "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/*/cc1.exe",
    "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/*/collect2.exe",
    "msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/*/liblto_plugin.dll",
    "msys64/ucrt64/x86_64-w64-mingw32/bin/as.exe",
    "msys64/ucrt64/x86_64-w64-mingw32/bin/ld.exe",
    *(f"msys64/ucrt64/lib/gcc/x86_64-w64-mingw32/*/{name}"
      for name in ("crtbegin.o", "crtend.o", "libgcc.a", "libgcc_eh.a")),
    *(f"msys64/ucrt64/lib/{name}" for name in ("crt2.o", "default-manifest.o", *BUNDLE_LIBRARIES)),
    # A game gets these DLLs, and a build without SDL3_ttf's header or DLL makes a game without in-game text.
    "msys64/ucrt64/bin/SDL3.dll",
    "msys64/ucrt64/bin/SDL3_ttf.dll",
    "msys64/ucrt64/bin/vulkan-1.dll",
    "msys64/ucrt64/include/vulkan/vulkan.h",
    "msys64/ucrt64/include/vulkan/vulkan_core.h",
    "msys64/ucrt64/include/vulkan/vk_platform.h",
    "msys64/ucrt64/include/SDL3/SDL.h",
    "msys64/ucrt64/include/SDL3/SDL_version.h",
    "msys64/ucrt64/include/SDL3/SDL_vulkan.h",
    "msys64/ucrt64/include/SDL3_ttf/SDL_textengine.h",
    "msys64/ucrt64/include/SDL3_ttf/SDL_ttf.h",
)
#: What else a bundle carries from the pinned packages: these files, the headers a build can include
#: (_build_headers) and the DLLs its programs and the game load (_build_dlls). The rest stays out (#5987,
#: #5997): the second names of the compiler, each a full copy because a ZIP has no links; the C++
#: compiler, the link-time optimiser and the rest of the binutils in bin/, which no game build runs, because
#: the player, the runtime and the games are C; import libraries, headers and DLLs no build uses;
#: translations; the libraries' own programs and data; and the GFDL manuals in share/doc, share/info and
#: share/man (release policy, #1285). Every package's licence and copying files are in notices/, those it
#: keeps only in share/doc included, and the source archive has the whole packages' source.
BUNDLE_ALLOWED = (
    # An Android build from a PC takes these two folders whole (nk_cli.py).
    r"msys64/ucrt64/include/SDL3(_ttf)?/.+",
    # tools/package_notices.py takes a folder for a toolchain only with its licences.
    r"msys64/ucrt64/share/licenses/.+",
)
# Names the source file of every bundled artifact (see _source_notice).
BUNDLE_SOURCE_NOTICE = "notices/SOURCES.txt"


def _check_bundle_path(relative: str) -> str:
    parts = relative.split("/")
    if (parts[0] not in BUNDLE_TREES or len(parts) < 2
            or any(part in {"", ".", ".."} for part in parts)
            or any(ord(ch) < 0x20 or ch in "\x7f\\:" for ch in relative)):
        raise PrerequisiteFetchError(f"BUNDLE_PATH_REJECTED: {relative!r} cannot be listed in the bundle inventory.")
    return relative


def _materialize_links(root: Path) -> None:
    """Replace every link under root with a copy of its target: a zip cannot carry links."""
    while True:
        links = [Path(directory) / name
                 for directory, dirnames, filenames in os.walk(root)
                 for name in dirnames + filenames
                 if (Path(directory) / name).is_symlink()]
        if not links:
            return
        for link in links:
            target = link.resolve(strict=False)
            if target != root and root not in target.parents:
                raise PrerequisiteFetchError("BUNDLE_LINK_REJECTED: a package link points outside the bundle.")
            if not target.exists():
                raise PrerequisiteFetchError("ARCHIVE_LINK_UNRESOLVED: package link target is missing.")
            link.unlink()
            if target.is_dir():
                shutil.copytree(target, link, symlinks=True)
            else:
                shutil.copyfile(target, link)


_INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include(?:_next)?[ \t]*[<"]([^>"\r\n]+)[>"]', re.MULTILINE)
_COMPUTED_INCLUDE = re.compile(rb'^[ \t]*#[ \t]*include(?:_next)?[ \t]+([A-Za-z_]\w*)', re.MULTILINE)
_HEADER = re.compile(r"msys64/ucrt64/(?:include|lib/gcc/x86_64-w64-mingw32/[^/]+/include)/(.+)")


def _included_names(text: bytes) -> list[str]:
    """What a C file includes, lower-case because Windows ignores letter case."""
    return [name.decode("utf-8", "replace").strip().replace("\\", "/").lower() for name in _INCLUDE.findall(text)]


@lru_cache(maxsize=1)
def _source_includes() -> frozenset[str]:
    """Every name this repository's C sources include."""
    return frozenset(name for folder in ("src", "third_party") for path in (REPOSITORY_ROOT / folder).rglob("*")
                     if path.suffix in {".c", ".h", ".inc"} for name in _included_names(path.read_bytes()))


def _build_headers(root: Path, files: Iterable[str]) -> set[str]:
    """The headers among ``files`` that a build can read: those the C sources include and those they include
    in turn, with every #if branch taken. A header that includes what a macro names is refused, because the
    file it reads cannot be told from its text."""
    headers: dict[str, list[str]] = {}
    for relative in files:
        if match := _HEADER.fullmatch(relative):
            headers.setdefault(match[1].lower(), []).append(relative)
    found: set[str] = set()
    pending = [("", name) for name in _source_includes()]
    while pending:
        folder, name = pending.pop()
        for logical in {name, posixpath.normpath(posixpath.join(folder, name))}:  # a header names its neighbours too
            for relative in headers.get(logical, ()):
                if relative in found:
                    continue
                found.add(relative)
                text = (root / relative).read_bytes()
                if computed := _COMPUTED_INCLUDE.search(text):
                    raise PrerequisiteFetchError(
                        f"BUNDLE_HEADER_UNKNOWN: {relative} includes the file {computed[1].decode('ascii')} names.")
                pending += [(posixpath.dirname(logical), inner) for inner in _included_names(text)]
    return found


def _build_dlls(root: Path, files: Iterable[str]) -> set[str]:
    """The DLLs in bin/ that the required programs and DLLs load, directly or through another."""
    # From here only: tools/package_notices.py imports this module.
    if (tools := str(REPOSITORY_ROOT / "tools")) not in sys.path:
        sys.path.insert(0, tools)
    from package_notices import PackageRouteError, is_system_dll, parse_pe_imports

    names = list(files)
    dlls = {PurePosixPath(name).name.lower(): name for name in names
            if re.fullmatch(r"msys64/ucrt64/bin/[^/]+\.dll", name, re.IGNORECASE)}
    pending = [name for name in names if name.startswith("msys64/") and name.lower().endswith((".exe", ".dll"))
               and any(fnmatchcase(name, required) for required in BUNDLE_REQUIRED_FILES)]
    found: set[str] = set()
    while pending:
        try:
            imported = parse_pe_imports(root / pending.pop())
        except PackageRouteError as exc:
            raise PrerequisiteFetchError(f"BUNDLE_PROGRAM_UNREADABLE: {exc}") from exc
        for name in imported:
            relative = dlls.get(name.lower())
            if not relative and not is_system_dll(name):
                raise PrerequisiteFetchError(f"BUNDLE_INCOMPLETE: the bundle does not hold {name}.")
            if relative and relative not in found:
                found.add(relative)
                pending.append(relative)
    return found


def _bundle_carries(root: Path, files: Collection[str]) -> set[str]:
    """Which of a tree's ``files`` a bundle carries: all outside msys64/, and there what a game build uses."""
    return {name for name in files
            if not name.startswith("msys64/")
            or any(fnmatchcase(name, required) for required in BUNDLE_REQUIRED_FILES)
            or any(re.fullmatch(pattern, name) for pattern in BUNDLE_ALLOWED)
            } | _build_headers(root, files) | _build_dlls(root, files)


def _leave_out_unused(root: Path) -> dict:
    """Remove from a staged bundle the package files no game build uses; how many went, and their bytes."""
    files = _bundle_files(root)
    unused = sorted(set(files) - _bundle_carries(root, files))
    size = 0
    for relative in unused:
        path = root / relative
        size += path.stat().st_size
        path.unlink()
    for directory, _dirnames, _filenames in os.walk(root / "msys64", topdown=False):
        if not any(Path(directory).iterdir()):
            Path(directory).rmdir()
    return {"file_count": len(unused), "bytes": size}


def missing_bundle_files(relatives: Iterable[str], required_files: Iterable[str] = BUNDLE_REQUIRED_FILES) -> list[str]:
    """The required files, or patterns, that none of a bundle's ``relatives`` is."""
    names = list(relatives)
    return [required for required in required_files if not any(fnmatchcase(name, required) for name in names)]


def _is_link_or_junction(path: Path) -> bool:
    if path.is_symlink():
        return True
    is_junction = getattr(path, "is_junction", None)
    return bool(is_junction and is_junction())


def _bundle_files(root: Path) -> list[str]:
    if _is_link_or_junction(root):
        raise PrerequisiteFetchError("BUNDLE_INVALID: the bundle root is a link.")
    files: list[str] = []
    for tree in BUNDLE_TREES:
        tree_root = root / tree
        if _is_link_or_junction(tree_root):
            raise PrerequisiteFetchError(
                "BUNDLE_INVALID: symlinked path is not allowed in the bundle."
            )
        for directory, dirnames, filenames in os.walk(tree_root, followlinks=False):
            current = Path(directory)
            for name in dirnames:
                if _is_link_or_junction(current / name):
                    raise PrerequisiteFetchError(
                        "BUNDLE_INVALID: symlinked path is not allowed in the bundle."
                    )
            for name in filenames:
                path = current / name
                if _is_link_or_junction(path):
                    raise PrerequisiteFetchError(
                        "BUNDLE_INVALID: symlinked path is not allowed in the bundle."
                    )
                files.append(_check_bundle_path(path.relative_to(root).as_posix()))
    return sorted(files)


def _bundle_inventory(root: Path) -> list[tuple[str, int, str]]:
    return [(_sha256_file(root / relative), (root / relative).stat().st_size, relative)
            for relative in _bundle_files(root)]


def stage_bundle(
    manifest_path: Path,
    destination: Path,
    download_cache: Path,
    *,
    progress: ProgressCallback | None = None,
    retries: int = 3,
    allow_http: bool = False,
    required_files: tuple[str, ...] = BUNDLE_REQUIRED_FILES,
) -> dict:
    """Stage the verified, unpacked prerequisite tree for a release zip's prereqs/ folder.

    Every artifact is downloaded into download_cache (or reused from it) and checked
    against its pinned size and SHA-256 before it is unpacked with the per-user
    installer's own extraction rules. The files no game build uses are left out (_bundle_carries),
    with their DLL records, notices/SOURCES.txt names each artifact's pinned source file, and the
    result is verified again before returning. A manifest without a pinned source for
    every artifact is refused: the bundle never ships without its corresponding source.
    """
    manifest_path = Path(manifest_path)
    manifest_bytes = manifest_path.read_bytes()
    manifest = json.loads(manifest_bytes)
    if not isinstance(manifest, dict) or not isinstance(manifest.get("artifacts"), list):
        raise PrerequisiteFetchError("MANIFEST_INVALID: artifacts must be a list.")
    sources = _pinned_sources(manifest, allow_http=allow_http)
    destination = _outside_repository(destination, "the prerequisite bundle")
    download_cache = _outside_repository(download_cache, "the bundle download cache")
    if destination.exists() and (not destination.is_dir() or any(destination.iterdir())):
        raise PrerequisiteFetchError("BUNDLE_DESTINATION_NOT_EMPTY: stage the bundle into a new, empty folder.")
    if download_cache == destination or destination in download_cache.parents:
        raise PrerequisiteFetchError("BUNDLE_CACHE_REJECTED: keep the download cache outside the bundle.")
    destination.mkdir(parents=True, exist_ok=True)
    records = _install_artifacts(
        manifest, destination, download_cache,
        progress=progress, retries=retries, allow_http=allow_http, cancelled=None,
        record_each=False,
    )
    shutil.rmtree(destination / ".staging", ignore_errors=True)
    _materialize_links(destination)
    left_out = _leave_out_unused(destination)
    for entry in records.values():
        if "package" in entry:
            entry["package"]["dlls"] = {path: digest for path, digest in entry["package"]["dlls"].items()
                                        if (destination / "msys64" / path).is_file()}
    by_id = {source["id"]: source for source in sources}
    copied = _stage_source_notices(manifest, by_id, destination, download_cache,
                                   progress=progress, retries=retries, allow_http=allow_http)
    for item_id, paths in copied.items():
        records[item_id]["notices"] = sorted(records[item_id]["notices"] + paths)
    _check_bundled_libraries(manifest, by_id, destination)
    for required in missing_bundle_files(_bundle_files(destination), required_files):
        raise PrerequisiteFetchError(f"BUNDLE_INCOMPLETE: the pinned artifacts do not provide {required}.")
    with (destination / BUNDLE_SOURCE_NOTICE).open("w", encoding="utf-8", newline="\n") as stream:
        stream.write(_source_notice(manifest_bytes, manifest, sources))
    entries = _bundle_inventory(destination)
    with (destination / BUNDLE_INVENTORY).open("w", encoding="utf-8", newline="\n") as stream:
        for digest, size, relative in entries:
            stream.write(f"{digest} {size} {relative}\n")
    bundle = {
        "schema_version": 1,
        "manifest_sha256": hashlib.sha256(manifest_bytes).hexdigest(),
        "inventory": BUNDLE_INVENTORY,
        "file_count": len(entries),
        "unpacked_bytes": sum(size for _, size, _ in entries),
        "left_out": left_out,
    }
    _write_install_record(destination / BUNDLE_RECORD, {
        "schema_version": 1,
        "bundle": bundle,
        "installed": records,
    })
    return verify_bundle(manifest_path, destination, required_files=required_files)


def verify_bundle(manifest_path: Path, bundle_root: Path, *,
                  required_files: tuple[str, ...] = BUNDLE_REQUIRED_FILES) -> dict:
    """Check a staged or extracted bundle completely, file contents included.

    The record must name the manifest's exact bytes and hold exactly its ready
    artifacts with their pinned version, size and SHA-256; every inventory line must
    match its file's size and SHA-256; no file outside the inventory may exist
    under python/, msys64/ or notices/; msys64/ must hold every file a game build needs and
    only files it uses; the package records must name exactly the DLLs under msys64/; and
    notices/SOURCES.txt must name the manifest's pinned sources. Returns the record's bundle section.
    """
    manifest_bytes = Path(manifest_path).read_bytes()
    manifest = json.loads(manifest_bytes)
    if not isinstance(manifest, dict) or not isinstance(manifest.get("artifacts"), list):
        raise PrerequisiteFetchError("MANIFEST_INVALID: artifacts must be a list.")
    # Verification downloads nothing: only the pinned names, sizes and digests matter.
    sources = _pinned_sources(manifest, allow_http=True)
    bundle_root = Path(bundle_root)
    bundle_files = _bundle_files(bundle_root)
    resolved_root = bundle_root.resolve(strict=False)
    try:
        record = json.loads((bundle_root / BUNDLE_RECORD).read_text(encoding="utf-8"))
        bundle = record["bundle"]
        installed = record["installed"]
        if (record.get("schema_version") != 1 or bundle.get("schema_version") != 1
                or bundle.get("inventory") != BUNDLE_INVENTORY or not isinstance(installed, dict)):
            raise KeyError("schema")
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as exc:
        raise PrerequisiteFetchError("BUNDLE_INVALID: installed.json is not a schema 1 bundle record.") from exc
    if bundle.get("manifest_sha256") != hashlib.sha256(manifest_bytes).hexdigest():
        raise PrerequisiteFetchError("BUNDLE_INVALID: the bundle was staged from a different manifest.")
    ready = {item["id"]: item for item in manifest.get("artifacts", []) if item.get("status", "ready") == "ready"}
    if set(installed) != set(ready):
        raise PrerequisiteFetchError("BUNDLE_INVALID: the bundle does not hold exactly the pinned artifacts.")
    for item_id, item in ready.items():
        entry = installed[item_id]
        if (entry.get("version") != item["version"] or entry.get("size_bytes") != item["size_bytes"]
                or str(entry.get("sha256", "")).lower() != item["sha256"].lower()):
            raise PrerequisiteFetchError(f"BUNDLE_INVALID: {item_id} differs from the pinned manifest.")
    listed: dict[str, tuple[str, int]] = {}
    try:
        lines = (bundle_root / BUNDLE_INVENTORY).read_text(encoding="utf-8").splitlines()
    except (OSError, UnicodeDecodeError) as exc:
        raise PrerequisiteFetchError("BUNDLE_INVALID: the file inventory is missing or unreadable.") from exc
    for number, line in enumerate(lines, 1):
        digest, _, rest = line.partition(" ")
        size_text, _, relative = rest.partition(" ")
        if (len(digest) != 64 or any(ch not in "0123456789abcdef" for ch in digest)
                or not size_text.isdigit() or relative in listed):
            raise PrerequisiteFetchError(f"BUNDLE_INVALID: inventory line {number} is malformed.")
        listed[_check_bundle_path(relative)] = (digest, int(size_text))
    if len(listed) != bundle.get("file_count") or sum(size for _, size in listed.values()) != bundle.get("unpacked_bytes"):
        raise PrerequisiteFetchError("BUNDLE_INVALID: the file inventory does not match its record.")
    for relative, (digest, size) in listed.items():
        path = bundle_root / relative
        if not path.is_file() or path.is_symlink():
            raise PrerequisiteFetchError(f"BUNDLE_INVALID: {relative} is missing.")
        try:
            path.resolve(strict=True).relative_to(resolved_root)
        except (OSError, RuntimeError, ValueError) as exc:
            raise PrerequisiteFetchError(
                "BUNDLE_INVALID: a listed path resolves outside the bundle."
            ) from exc
        if path.stat().st_size != size or _sha256_file(path) != digest:
            raise PrerequisiteFetchError(f"BUNDLE_INVALID: {relative} does not match its recorded size and SHA-256.")
    unlisted = sorted(set(bundle_files) - set(listed))
    if unlisted:
        raise PrerequisiteFetchError(f"BUNDLE_INVALID: {unlisted[0]} is not in the file inventory.")
    for required in missing_bundle_files(listed, required_files):
        raise PrerequisiteFetchError(f"BUNDLE_INCOMPLETE: the bundle does not hold {required}.")
    unused = sorted(set(listed) - _bundle_carries(bundle_root, listed))
    if unused:
        raise PrerequisiteFetchError(f"BUNDLE_INVALID: {unused[0]} is not a file the bundle ships.")
    # The package records tools/package_notices.py reads in place of a pacman database
    # (#3450) must name the pinned package and the exact bytes the bundle ships.
    recorded: set[str] = set()
    for item_id, item in ready.items():
        notices = installed[item_id].get("notices")
        expected = {path for path in listed if path.startswith(f"notices/{item_id}/")}
        if not isinstance(notices, list) or not all(isinstance(n, str) for n in notices) or set(notices) != expected:
            raise PrerequisiteFetchError(f"BUNDLE_INVALID: {item_id} notices differ from the file inventory.")
        package = installed[item_id].get("package")
        if package is None:
            continue
        dlls = package.get("dlls") if isinstance(package, dict) else None
        if (not isinstance(dlls, dict) or package.get("name") != item.get("name", item_id)
                or package.get("version") != item["version"]):
            raise PrerequisiteFetchError(
                f"BUNDLE_INVALID: the package record of {item_id} does not name the pinned package."
            )
        for relative, digest in dlls.items():
            if listed.get(f"msys64/{relative}", ("",))[0] != digest:
                raise PrerequisiteFetchError(
                    f"BUNDLE_INVALID: msys64/{relative} is not the DLL {item_id} installed."
                )
            recorded.add(f"msys64/{relative}")
    unrecorded = sorted(relative for relative in listed
                        if relative.startswith("msys64/") and relative.lower().endswith(".dll")
                        and relative not in recorded)
    if unrecorded:
        raise PrerequisiteFetchError(f"BUNDLE_INVALID: no package record names {unrecorded[0]}.")
    if (BUNDLE_SOURCE_NOTICE not in listed or (bundle_root / BUNDLE_SOURCE_NOTICE).read_bytes()
            != _source_notice(manifest_bytes, manifest, sources).encode("utf-8")):
        raise PrerequisiteFetchError(f"BUNDLE_INVALID: {BUNDLE_SOURCE_NOTICE} does not name the pinned sources.")
    for item in _ready_artifacts(manifest):
        for notice in item.get("source_notices", []):
            relative = _source_notice_path(item["id"], notice)
            if listed.get(relative) != (notice["sha256"].lower(), notice["size_bytes"]):
                raise PrerequisiteFetchError(f"BUNDLE_INVALID: {relative} is not the pinned licence file.")
    _check_bundled_libraries(manifest, {source["id"]: source for source in sources}, bundle_root)
    returned: dict[str, Any] = bundle
    return returned


# ---- Corresponding source (#1285) -------------------------------------------
# Release policy (#1285): the release ships the source of
# every bundled package, not only the copyleft ones, as one archive published
# next to the zip, instead of a written offer. Every ready artifact names an
# entry of the manifest's "sources" list in "source": the MSYS2 source package
# (*.src.tar.zst) of its pkgbase at the same version, or the python.org source
# release of CPython. An artifact that carries libraries built from other
# projects names their source releases in "bundled_sources"; each such entry
# lists the artifact files it "provides" and the "artifact_version" it was
# checked against, and the artifact lists its "libraries_from_source", so a
# library that nothing accounts for is refused. A library with no public source
# (the Microsoft C runtime) is named in "no_source" with the notice holding its
# redistribution terms. "source_notices" copies licence files out of the pinned
# sources into notices/ where the binary package carries none. Every entry is
# pinned by URL, size and SHA-256 like the binaries, and a version bump that
# leaves a source behind is refused.

SOURCE_ARCHIVE_NOTICE = "SOURCES.txt"
_MINGW_ARCHIVE = "mingw-w64.tar.xz"
_MINGW_SOURCES = {"mingw-w64-crt", "mingw-w64-headers", "mingw-w64-winpthreads"}
# Fixed member metadata for reproducible archives.
_SOURCE_ARCHIVE_TIME = (1980, 1, 1, 0, 0, 0)


def _is_sha256(value: object) -> bool:
    return isinstance(value, str) and len(value) == 64 and all(ch in "0123456789abcdef" for ch in value.lower())


def _simple_names(value: object) -> bool:
    return (isinstance(value, list) and bool(value)
            and all(isinstance(name, str) and name not in {"", ".", ".."} and "\\" not in name
                    and PurePosixPath(name).name == name for name in value))


def _ready_artifacts(manifest: dict) -> list[dict]:
    return [item for item in manifest["artifacts"] if item.get("status", "ready") == "ready"]


def _check_artifact_sources(item: dict, by_id: dict[str, dict]) -> set[str]:
    """Check one artifact's source references; return the source ids it names."""
    source_id = item.get("source")
    source = None if source_id is None else by_id.get(source_id)
    if source is None:
        raise PrerequisiteFetchError(f"SOURCE_UNPINNED: {item.get('id')} names no pinned source.")
    if source["version"] != item.get("version"):
        raise PrerequisiteFetchError(
            f"SOURCE_VERSION_MISMATCH: {item['id']} {item.get('version')} names source "
            f"{source['id']} {source['version']}."
        )
    bundled = item.get("bundled_sources", [])
    if not isinstance(bundled, list):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item['id']} bundled_sources must be a list.")
    for source_id in bundled:
        library = by_id.get(source_id)
        if library is None:
            raise PrerequisiteFetchError(f"SOURCE_UNPINNED: {item['id']} names no pinned source {source_id!r}.")
        if library.get("artifact_version") != item.get("version"):
            raise PrerequisiteFetchError(
                f"SOURCE_VERSION_MISMATCH: {source_id} was checked against {item['id']} "
                f"{library.get('artifact_version')}, not {item.get('version')}."
            )
        if not _simple_names(library.get("provides")):
            raise PrerequisiteFetchError(f"MANIFEST_INVALID: source {source_id} must name the files it provides.")
    if bundled and not _simple_names(item.get("libraries_from_source")):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item['id']} must name the libraries built from its source.")
    no_source = item.get("no_source")
    if no_source is not None and (
            not isinstance(no_source, dict) or not _simple_names(no_source.get("files"))
            or not isinstance(no_source.get("notice"), str) or not no_source.get("terms")
            or not isinstance(no_source["terms"], str)):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item['id']} no_source needs files, a notice and terms.")
    if no_source is not None:
        _safe_relative_path(no_source["notice"])
    named = {source["id"], *bundled}
    notices = item.get("source_notices", [])
    if not isinstance(notices, list):
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item['id']} source_notices must be a list.")
    for notice in notices:
        if (not isinstance(notice, dict) or notice.get("source") not in named or not _is_sha256(notice.get("sha256"))
                or not isinstance(notice.get("size_bytes"), int) or notice["size_bytes"] <= 0):
            raise PrerequisiteFetchError(f"MANIFEST_INVALID: {item['id']} has a malformed source notice.")
        _safe_relative_path(notice.get("member"))
        if "inner" in notice:
            _safe_relative_path(notice["inner"])
    return named


def _pinned_sources(manifest: dict, *, allow_http: bool) -> list[dict]:
    """Return the manifest's source pins after checking them and their artifact mapping."""
    sources = manifest.get("sources")
    if not isinstance(sources, list) or not sources:
        raise PrerequisiteFetchError("SOURCE_UNPINNED: the manifest lists no pinned sources.")
    by_id: dict[str, dict] = {}
    filenames: set[str] = set()
    for source in sources:
        if not isinstance(source, dict):
            raise PrerequisiteFetchError("MANIFEST_INVALID: a source entry is not an object.")
        _validated_item(source, allow_http=allow_http)
        filename = source.get("filename")
        if (not isinstance(filename, str) or PurePosixPath(filename).name != filename or "\\" in filename
                or filename in {".", "..", SOURCE_ARCHIVE_NOTICE, _MINGW_ARCHIVE}):
            raise PrerequisiteFetchError(f"MANIFEST_INVALID: source {source['id']} needs a simple file name.")
        if not isinstance(source.get("version"), str) or not source["version"]:
            raise PrerequisiteFetchError(f"MANIFEST_INVALID: source {source['id']} has no version.")
        if source["id"] in by_id or filename in filenames:
            raise PrerequisiteFetchError(f"MANIFEST_INVALID: source {source['id']} is listed twice.")
        by_id[source["id"]] = source
        filenames.add(filename)
    named: set[str] = set()
    for item in _ready_artifacts(manifest):
        named |= _check_artifact_sources(item, by_id)
    unused = sorted(set(by_id) - named)
    if unused:
        raise PrerequisiteFetchError(f"MANIFEST_INVALID: source {unused[0]} is not named by any bundled artifact.")
    return sources


def _source_notice(manifest_bytes: bytes, manifest: dict, sources: list[dict]) -> str:
    """The text of notices/SOURCES.txt and of the source archive's SOURCES.txt."""
    by_id = {source["id"]: source for source in sources}
    uses: dict[str, list[str]] = {}
    for item in _ready_artifacts(manifest):
        uses.setdefault(item["source"], []).append(
            f"Source of: {item['id']} {item['version']} ({item.get('license', 'no licence recorded')})")
        for source_id in item.get("bundled_sources", []):
            library = by_id[source_id]
            uses.setdefault(source_id, []).append(
                f"Bundled in: {item['id']} {item['version']} as {', '.join(library['provides'])} "
                f"({library.get('license', 'no licence recorded')})")
    lines = [
        "Corresponding source of the bundled build prerequisites",
        "",
        "The prereqs/ folder of the Nakagawa Recomp release zip holds the build prerequisites",
        "pinned in source/assets/prereq_manifest.json. The source of every one of them is",
        "published with the same release as one archive next to the zip,",
        "nakagawa-recomp-<version>-prerequisite-sources.zip: the MSYS2 source package",
        "(*.src.tar.zst) of each MSYS2 package, the python.org source release of CPython, and",
        "the source releases of the libraries built into the CPython runtime. Each file below",
        "is pinned by size and SHA-256 in that manifest. prereqs/ holds the files of these",
        "packages that a game build uses; the licence and copying files of every package are in",
        "prereqs/notices.",
        "",
        f"Manifest SHA-256: {hashlib.sha256(manifest_bytes).hexdigest()}",
    ]
    for source in sources:
        lines += ["", source["filename"]]
        if source["id"] in _MINGW_SOURCES:
            lines.append(f"  In: {_MINGW_ARCHIVE}")
        lines += [
            f"  SHA-256: {source['sha256'].lower()}",
            f"  Size: {source['size_bytes']} bytes",
            f"  From: {source['url']}",
        ]
        lines += [f"  {use}" for use in uses[source["id"]]]
    for item in _ready_artifacts(manifest):
        no_source = item.get("no_source")
        if no_source:
            lines += [
                "",
                f"No public source: {', '.join(no_source['files'])} in {item['id']} {item['version']}",
                f"  Redistributed under: notices/{item['id']}/{no_source['notice']}, "
                f"section \"{no_source['terms']}\"",
            ]
    return "\n".join(lines) + "\n"


def _read_archive_member(archive: Path | io.BytesIO, member: str, label: str) -> bytes:
    """Read one member of a zip or of a tar in any compression tarfile reads."""
    try:
        if zipfile.is_zipfile(archive):
            with zipfile.ZipFile(archive) as package:
                return package.read(member)
        if isinstance(archive, io.BytesIO):
            archive.seek(0)
            tar = tarfile.open(fileobj=archive, mode="r:*")
        else:
            tar = tarfile.open(archive, mode="r:*")
        with tar:
            stream = tar.extractfile(member)
            if stream is None:
                raise KeyError(member)
            returned: bytes = stream.read()
            return returned
    except (KeyError, OSError, EOFError, tarfile.TarError, zipfile.BadZipFile) as exc:
        raise PrerequisiteFetchError(f"SOURCE_NOTICE_MISSING: {label} has no {member}.") from exc


def _source_notice_path(item_id: str, notice: dict) -> str:
    """Where a copied licence file lands: notices/<artifact>/sources/<source>/<path>."""
    return "/".join(("notices", item_id, "sources", notice["source"], notice.get("inner") or notice["member"]))


def _stage_source_notices(
    manifest: dict,
    by_id: dict[str, dict],
    destination: Path,
    download_cache: Path,
    *,
    progress: ProgressCallback | None,
    retries: int,
    allow_http: bool,
) -> dict[str, list[str]]:
    """Copy each pinned licence file out of its verified source into notices/."""
    copied: dict[str, list[str]] = {}
    members: dict[tuple[str, str], bytes] = {}
    for item in _ready_artifacts(manifest):
        for notice in item.get("source_notices", []):
            source = by_id[notice["source"]]
            key = (source["id"], notice["member"])
            if key not in members:
                path = download_verified_item(
                    source, download_cache / "sources" / source["id"] / source["filename"],
                    progress=progress, retries=retries, allow_http=allow_http,
                )
                members[key] = _read_archive_member(path, notice["member"], source["filename"])
            data = members[key]
            if "inner" in notice:
                data = _read_archive_member(io.BytesIO(data), notice["inner"], notice["member"])
            if len(data) != notice["size_bytes"] or hashlib.sha256(data).hexdigest() != notice["sha256"].lower():
                raise PrerequisiteFetchError(
                    f"SOURCE_NOTICE_MISMATCH: {notice.get('inner') or notice['member']} in {source['filename']} "
                    "does not match its pinned size and SHA-256."
                )
            relative = _source_notice_path(item["id"], notice)
            target = destination / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(data)
            copied.setdefault(item["id"], []).append(relative)
    return copied


def _check_bundled_libraries(manifest: dict, by_id: dict[str, dict], root: Path) -> None:
    """Every library a bundled runtime ships is accounted for by a pinned source or a notice."""
    for item in _ready_artifacts(manifest):
        bundled = item.get("bundled_sources", [])
        no_source = item.get("no_source")
        if not bundled and not no_source:
            continue
        install_root = root / item.get("install_subdir", "msys64")
        accounted = set(item.get("libraries_from_source", []))
        for source_id in bundled:
            for name in by_id[source_id]["provides"]:
                if not (install_root / name).is_file():
                    raise PrerequisiteFetchError(
                        f"BUNDLE_SOURCE_DRIFT: {item['id']} does not ship {name}, which source {source_id} provides.")
                accounted.add(name)
        if no_source:
            for name in no_source["files"]:
                if not (install_root / name).is_file():
                    raise PrerequisiteFetchError(f"BUNDLE_SOURCE_DRIFT: {item['id']} does not ship {name}.")
                accounted.add(name)
            notice = root / "notices" / item["id"] / no_source["notice"]
            if not notice.is_file() or no_source["terms"] not in notice.read_text(encoding="utf-8", errors="replace"):
                raise PrerequisiteFetchError(
                    f"BUNDLE_NOTICE_MISSING: notices/{item['id']}/{no_source['notice']} does not carry "
                    f"\"{no_source['terms']}\".")
        if bundled:
            for library in sorted(path.name for path in install_root.glob("*.dll")):
                if library not in accounted:
                    raise PrerequisiteFetchError(
                        f"BUNDLE_SOURCE_UNACCOUNTED: {item['id']} ships {library}, which no pinned source or "
                        "notice accounts for.")


def _source_archive_info(name: str, size: int) -> zipfile.ZipInfo:
    info = zipfile.ZipInfo(name, _SOURCE_ARCHIVE_TIME)
    info.create_system = 3
    info.external_attr = 0o100644 << 16
    info.compress_type = zipfile.ZIP_STORED
    info.file_size = size
    return info


def _pack_mingw(output: IO[bytes], files: list[tuple[dict, Path]]) -> None:
    # The first and third copies of the Git pack are about 123 MiB apart (#5994).
    filters = [{"id": lzma.FILTER_LZMA2, "preset": 1, "dict_size": 128 << 20}]
    with lzma.open(output, "wb", filters=filters) as compressed:
        with tarfile.open(fileobj=compressed, mode="w") as archive:
            for source, path in files:
                info = tarfile.TarInfo(source["filename"])
                info.size = source["size_bytes"]
                with path.open("rb") as stream:
                    archive.addfile(info, stream)


def stage_sources(
    manifest_path: Path,
    archive_path: Path,
    download_cache: Path,
    *,
    progress: ProgressCallback | None = None,
    retries: int = 3,
    allow_http: bool = False,
) -> dict:
    """Write the corresponding-source archive published next to the release zip.

    Every pinned source file is downloaded into download_cache/sources (or reused
    from it) and checked against its pinned size and SHA-256, then stored unchanged
    in one zip under a single folder named after the archive, with SOURCES.txt; the
    MinGW-w64 packages go together into _MINGW_ARCHIVE in that folder. The archive is
    verified again, contents included, before returning.
    """
    manifest_path = Path(manifest_path)
    manifest_bytes = manifest_path.read_bytes()
    manifest = json.loads(manifest_bytes)
    if not isinstance(manifest, dict) or not isinstance(manifest.get("artifacts"), list):
        raise PrerequisiteFetchError("MANIFEST_INVALID: artifacts must be a list.")
    sources = _pinned_sources(manifest, allow_http=allow_http)
    archive_path = _outside_repository(archive_path, "the source archive")
    download_cache = _outside_repository(download_cache, "the source download cache")
    if archive_path.suffix.lower() != ".zip" or not archive_path.stem:
        raise PrerequisiteFetchError("SOURCE_ARCHIVE_REJECTED: name the source archive <name>.zip.")
    if archive_path.exists():
        raise PrerequisiteFetchError("SOURCE_ARCHIVE_EXISTS: write the source archive to a new file.")
    files = [
        (source, download_verified_item(
            source, download_cache / "sources" / source["id"] / source["filename"],
            progress=progress, retries=retries, allow_http=allow_http,
        ))
        for source in sources
    ]
    notice = _source_notice(manifest_bytes, manifest, sources).encode("utf-8")
    root = archive_path.stem
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    partial = archive_path.with_name(archive_path.name + ".part")
    try:
        with zipfile.ZipFile(partial, "w", allowZip64=True) as archive:
            archive.writestr(_source_archive_info(f"{root}/{SOURCE_ARCHIVE_NOTICE}", len(notice)), notice)
            mingw = [(source, path) for source, path in files if source["id"] in _MINGW_SOURCES]
            if mingw:
                with archive.open(_source_archive_info(f"{root}/{_MINGW_ARCHIVE}", 0), "w") as output:
                    _pack_mingw(output, mingw)
            for source, path in files:
                if source["id"] in _MINGW_SOURCES:
                    continue
                info = _source_archive_info(f"{root}/{source['filename']}", path.stat().st_size)
                with path.open("rb") as stream, archive.open(info, "w") as output:
                    shutil.copyfileobj(stream, output, CHUNK_SIZE)
        os.replace(partial, archive_path)
    finally:
        partial.unlink(missing_ok=True)
    return verify_source_archive(manifest_path, archive_path)


def _verify_source_file(source: dict, stream: IO[bytes]) -> None:
    digest = hashlib.sha256()
    size = 0
    while block := stream.read(CHUNK_SIZE):
        digest.update(block)
        size += len(block)
    if size != source["size_bytes"] or digest.hexdigest() != source["sha256"].lower():
        raise PrerequisiteFetchError(
            f"SOURCE_ARCHIVE_INVALID: {source['filename']} does not match its pinned size and SHA-256.")


def _verify_mingw(stream: IO[bytes], sources: list[dict]) -> None:
    remaining = {source["filename"]: source for source in sources}
    with lzma.open(stream, "rb", format=lzma.FORMAT_XZ) as decoded:
        with tarfile.open(fileobj=decoded, mode="r:") as archive:
            for member in archive:
                source = remaining.pop(member.name, None)
                if source is None or not member.isfile() or member.size != source["size_bytes"]:
                    raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: unexpected member {member.name}.")
                body = archive.extractfile(member)
                if body is None:
                    raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: cannot read {member.name}.")
                with body:
                    _verify_source_file(source, body)
        if remaining:
            raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: {min(remaining)} is missing.")
        # Read through the XZ checksum. Only tar padding may follow the end marker.
        tail = decoded.read(tarfile.RECORDSIZE + 1)
        if len(tail) > tarfile.RECORDSIZE or any(tail):
            raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: extra data in {_MINGW_ARCHIVE}.")


def verify_source_archive(manifest_path: Path, archive_path: Path) -> dict:
    """Check a corresponding-source archive against the manifest's source pins.

    The archive must hold one top-level folder with exactly SOURCES.txt, matching the
    manifest, and every pinned source file with its pinned size and SHA-256, the
    MinGW-w64 packages in _MINGW_ARCHIVE.
    """
    manifest_bytes = Path(manifest_path).read_bytes()
    manifest = json.loads(manifest_bytes)
    if not isinstance(manifest, dict) or not isinstance(manifest.get("artifacts"), list):
        raise PrerequisiteFetchError("MANIFEST_INVALID: artifacts must be a list.")
    # Verification downloads nothing: only the pinned names, sizes and digests matter.
    sources = _pinned_sources(manifest, allow_http=True)
    archive_path = Path(archive_path)
    try:
        package = zipfile.ZipFile(archive_path)
    except (OSError, zipfile.BadZipFile) as exc:
        raise PrerequisiteFetchError("SOURCE_ARCHIVE_INVALID: the source archive is missing or not a zip.") from exc
    with package:
        names = [info.filename for info in package.infolist()]
        roots = {name.partition("/")[0] for name in names}
        if len(roots) != 1 or len(set(names)) != len(names) or any(name.count("/") != 1 for name in names):
            raise PrerequisiteFetchError("SOURCE_ARCHIVE_INVALID: the archive must hold its files in one folder.")
        root = roots.pop()
        mingw = [source for source in sources if source["id"] in _MINGW_SOURCES]
        direct = [source for source in sources if source["id"] not in _MINGW_SOURCES]
        expected = {f"{root}/{SOURCE_ARCHIVE_NOTICE}"} | {f"{root}/{source['filename']}" for source in direct}
        if mingw:
            expected.add(f"{root}/{_MINGW_ARCHIVE}")
        missing = sorted(expected - set(names))
        if missing:
            raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: {missing[0]} is missing.")
        unlisted = sorted(set(names) - expected)
        if unlisted:
            raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: {unlisted[0]} is not a pinned source.")
        try:
            if package.read(f"{root}/{SOURCE_ARCHIVE_NOTICE}") != _source_notice(
                    manifest_bytes, manifest, sources).encode("utf-8"):
                raise PrerequisiteFetchError(
                    f"SOURCE_ARCHIVE_INVALID: {SOURCE_ARCHIVE_NOTICE} does not match the manifest.")
            if mingw:
                with package.open(f"{root}/{_MINGW_ARCHIVE}") as stream:
                    _verify_mingw(stream, mingw)
            for source in direct:
                with package.open(f"{root}/{source['filename']}") as stream:
                    _verify_source_file(source, stream)
        except (OSError, EOFError, lzma.LZMAError, tarfile.TarError, zipfile.BadZipFile) as exc:
            raise PrerequisiteFetchError(f"SOURCE_ARCHIVE_INVALID: the archive cannot be read: {exc}") from exc
    return {
        "schema_version": 1,
        "manifest_sha256": hashlib.sha256(manifest_bytes).hexdigest(),
        "source_count": len(sources),
        "source_bytes": sum(source["size_bytes"] for source in sources),
        "archive_bytes": archive_path.stat().st_size,
        "archive_sha256": _sha256_file(archive_path),
    }


def _bundle_main(args: argparse.Namespace) -> int:
    kind = "sources" if args.source_archive or args.verify_source_archive else "bundle"
    try:
        if (args.bundle_dest or args.source_archive) and not args.download_cache:
            raise PrerequisiteFetchError(
                "BUNDLE_CACHE_REJECTED: --bundle-dest and --source-archive need --download-cache.")
        if args.bundle_dest:
            result = stage_bundle(args.manifest, args.bundle_dest, args.download_cache)
            event = "bundle-staged"
        elif args.source_archive:
            result = stage_sources(args.manifest, args.source_archive, args.download_cache)
            event = "sources-staged"
        elif args.verify_source_archive:
            result = verify_source_archive(args.manifest, args.verify_source_archive)
            event = "sources-verified"
        else:
            result = verify_bundle(args.manifest, args.verify_bundle)
            event = "bundle-verified"
    except PrerequisiteFetchError as exc:
        print(json.dumps({"event": f"{kind}-failed", "code": str(exc).partition(":")[0], "message": str(exc)}))
        return 2
    except json.JSONDecodeError as exc:
        print(json.dumps({"event": f"{kind}-failed", "code": "MANIFEST_INVALID", "message": str(exc)}))
        return 2
    except OSError as exc:
        print(json.dumps({"event": f"{kind}-failed", "code": "BUNDLE_IO_FAILED", "message": str(exc)}))
        return 2
    print(json.dumps({"event": event, **result}))
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Install verified build prerequisites into per-user data.")
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--data-root", type=Path)
    parser.add_argument("--progress-file", type=Path)
    parser.add_argument("--cancel-file", type=Path)
    parser.add_argument("--progress-base", type=int, default=0)
    parser.add_argument("--total-bytes", type=int)
    bundle = parser.add_mutually_exclusive_group()
    bundle.add_argument("--bundle-dest", type=Path,
                        help="release packaging: stage the verified tree for the zip's prereqs/ folder here")
    bundle.add_argument("--verify-bundle", type=Path,
                        help="check a staged or extracted prereqs/ folder completely, file contents included")
    bundle.add_argument("--source-archive", type=Path,
                        help="release packaging: write the corresponding-source archive (a new .zip) here")
    bundle.add_argument("--verify-source-archive", type=Path,
                        help="check a corresponding-source archive against the pinned sources, contents included")
    parser.add_argument("--download-cache", type=Path,
                        help="with --bundle-dest or --source-archive: keep and reuse verified archives here, "
                             "outside the bundle")
    args = parser.parse_args(argv)
    if args.bundle_dest or args.verify_bundle or args.source_archive or args.verify_source_archive:
        return _bundle_main(args)
    progress_stream = args.progress_file.open("a", encoding="utf-8") if args.progress_file else sys.stdout
    received_by_item: dict[str, int] = {}
    total_bytes = args.total_bytes

    def report(item_id: str, received: int, expected: int) -> None:
        received_by_item[item_id] = received
        received_total = args.progress_base + sum(received_by_item.values())
        progress_stream.write(json.dumps({
            "event": "download-progress", "item_id": item_id,
            "received_bytes": received, "expected_bytes": expected,
            "total_received_bytes": received_total, "total_bytes": total_bytes,
        }) + "\n")
        progress_stream.flush()

    def cancelled() -> bool:
        return bool(args.cancel_file and args.cancel_file.exists())

    try:
        manifest = json.loads(args.manifest.read_text(encoding="utf-8"))
        if total_bytes is None:
            total_bytes = manifest.get("total_download_bytes")
        data_root = args.data_root or default_data_root()
        records = install_items(manifest, data_root, progress=report, cancelled=cancelled)
        progress_stream.write(json.dumps({
            "event": "install-complete", "installed": sorted(records),
            "total_received_bytes": args.progress_base + sum(received_by_item.values()),
            "total_bytes": total_bytes,
        }) + "\n")
        progress_stream.flush()
        return 0
    except OSError as exc:
        if exc.errno == errno.ENOSPC:
            code = "DISK_FULL"
            message = "DISK_FULL: App data ran out of space while installing verified build tools. Free disk space and retry."
        else:
            code = "INSTALL_WRITE_FAILED"
            message = f"INSTALL_WRITE_FAILED: Could not write verified build tools in app data: {exc}"
        progress_stream.write(json.dumps({"event": "install-failed", "code": code, "message": message}) + "\n")
        progress_stream.flush()
        return 2
    except json.JSONDecodeError as exc:
        progress_stream.write(json.dumps({
            "event": "install-failed", "code": "MANIFEST_INVALID",
            "message": f"MANIFEST_INVALID: Could not parse the pinned prerequisite manifest: {exc}",
        }) + "\n")
        progress_stream.flush()
        return 2
    except PrerequisiteFetchError as exc:
        code = str(exc).partition(":")[0]
        progress_stream.write(json.dumps({"event": "install-failed", "code": code, "message": str(exc)}) + "\n")
        progress_stream.flush()
        return 2
    except Exception as exc:
        progress_stream.write(json.dumps({
            "event": "install-failed",
            "code": "PREREQUISITE_INSTALL_FAILED",
            "message": f"PREREQUISITE_INSTALL_FAILED: prerequisite installation stopped ({type(exc).__name__}).",
        }) + "\n")
        progress_stream.flush()
        return 2
    finally:
        if args.progress_file:
            progress_stream.close()


if __name__ == "__main__":
    raise SystemExit(main())
