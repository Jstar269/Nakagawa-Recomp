# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""No-network tests for the pinned prerequisite download and install path."""

from __future__ import annotations

import contextlib
from contextlib import redirect_stderr
import hashlib
import errno
import json
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import io
import lzma
import os
import re
from pathlib import Path, PurePosixPath
import socket
import subprocess
import sys
import shutil
import tarfile
import tempfile
import threading
import time
from typing import Any, Callable, Iterator, Literal
import unittest
from unittest.mock import patch
from urllib.parse import urlsplit
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
REPOSITORY_ROOT_FOR_TESTS = Path(__file__).resolve().parent.parent

import check_online_services  # noqa: E402
from test_package_notices import synthetic_pe  # noqa: E402
from nk_core.prereq_fetcher import (
    BUNDLE_REQUIRED_FILES,
    PrerequisiteFetchError,
    default_data_root,
    _refuse_when_offline,
    download_verified_item,
    install_items,
    _pinned_sources,
    _data_root_before_324,
    _layout_folders,
    main as fetcher_main,
    stage_bundle,
    stage_sources,
    verify_bundle,
    verify_source_archive,
    _install_root_lock,
)


#: Stand-ins, as package members, for the build tools no release bundle may lack.
REQUIRED_TOOLS = {path.removeprefix("msys64/").replace("*", "1.0"):
                  (synthetic_pe() if path.endswith((".exe", ".dll")) else b"") + f"synthetic {path}\n".encode()
                  for path in BUNDLE_REQUIRED_FILES if path.startswith("msys64/")}
GCC = REQUIRED_TOOLS["ucrt64/bin/gcc.exe"]


def _zip_payload() -> bytes:
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w") as archive:
        archive.writestr("python314/LICENSE.txt", "Python license text\n")
        archive.writestr("python314/python.exe", b"synthetic fixture\n")
    return stream.getvalue()


class _MockPosixPath(PurePosixPath):
    __slots__ = ()

    @classmethod
    def home(cls) -> _MockPosixPath:
        return cls(os.environ["HOME"])

    def is_dir(self) -> bool:
        return False


class _PayloadHandler(BaseHTTPRequestHandler):
    server: ThreadingHTTPServer
    payload = b""
    payloads: dict[str, bytes] = {}
    mode = "ok"
    requests = 0

    def do_GET(self) -> None:
        type(self).requests += 1
        if self.path == "/foreign-redirect":
            self.send_response(302)
            self.send_header("Location", f"http://localhost:{self.server.server_port}/payload")
            self.end_headers()
            return
        body = type(self).payloads.get(self.path, type(self).payload)
        self.send_response(200)
        if type(self).mode == "chunked-incomplete":
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            if type(self).requests == 1:
                partial = body[: max(1, len(body) // 2)]
                self.wfile.write(f"{len(body) + 7:X}\r\n".encode("ascii") + partial + b"\r\n")
                self.wfile.flush()
                self.close_connection = True
            else:
                self.wfile.write(f"{len(body):X}\r\n".encode("ascii") + body + b"\r\n0\r\n\r\n")
            return
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        if type(self).mode == "interrupt" and type(self).requests == 1:
            self.wfile.write(body[: max(1, len(body) // 2)])
            self.wfile.flush()
            self.close_connection = True
            return
        self.wfile.write(body)

    def log_message(self, _format: str, *_args: object) -> None:
        return


class TestPrerequisiteFetcher(unittest.TestCase):
    def setUp(self) -> None:
        _PayloadHandler.payload = _zip_payload()
        _PayloadHandler.payloads = {}
        _PayloadHandler.mode = "ok"
        _PayloadHandler.requests = 0
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), _PayloadHandler)
        self.server_thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.server_thread.start()
        self.temp = tempfile.TemporaryDirectory(prefix="nk-prereq-fetch-test-")
        self.root = Path(self.temp.name)

    def tearDown(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.server_thread.join(timeout=5)
        self.temp.cleanup()

    def item(self, *, path: str = "/payload", payload: bytes | None = None) -> dict:
        body = _PayloadHandler.payload if payload is None else payload
        return {
            "id": "python-test",
            "version": "3.15-test",
            "url": f"http://127.0.0.1:{self.server.server_port}{path}",
            "allowed_hosts": ["127.0.0.1"],
            "filename": "payload.zip",
            "size_bytes": len(body),
            "sha256": hashlib.sha256(body).hexdigest(),
            "license": "PSF-2.0",
            "archive_format": "zip",
            "install_subdir": "python",
        }

    def test_windows_data_root_does_not_fall_back_to_userprofile(self) -> None:
        import nk_cli
        import package_notices
        from nk_core import fonts

        with patch.dict(os.environ, {
            "LOCALAPPDATA": "",
            "APPDATA": "",
            "USERPROFILE": str(self.root / "profile"),
        }, clear=True), patch.object(os, "name", "nt"):
            with self.assertRaises(PrerequisiteFetchError) as raised:
                default_data_root()
            with self.assertRaisesRegex(nk_cli.PackageBuildError, "DATA_DIR_UNAVAILABLE"):
                nk_cli.default_user_data_root()
            with self.assertRaisesRegex(PrerequisiteFetchError, "DATA_DIR_UNAVAILABLE"):
                fonts.default_user_data_root()
            self.assertIsNone(package_notices._prerequisite_toolchain_root())

        self.assertIn("DATA_DIR_UNAVAILABLE", str(raised.exception))
        self.assertIn("LOCALAPPDATA", str(raised.exception))
        self.assertIn("APPDATA", str(raised.exception))

    def test_python_data_root_callers_share_the_platform_rule(self) -> None:
        import nk_cli
        import nk_doctor_checks
        import nk_doctor_core
        import nk_core.prereq_fetcher as prereq_fetcher
        import package_notices
        from nk_core import fonts

        home = self.root / "profile"
        environment = {
            "LOCALAPPDATA": "",
            "APPDATA": "",
            "XDG_DATA_HOME": str(self.root / "xdg"),
            "HOME": str(home),
            "USERPROFILE": str(home),
        }
        expected = _MockPosixPath(str(home)) / "Library" / "Application Support" / "Nakagawa" / "data"
        with patch.dict(os.environ, environment, clear=True), \
             patch.object(os, "name", "posix"), \
             patch.object(sys, "platform", "darwin"), \
             patch.object(prereq_fetcher, "Path", _MockPosixPath), \
             patch.object(nk_cli, "Path", _MockPosixPath), \
             patch.object(fonts, "Path", _MockPosixPath), \
             patch.object(package_notices, "Path", _MockPosixPath), \
             patch.object(nk_doctor_checks, "Path", _MockPosixPath):
            roots = {
                "prerequisite fetcher": default_data_root(),
                "CLI": nk_cli.default_user_data_root(),
                "fonts": fonts.default_user_data_root(),
            }
            toolchain_root = package_notices._prerequisite_toolchain_root()
            self.assertIsNotNone(toolchain_root)
            roots["package notices"] = toolchain_root.parents[2]
            report = nk_doctor_core.Report(_MockPosixPath("/repo"), "repo")
            nk_doctor_checks.check_data_directory(report)
            roots["Doctor"] = next(
                result.path for result in report.results if result.code == "DATA_DIR_ROOT"
            )

        self.assertEqual(roots, {name: expected for name in roots})

    @staticmethod
    def _rule_cases() -> list[dict[str, str]]:
        """The rule's cases, from the table the player's test reads too (src/core/nk_data_migrate.h)."""
        header = (REPOSITORY_ROOT_FOR_TESTS / "src" / "core" / "nk_data_migrate.h").read_text(encoding="utf-8")
        table = header.split("BEGIN DATA FOLDER RULE CASES", 1)[1].split("END DATA FOLDER RULE CASES", 1)[0]
        rows = [line.strip().lstrip("*").split() for line in table.splitlines()]
        rows = [row for row in rows if len(row) == 5]
        columns = rows[0]
        return [dict(zip(columns, row, strict=True)) for row in rows[1:]]

    @staticmethod
    def _environment(root: Path) -> dict[str, str]:
        return {
            "HOME": str(root / "home"),
            "XDG_DATA_HOME": str(root / "share"),
            "XDG_CONFIG_HOME": str(root / "config"),
            "XDG_CACHE_HOME": str(root / "cache"),
            "XDG_STATE_HOME": str(root / "state"),
        }

    @staticmethod
    def _make_state(folders: tuple[str, str, str], cache: tuple[Path, Path], state: str) -> None:
        """One layout's state, as the table's header in nk_data_migrate.h describes it."""
        config, data, saves = (Path(folder) for folder in folders)

        def put(folder: Path, name: str) -> None:
            folder.mkdir(parents=True, exist_ok=True)
            (folder / name).write_text("{}", encoding="utf-8")

        if state == "empty":
            for folder in (config, data, saves):
                folder.mkdir(parents=True, exist_ok=True)
        elif state == "emptydata":
            data.mkdir(parents=True)
        elif state == "emptyconfig":
            config.mkdir(parents=True)
        elif state == "dangling":
            data.parent.mkdir(parents=True, exist_ok=True)
            os.symlink(data.parent / "unmounted-drive" / "nakagawa-recomp", data)
        elif state == "fonts":
            put(data / "fonts" / "v2", "jpn0.pgf")
        elif state == "cache":
            put(cache[0], "shader.bin")
            put(cache[1], "player.log")
        elif state == "settings":
            put(config, "settings.json")
        elif state == "library":
            put(data, "library.json")
        elif state == "saves":
            put(saves / "ULUS10000", "DATA.BIN")
        else:
            assert state == "none", state

    @staticmethod
    def _cache_folders(root: Path, platform: str, old: bool) -> tuple[Path, Path]:
        """The cache and logs folders the player uses (nk_platform_posix.c)."""
        if platform != "darwin":
            return root / "cache" / "nakagawa-recomp", root / "state" / "nakagawa-recomp" / "logs"
        library = root / "home" / "Library"
        if old:
            return library / "Caches" / "NakagawaRecomp", library / "Logs" / "NakagawaRecomp"
        return (library / "Application Support" / "Nakagawa" / "cache",
                library / "Application Support" / "Nakagawa" / "logs")

    @unittest.skipUnless(os.name == "posix", "the rule is for Linux and macOS paths")
    def test_tools_follow_the_shared_rule_table(self) -> None:
        """#324: every case of the player's rule, from the one table both suites read."""
        import nk_cli

        cases = self._rule_cases()
        self.assertGreaterEqual(len(cases), 14)
        for platform in ("linux", "darwin"):
            for number, case in enumerate(cases):
                with self.subTest(platform=platform, case=case["case"]):
                    root = self.root / f"{platform}-{number}"
                    (root / "home").mkdir(parents=True)
                    with patch.dict(os.environ, self._environment(root), clear=True), \
                         patch.object(sys, "platform", platform):
                        new = _layout_folders(False, platform)
                        old = _layout_folders(True, platform)
                        self._make_state(new, self._cache_folders(root, platform, False), case["new"])
                        self._make_state(old, self._cache_folders(root, platform, True), case["old"])
                        got = default_data_root()
                        with contextlib.redirect_stderr(io.StringIO()) as notice:
                            self.assertEqual(nk_cli.default_user_data_root(), got)
                            self.assertEqual(nk_cli.default_user_data_root(), got)
                        before_324 = _data_root_before_324()
                    if case["notice"] == "yes":
                        self.assertEqual(len(notice.getvalue().splitlines()), 1)
                        self.assertIn(f"Nakagawa uses your old data folder, {before_324}.", notice.getvalue())
                        self.assertIn(str(Path(new[1]).parent), notice.getvalue())
                    else:
                        self.assertEqual(notice.getvalue(), "")
                    # The old layout is the one the tools resolved before #324, and the folder the
                    # player's rule reads for it.
                    self.assertEqual(Path(old[1]), before_324)
                    self.assertEqual(got, before_324 if case["layout"] == "old" else Path(new[1]))
                    if platform == "linux":
                        self.assertEqual(Path(new[1]), root / "share" / "Nakagawa" / "data")

    @unittest.skipUnless(os.name == "posix", "the rule is for Linux and macOS paths")
    def test_the_decision_is_kept_for_the_process(self) -> None:
        """#324: an old folder that appears later does not switch a running tool."""
        with patch.dict(os.environ, self._environment(self.root), clear=True), \
             patch.object(sys, "platform", "linux"):
            new = self.root / "share" / "Nakagawa" / "data"
            self.assertEqual(default_data_root(), new)
            (self.root / "share" / "nakagawa-recomp").mkdir(parents=True)
            self.assertEqual(default_data_root(), new)

    @unittest.skipUnless(os.name == "posix", "the rule is for Linux and macOS paths")
    def test_old_folders_moved_away_between_two_starts(self) -> None:
        """#324: nothing is recorded; once the old folders are moved away the new one is used."""
        environment = self._environment(self.root)
        old = self.root / "share" / "nakagawa-recomp"
        new = self.root / "share" / "Nakagawa" / "data"
        old.mkdir(parents=True)
        (old / "library.json").write_text("{}", encoding="utf-8")
        new.mkdir(parents=True)
        (new / "library.json").write_text("{}", encoding="utf-8")
        with patch.dict(os.environ, environment, clear=True), patch.object(sys, "platform", "linux"):
            self.assertEqual(default_data_root(), old, "both exist: the old layout is used")
        old.rename(self.root / "moved-away")
        # HOME spelled with a trailing "/" names the same folders and decides afresh, as a new start.
        environment["HOME"] += "/"
        with patch.dict(os.environ, environment, clear=True), patch.object(sys, "platform", "linux"):
            self.assertEqual(default_data_root(), new, "the old folders are gone: the new one is used")

    @unittest.skipUnless(os.name == "posix", "the rule is for Linux and macOS paths")
    def test_xdg_variables_and_home(self) -> None:
        """#324: a relative XDG value is ignored (XDG spec); HOME is the fallback, as in the player."""
        home = self.root / "home"
        home.mkdir()
        with patch.object(sys, "platform", "linux"):
            with patch.dict(os.environ, {"HOME": str(home), "XDG_DATA_HOME": "relative/share"},
                            clear=True):
                self.assertEqual(default_data_root(), home / ".local" / "share" / "Nakagawa" / "data")
            with patch.dict(os.environ, {"HOME": str(home)}, clear=True):
                self.assertEqual(default_data_root(), home / ".local" / "share" / "Nakagawa" / "data")
                settings = home / ".config" / "nakagawa-recomp"
                settings.mkdir(parents=True)
                (settings / "settings.json").write_text("{}", encoding="utf-8")
            with patch.dict(os.environ, {"HOME": str(home), "XDG_CONFIG_HOME": ""}, clear=True):
                self.assertEqual(default_data_root(), home / ".local" / "share" / "nakagawa-recomp",
                                 "old settings found through HOME choose the old layout")
            # Without HOME or an absolute XDG_DATA_HOME there is no folder, as in the player (which
            # never read the password database); origin/main's tools fell back to it.
            for environment in ({"XDG_DATA_HOME": "relative"}, {}):
                with patch.dict(os.environ, environment, clear=True):
                    with self.assertRaisesRegex(PrerequisiteFetchError, "DATA_DIR_UNAVAILABLE"):
                        default_data_root()
            # A path too long for the player to name (NK_MAX_PATH) is no folder either.
            overlong = str(self.root / ("0" * 200) / ("0" * 200) / ("0" * 200))
            fresh_home = str(self.root / "fresh-home")
            with patch.dict(os.environ, {"HOME": fresh_home, "XDG_DATA_HOME": overlong}, clear=True):
                with self.assertRaisesRegex(PrerequisiteFetchError, "DATA_DIR_UNAVAILABLE"):
                    default_data_root()
        with patch.object(sys, "platform", "darwin"), patch.dict(os.environ, {}, clear=True):
            with self.assertRaisesRegex(PrerequisiteFetchError, "DATA_DIR_UNAVAILABLE"):
                default_data_root()

    @unittest.skipUnless(os.name == "posix", "the rule is for Linux and macOS paths")
    def test_old_settings_without_home_name_no_data_folder(self) -> None:
        """#324: the old layout found through XDG_CONFIG_HOME alone, with HOME and XDG_DATA_HOME
        unset: the player names no data folder (nk_platform_posix.c), so the tools stop with
        DATA_DIR_UNAVAILABLE too instead of finding a home folder in the password database."""
        config = self.root / "config"
        (config / "nakagawa-recomp").mkdir(parents=True)
        with patch.dict(os.environ, {"XDG_CONFIG_HOME": str(config)}, clear=True), \
             patch.object(sys, "platform", "linux"):
            with self.assertRaisesRegex(PrerequisiteFetchError, "DATA_DIR_UNAVAILABLE"):
                default_data_root()

    def test_happy_path_extracts_only_verified_payload_and_records_license(self) -> None:
        item = self.item()
        result = install_items({"artifacts": [item]}, self.root, allow_http=True)
        install_root = self.root / "prerequisites"
        self.assertEqual((install_root / "python" / "python314" / "python.exe").read_bytes(), b"synthetic fixture\n")
        notice = install_root / "notices" / "python-test" / "python314" / "LICENSE.txt"
        self.assertEqual(notice.read_text(encoding="utf-8"), "Python license text\n")
        self.assertEqual(result["python-test"]["sha256"], item["sha256"])
        self.assertTrue((install_root / "installed.json").is_file())

    def test_msys2_libstdcxx_artifact_id_allows_plus_characters(self) -> None:
        item = self.item()
        item["id"] = "mingw-w64-ucrt-x86_64-libstdc++"
        result = install_items({"artifacts": [item]}, self.root, allow_http=True)
        self.assertEqual(result[item["id"]]["sha256"], item["sha256"])

    def test_current_cpython_fetcher_does_not_replace_its_running_runtime(self) -> None:
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as archive:
            archive.writestr("python.exe", b"archive runtime\n")
            archive.writestr("libcrypto-3.dll", b"archive crypto\n")
            archive.writestr("LICENSE.txt", "Python license text\n")
        _PayloadHandler.payload = stream.getvalue()
        item = self.item(payload=_PayloadHandler.payload)
        item["id"] = "cpython-embed-amd64"
        item["filename"] = "python-3.15-embed-amd64.zip"
        python_root = self.root / "prerequisites" / "python"
        python_root.mkdir(parents=True)
        running_python = python_root / "python.exe"
        running_python.write_bytes(b"running bootstrap runtime\n")
        running_crypto = python_root / "libcrypto-3.dll"
        running_crypto.write_bytes(b"loaded OpenSSL library\n")

        with patch.object(sys, "executable", str(running_python)):
            records = install_items({"artifacts": [item]}, self.root, allow_http=True)

        self.assertEqual(running_python.read_bytes(), b"running bootstrap runtime\n")
        self.assertEqual(running_crypto.read_bytes(), b"loaded OpenSSL library\n")
        self.assertEqual(records[item["id"]]["sha256"], item["sha256"])
        notice = self.root / "prerequisites" / "notices" / item["id"] / "LICENSE.txt"
        self.assertTrue(notice.is_file())

    def test_hash_mismatch_fails_closed(self) -> None:
        item = self.item()
        item["sha256"] = "0" * 64
        with self.assertRaisesRegex(PrerequisiteFetchError, "HASH_MISMATCH"):
            download_verified_item(item, self.root / "payload.zip", allow_http=True)
        self.assertFalse((self.root / "payload.zip").exists())
        self.assertFalse((self.root / "payload.zip.part").exists())

    def test_size_mismatch_fails_closed_without_installing_partial_file(self) -> None:
        item = self.item()
        item["size_bytes"] += 1
        with self.assertRaisesRegex(PrerequisiteFetchError, "SIZE_MISMATCH"):
            download_verified_item(item, self.root / "payload.zip", allow_http=True)
        self.assertFalse((self.root / "payload.zip").exists())
        self.assertFalse((self.root / "payload.zip.part").exists())

    def test_redirect_to_foreign_host_is_rejected_before_following(self) -> None:
        item = self.item(path="/foreign-redirect")
        with self.assertRaisesRegex(PrerequisiteFetchError, "REDIRECT_REJECTED"):
            download_verified_item(item, self.root / "payload.zip", allow_http=True)
        self.assertEqual(_PayloadHandler.requests, 1)
        self.assertFalse((self.root / "payload.zip").exists())

    def test_interrupted_transfer_retries_from_clean_partial_and_succeeds(self) -> None:
        _PayloadHandler.mode = "interrupt"
        item = self.item()
        destination = download_verified_item(item, self.root / "payload.zip", allow_http=True)
        self.assertEqual(destination.read_bytes(), _PayloadHandler.payload)
        self.assertEqual(_PayloadHandler.requests, 2)
        self.assertFalse((self.root / "payload.zip.part").exists())

    def test_cancelled_second_download_keeps_first_downloads_partial(self) -> None:
        item = self.item()
        destination = self.root / "shared.zip"
        started = threading.Event()
        release = threading.Event()
        results: list[object] = []

        def blocks(_opener, _request, _cancelled):
            yield {"Content-Length": str(item["size_bytes"])}
            yield _PayloadHandler.payload[:1]
            started.set()
            self.assertTrue(release.wait(5))
            yield _PayloadHandler.payload[1:]

        def first() -> None:
            try:
                results.append(download_verified_item(item, destination, allow_http=True))
            except Exception as exc:
                results.append(exc)

        with patch("nk_core.prereq_fetcher._response_blocks", side_effect=blocks):
            worker = threading.Thread(target=first)
            worker.start()
            try:
                self.assertTrue(started.wait(5))
                with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                    download_verified_item(item, destination, allow_http=True,
                                           cancelled=lambda: True)
                self.assertEqual(len(list(self.root.glob(".*.part"))), 1,
                                 "the first download still owns its unfinished file")
            finally:
                release.set()
                worker.join(5)
        self.assertEqual(results, [destination])
        self.assertEqual(destination.read_bytes(), _PayloadHandler.payload)
        self.assertEqual(list(self.root.glob(".*.part")), [])

    def test_install_root_lock_blocks_another_process(self) -> None:
        root = self.root / "prerequisites"
        entered = self.root / "entered"
        release = self.root / "release"
        code = ("import sys, time\n"
                "from pathlib import Path\n"
                "sys.path.insert(0, sys.argv[1])\n"
                "from nk_core.prereq_fetcher import _install_root_lock\n"
                "with _install_root_lock(Path(sys.argv[2])):\n"
                "    Path(sys.argv[3]).touch()\n"
                "    while not Path(sys.argv[4]).exists(): time.sleep(.01)\n")
        process = subprocess.Popen([sys.executable, "-c", code, str(Path(__file__).resolve().parent),
                                    str(root), str(entered), str(release)])
        try:
            deadline = time.monotonic() + 5
            while not entered.exists() and time.monotonic() < deadline:
                time.sleep(.01)
            self.assertTrue(entered.exists(), "first process did not enter")
            second_entered = threading.Event()

            def second() -> None:
                install_items({"artifacts": []}, self.root)

            def entered_install(*_args, **_kwargs):
                second_entered.set()
                return {}

            with patch("nk_core.prereq_fetcher._install_artifacts", side_effect=entered_install):
                worker = threading.Thread(target=second)
                worker.start()
                self.assertFalse(second_entered.wait(.2), "second install entered a busy root")
                release.touch()
                self.assertEqual(process.wait(timeout=5), 0)
                worker.join(5)
                self.assertTrue(second_entered.is_set())
        finally:
            release.touch()
            process.kill()
            process.wait()

    def test_a_wait_for_the_install_lock_ends_with_cancel(self) -> None:
        """Another window installs: Cancel here must not wait until that is over."""
        asked: list[float] = []

        def cancelled() -> bool:
            asked.append(time.monotonic())
            return len(asked) > 2

        with _install_root_lock(self.root / "prerequisites"):
            with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                install_items({"artifacts": []}, self.root, cancelled=cancelled)
        self.assertEqual(len(asked), 3, "the wait asks again and again")

    def test_chunked_incomplete_read_retries_and_cleans_the_partial_archive(self) -> None:
        _PayloadHandler.mode = "chunked-incomplete"
        item = self.item()
        destination = download_verified_item(
            item, self.root / "chunked-payload.zip", retries=2, allow_http=True
        )

        self.assertEqual(destination.read_bytes(), _PayloadHandler.payload)
        self.assertEqual(_PayloadHandler.requests, 2)
        self.assertEqual(list(self.root.glob(".*.part")), [])
        self.assertFalse(destination.with_name(destination.name + ".part").exists())

    def test_local_disk_full_is_not_retried_as_a_network_error(self) -> None:
        item = self.item()
        destination = self.root / "disk-full.zip"
        original_open = Path.open

        def fail_partial_open(path, *args, **kwargs):
            if (path.parent == destination.parent and path.name.startswith(".") and
                    path.name.endswith(".part") and args and args[0] == "xb"):
                raise OSError(errno.ENOSPC, "synthetic disk full")
            return original_open(path, *args, **kwargs)

        with patch.object(Path, "open", new=fail_partial_open):
            with self.assertRaisesRegex(PrerequisiteFetchError, "DISK_FULL"):
                download_verified_item(item, destination, retries=3, allow_http=True)

        self.assertEqual(_PayloadHandler.requests, 1)
        self.assertEqual(list(self.root.glob(".*.part")), [])

    def test_main_records_an_unexpected_install_failure(self) -> None:
        manifest = self.root / "manifest.json"
        manifest.write_text(json.dumps({"artifacts": []}), encoding="utf-8")
        progress = self.root / "progress.jsonl"

        with patch("nk_core.prereq_fetcher.install_items", side_effect=RuntimeError("synthetic failure")):
            status = fetcher_main([
                "--manifest", str(manifest), "--data-root", str(self.root / "data"),
                "--progress-file", str(progress),
            ])

        self.assertEqual(status, 2)
        events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
        self.assertEqual(events[-1]["event"], "install-failed")
        self.assertEqual(events[-1]["code"], "PREREQUISITE_INSTALL_FAILED")

    def test_valid_cached_archive_reports_completed_progress_without_network(self) -> None:
        item = self.item()
        destination = download_verified_item(item, self.root / "payload.zip", allow_http=True)
        first_request_count = _PayloadHandler.requests
        progress: list[tuple[str, int, int]] = []
        cached = download_verified_item(
            item, destination,
            progress=lambda item_id, received, expected:
                progress.append((item_id, received, expected)),
            allow_http=True,
        )
        self.assertEqual(cached, destination)
        self.assertEqual(_PayloadHandler.requests, first_request_count)
        self.assertEqual(progress, [(item["id"], item["size_bytes"], item["size_bytes"])])

    def test_cached_archive_never_loads_urllib_and_a_download_still_does(self) -> None:
        # Fast path: a verified cached archive is served in a fresh interpreter
        # without urllib.request ever being imported. Slow path: the same item,
        # when absent, is fetched by that interpreter, makes exactly one request,
        # loads urllib, and verifies to the same bytes.
        destination = download_verified_item(self.item(), self.root / "payload.zip", allow_http=True)
        item = self.item()
        probe = (
            "import json, sys\n"
            "from pathlib import Path\n"
            "sys.path.insert(0, sys.argv[1])\n"
            "from nk_core.prereq_fetcher import download_verified_item\n"
            "dest = download_verified_item(json.loads(sys.argv[2]), Path(sys.argv[3]), allow_http=True)\n"
            "print(json.dumps({'path': str(dest), 'urllib_loaded': 'urllib.request' in sys.modules}))\n"
        )
        tools = str(Path(__file__).resolve().parent)

        def run_probe(target: Path) -> dict:
            result = subprocess.run(
                [sys.executable, "-c", probe, tools, json.dumps(item), str(target)],
                capture_output=True, text=True, check=True,
            )
            returned: dict[str, Any] = json.loads(result.stdout)
            return returned

        before = _PayloadHandler.requests
        self.assertEqual(run_probe(destination),
                         {"path": str(destination), "urllib_loaded": False})
        self.assertEqual(_PayloadHandler.requests, before)

        fetched = self.root / "fetched.zip"
        self.assertEqual(run_probe(fetched), {"path": str(fetched), "urllib_loaded": True})
        self.assertEqual(_PayloadHandler.requests, before + 1)
        self.assertEqual(fetched.read_bytes(), destination.read_bytes())

    def test_cancel_during_transfer_discards_partial_archive(self) -> None:
        item = self.item()

        def cancel_after_chunk(_item_id: str, _received: int, _expected: int) -> None:
            raise PrerequisiteFetchError("INSTALL_CANCELLED: download cancelled by the user.")

        with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
            download_verified_item(item, self.root / "cancelled.zip", progress=cancel_after_chunk,
                                   allow_http=True)
        self.assertFalse((self.root / "cancelled.zip").exists())
        self.assertFalse((self.root / "cancelled.zip.part").exists())

    @contextlib.contextmanager
    def stalled_server(self, answer: bytes) -> Iterator[tuple[int, threading.Event]]:
        """A loopback server that accepts one connection, sends ``answer`` and then nothing more:
        its port, and an event set once it has. The connection stays open until the end."""
        accepted = threading.Event()
        finished = threading.Event()
        with socket.create_server(("127.0.0.1", 0)) as listener:
            def serve() -> None:
                connection, _address = listener.accept()
                with connection:
                    connection.sendall(answer)
                    accepted.set()
                    finished.wait(60)

            server = threading.Thread(target=serve, daemon=True)
            server.start()
            try:
                yield listener.getsockname()[1], accepted
            finally:
                finished.set()
                server.join(timeout=5)

    def test_cancel_ends_a_download_whose_server_never_answers(self) -> None:
        """#5665: a cancel was seen only when data arrived, so a stalled connection held it for up
        to three tries of 30 seconds. 5 seconds is generous for a busy PC and far below one try."""
        size = len(_PayloadHandler.payload)
        part = b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % size + _PayloadHandler.payload[:10]
        for name, answer in (("no answer", b""), ("a body that stops", part)):
            with self.subTest(name), self.stalled_server(answer) as (port, accepted):
                item = self.item()
                item["url"] = f"http://127.0.0.1:{port}/payload"
                started = time.monotonic()
                with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                    install_items({"artifacts": [item]}, self.root, allow_http=True,
                                  cancelled=accepted.is_set)
                self.assertLess(time.monotonic() - started, 5.0)
                self.assertEqual(list(self.root.rglob("payload.zip*")), [])

    def test_cancelled_fetcher_process_ends_while_its_connection_is_stalled(self) -> None:
        """#5665: the player waits for the process, so the process itself has to end, with the
        read still waiting."""
        with self.stalled_server(b"") as (port, accepted):
            item = self.item()
            item["url"] = f"http://127.0.0.1:{port}/payload"
            manifest = self.root / "manifest.json"
            manifest.write_text(json.dumps({"artifacts": [item]}), encoding="utf-8")
            cancel = self.root / "cancel.signal"
            progress = self.root / "progress.jsonl"
            # main() takes HTTPS only; the loopback server is plain HTTP.
            code = ("import functools, sys\n"
                    "sys.path.insert(0, sys.argv.pop(1))\n"
                    "from nk_core import prereq_fetcher as fetcher\n"
                    "fetcher.install_items = functools.partial(fetcher.install_items, allow_http=True)\n"
                    "raise SystemExit(fetcher.main())\n")
            process = subprocess.Popen([
                sys.executable, "-c", code, str(Path(__file__).resolve().parent),
                "--manifest", str(manifest), "--data-root", str(self.root / "data"),
                "--progress-file", str(progress), "--cancel-file", str(cancel)])
            try:
                self.assertTrue(accepted.wait(60), "the fetcher never connected")
                cancel.write_text("cancel\n", encoding="utf-8")
                self.assertEqual(process.wait(timeout=5), 2)
            finally:
                process.kill()
                process.wait()
            events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()]
            self.assertEqual(events[-1]["code"], "INSTALL_CANCELLED")

    def test_cancel_before_attempt_starts_no_worker(self) -> None:
        def stalled(*args):
            yield from ()  # As with the real generator, the first read raises.
            raise TimeoutError

        for finished in (0, 1, 2):
            with self.subTest(finished=finished), patch(
                "nk_core.prereq_fetcher._response_blocks", side_effect=stalled
            ) as transfer:
                with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                    download_verified_item(self.item(), self.root / "cancel.zip", allow_http=True,
                                           cancelled=lambda finished=finished: transfer.call_count == finished)
                self.assertEqual(transfer.call_count, finished)

    def test_a_cancel_after_a_failed_try_starts_no_further_one(self) -> None:
        tries: list[object] = []

        class RefusedOpener:
            def open(self, request: object, timeout: float) -> object:
                tries.append(request)
                raise ConnectionRefusedError("synthetic refusal")

        with patch("nk_core.prereq_fetcher._allow_listed_opener", return_value=RefusedOpener()):
            with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                download_verified_item(self.item(), self.root / "payload.zip", allow_http=True,
                                       cancelled=lambda: len(tries) == 1)
        self.assertEqual(len(tries), 1)

    def test_install_drops_what_a_killed_install_left(self) -> None:
        """#5665: closing the player may end the fetcher at any point. The next install clears its
        unpacked files and its .part, and finishes."""
        install_root = self.root / "prerequisites"
        partial = install_root / "downloads" / "python-test" / "payload.zip.part"
        leftovers = [partial, install_root / ".staging" / "python-test-abc" / "payload" / "old",
                     install_root / ".old-abc" / "old", install_root / ".prereq-merge-backup-abc" / "old"]
        for path in leftovers:
            path.parent.mkdir(parents=True)
            path.write_bytes(b"half")
        install_items({"artifacts": [self.item()]}, self.root, allow_http=True)
        self.assertTrue((install_root / "python" / "python314" / "python.exe").is_file())
        for path in leftovers:
            self.assertFalse(path.exists(), path)

    def test_the_launcher_checks_the_longest_name_of_a_tool_download(self) -> None:
        """#6050: without Windows' long paths a longer name stops the download half way, so
        package_builder_path_problem (src/player/package_builder.c) counts it before a build starts."""
        from nk_core import prereq_fetcher

        with patch.object(prereq_fetcher, "_extract_zip", side_effect=InterruptedError) as unpack, \
                self.assertRaises(InterruptedError):
            install_items({"artifacts": [self.item()]}, self.root, allow_http=True)
        folders = [Path(folder).relative_to(self.root).as_posix() for folder in unpack.call_args.args[2:4]]
        self.assertEqual({len(folder) for folder in folders}, {len("prerequisites/.staging/12345678")})
        # A second download moves each old file away before the new one takes its place.
        install_items({"artifacts": [self.item()]}, self.root, allow_http=True)
        with patch.object(prereq_fetcher.os, "replace", side_effect=os.replace) as moved:
            install_items({"artifacts": [self.item()]}, self.root, allow_http=True)
        waiting = {Path(call.args[1]).relative_to(self.root).as_posix().split("/python314/")[0]
                   for call in moved.call_args_list if "/python/python314/" in Path(call.args[0]).as_posix()}
        self.assertEqual(len(waiting), 1, waiting)
        folders += waiting
        # GCC 16.2's longest header, and the longest archive of the pinned tools.
        names = [folder + "/ucrt64/include/c++/16.2.0/ext/pb_ds/detail/cc_hash_table_map_/"
                 "constructor_destructor_no_store_hash_fn_imps.hpp" for folder in folders]
        manifest = json.loads((REPO_ROOT / "assets" / "prereq_manifest.json").read_text(encoding="utf-8"))
        names += [f"prerequisites/downloads/{item['id']}/{item['filename']}" for item in manifest["artifacts"]]
        check = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8").split(
            "const char *package_builder_path_problem(", 1)[1].split("\n}\n", 1)[0]
        counted = re.search(r'"%s/%0(\d+)d"', check)
        assert counted is not None
        self.assertEqual(max(map(len, names)), int(counted[1]), max(names, key=len))

    def test_cancel_before_install_leaves_no_component_files(self) -> None:
        item = self.item()
        with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
            install_items({"artifacts": [item]}, self.root, allow_http=True,
                          cancelled=lambda: True)
        install_root = self.root / "prerequisites"
        self.assertFalse((install_root / "python" / "python314" / "python.exe").exists())
        self.assertFalse((install_root / "installed.json").exists())

    def test_cancel_during_extraction_discards_staged_component(self) -> None:
        stream = io.BytesIO()
        with zipfile.ZipFile(stream, "w") as archive:
            archive.writestr("python314/LICENSE.txt", "Python license text\n")
            archive.writestr("python314/python.exe", b"synthetic fixture\n" * 12000)
        _PayloadHandler.payload = stream.getvalue()
        item = self.item()

        def cancel_during_copy() -> bool:
            # Once the program itself is being unpacked, however often the download asked.
            return any(self.root.glob("prerequisites/.staging/*/python314/python.exe"))

        with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
            install_items({"artifacts": [item]}, self.root, allow_http=True,
                          cancelled=cancel_during_copy)
        install_root = self.root / "prerequisites"
        self.assertFalse((install_root / "python" / "python314" / "python.exe").exists())
        self.assertFalse((install_root / "installed.json").exists())
        staging_root = install_root / ".staging"
        self.assertTrue(not staging_root.exists() or not any(staging_root.iterdir()))

    def test_windows_link_fallback_resolves_links_after_their_targets(self) -> None:
        from nk_core import prereq_fetcher

        archive = self.root / "link-chain.tar"
        payload = b"synthetic link target\n"
        with tarfile.open(archive, "w") as package:
            first = tarfile.TarInfo("first.txt")
            first.type = tarfile.SYMTYPE
            first.linkname = "second.txt"
            package.addfile(first)
            second = tarfile.TarInfo("second.txt")
            second.type = tarfile.SYMTYPE
            second.linkname = "target.txt"
            package.addfile(second)
            target = tarfile.TarInfo("target.txt")
            target.size = len(payload)
            package.addfile(target, io.BytesIO(payload))

        install_root = self.root / "link-chain-install"
        with patch.object(prereq_fetcher.os, "symlink", side_effect=OSError("synthetic privilege refusal")):
            prereq_fetcher._extract_tar(
                {"id": "python-test"}, archive, install_root, self.root / "notices"
            )

        self.assertEqual((install_root / "first.txt").read_bytes(), payload)
        self.assertEqual((install_root / "second.txt").read_bytes(), payload)
        self.assertEqual((install_root / "target.txt").read_bytes(), payload)

    def test_failed_shared_prefix_merge_restores_files_already_replaced(self) -> None:
        from nk_core import prereq_fetcher

        source = self.root / "staged-merge"
        target = self.root / "shared-prefix"
        source.mkdir()
        (source / "z-dir").mkdir()
        (source / "first.dll").write_bytes(b"synthetic new first\n")
        (source / "z-dir" / "second.dll").write_bytes(b"synthetic new second\n")
        (target / "z-dir").mkdir(parents=True)
        (target / "first.dll").write_bytes(b"synthetic old first\n")
        (target / "z-dir" / "second.dll").write_bytes(b"synthetic old second\n")
        original_replace = prereq_fetcher.os.replace
        failed_destination = False

        def fail_second_artifact(source_path, destination_path):
            nonlocal failed_destination
            if (
                Path(destination_path) == target / "z-dir" / "second.dll"
                and not failed_destination
            ):
                failed_destination = True
                raise PermissionError(errno.EACCES, "synthetic file-in-use")
            return original_replace(source_path, destination_path)

        with patch.object(prereq_fetcher.os, "replace", side_effect=fail_second_artifact):
            with self.assertRaises(PermissionError):
                prereq_fetcher._merge_staged_tree(source, target)

        self.assertEqual((target / "first.dll").read_bytes(), b"synthetic old first\n")
        self.assertEqual(
            (target / "z-dir" / "second.dll").read_bytes(), b"synthetic old second\n"
        )

    def test_installed_record_names_notices_relative_to_the_install_root(self) -> None:
        # The notices were recorded at their temporary staging paths, which are
        # deleted after the merge and would put the packaging machine's folders
        # into a release bundle's installed.json (#1285).
        records = install_items({"artifacts": [self.item()]}, self.root, allow_http=True)
        self.assertEqual(records["python-test"]["notices"], ["notices/python-test/python314/LICENSE.txt"])
        install_root = self.root / "prerequisites"
        self.assertTrue((install_root / records["python-test"]["notices"][0]).is_file())

    def test_installed_record_keeps_the_size_of_each_file_the_check_reads(self) -> None:
        # #5224: the player's check compares these sizes, so a tool file cut short is found
        # without hashing it. Programs and DLLs of either archive kind and the notices are
        # recorded under their paths below the install root; a header the check never reads
        # is not.
        package = self._tar({
            ".PKGINFO": b"pkgname = sized-test\npkgver = 1.0-1\n",
            "ucrt64/bin/tool.exe": b"synthetic program\n",
            "ucrt64/bin/LIB.DLL": b"synthetic library bytes\n",
            "ucrt64/include/tool.h": b"int tool;\n",
            "ucrt64/share/licenses/sized-test/COPYING": b"synthetic licence\n",
        }, "w:gz")
        tar_item = self.item(path="/package", payload=package)
        _PayloadHandler.payloads = {"/package": package}
        tar_item.update({"id": "sized-test", "name": "sized-test", "version": "1.0-1",
                         "archive_format": "tar.gz", "install_subdir": "msys64",
                         "filename": "sized-test-1.0-1-any.pkg.tar.gz"})
        records = install_items({"artifacts": [self.item(), tar_item]}, self.root, allow_http=True)
        install_root = self.root / "prerequisites"
        expected = {
            "python-test": ["notices/python-test/python314/LICENSE.txt", "python/python314/python.exe"],
            "sized-test": ["msys64/ucrt64/bin/LIB.DLL", "msys64/ucrt64/bin/tool.exe",
                           "notices/sized-test/ucrt64/share/licenses/sized-test/COPYING"],
        }
        on_disk = json.loads((install_root / "installed.json").read_text(encoding="utf-8"))["installed"]
        for item_id, paths in expected.items():
            with self.subTest(item=item_id):
                self.assertEqual(on_disk[item_id]["file_sizes"], records[item_id]["file_sizes"])
                self.assertEqual(records[item_id]["file_sizes"],
                                 {path: (install_root / path).stat().st_size for path in paths})
        self.assertEqual(list(records["sized-test"]["package"]["dlls"]), ["ucrt64/bin/LIB.DLL"])

    # A member name Windows would not store as written: a colon makes "a/D:evil.dll"
    # drive-relative (outside the install folder) or names a data stream, a trailing dot or
    # space is dropped, a device name opens the device. Each is refused in both archive kinds
    # before anything is installed. The drive letter is the temp folder's own, so a regression
    # run on Windows writes inside the test folder rather than into another drive.
    TEMP_DRIVE = Path(tempfile.gettempdir()).drive.rstrip(":") or "D"
    UNSAFE_MEMBER_NAMES = (
        f"bin/{TEMP_DRIVE}:evil.dll", f"{TEMP_DRIVE}:evil.dll", "bin/evil.dll:stream", "bin/NUL",
        "bin/com1.txt", "bin/Aux .h", "bin/LPT¹", "bin/name.", "bin/name ", "bin/a|b", "bin/a?b",
        "bin/a<b", "bin/tab\there",
    )

    def assert_unsafe_member_refused(self, fmt: str, name: str, case: int) -> None:
        root = self.root / f"case-{fmt}-{case}"
        good = "bin/good.dll"
        if fmt == "zip":
            stream = io.BytesIO()
            with zipfile.ZipFile(stream, "w") as archive:
                archive.writestr(good, b"good\n")
                archive.writestr(name, b"planted\n")
            body = stream.getvalue()
        else:
            body = self._tar({good: b"good\n", name: b"planted\n"}, "w:gz")
        item = self.item(payload=body)
        _PayloadHandler.payload = body
        item.update({"archive_format": fmt, "install_subdir": "msys64",
                     "filename": "payload.zip" if fmt == "zip" else "payload.tar.gz"})
        with self.assertRaisesRegex(PrerequisiteFetchError, "ARCHIVE_PATH_REJECTED"):
            install_items({"artifacts": [item]}, root, allow_http=True)
        installed = root / "prerequisites" / "msys64"
        self.assertEqual([p for p in installed.rglob("*") if p.is_file()] if installed.exists() else [], [])

    def test_zip_member_names_windows_cannot_store_are_refused(self) -> None:
        for case, name in enumerate(self.UNSAFE_MEMBER_NAMES):
            with self.subTest(name=name):
                self.assert_unsafe_member_refused("zip", name, case)

    def test_tar_member_names_windows_cannot_store_are_refused(self) -> None:
        for case, name in enumerate(self.UNSAFE_MEMBER_NAMES):
            with self.subTest(name=name):
                self.assert_unsafe_member_refused("tar.gz", name, case)

    def test_tar_link_targets_windows_cannot_store_are_refused(self) -> None:
        # A link target is joined onto the install folder like a member name: "D:x" as a
        # hard-link source names a file on another drive (copied in when linking fails), and
        # as a symlink target it made os.path.relpath raise instead of a named refusal.
        targets = (f"{self.TEMP_DRIVE}:evil.dll", f"bin/{self.TEMP_DRIVE}:evil.dll", "bin/NUL",
                   "bin/good.dll:stream", "bin/good.dll.")
        case = 0
        for link_type in (tarfile.LNKTYPE, tarfile.SYMTYPE):
            for link_target in targets:
                case += 1
                with self.subTest(link_type=link_type, target=link_target):
                    stream = io.BytesIO()
                    with tarfile.open(fileobj=stream, mode="w:gz") as archive:
                        info = tarfile.TarInfo("bin/good.dll")
                        info.size = 5
                        archive.addfile(info, io.BytesIO(b"good\n"))
                        link = tarfile.TarInfo("bin/link.dll")
                        link.type = link_type
                        link.linkname = link_target
                        archive.addfile(link)
                    body = stream.getvalue()
                    _PayloadHandler.payload = body
                    item = self.item(payload=body)
                    item.update({"archive_format": "tar.gz", "install_subdir": "msys64",
                                 "filename": "payload.tar.gz"})
                    root = self.root / f"link-case-{case}"
                    with self.assertRaisesRegex(PrerequisiteFetchError, "ARCHIVE_LINK_REJECTED"):
                        install_items({"artifacts": [item]}, root, allow_http=True)
                    installed = root / "prerequisites" / "msys64"
                    self.assertEqual(list(installed.rglob("*")) if installed.exists() else [], [])

    def test_tar_hard_links_inside_the_package_still_install(self) -> None:
        # The pinned MSYS2 packages carry hundreds of hard links (tzdata, binutils, gcc).
        stream = io.BytesIO()
        with tarfile.open(fileobj=stream, mode="w:gz") as archive:
            info = tarfile.TarInfo("ucrt64/share/zoneinfo/Etc/UCT")
            info.size = 4
            archive.addfile(info, io.BytesIO(b"utc\n"))
            link = tarfile.TarInfo("ucrt64/share/zoneinfo/Zulu")
            link.type = tarfile.LNKTYPE
            link.linkname = "ucrt64/share/zoneinfo/Etc/UCT"
            archive.addfile(link)
        body = stream.getvalue()
        _PayloadHandler.payload = body
        item = self.item(payload=body)
        item.update({"archive_format": "tar.gz", "install_subdir": "msys64", "filename": "payload.tar.gz"})
        install_items({"artifacts": [item]}, self.root, allow_http=True)
        zulu = self.root / "prerequisites" / "msys64" / "ucrt64" / "share" / "zoneinfo" / "Zulu"
        self.assertEqual(zulu.read_bytes(), b"utc\n")

    def _link_archive(self, name: str, members: list[tuple[str, str, str]]) -> Path:
        """A tar in the test folder, one (name, kind, file text or link target) per member, in order."""
        kinds = {"dir": tarfile.DIRTYPE, "symlink": tarfile.SYMTYPE, "hardlink": tarfile.LNKTYPE,
                 "chr": tarfile.CHRTYPE, "blk": tarfile.BLKTYPE, "fifo": tarfile.FIFOTYPE}
        archive = self.root / f"{name}.tar"
        with tarfile.open(archive, "w") as package:
            for member_name, kind, value in members:
                info = tarfile.TarInfo(member_name)
                if kind == "file":
                    data = value.encode("utf-8")
                    info.size = len(data)
                    package.addfile(info, io.BytesIO(data))
                else:
                    info.type = kinds[kind]
                    info.linkname = value
                    package.addfile(info)
        return archive

    def _unpack_both_ways(self, name: str, members: list[tuple[str, str, str]]) -> dict[str, str]:
        """Unpack one archive with the links the host makes, and with symlinks refused (the
        Windows fallback, which copies a link's target). Each way's refusal, or "installed"."""
        from nk_core import prereq_fetcher

        archive = self._link_archive(name, members)
        outcomes: dict[str, str] = {}
        for way in ("links", "copies"):
            root = self.root / f"{name}-{way}"

            def unpack(root: Path = root) -> None:
                prereq_fetcher._extract_tar({"id": "links-test"}, archive, root, self.root / "notices")

            try:
                if way == "copies":
                    with patch.object(prereq_fetcher.os, "symlink",
                                      side_effect=OSError("synthetic privilege refusal")):
                        unpack()
                else:
                    unpack()
                outcomes[way] = "installed"
            except PrerequisiteFetchError as exc:
                outcomes[way] = str(exc)
        return outcomes

    def test_tar_links_to_themselves_their_folder_or_above_are_refused(self) -> None:
        # #3746: a link to "." made a link loop where links can be made, and the fallback that
        # copies a folder copied it into itself; a hard link to a folder above it recursed
        # until Python stopped it; a link to a path inside itself made a loop. Each is refused
        # by name before anything is written.
        cases = {
            "symlink-own-folder": [("bin/tool.exe", "file", "tool"), ("bin/self", "symlink", ".")],
            "symlink-empty-target": [("bin/tool.exe", "file", "tool"), ("bin/self", "symlink", "")],
            "symlink-dot-dot-slash": [("bin/tool.exe", "file", "tool"), ("bin/self", "symlink", "./.")],
            "symlink-itself": [("bin/tool.exe", "file", "tool"), ("bin/loop", "symlink", "loop")],
            "hardlink-root": [("bin/tool.exe", "file", "tool"), ("bin/h", "hardlink", ".")],
            "hardlink-own-folder": [("bin/sub/tool.exe", "file", "tool"), ("bin/sub/h", "hardlink", "bin/sub")],
            "hardlink-folder-above": [("bin/sub/tool.exe", "file", "tool"), ("bin/sub/h", "hardlink", "bin")],
            # Windows ignores letter case, so "BIN" names the folder "bin" there.
            "hardlink-folder-above-other-case": [("bin/sub/tool.exe", "file", "tool"),
                                                 ("bin/sub/h", "hardlink", "BIN")],
            "symlink-inside-itself": [("bin/tool.exe", "file", "tool"), ("bin/l", "symlink", "l/x")],
            "symlink-deep-inside-itself": [("bin/tool.exe", "file", "tool"), ("bin/l", "symlink", "l/x/y/z")],
            "symlink-dot-inside-itself": [("bin/tool.exe", "file", "tool"), ("bin/l", "symlink", "./l/x")],
            "symlink-inside-itself-other-case": [("bin/tool.exe", "file", "tool"), ("bin/l", "symlink", "L/x")],
            "hardlink-inside-itself": [("bin/tool.exe", "file", "tool"), ("bin/h", "hardlink", "bin/h/x")],
        }
        for name, members in cases.items():
            with self.subTest(name):
                outcomes = self._unpack_both_ways(name, members)
                for way, outcome in outcomes.items():
                    self.assertTrue(outcome.startswith(
                        "ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                        "or a folder above it"), f"{way}: {outcome}")
                    self.assertFalse((self.root / f"{name}-{way}").exists(), way)

    def _host_makes_symlinks(self) -> bool:
        probe = self.root / "symlink-probe"
        try:
            os.symlink("target", probe)
        except (OSError, NotImplementedError):
            return False
        probe.unlink()
        return True

    def test_tar_link_targets_are_resolved_through_the_links_already_made(self) -> None:
        # No link below points back by name, but through another link each does: a/s is a/b, so
        # a hard link a/b/h to a/s copied a/b into itself; two symlinks that name each other, or
        # one that names a path inside the other, made a loop where links can be made. Where they
        # cannot, a hard link through the copied a/s names a folder, and a link whose target never
        # appears is unresolved. The check after every link is made is set aside, so this pins the
        # one made before each link.
        from nk_core import prereq_fetcher

        loops_back = ("ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                      "or a folder above it.")
        folder = "ARCHIVE_LINK_REJECTED: package hard link names a folder."
        unresolved = "ARCHIVE_LINK_UNRESOLVED: package link target is missing."
        cases = {
            "hardlink-through-symlink": ([("a/b/f", "file", "f"), ("a/s", "symlink", "b"),
                                          ("a/b/h", "hardlink", "a/s")], loops_back, folder),
            "hardlink-before-its-symlink": ([("a/b/f", "file", "f"), ("a/b/h", "hardlink", "a/s"),
                                             ("a/s", "symlink", "b")], loops_back, folder),
            "symlinks-naming-each-other": ([("a/f", "file", "f"), ("a/l1", "symlink", "l2"),
                                            ("a/l2", "symlink", "l1")], loops_back, unresolved),
            "symlink-inside-the-other": ([("a/f", "file", "f"), ("a/l1", "symlink", "l2/x"),
                                          ("a/l2", "symlink", "l1")], loops_back, unresolved),
            "symlink-two-levels-inside-the-other": ([("a/f", "file", "f"), ("a/l1", "symlink", "l2/x/y"),
                                                     ("a/l2", "symlink", "l1")], loops_back, unresolved),
        }
        host_links = self._host_makes_symlinks()
        for name, (members, with_links, with_copies) in cases.items():
            with self.subTest(name), patch.object(prereq_fetcher, "_refuse_symlink_loops"):
                outcomes = self._unpack_both_ways(name, members)
                self.assertEqual(outcomes["links"], with_links if host_links else with_copies)
                self.assertEqual(outcomes["copies"], with_copies)

    def test_tar_hard_links_name_files_not_folders(self) -> None:
        # os.link cannot link a folder, and the copy that replaced it duplicated the folder.
        cases = {
            "hardlink-sibling-folder": [("a/f", "file", "f"), ("c/d/f", "file", "f"), ("a/h", "hardlink", "c")],
            "hardlink-folder-member": [("a/f", "file", "f"), ("c", "dir", ""), ("a/h", "hardlink", "c")],
        }
        for name, members in cases.items():
            with self.subTest(name):
                for way, outcome in self._unpack_both_ways(name, members).items():
                    self.assertTrue(outcome.startswith("ARCHIVE_LINK_REJECTED: package hard link names a folder"),
                                    f"{way}: {outcome}")
                    self.assertFalse((self.root / f"{name}-{way}").exists(), way)

    def test_tar_links_that_share_a_path_with_another_member_are_refused(self) -> None:
        # Links are made after every file and folder, so a later member never writes through one.
        # A link with another member's name, or with a member inside it, was merged with that
        # member, overwrote it with the link's target, or stopped the unpack with an unnamed error.
        cases = {
            "link-then-file": [("a/y", "file", "y"), ("a/x", "symlink", "y"), ("a/x", "file", "later")],
            "file-then-link": [("a/y", "file", "y"), ("a/x", "file", "first"), ("a/x", "symlink", "y")],
            "hardlink-then-file": [("a/y", "file", "y"), ("a/x", "hardlink", "a/y"), ("a/x", "file", "later")],
            "member-inside-folder-link": [("a/real/f", "file", "f"), ("a/x", "symlink", "real"),
                                          ("a/x/g", "file", "g")],
            "member-inside-file-link": [("a/y", "file", "y"), ("a/x", "symlink", "y"), ("a/x/g", "file", "g")],
            "member-two-levels-inside-link": [("a/real/y/f", "file", "f"), ("a/x", "symlink", "real"),
                                              ("a/x/y/g", "file", "g")],
            "names-differing-in-case": [("a/y", "file", "y"), ("a/X", "symlink", "y"), ("a/x", "file", "x")],
        }
        for name, members in cases.items():
            with self.subTest(name):
                for way, outcome in self._unpack_both_ways(name, members).items():
                    self.assertTrue(outcome.startswith(
                        "ARCHIVE_LINK_REJECTED: package link has the same name as another member, "
                        "or another member is inside it"), f"{way}: {outcome}")
                    self.assertFalse((self.root / f"{name}-{way}").exists(), way)

    def test_a_link_is_never_made_where_a_path_already_exists(self) -> None:
        # Links are made after every member, so a path that exists is another member's. On
        # Windows an 8.3 alias (LONGFO~1 for a folder longfoldername) reaches a member that the
        # folded names do not match. This host makes no such alias, so the name rule is set aside
        # to put a member in the link's way: the link is refused and the member is kept.
        from nk_core import prereq_fetcher

        cases = {
            "existing-path-symlink": [("a/y", "file", "y"), ("a/x", "file", "first"), ("a/x", "symlink", "y")],
            "existing-path-hardlink": [("a/y", "file", "y"), ("a/x", "file", "first"), ("a/x", "hardlink", "a/y")],
        }
        for name, members in cases.items():
            with self.subTest(name), patch.object(prereq_fetcher, "_check_tar_link_layout"):
                for way, outcome in self._unpack_both_ways(name, members).items():
                    self.assertEqual(outcome, "ARCHIVE_LINK_REJECTED: package link has the same name as "
                                              "another member, or another member is inside it.", way)
                    self.assertEqual((self.root / f"{name}-{way}" / "a" / "x").read_bytes(), b"first", way)

    def test_a_cycle_of_three_symlinks_through_a_path_inside_is_refused(self) -> None:
        # a/l1 to l2/x, a/l2 to l3, a/l3 to l1: Linux sees the loop before l3 is made; Windows'
        # non-strict resolve() stops at the first missing part, so there only the check after every
        # link is made sees it. Either way it is refused and no link is left in a loop.
        members = [("a/f", "file", "f"), ("a/l1", "symlink", "l2/x"), ("a/l2", "symlink", "l3"),
                   ("a/l3", "symlink", "l1")]
        loops_back = ("ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                      "or a folder above it.")
        unresolved = "ARCHIVE_LINK_UNRESOLVED: package link target is missing."
        outcomes = self._unpack_both_ways("three-link-cycle", members)
        self.assertEqual(outcomes["links"], loops_back if self._host_makes_symlinks() else unresolved)
        self.assertEqual(outcomes["copies"], unresolved)

    def test_a_symlink_loop_left_after_every_link_is_made_is_refused(self) -> None:
        # On Windows a non-strict resolve() stops reading links at the first missing part, so a
        # loop can pass the check made before each link. Setting that check aside stands in for it
        # here: once every link is made the loop is complete, the archive is refused, and no
        # link is left behind.
        from nk_core import prereq_fetcher

        members = [("a/f", "file", "f"), ("a/l1", "symlink", "l2/x"), ("a/l2", "symlink", "l3"),
                   ("a/l3", "symlink", "l1")]
        loops_back = ("ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                      "or a folder above it.")
        unresolved = "ARCHIVE_LINK_UNRESOLVED: package link target is missing."
        with patch.object(prereq_fetcher, "_check_resolved_link"):
            outcomes = self._unpack_both_ways("loop-after-links", members)
        self.assertEqual(outcomes["links"], loops_back if self._host_makes_symlinks() else unresolved)
        self.assertEqual(outcomes["copies"], unresolved)
        for way in outcomes:
            root = self.root / f"loop-after-links-{way}"
            self.assertEqual([path for path in root.rglob("*") if path.is_symlink()], [], way)

    def test_ordinary_symlinks_with_several_path_parts_read_back_through_the_link(self) -> None:
        # #3979: a target with "/" between its parts is unusable on Windows, so every separator
        # of every link is converted, not only the first. This installs ordinary (not looping)
        # links of two and of three parts and reads each file through its installed link.
        from nk_core import prereq_fetcher

        if not self._host_makes_symlinks():
            self.skipTest("SYMLINKS_UNAVAILABLE: this host cannot create symlinks")
        members = [("a/sub/g", "file", "two parts"), ("a/x/y/z", "file", "three parts"),
                   ("a/deep2", "symlink", "sub/g"), ("a/deep3", "symlink", "x/y/z")]
        archive = self._link_archive("ordinary-links", members)
        root = self.root / "ordinary-links-installed"
        real_relpath = os.path.relpath

        def slash_relpath(path: str | os.PathLike[str], start: str | os.PathLike[str]) -> str:
            # A Python whose separator is "/" (MSYS2's) spells a relative target with "/"; native
            # Windows Python already writes "\", so the "/" spelling is made here to cover both.
            return real_relpath(path, start).replace("\\", "/")

        with patch.object(prereq_fetcher.os.path, "relpath", slash_relpath):
            prereq_fetcher._extract_tar({"id": "links-test"}, archive, root, self.root / "notices")
        for link, expected in (("deep2", "two parts"), ("deep3", "three parts")):
            with self.subTest(link):
                path = root / "a" / link
                self.assertTrue(path.is_symlink())
                self.assertEqual(path.read_text(encoding="utf-8"), expected)
                if os.name == "nt":
                    self.assertNotIn("/", os.readlink(path))

    @unittest.skipUnless(os.name == "nt", "WINDOWS_ONLY: an 8.3 short name is a Windows volume's alias")
    def test_a_symlink_into_its_own_short_name_is_refused(self) -> None:
        # No name comparison sees that LONGLI~1 is longlinkname itself; following the link does.
        probe = self.root / "longlinkprobe"
        probe.write_bytes(b"")
        if not (self.root / "LONGLI~1").exists():
            self.skipTest("WINDOWS_ONLY: this volume makes no 8.3 short names")
        probe.unlink()
        loops_back = ("ARCHIVE_LINK_REJECTED: package link points at itself, inside itself, its own folder "
                      "or a folder above it.")
        unresolved = "ARCHIVE_LINK_UNRESOLVED: package link target is missing."
        for name, target in (("short-name-inside", "LONGLI~1/x"), ("short-name-itself", "LONGLI~1")):
            with self.subTest(name):
                outcomes = self._unpack_both_ways(name, [("longlinkname", "symlink", target)])
                self.assertEqual(outcomes["links"], loops_back if self._host_makes_symlinks() else unresolved)
                self.assertEqual(outcomes["copies"], unresolved)

    def test_tar_absolute_and_parent_link_targets_and_special_files_stay_refused(self) -> None:
        cases = {
            "absolute-symlink": ([("a/s", "symlink", "/synthetic-root/file")], "ARCHIVE_LINK_REJECTED"),
            "absolute-hardlink": ([("a/h", "hardlink", "/synthetic-root/file")], "ARCHIVE_LINK_REJECTED"),
            "parent-chain": ([("a/b/s", "symlink", "../../../synthetic")], "ARCHIVE_LINK_REJECTED"),
            "parent-chain-down-and-up": ([("a/b/s", "symlink", "c/../../../synthetic")], "ARCHIVE_LINK_REJECTED"),
            # A ".." that stays inside is refused too: no pinned package needs one.
            "parent-inside": ([("a/f", "file", "f"), ("a/b/s", "symlink", "../f")], "ARCHIVE_LINK_REJECTED"),
            "hardlink-parent": ([("a/f", "file", "f"), ("a/h", "hardlink", "a/../a/f")], "ARCHIVE_LINK_REJECTED"),
            "character-device": ([("a/dev", "chr", "")], "ARCHIVE_SPECIAL_FILE_REJECTED"),
            "block-device": ([("a/dev", "blk", "")], "ARCHIVE_SPECIAL_FILE_REJECTED"),
            "fifo": ([("a/pipe", "fifo", "")], "ARCHIVE_SPECIAL_FILE_REJECTED"),
        }
        for name, (members, code) in cases.items():
            with self.subTest(name):
                for way, outcome in self._unpack_both_ways(name, members).items():
                    self.assertTrue(outcome.startswith(f"{code}: "), f"{way}: {outcome}")
                    self.assertFalse((self.root / f"{name}-{way}").exists(), way)

    def test_ordinary_member_names_beside_the_refused_ones_still_install(self) -> None:
        # Names close to the refused ones that Windows stores as written.
        names = ("bin/console.dll", "bin/nuls/x", "bin/com10.txt", "bin/.hidden", "bin/a.b.c",
                 "share/licenses/x/COPYING", "bin/con-x.h", "bin/libstdc++-6.dll")
        body = self._tar({name: b"x\n" for name in names}, "w:gz")
        _PayloadHandler.payload = body
        item = self.item(payload=body)
        item.update({"archive_format": "tar.gz", "install_subdir": "msys64", "filename": "payload.tar.gz"})
        install_items({"artifacts": [item]}, self.root, allow_http=True)
        installed = self.root / "prerequisites" / "msys64"
        for name in names:
            self.assertTrue((installed / name).is_file(), name)

    # ---- Release bundle (#1285) ----------------------------------------------

    def bundle_manifest(self, *, msys_members: dict[str, bytes] | None = None,
                        python_members: dict[str, bytes] | None = None,
                        source_bodies: dict[str, bytes] | None = None,
                        extra_sources: dict[str, tuple[str, bytes]] | None = None,
                        edit: Callable[[dict], None] | None = None) -> Path:
        """A two-artifact manifest served by the test server, with a pinned source for each."""
        python_zip = io.BytesIO()
        python_files = python_members if python_members is not None else {
            "python.exe": b"synthetic python\n",
            "LICENSE.txt": b"Python license text\n",
        }
        with zipfile.ZipFile(python_zip, "w") as archive:
            for name, data in python_files.items():
                archive.writestr(name, data)
        members = msys_members if msys_members is not None else {
            **REQUIRED_TOOLS, "ucrt64/share/licenses/gcc/COPYING": b"GPL text\n",
        }
        # Every MSYS2 package names itself, and the bundle records its DLLs under that name (#3450).
        members = {".PKGINFO": b"pkgname = mingw-w64-ucrt-x86_64-gcc\npkgver = 1.0-test\n", **members}
        msys_tar = io.BytesIO()
        with tarfile.open(fileobj=msys_tar, mode="w:gz") as archive:
            for name, data in members.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))
            if "ucrt64/bin/gcc.exe" in members:
                link = tarfile.TarInfo("ucrt64/bin/cc.exe")
                link.type = tarfile.SYMTYPE
                link.linkname = "gcc.exe"
                archive.addfile(link)
        artifacts = []
        for item_id, path, body, fmt, subdir, source in (
            ("cpython-embed-amd64", "/python.zip", python_zip.getvalue(), "zip", "python", "cpython"),
            ("mingw-w64-ucrt-x86_64-gcc", "/gcc.pkg.tar.gz", msys_tar.getvalue(), "tar.gz", "msys64",
             "mingw-w64-gcc"),
        ):
            _PayloadHandler.payloads[path] = body
            artifacts.append({
                "id": item_id, "name": item_id, "version": "1.0-test",
                "url": f"http://127.0.0.1:{self.server.server_port}{path}",
                "allowed_hosts": ["127.0.0.1"], "filename": path.lstrip("/"),
                "size_bytes": len(body), "sha256": hashlib.sha256(body).hexdigest(),
                "license": "GPL-3.0-or-later", "archive_format": fmt, "install_subdir": subdir,
                "source": source, "status": "ready",
            })
        sources = []
        files = {
            "cpython": ("Python-1.0-test.tar.xz", b"synthetic CPython source release\n"),
            "mingw-w64-gcc": ("mingw-w64-gcc-1.0-test.src.tar.zst", b"synthetic gcc source package\n"),
        }
        for source_id, body in (source_bodies or {}).items():
            files[source_id] = (files[source_id][0], body)
        files.update(extra_sources or {})
        for source_id, (filename, body) in files.items():
            _PayloadHandler.payloads[f"/sources/{filename}"] = body
            sources.append({
                "id": source_id, "name": source_id, "version": "1.0-test",
                "url": f"http://127.0.0.1:{self.server.server_port}/sources/{filename}",
                "allowed_hosts": ["127.0.0.1"], "filename": filename,
                "size_bytes": len(body), "sha256": hashlib.sha256(body).hexdigest(),
            })
        manifest_data = {"schema_version": 1, "artifacts": artifacts, "sources": sources}
        if edit:
            edit(manifest_data)
        manifest = self.root / f"prereq_manifest_{len(list(self.root.glob('prereq_manifest_*')))}.json"
        manifest.write_text(json.dumps(manifest_data), encoding="utf-8")
        return manifest

    def test_bundle_stages_the_per_user_layout_with_a_full_inventory(self) -> None:
        manifest = self.bundle_manifest()
        dest = self.root / "release" / "prereqs"
        bundle = stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        self.assertEqual((dest / "python" / "python.exe").read_bytes(), b"synthetic python\n")
        self.assertEqual((dest / "msys64" / "ucrt64" / "bin" / "gcc.exe").read_bytes(), GCC)
        # A zip cannot carry links, so the package's cc.exe would be a second copy of gcc.exe (#5987).
        self.assertFalse(os.path.lexists(dest / "msys64" / "ucrt64" / "bin" / "cc.exe"))
        self.assertFalse((dest / ".staging").exists())
        self.assertFalse((dest / "downloads").exists())
        lines = (dest / "bundle-inventory.txt").read_text(encoding="utf-8").splitlines()
        listed = {}
        for line in lines:
            digest, size_text, relative = line.split(" ", 2)
            listed[relative] = (digest, int(size_text))
        self.assertEqual(sorted(listed), [
            *sorted(f"msys64/{name}" for name in (*REQUIRED_TOOLS, "ucrt64/share/licenses/gcc/COPYING")),
            "notices/SOURCES.txt",
            "notices/cpython-embed-amd64/LICENSE.txt",
            "notices/mingw-w64-ucrt-x86_64-gcc/ucrt64/share/licenses/gcc/COPYING",
            "python/LICENSE.txt", "python/python.exe",
        ])
        for relative, (digest, size) in listed.items():
            file_bytes = (dest / relative).read_bytes()
            self.assertEqual((hashlib.sha256(file_bytes).hexdigest(), len(file_bytes)), (digest, size), relative)
        record = json.loads((dest / "installed.json").read_text(encoding="utf-8"))
        self.assertEqual(record["bundle"], bundle)
        self.assertEqual(bundle["file_count"], len(lines))
        self.assertEqual(bundle["unpacked_bytes"], sum(size for _, size in listed.values()))
        self.assertEqual(bundle["manifest_sha256"], hashlib.sha256(manifest.read_bytes()).hexdigest())
        self.assertEqual(record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["notices"],
                         ["notices/mingw-w64-ucrt-x86_64-gcc/ucrt64/share/licenses/gcc/COPYING"])
        self.assertEqual(record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["archive"], "gcc.pkg.tar.gz")
        # The bundle's sizes are in its inventory; the per-user record's are not copied in (#5224).
        self.assertFalse(any("file_sizes" in entry for entry in record["installed"].values()))
        # Nothing in the records names the packaging machine's folders.
        for name in ("installed.json", "bundle-inventory.txt"):
            text = (dest / name).read_text(encoding="utf-8")
            self.assertNotIn(self.root.as_posix(), text)
            self.assertNotIn(str(self.root), text)
        self.assertEqual(verify_bundle(manifest, dest), bundle)

    def test_bundle_restages_from_the_verified_cache_without_network(self) -> None:
        manifest = self.bundle_manifest()
        stage_bundle(manifest, self.root / "first", self.root / "cache", allow_http=True)
        requests = _PayloadHandler.requests
        self.server.shutdown()
        bundle = stage_bundle(manifest, self.root / "second", self.root / "cache", allow_http=True)
        self.assertEqual(_PayloadHandler.requests, requests)
        self.assertEqual(verify_bundle(manifest, self.root / "second"), bundle)

    def test_bundle_verification_refuses_changed_trees(self) -> None:
        manifest = self.bundle_manifest()
        cache = self.root / "cache"

        def fresh(name: str) -> Path:
            dest = self.root / name
            stage_bundle(manifest, dest, cache, allow_http=True)
            return dest

        dest = fresh("same-size")
        gcc = dest / "msys64" / "ucrt64" / "bin" / "gcc.exe"
        gcc.write_bytes(b"tampered gcc\n\n")
        self.assertEqual(len(gcc.read_bytes()), len(b"synthetic gcc\n"))
        with self.assertRaisesRegex(PrerequisiteFetchError, "gcc.exe does not match its recorded size and SHA-256"):
            verify_bundle(manifest, dest)
        dest = fresh("missing")
        (dest / "python" / "python.exe").unlink()
        with self.assertRaisesRegex(PrerequisiteFetchError, "python/python.exe is missing"):
            verify_bundle(manifest, dest)
        dest = fresh("licence")
        record = json.loads((dest / "installed.json").read_bytes())
        notice = record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["notices"][0]
        record["bundle"]["file_count"] -= 1
        record["bundle"]["unpacked_bytes"] -= (dest / notice).stat().st_size
        (dest / notice).unlink()
        inventory = dest / "bundle-inventory.txt"
        inventory.write_bytes(b"".join(line for line in inventory.read_bytes().splitlines(True)
                                       if not line.rstrip().endswith(notice.encode())))
        (dest / "installed.json").write_text(json.dumps(record), encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_INVALID: .*notices"):
            verify_bundle(manifest, dest)
        dest = fresh("unlisted")
        (dest / "msys64" / "ucrt64" / "bin" / "extra.exe").write_bytes(b"x")
        with self.assertRaisesRegex(PrerequisiteFetchError, "extra.exe is not in the file inventory"):
            verify_bundle(manifest, dest)
        dest = fresh("record")
        record = json.loads((dest / "installed.json").read_text(encoding="utf-8"))
        record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["version"] = "0.9-test"
        (dest / "installed.json").write_text(json.dumps(record), encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError,
                                    "mingw-w64-ucrt-x86_64-gcc differs from the pinned manifest"):
            verify_bundle(manifest, dest)
        other_manifest = self.root / "other_manifest.json"
        other_manifest.write_bytes(manifest.read_bytes() + b"\n")
        with self.assertRaisesRegex(PrerequisiteFetchError, "staged from a different manifest"):
            verify_bundle(other_manifest, fresh("manifest"))
        dest = fresh("escape")
        with (dest / "bundle-inventory.txt").open("a", encoding="utf-8", newline="\n") as stream:
            stream.write(f"{'0' * 64} 1 msys64/../../outside.txt\n")
        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_PATH_REJECTED"):
            verify_bundle(manifest, dest)

    def test_bundle_verification_refuses_a_symlinked_directory(self) -> None:
        manifest = self.bundle_manifest()
        dest = self.root / "directory-link"
        stage_bundle(manifest, dest, self.root / "directory-link-cache", allow_http=True)
        bundle_bin = dest / "msys64" / "ucrt64" / "bin"
        outside_bin = self.root / "outside-bundle-bin"
        shutil.copytree(bundle_bin, outside_bin)
        (outside_bin / "unlisted.synthetic").write_bytes(b"unlisted synthetic file\n")
        shutil.rmtree(bundle_bin)
        try:
            bundle_bin.symlink_to(outside_bin, target_is_directory=True)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"directory symlink creation is unavailable: {type(exc).__name__}")

        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_INVALID: symlinked path"):
            verify_bundle(manifest, dest)

    def test_bundle_refuses_unsafe_destinations_and_incomplete_toolchains(self) -> None:
        manifest = self.bundle_manifest()
        occupied = self.root / "occupied"
        occupied.mkdir()
        (occupied / "old.txt").write_text("x", encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_DESTINATION_NOT_EMPTY"):
            stage_bundle(manifest, occupied, self.root / "cache", allow_http=True)
        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_CACHE_REJECTED"):
            stage_bundle(manifest, self.root / "dest", self.root / "dest" / "cache", allow_http=True)
        with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_ROOT_REJECTED"):
            stage_bundle(manifest, REPOSITORY_ROOT_FOR_TESTS / "build" / "prereqs-test",
                         self.root / "cache", allow_http=True)
        self.assertFalse((REPOSITORY_ROOT_FOR_TESTS / "build" / "prereqs-test").exists())
        for number, tool in enumerate(REQUIRED_TOOLS):
            with self.subTest(tool=tool):
                without = self.bundle_manifest(msys_members={k: v for k, v in REQUIRED_TOOLS.items() if k != tool})
                with self.assertRaisesRegex(PrerequisiteFetchError,
                                            f"BUNDLE_INCOMPLETE: .*/{re.escape(tool.rpartition('/')[2])}"):
                    stage_bundle(without, self.root / f"incomplete-{number}", self.root / f"cache-{number}",
                                 allow_http=True)

    def test_bundle_command_line_reports_json_and_refuses_a_missing_cache(self) -> None:
        manifest = self.bundle_manifest()
        dest = self.root / "cli"
        bundle = stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        out = io.StringIO()
        with patch("sys.stdout", out):
            self.assertEqual(fetcher_main(["--manifest", str(manifest), "--verify-bundle", str(dest)]), 0)
        self.assertEqual(json.loads(out.getvalue()), {"event": "bundle-verified", **bundle})
        out = io.StringIO()
        with patch("sys.stdout", out):
            self.assertEqual(fetcher_main(["--manifest", str(manifest), "--bundle-dest", str(self.root / "x")]), 2)
        self.assertEqual(json.loads(out.getvalue())["code"], "BUNDLE_CACHE_REJECTED")

    def test_bundle_carries_what_a_build_uses_and_every_licence_file(self) -> None:
        # #5987, #5997: of the pinned packages a bundle carries the programs a game build runs, each once, what
        # they load, and what the build includes and links. #1285: the GFDL manuals stay out, and a licence that a
        # package keeps only in share/doc (MSYS2 mpfr's COPYING.LESSER) still reaches notices/.
        gcc = "ucrt64/lib/gcc/x86_64-w64-mingw32/1.0"
        carried = {
            **REQUIRED_TOOLS,
            # gcc loads one DLL, which loads the next; Windows brings its own.
            "ucrt64/bin/gcc.exe": synthetic_pe("LIBGCC_S_SEH-1.dll", "KERNEL32.dll"),
            "ucrt64/bin/libgcc_s_seh-1.dll": synthetic_pe("libwinpthread-1.dll"),
            "ucrt64/bin/libwinpthread-1.dll": synthetic_pe(),
            # The runtime includes <stdio.h>, <windows.h> and <vulkan/vulkan.h>; they include the rest, in any #if
            # branch and letter case, from the compiler's own folder, and beside themselves.
            "ucrt64/include/stdio.h": b"#include <CoreCrt.h>\n#if 0\n #  include_next <stdarg.h>\n#endif\n",
            "ucrt64/include/corecrt.h": b"/* C */\n", f"{gcc}/include/stdarg.h": b"/* compiler */\n",
            "ucrt64/include/Windows.h": b"/* Win32 */\n",
            "ucrt64/include/vulkan/vulkan.h": b'#include "vk_platform.h"\n',
            "ucrt64/include/vulkan/vk_platform.h": b"/* Vulkan */\n",
            # An Android build takes SDL3's headers whole.
            "ucrt64/include/SDL3/SDL_not_included.h": b"/* SDL3 */\n",
            "ucrt64/share/licenses/gcc/COPYING": b"GPL text\n",
        }
        left_out = {
            # Second names, and binutils' second folder.
            "ucrt64/bin/x86_64-w64-mingw32-gcc.exe": GCC, "ucrt64/bin/ld.exe": b"linker\n",
            "ucrt64/bin/ar.exe": b"archiver\n", "ucrt64/x86_64-w64-mingw32/bin/objdump.exe": b"objdump\n",
            "ucrt64/x86_64-w64-mingw32/bin/ld.bfd.exe": b"linker\n",
            # The C++ compiler and link-time optimisation.
            "ucrt64/bin/g++.exe": b"C++\n", f"{gcc}/cc1plus.exe": b"C++\n", f"{gcc}/lto1.exe": b"LTO\n",
            f"{gcc}/libstdc++.a": b"!<arch>\n", "ucrt64/include/c++/1.0/vector": b"// C++\n",
            "ucrt64/lib/bfd-plugins/liblto_plugin.dll": b"plugin\n",
            # Import libraries, headers and DLLs that no build links, includes or loads.
            "ucrt64/lib/libcomdlg32.a": b"!<arch>\n", "ucrt64/lib/libSDL3.a": b"!<arch>\n",
            "ucrt64/lib/dllcrt2.o": b"start\n", "ucrt64/include/glib-2.0/glib.h": b"/* GLib */\n",
            "ucrt64/include/mshtml.h": b"/* Win32 */\n", f"{gcc}/include/quadmath.h": b"/* compiler */\n",
            "ucrt64/bin/libgomp-1.dll": synthetic_pe("libgcc_s_seh-1.dll"), "ucrt64/bin/sub/other.dll": b"library\n",
            # The libraries' own programs and data.
            "ucrt64/bin/license-check.exe": b"tool\n", "ucrt64/bin/glib-mkenums.py": b"tool\n",
            "ucrt64/lib/pkgconfig/sdl3.pc": b"Name: SDL3\n", "ucrt64/share/gcc-1.0/python/libstdcxx.py": b"printers\n",
            "ucrt64/share/locale/de/LC_MESSAGES/gcc.mo": b"Deutsch\n",
            # Manuals.
            "ucrt64/share/doc/mpfr/COPYING.LESSER": b"LGPL-3.0 text\n",
            "ucrt64/share/doc/mpfr/COPYINGS": b"not a licence\n",  # the name rule takes only a dotted suffix
            "ucrt64/share/info/gcc.info": b"GFDL manual\n", "ucrt64/share/man/man1/gcc.1": b".TH GCC 1\n",
        }
        manifest = self.bundle_manifest(msys_members={**carried, **left_out})
        dest = self.root / "used"
        bundle = stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        msys = dest / "msys64"
        self.assertEqual(sorted(path.relative_to(msys).as_posix() for path in msys.rglob("*") if path.is_file()),
                         sorted(carried))
        self.assertFalse([path for path in msys.rglob("*") if path.is_dir() and not any(path.iterdir())])
        notices = dest / "notices" / "mingw-w64-ucrt-x86_64-gcc"
        self.assertEqual(sorted(path.relative_to(notices).as_posix() for path in notices.rglob("*") if path.is_file()),
                         ["ucrt64/share/doc/mpfr/COPYING.LESSER", "ucrt64/share/licenses/gcc/COPYING"])
        self.assertEqual((notices / "ucrt64/share/doc/mpfr/COPYING.LESSER").read_bytes(), b"LGPL-3.0 text\n")
        # cc.exe, the package's link to gcc.exe, is the one more.
        self.assertEqual(bundle["left_out"], {
            "file_count": len(left_out) + 1,
            "bytes": sum(map(len, left_out.values())) + len(carried["ucrt64/bin/gcc.exe"])})
        self.assertEqual(verify_bundle(manifest, dest), bundle)
        # tools/package_notices.py reads a DLL's package version from the records (#3450): exactly the DLLs left.
        record = json.loads((dest / "installed.json").read_text(encoding="utf-8"))
        dlls = record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["package"]["dlls"]
        self.assertEqual(sorted(dlls), sorted(name for name in carried if name.endswith(".dll")))
        # A finished tree that holds such a file again, or a DLL no record names, is refused by name.
        inventory = (dest / "bundle-inventory.txt").read_text(encoding="utf-8")
        for name in ("ucrt64/share/info/gcc.info", "ucrt64/bin/g++.exe", "ucrt64/lib/libcomdlg32.a",
                     "ucrt64/include/glib-2.0/glib.h", "ucrt64/bin/libgomp-1.dll", "ucrt64/include/c++/1.0/vector"):
            with self.subTest(name=name):
                added = msys / name
                added.parent.mkdir(parents=True, exist_ok=True)
                added.write_bytes(left_out[name])
                digest = hashlib.sha256(left_out[name]).hexdigest()
                (dest / "bundle-inventory.txt").write_text(
                    f"{inventory}{digest} {len(left_out[name])} msys64/{name}\n", encoding="utf-8", newline="\n")
                record["bundle"] = {**bundle, "file_count": bundle["file_count"] + 1,
                                    "unpacked_bytes": bundle["unpacked_bytes"] + len(left_out[name])}
                (dest / "installed.json").write_text(json.dumps(record), encoding="utf-8")
                with self.assertRaisesRegex(PrerequisiteFetchError,
                                            f"BUNDLE_INVALID: msys64/{re.escape(name)} is not a file the bundle ships"):
                    verify_bundle(manifest, dest)
                added.unlink()
        (dest / "bundle-inventory.txt").write_text(inventory, encoding="utf-8", newline="\n")
        del dlls["ucrt64/bin/libwinpthread-1.dll"]
        record["bundle"] = bundle
        (dest / "installed.json").write_text(json.dumps(record), encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_INVALID: no package record names "
                                                            "msys64/ucrt64/bin/libwinpthread-1.dll"):
            verify_bundle(manifest, dest)

    def test_a_finished_bundle_without_a_file_a_build_needs_is_refused(self) -> None:
        # Its inventory and its record agree with it, so only the list of needed files can tell (#5987).
        for number, name in enumerate(REQUIRED_TOOLS):
            with self.subTest(name=name):
                manifest = self.bundle_manifest(msys_members={k: v for k, v in REQUIRED_TOOLS.items() if k != name})
                dest = self.root / f"finished-{number}"
                stage_bundle(manifest, dest, self.root / f"cache-{number}", allow_http=True, required_files=())
                with self.assertRaisesRegex(PrerequisiteFetchError, "BUNDLE_INCOMPLETE: the bundle does not hold "
                                                                    f".*/{re.escape(name.rpartition('/')[2])}"):
                    verify_bundle(manifest, dest)

    def test_a_program_or_header_whose_needs_cannot_be_read_is_refused(self) -> None:
        # Guessing here would leave out a file and stop every game build (#5997).
        for name, data, reason in (
            ("ucrt64/bin/objdump.exe", synthetic_pe("libwinpthread-1.dll"), "BUNDLE_INCOMPLETE: .*libwinpthread"),
            ("ucrt64/bin/gcc.exe", b"not a program\n", "BUNDLE_PROGRAM_UNREADABLE: .*gcc.exe"),
            ("ucrt64/include/stdio.h", b"#include NK_HEADER\n",
             "BUNDLE_HEADER_UNKNOWN: msys64/ucrt64/include/stdio.h includes the file NK_HEADER names"),
        ):
            with self.subTest(name=name), self.assertRaisesRegex(PrerequisiteFetchError, reason):
                stage_bundle(self.bundle_manifest(msys_members={**REQUIRED_TOOLS, name: data}),
                             self.root / Path(name).stem, self.root / f"cache-{Path(name).stem}", allow_http=True)

    def test_bundle_notices_name_the_pinned_source_of_every_artifact(self) -> None:
        manifest = self.bundle_manifest()
        dest = self.root / "named"
        bundle = stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        notice = (dest / "notices" / "SOURCES.txt").read_text(encoding="utf-8")
        data = json.loads(manifest.read_text(encoding="utf-8"))
        self.assertIn(f"Manifest SHA-256: {hashlib.sha256(manifest.read_bytes()).hexdigest()}", notice)
        for source in data["sources"]:
            self.assertIn(f"\n{source['filename']}\n  SHA-256: {source['sha256']}\n"
                          f"  Size: {source['size_bytes']} bytes\n", notice)
        self.assertIn("  Source of: cpython-embed-amd64 1.0-test (GPL-3.0-or-later)", notice)
        self.assertIn("  Source of: mingw-w64-ucrt-x86_64-gcc 1.0-test (GPL-3.0-or-later)", notice)
        # A forged notice with a consistent inventory and record is still refused.
        forged = notice.replace("Python-1.0-test.tar.xz", "Python-0.9-test.tar.xz").encode("utf-8")
        (dest / "notices" / "SOURCES.txt").write_bytes(forged)
        lines = (dest / "bundle-inventory.txt").read_text(encoding="utf-8").splitlines()
        lines = [f"{hashlib.sha256(forged).hexdigest()} {len(forged)} notices/SOURCES.txt"
                 if line.endswith(" notices/SOURCES.txt") else line for line in lines]
        (dest / "bundle-inventory.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        record = json.loads((dest / "installed.json").read_text(encoding="utf-8"))
        record["bundle"]["unpacked_bytes"] = bundle["unpacked_bytes"] + len(forged) - len(notice.encode("utf-8"))
        (dest / "installed.json").write_text(json.dumps(record), encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError, "notices/SOURCES.txt does not name the pinned sources"):
            verify_bundle(manifest, dest)

    def test_bundle_and_sources_refuse_artifacts_without_a_matching_source_pin(self) -> None:
        def drop_sources(data: dict) -> None:
            del data["sources"]

        def unnamed(data: dict) -> None:
            del data["artifacts"][1]["source"]

        def bumped(data: dict) -> None:
            data["artifacts"][1]["version"] = "1.1-test"

        def unused(data: dict) -> None:
            data["sources"].append({**data["sources"][1], "id": "mingw-w64-extra", "filename": "extra.src.tar.zst"})

        def duplicate(data: dict) -> None:
            data["sources"][1]["filename"] = data["sources"][0]["filename"]

        for edit, message in (
            (drop_sources, "SOURCE_UNPINNED: the manifest lists no pinned sources"),
            (unnamed, "SOURCE_UNPINNED: mingw-w64-ucrt-x86_64-gcc names no pinned source"),
            (bumped, "SOURCE_VERSION_MISMATCH: mingw-w64-ucrt-x86_64-gcc 1.1-test names source mingw-w64-gcc 1.0-test"),
            (unused, "source mingw-w64-extra is not named by any bundled artifact"),
            (duplicate, "source mingw-w64-gcc is listed twice"),
        ):
            with self.subTest(case=edit.__name__):
                manifest = self.bundle_manifest(edit=edit)
                requests = _PayloadHandler.requests
                dest = self.root / f"refused-{edit.__name__}"
                with self.assertRaisesRegex(PrerequisiteFetchError, message):
                    stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
                with self.assertRaisesRegex(PrerequisiteFetchError, message):
                    stage_sources(manifest, self.root / f"{edit.__name__}.zip", self.root / "cache", allow_http=True)
                # Refused before any download or any output.
                self.assertEqual(_PayloadHandler.requests, requests)
                self.assertFalse(dest.exists())
                self.assertFalse((self.root / f"{edit.__name__}.zip").exists())

    def test_source_archive_holds_exactly_the_pinned_sources(self) -> None:
        manifest = self.bundle_manifest()
        data = json.loads(manifest.read_text(encoding="utf-8"))
        archive_path = self.root / "release" / "nakagawa-recomp-1.0-prerequisite-sources.zip"
        result = stage_sources(manifest, archive_path, self.root / "cache", allow_http=True)
        with zipfile.ZipFile(archive_path) as archive:
            names = archive.namelist()
            self.assertEqual(names, [
                "nakagawa-recomp-1.0-prerequisite-sources/SOURCES.txt",
                "nakagawa-recomp-1.0-prerequisite-sources/Python-1.0-test.tar.xz",
                "nakagawa-recomp-1.0-prerequisite-sources/mingw-w64-gcc-1.0-test.src.tar.zst",
            ])
            for source in data["sources"]:
                body = archive.read(f"nakagawa-recomp-1.0-prerequisite-sources/{source['filename']}")
                self.assertEqual(body, _PayloadHandler.payloads[f"/sources/{source['filename']}"])
            notice = archive.read("nakagawa-recomp-1.0-prerequisite-sources/SOURCES.txt")
            self.assertTrue(all(info.compress_type == zipfile.ZIP_STORED for info in archive.infolist()))
        self.assertFalse(archive_path.with_name(archive_path.name + ".part").exists())
        # The same notice ships in the bundle's notices/.
        stage_bundle(manifest, self.root / "bundle", self.root / "cache", allow_http=True)
        self.assertEqual(notice, (self.root / "bundle" / "notices" / "SOURCES.txt").read_bytes())
        self.assertEqual(result, {
            "schema_version": 1,
            "manifest_sha256": hashlib.sha256(manifest.read_bytes()).hexdigest(),
            "source_count": 2,
            "source_bytes": sum(source["size_bytes"] for source in data["sources"]),
            "archive_bytes": archive_path.stat().st_size,
            "archive_sha256": hashlib.sha256(archive_path.read_bytes()).hexdigest(),
        })
        # A second staging reuses the verified cache, makes no request, and writes the same bytes.
        requests = _PayloadHandler.requests
        self.server.shutdown()
        again = stage_sources(manifest, self.root / "again" / archive_path.name, self.root / "cache", allow_http=True)
        self.assertEqual(_PayloadHandler.requests, requests)
        self.assertEqual(again["archive_sha256"], result["archive_sha256"])
        self.assertEqual(verify_source_archive(manifest, archive_path), result)

    def test_mingw_sources_share_compression_but_keep_each_package(self) -> None:
        # #5994, maintainer decision of 28 December. Only the Git pack repeats.
        shared = hashlib.shake_256(b"synthetic Git pack").digest(128 * 1024)
        packages = {f"mingw-w64-{part}": (f"{part}.src.tar.zst", part.encode() + shared + b"COPYING")
                    for part in ("crt", "headers", "winpthreads")}

        def add_artifacts(data: dict) -> None:
            for name in packages:
                data["artifacts"].append({**data["artifacts"][1], "id": name, "source": name})

        manifest = self.bundle_manifest(extra_sources=packages, edit=add_artifacts)
        path = self.root / "sources.zip"
        result = stage_sources(manifest, path, self.root / "cache", allow_http=True)
        self.assertEqual(result["source_count"], 5)
        self.assertLess(result["archive_bytes"], 2 * len(shared))
        with zipfile.ZipFile(path) as archive:
            files = {name: archive.read(name) for name in archive.namelist()}
        packed = files.pop("sources/mingw-w64.tar.xz")
        notice = files["sources/SOURCES.txt"].decode()
        members = dict(packages.values())
        with tarfile.open(fileobj=io.BytesIO(packed), mode="r:xz") as inner:
            self.assertEqual(inner.getnames(), list(members))
            for filename, body in members.items():
                self.assertIn(f"{filename}\n  In: mingw-w64.tar.xz\n", notice)
                stream = inner.extractfile(filename)
                if stream is None:
                    self.fail(filename)
                self.assertEqual(stream.read(), body)
        again = stage_sources(manifest, self.root / "again" / path.name, self.root / "cache", allow_http=True)
        self.assertEqual(again, result)

        for case, replacement in (
            ("missing", self._tar({k: v for k, v in members.items() if k != "headers.src.tar.zst"}, "w:xz")),
            ("changed", self._tar({**members, "crt.src.tar.zst": b"CRT" + shared + b"COPYING"}, "w:xz")),
            ("extra", self._tar({**members, "extra": b"x"}, "w:xz")),
            ("truncated", packed[:-10]),
            ("appended", lzma.compress(lzma.decompress(packed) + b"x")),
        ):
            with self.subTest(case=case):
                with zipfile.ZipFile(path, "w") as archive:
                    for name, body in files.items():
                        archive.writestr(name, body)
                    archive.writestr("sources/mingw-w64.tar.xz", replacement)
                with self.assertRaisesRegex(PrerequisiteFetchError, "SOURCE_ARCHIVE_INVALID"):
                    verify_source_archive(manifest, path)

    def test_source_archive_refuses_unsafe_outputs_and_changed_archives(self) -> None:
        manifest = self.bundle_manifest()
        cache = self.root / "cache"
        archive_path = self.root / "sources.zip"
        result = stage_sources(manifest, archive_path, cache, allow_http=True)
        with self.assertRaisesRegex(PrerequisiteFetchError, "SOURCE_ARCHIVE_EXISTS"):
            stage_sources(manifest, archive_path, cache, allow_http=True)
        with self.assertRaisesRegex(PrerequisiteFetchError, "SOURCE_ARCHIVE_REJECTED"):
            stage_sources(manifest, self.root / "sources.tar", cache, allow_http=True)
        with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_ROOT_REJECTED"):
            stage_sources(manifest, REPOSITORY_ROOT_FOR_TESTS / "build" / "sources-test.zip", cache, allow_http=True)
        self.assertFalse((REPOSITORY_ROOT_FOR_TESTS / "build" / "sources-test.zip").exists())

        with zipfile.ZipFile(archive_path) as archive:
            members = {info.filename: archive.read(info) for info in archive.infolist()}

        def rewritten(name: str, entries: dict[str, bytes]) -> Path:
            path = self.root / name
            with zipfile.ZipFile(path, "w") as archive:
                for member, body in entries.items():
                    archive.writestr(member, body)
            return path

        gcc = "sources/mingw-w64-gcc-1.0-test.src.tar.zst"
        notice = "sources/SOURCES.txt"
        same_size = dict(members)
        same_size[gcc] = members[gcc].replace(b"gcc", b"GCC")
        self.assertEqual(len(same_size[gcc]), len(members[gcc]))
        missing = {name: body for name, body in members.items() if name != gcc}
        extra = {**members, "sources/README.txt": b"x"}
        nested = {**members, "sources/more/README.txt": b"x"}
        two_roots = {**members, "other/README.txt": b"x"}
        edited_notice = {**members, notice: members[notice] + b"\n"}
        for name, entries, message in (
            ("same-size.zip", same_size,
             "mingw-w64-gcc-1.0-test.src.tar.zst does not match its pinned size and SHA-256"),
            ("missing.zip", missing, "sources/mingw-w64-gcc-1.0-test.src.tar.zst is missing"),
            ("extra.zip", extra, "sources/README.txt is not a pinned source"),
            ("nested.zip", nested, "one folder"),
            ("two-roots.zip", two_roots, "one folder"),
            ("notice.zip", edited_notice, "SOURCES.txt does not match the manifest"),
        ):
            with self.subTest(case=name):
                with self.assertRaisesRegex(PrerequisiteFetchError, message):
                    verify_source_archive(manifest, rewritten(name, entries))
        self.assertEqual(verify_source_archive(manifest, rewritten("renamed.zip", members))["source_count"],
                         result["source_count"])
        (self.root / "not-a-zip.zip").write_bytes(b"not a zip")
        with self.assertRaisesRegex(PrerequisiteFetchError, "SOURCE_ARCHIVE_INVALID: the source archive is missing"):
            verify_source_archive(manifest, self.root / "not-a-zip.zip")

        # A source served with bytes other than its pin is never stored.
        def tampered(data: dict) -> None:
            data["sources"][0]["sha256"] = hashlib.sha256(b"other bytes").hexdigest()

        with self.assertRaisesRegex(PrerequisiteFetchError, "HASH_MISMATCH"):
            stage_sources(self.bundle_manifest(edit=tampered), self.root / "tampered.zip",
                          self.root / "cache-tampered", allow_http=True)
        self.assertFalse((self.root / "tampered.zip").exists())

    def test_source_archive_command_line_reports_json(self) -> None:
        manifest = self.bundle_manifest()
        archive_path = self.root / "cli-sources.zip"
        out = io.StringIO()
        with patch("sys.stdout", out):
            self.assertEqual(fetcher_main(["--manifest", str(manifest), "--source-archive", str(archive_path)]), 2)
        self.assertEqual(json.loads(out.getvalue())["event"], "sources-failed")
        self.assertEqual(json.loads(out.getvalue())["code"], "BUNDLE_CACHE_REJECTED")
        result = stage_sources(manifest, archive_path, self.root / "cache", allow_http=True)
        out = io.StringIO()
        with patch("sys.stdout", out):
            self.assertEqual(fetcher_main(["--manifest", str(manifest), "--verify-source-archive",
                                           str(archive_path)]), 0)
        self.assertEqual(json.loads(out.getvalue()), {"event": "sources-verified", **result})

    @staticmethod
    def _tar(members: dict[str, bytes], mode: Literal["w:gz", "w:xz"]) -> bytes:
        stream = io.BytesIO()
        with tarfile.open(fileobj=stream, mode=mode) as archive:
            for name, data in members.items():
                info = tarfile.TarInfo(name)
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))
        return stream.getvalue()

    def test_bundle_copies_pinned_licence_files_out_of_the_sources(self) -> None:
        # Release policy (#1285): a package whose binary carries no licence
        # file (MSYS2 cc-libs, gmp, isl, mpc, windows-default-manifest) gets the one
        # from its pinned source package, nested upstream tarball included.
        copying = b"GNU GENERAL PUBLIC LICENSE Version 3\n"
        pkgbuild = b"license=('custom:Public Domain')\n"
        upstream = self._tar({"gcc-1.0/COPYING3": copying, "gcc-1.0/gcc/main.c": b"int main;\n"}, "w:xz")
        package = self._tar({"mingw-w64-gcc/PKGBUILD": pkgbuild, "mingw-w64-gcc/gcc-1.0.tar.xz": upstream}, "w:gz")
        notices = [
            {"source": "mingw-w64-gcc", "member": "mingw-w64-gcc/gcc-1.0.tar.xz", "inner": "gcc-1.0/COPYING3",
             "size_bytes": len(copying), "sha256": hashlib.sha256(copying).hexdigest()},
            {"source": "mingw-w64-gcc", "member": "mingw-w64-gcc/PKGBUILD",
             "size_bytes": len(pkgbuild), "sha256": hashlib.sha256(pkgbuild).hexdigest()},
        ]

        def with_notices(entries: list[dict]) -> Callable[[dict], None]:
            def edit(data: dict) -> None:
                data["artifacts"][1]["source_notices"] = entries
            return edit

        manifest = self.bundle_manifest(source_bodies={"mingw-w64-gcc": package}, edit=with_notices(notices))
        dest = self.root / "notices"
        stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        copied = dest / "notices" / "mingw-w64-ucrt-x86_64-gcc" / "sources" / "mingw-w64-gcc"
        self.assertEqual((copied / "gcc-1.0" / "COPYING3").read_bytes(), copying)
        self.assertEqual((copied / "mingw-w64-gcc" / "PKGBUILD").read_bytes(), pkgbuild)
        record = json.loads((dest / "installed.json").read_text(encoding="utf-8"))
        self.assertEqual(record["installed"]["mingw-w64-ucrt-x86_64-gcc"]["notices"], [
            "notices/mingw-w64-ucrt-x86_64-gcc/sources/mingw-w64-gcc/gcc-1.0/COPYING3",
            "notices/mingw-w64-ucrt-x86_64-gcc/sources/mingw-w64-gcc/mingw-w64-gcc/PKGBUILD",
            "notices/mingw-w64-ucrt-x86_64-gcc/ucrt64/share/licenses/gcc/COPYING",
        ])
        verify_bundle(manifest, dest)
        # A swapped licence file is refused even with a consistent inventory and record.
        swapped = copied / "gcc-1.0" / "COPYING3"
        swapped.write_bytes(b"GNU GENERAL PUBLIC LICENSE Version 2\n")
        lines = [f"{hashlib.sha256(swapped.read_bytes()).hexdigest()} {swapped.stat().st_size} {line.split(' ', 2)[2]}"
                 if line.endswith("/gcc-1.0/COPYING3") else line
                 for line in (dest / "bundle-inventory.txt").read_text(encoding="utf-8").splitlines()]
        (dest / "bundle-inventory.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
        with self.assertRaisesRegex(PrerequisiteFetchError, "gcc-1.0/COPYING3 is not the pinned licence file"):
            verify_bundle(manifest, dest)
        for name, entries, message in (
            ("mismatch", [{**notices[0], "sha256": hashlib.sha256(b"other").hexdigest()}],
             "SOURCE_NOTICE_MISMATCH: gcc-1.0/COPYING3 in mingw-w64-gcc-1.0-test.src.tar.zst"),
            ("missing-inner", [{**notices[0], "inner": "gcc-1.0/COPYING.LIB"}],
             "SOURCE_NOTICE_MISSING: mingw-w64-gcc/gcc-1.0.tar.xz has no gcc-1.0/COPYING.LIB"),
            ("missing-member", [{**notices[1], "member": "mingw-w64-gcc/LICENSE"}],
             "SOURCE_NOTICE_MISSING: mingw-w64-gcc-1.0-test.src.tar.zst has no mingw-w64-gcc/LICENSE"),
            ("other-source", [{**notices[1], "source": "cpython"}], "has a malformed source notice"),
            ("escape", [{**notices[1], "member": "../PKGBUILD"}], "ARCHIVE_PATH_REJECTED"),
        ):
            with self.subTest(case=name):
                manifest = self.bundle_manifest(source_bodies={"mingw-w64-gcc": package}, edit=with_notices(entries))
                with self.assertRaisesRegex(PrerequisiteFetchError, message):
                    stage_bundle(manifest, self.root / f"refused-{name}", self.root / "cache", allow_http=True)

    def test_bundled_runtime_libraries_are_accounted_for(self) -> None:
        # Release policy (#1285): the libraries built into the CPython
        # runtime ship their own source releases; a library without a public source
        # (the Microsoft C runtime) ships its redistribution terms; and a library that
        # neither accounts for is refused, so a CPython update cannot add one silently.
        terms = "Additional Conditions for this Windows binary build"
        runtime = {
            "python.exe": b"synthetic python\n",
            "python3.dll": b"synthetic stable ABI\n",
            "libfoo.dll": b"synthetic bundled library\n",
            "vcruntime140.dll": b"synthetic C runtime\n",
            "LICENSE.txt": f"Python license text\n\n{terms}\n----\n".encode(),
        }

        def bundled(**changes: object) -> Callable[[dict], None]:
            def edit(data: dict) -> None:
                cpython = data["artifacts"][0]
                cpython["bundled_sources"] = ["foo"]
                cpython["libraries_from_source"] = ["python3.dll"]
                cpython["no_source"] = {"files": ["vcruntime140.dll"], "notice": "LICENSE.txt", "terms": terms}
                foo = next(source for source in data["sources"] if source["id"] == "foo")
                foo.update({"version": "2.0", "license": "MIT", "provides": ["libfoo.dll"],
                            "artifact_version": "1.0-test"})
                for key, value in changes.items():
                    target = foo if key in {"provides", "artifact_version"} else cpython
                    if value is None:
                        del target[key]
                    else:
                        target[key] = value
            return edit

        extra = {"foo": ("foo-2.0.tar.gz", b"synthetic foo source release\n")}
        manifest = self.bundle_manifest(python_members=runtime, extra_sources=extra, edit=bundled())
        dest = self.root / "runtime"
        stage_bundle(manifest, dest, self.root / "cache", allow_http=True)
        notice = (dest / "notices" / "SOURCES.txt").read_text(encoding="utf-8")
        self.assertIn("\nfoo-2.0.tar.gz\n", notice)
        self.assertIn("  Bundled in: cpython-embed-amd64 1.0-test as libfoo.dll (MIT)\n", notice)
        self.assertIn("No public source: vcruntime140.dll in cpython-embed-amd64 1.0-test\n"
                      f"  Redistributed under: notices/cpython-embed-amd64/LICENSE.txt, section \"{terms}\"\n", notice)
        archive = self.root / "runtime-sources.zip"
        stage_sources(manifest, archive, self.root / "cache", allow_http=True)
        with zipfile.ZipFile(archive) as package:
            self.assertIn("runtime-sources/foo-2.0.tar.gz", package.namelist())
        verify_bundle(manifest, dest)
        for name, members, edit, message in (
            ("unaccounted", {**runtime, "libbar.dll": b"x"}, bundled(),
             "BUNDLE_SOURCE_UNACCOUNTED: cpython-embed-amd64 ships libbar.dll"),
            ("drift", runtime, bundled(provides=["libfoo.dll", "libgone.dll"]),
             "BUNDLE_SOURCE_DRIFT: cpython-embed-amd64 does not ship libgone.dll, which source foo provides"),
            ("no-terms", {**runtime, "LICENSE.txt": b"Python license text\n"}, bundled(),
             "BUNDLE_NOTICE_MISSING: notices/cpython-embed-amd64/LICENSE.txt"),
            ("stale", runtime, bundled(artifact_version="0.9-test"),
             "SOURCE_VERSION_MISMATCH: foo was checked against cpython-embed-amd64 0.9-test, not 1.0-test"),
            ("own-unnamed", runtime, bundled(libraries_from_source=None),
             "cpython-embed-amd64 must name the libraries built from its source"),
            ("no-provides", runtime, bundled(provides=[]), "source foo must name the files it provides"),
        ):
            with self.subTest(case=name):
                manifest = self.bundle_manifest(python_members=members, extra_sources=extra, edit=edit)
                with self.assertRaisesRegex(PrerequisiteFetchError, message):
                    stage_bundle(manifest, self.root / f"refused-{name}", self.root / f"cache-{name}", allow_http=True)

    def test_offline_failure_names_network_boundary(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.server_thread.join(timeout=5)
        # The probe stays bound, never listening, for the whole download: the connection is
        # refused, and no other process can take the port and answer in the meantime.
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            unused_port = probe.getsockname()[1]
            item = self.item()
            item["url"] = f"http://127.0.0.1:{unused_port}/payload"
            with self.assertRaisesRegex(PrerequisiteFetchError, "OFFLINE_OR_NETWORK_ERROR"):
                download_verified_item(item, self.root / "payload.zip", retries=2, allow_http=True)

    def test_font_closure_packages_are_pinned_in_the_manifest(self) -> None:
        """The readable-font DLL closure must ship on the prerequisite route (#421).

        The 17-DLL closure of SDL3.dll/SDL3_ttf.dll maps (mechanically, via
        pacman -Qo) to twelve MSYS2 UCRT64 packages; the nine that the manifest
        did not yet pin must be pinned like every other artifact: official
        repository database %SHA256SUM%, exact size, HTTPS host allow-list.
        """
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        artifacts = {item["id"]: item for item in manifest["artifacts"]}
        expected = {
            "mingw-w64-ucrt-x86_64-brotli",
            "mingw-w64-ucrt-x86_64-bzip2",
            "mingw-w64-ucrt-x86_64-freetype",
            "mingw-w64-ucrt-x86_64-glib2",
            "mingw-w64-ucrt-x86_64-graphite2",
            "mingw-w64-ucrt-x86_64-harfbuzz",
            "mingw-w64-ucrt-x86_64-libpng",
            "mingw-w64-ucrt-x86_64-pcre2",
            "mingw-w64-ucrt-x86_64-sdl3-ttf",
        }
        self.assertTrue(
            expected <= set(artifacts),
            f"missing pinned font-closure packages: {sorted(expected - set(artifacts))}",
        )
        for package in sorted(expected):
            with self.subTest(package=package):
                item = artifacts[package]
                self.assertEqual(item["allowed_hosts"], ["repo.msys2.org"])
                self.assertTrue(item["url"].startswith("https://repo.msys2.org/mingw/ucrt64/"))
                self.assertEqual(item["filename"], f"{package}-{item['version']}-any.pkg.tar.zst")
                self.assertTrue(item["url"].endswith(item["filename"]))
                digest = item["sha256"]
                self.assertEqual(len(digest), 64)
                self.assertTrue(all(ch in "0123456789abcdef" for ch in digest))
                self.assertIsInstance(item["size_bytes"], int)
                self.assertGreater(item["size_bytes"], 0)
                self.assertEqual(item["archive_format"], "tar.zst")
                self.assertEqual(item["install_subdir"], "msys64")
                self.assertEqual(item["status"], "ready")
                self.assertTrue(item["license"])
                self.assertTrue(item["license_metadata"])
                source = item["sha256_source"]
                self.assertEqual(source["url"],
                                 "https://repo.msys2.org/mingw/ucrt64/ucrt64.db")
                self.assertEqual(source["signature_url"],
                                 "https://repo.msys2.org/mingw/ucrt64/ucrt64.db.sig")
                self.assertIn("%SHA256SUM%", source["method"])
        declared_total = manifest["total_download_bytes"]
        self.assertEqual(
            declared_total,
            sum(item["size_bytes"] for item in manifest["artifacts"]),
            "total_download_bytes must match the pinned artifact sizes",
        )

    def test_glib_and_pcre2_package_dependencies_are_pinned(self) -> None:
        """The signed UCRT64 snapshot lists libffi for GLib and wineditline for PCRE2."""
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        artifacts = {item["id"] for item in manifest["artifacts"]}
        self.assertLessEqual({"mingw-w64-ucrt-x86_64-libffi", "mingw-w64-ucrt-x86_64-wineditline"}, artifacts)

    def test_every_pinned_license_is_a_resolved_spdx_expression(self) -> None:
        """No pinned prerequisite carries an unresolved licence (#1285).

        Each ``license`` is one single-line SPDX expression: identifiers joined
        by AND or OR, an optional WITH exception, and parentheses. NOASSERTION
        and NONE are refused. A LicenseRef- identifier has no SPDX licence-list
        text, so its artifact's ``notice_location`` must name the notice
        itself rather than only the generic licence directory.
        """
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        identifier = re.compile(r"(?:LicenseRef-[A-Za-z0-9.-]+|[A-Za-z0-9][A-Za-z0-9.+-]*)\Z")
        operators = {"AND", "OR", "WITH"}

        def parse(tokens: list[str], pos: int) -> int:
            pos = parse_term(tokens, pos)
            while pos < len(tokens) and tokens[pos] in {"AND", "OR"}:
                pos = parse_term(tokens, pos + 1)
            return pos

        def parse_term(tokens: list[str], pos: int) -> int:
            self.assertLess(pos, len(tokens), "expression ends where a licence is expected")
            if tokens[pos] == "(":
                pos = parse(tokens, pos + 1)
                self.assertLess(pos, len(tokens), "unbalanced parenthesis")
                self.assertEqual(tokens[pos], ")")
                return pos + 1
            pos = parse_id(tokens, pos)
            if pos < len(tokens) and tokens[pos] == "WITH":
                pos = parse_id(tokens, pos + 1)
            return pos

        def parse_id(tokens: list[str], pos: int) -> int:
            self.assertLess(pos, len(tokens), "expression ends where an identifier is expected")
            token = tokens[pos]
            self.assertNotIn(token, operators | {"(", ")", "NOASSERTION", "NONE"})
            self.assertRegex(token, identifier)
            return pos + 1

        for item in manifest["artifacts"]:
            with self.subTest(artifact=item["id"]):
                expression = item["license"]
                self.assertIsInstance(expression, str)
                self.assertEqual(expression, " ".join(expression.split()),
                                 "licence must be one line with single spaces")
                tokens = re.findall(r"\(|\)|[^\s()]+", expression)
                self.assertEqual(parse(tokens, 0), len(tokens),
                                 f"trailing tokens in {expression!r}")
                if any(token.startswith("LicenseRef-") for token in tokens):
                    notice = item.get("notice_location", "")
                    self.assertIsInstance(notice, str)
                    self.assertNotEqual(notice.strip(), "archive ucrt64/share/licenses/",
                                        "a LicenseRef- licence must name its notice")
                    self.assertTrue(notice.strip())

    def test_brotli_pin_includes_the_cve_2026_111497_fix(self) -> None:
        """The shipped Brotli decoder must be 1.2.1 or later (CVE-2026-111497).

        Brotli 1.0.3 to 1.2.0 can write out of bounds while decoding an
        attacker-controlled stream; the player stages libbrotlidec.dll from
        this pin (SDL3_ttf -> FreeType, WOFF2). A re-pin after the manifest's
        source snapshot records the date its database entry was read.
        """
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        item = next(item for item in manifest["artifacts"]
                    if item["id"] == "mingw-w64-ucrt-x86_64-brotli")
        upstream, _, pkgrel = item["version"].partition("-")
        self.assertTrue(pkgrel.isdigit(), item["version"])
        self.assertGreaterEqual(tuple(int(part) for part in upstream.split(".")), (1, 2, 1))
        retrieved = item["sha256_source"].get("retrieved_utc", manifest["source_snapshot_date"])
        self.assertRegex(retrieved, r"^\d{4}-\d{2}-\d{2}$")
        self.assertGreaterEqual(retrieved, manifest["source_snapshot_date"])

    def test_every_bundled_artifact_names_its_pinned_source(self) -> None:
        """The corresponding source of every bundled artifact is pinned (#1285).

        Release policy (#1285): the release ships the source of every bundled
        package, not only the copyleft ones, as one archive next to the zip. Each
        MSYS2 package names the MSYS2 source package of its pkgbase at the same
        version, pinned from the file whose detached package signature verified
        against the MSYS2 keyring; CPython names its python.org source release.
        """
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        sources = {source["id"]: source for source in _pinned_sources(manifest, allow_http=False)}
        self.assertEqual(manifest["total_source_bytes"],
                         sum(source["size_bytes"] for source in sources.values()))
        for item in manifest["artifacts"]:
            source = sources[item["source"]]
            with self.subTest(artifact=item["id"]):
                pin = source["sha256_source"]
                if item["id"] == "cpython-embed-amd64":
                    self.assertEqual(source["url"], f"https://www.python.org/ftp/python/{item['version']}/"
                                                    f"Python-{item['version']}.tar.xz")
                    self.assertEqual(pin["method"], "python.org release_file API sha256_sum")
                else:
                    self.assertTrue(item["id"].startswith("mingw-w64-ucrt-x86_64-"), item["id"])
                    self.assertTrue(source["id"].startswith("mingw-w64-"), source["id"])
                    self.assertEqual(source["url"], f"https://repo.msys2.org/mingw/sources/"
                                                    f"{source['id']}-{item['version']}.src.tar.zst")
                    self.assertEqual(pin["signature_url"], source["url"] + ".sig")
                    self.assertRegex(pin["signing_key_fingerprint"], r"^[0-9A-F]{40}$")
                self.assertTrue(source["url"].endswith("/" + source["filename"]))
                self.assertRegex(pin["retrieved_utc"], r"^\d{4}-\d{2}-\d{2}$")

    def test_runtime_libraries_and_missing_licence_files_are_pinned(self) -> None:
        """The CPython runtime's own libraries and the packages without licence files (#1285).

        Release policy (#1285): the source archive also carries the source
        inputs for the third-party libraries inside the CPython 3.15.3 embeddable
        runtime (CPython's PCbuild/get_externals.bat, checked against the shipped
        binaries), the Microsoft C runtime ships its redistribution terms instead, and
        the five MSYS2 packages whose binaries carry no licence file get theirs from
        their pinned source packages.
        """
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        sources = {source["id"]: source for source in _pinned_sources(manifest, allow_http=False)}
        artifacts = {item["id"]: item for item in manifest["artifacts"]}
        cpython = artifacts["cpython-embed-amd64"]
        self.assertEqual(cpython["version"], "3.15.3")
        # PCbuild/get_externals.bat and the release's Windows AMD64 embeddable SBOM.
        windows_build_pins = {
            "openssl": "3.5.10",
            "libffi": "3.4.4",
            "sqlite": "3.53.4.0",
            "bzip2": "1.0.8",
            "xz": "5.8.1.1",
            "zlib-ng": "2.2.5",
            "zstd": "1.6.0",
            "mpdecimal": "4.0.0",
            "tcl": "9.0.5.0",
        }
        self.assertEqual(set(cpython["bundled_sources"]), set(windows_build_pins))
        provided = {name for source_id in cpython["bundled_sources"] for name in sources[source_id]["provides"]}
        self.assertLessEqual({"libcrypto-3.dll", "libssl-3.dll", "libffi-8.dll", "sqlite3.dll", "libtommath.dll"},
                             provided)
        self.assertEqual(cpython["no_source"]["files"], ["vcruntime140.dll", "vcruntime140_1.dll"])
        noticed = {notice["source"] for notice in cpython["source_notices"]}
        self.assertIn(("cpython", "Python-3.15.3/Modules/expat/COPYING"),
                      {(notice["source"], notice["member"]) for notice in cpython["source_notices"]})
        for source_id in cpython["bundled_sources"]:
            with self.subTest(source=source_id):
                source = sources[source_id]
                self.assertEqual(source["artifact_version"], cpython["version"])
                self.assertEqual(source["version"], windows_build_pins[source_id])
                self.assertEqual(source["url"], "https://github.com/python/cpython-source-deps/archive/refs/tags/"
                                 f"{source_id}-{windows_build_pins[source_id]}.tar.gz")
                self.assertTrue(source["license"])
                self.assertTrue(source["sha256_source"]["method"])
                # Every bundled library's licence file ships in notices/; SQLite has none
                # (its source carries a public-domain blessing instead).
                self.assertEqual(source_id in noticed, source["license"] != "blessing")
        for name in ("cc-libs", "gmp", "isl", "mpc", "windows-default-manifest"):
            item = artifacts[f"mingw-w64-ucrt-x86_64-{name}"]
            with self.subTest(artifact=name):
                self.assertTrue(item["source_notices"])
                self.assertEqual({notice["source"] for notice in item["source_notices"]}, {item["source"]})
                self.assertIn("source_notices", item["notice_location"])

    def test_synthetic_installed_toolchain_resolves_the_font_closure(self) -> None:
        """The installer's extracted layout must resolve the closure (#421).

        The pinned prerequisites extract to
        <data>/prerequisites/msys64/ucrt64 with bin/ and share/licenses/;
        stage_runtime_dlls must find the DLL closure there without any MSYS2 on
        PATH. Fake DLLs and a fake import resolver keep this offline.
        """
        import package_notices
        import stage_runtime_dlls

        with patch.dict(os.environ, {
            "LOCALAPPDATA": str(self.root),
            "XDG_DATA_HOME": str(self.root),
        }):
            data_root = default_data_root()
        toolchain_root = data_root / "prerequisites" / "msys64" / "ucrt64"
        bin_dir = toolchain_root / "bin"
        (toolchain_root / "share" / "licenses" / "mingw-w64-ucrt-x86_64-sdl3-ttf").mkdir(parents=True)
        bin_dir.mkdir(parents=True)
        (bin_dir / "gcc.exe").write_bytes(b"source-owned synthetic test payload\n")
        closure = [
            "SDL3.dll", "SDL3_ttf.dll", "libbrotlicommon.dll", "libbrotlidec.dll",
            "libbz2-1.dll", "libfreetype-6.dll", "libgcc_s_seh-1.dll",
            "libglib-2.0-0.dll", "libgraphite2.dll", "libharfbuzz-0.dll",
            "libiconv-2.dll", "libintl-8.dll", "libpcre2-8-0.dll",
            "libpng16-16.dll", "libstdc++-6.dll", "libwinpthread-1.dll", "zlib1.dll",
        ]
        for name in closure:
            (bin_dir / name).write_bytes(b"source-owned synthetic test payload\n")

        def fake_imports(path: Path) -> list[str]:
            if path.name == "SDL3_ttf.dll":
                return [name for name in closure if name != "SDL3_ttf.dll"]
            return []

        with patch.dict(os.environ, {
            "LOCALAPPDATA": str(self.root),
            "XDG_DATA_HOME": str(self.root),
            "MINGW_PREFIX": "",
        }), patch.object(package_notices.shutil, "which", return_value=None):
            resolved_root = package_notices.resolve_toolchain_root()
            self.assertEqual(resolved_root, toolchain_root.resolve())
            search_dirs = stage_runtime_dlls.default_search_dirs()
            self.assertIn(bin_dir.resolve(), [d.resolve() for d in search_dirs])
            root_dll = stage_runtime_dlls.resolve_root_dll("SDL3_ttf.dll", "", search_dirs)
            resolved = stage_runtime_dlls.resolve_dll_closure(
                root_dll, search_dirs=search_dirs, imports_of=fake_imports
            )
        self.assertEqual(
            {path.name.lower() for path in resolved},
            {name.lower() for name in closure},
        )

    def test_manifest_has_no_firmware_or_font_download_hook(self) -> None:
        # The player never fetches PSP system software, firmware or system fonts:
        # those come only from the user's own device. The prerequisite manifest
        # therefore carries no font-source hook and names no firmware download.
        manifest_path = Path(__file__).resolve().parents[1] / "assets" / "prereq_manifest.json"
        text = manifest_path.read_text(encoding="utf-8")
        manifest = json.loads(text)
        self.assertNotIn("font_source_hooks", manifest)
        self.assertNotIn("system-software-update", text.lower())
        self.assertNotIn("firmware", text.lower())


REPO_ROOT = Path(__file__).resolve().parent.parent

# Offline by default (AGENTS.md section 5): the shipped player, runtime and
# their Python helpers reach the network only through these files. Both serve
# the consented, pinned prerequisite download; package_builder.c's WinHTTP
# transport also carries the user-started update check (see
# UPDATE_CHECK_HOSTS below). prereq_fetcher.py also serves the
# maintainer's release staging (--bundle-dest and --source-archive, #1285) from
# the same pinned hosts; the player never passes those options, and a release
# that carries prereqs/ makes no download at all. A new egress needs a
# maintainer decision, a "Network use" entry in docs/SETUP.md, and a line here.
# nk_adhoc_relay_client.c (#1139) implements opt-in plain-TCP ad hoc relay play,
# active only when the user enables Online play or Local play in Settings (both off by default).
# nk_adhoc_lan_host.c (#4085) is Local play's LAN host: it listens, on the one home-network
# address the user chose, only while Local play hosts a game (off by default), and never
# connects out. The Local play card alone may ask the subnet for rooms or answer
# a local request (UDP 27314/27315, NETWORK_LISTEN_ALLOWLIST below).
NETWORK_EGRESS_ALLOWLIST = frozenset({
    "src/core/nk_adhoc_lan_host.c",
    "src/core/nk_adhoc_relay_client.c",
    "src/player/package_builder.c",
    "tools/nk_core/prereq_fetcher.py",
})

# Opt-in ad hoc relay defaults (#1139): the shipped servers and plain-TCP ports documented in
# docs/SETUP.md ("Network use") and docs/ONLINE_FEATURES.md. The shipped servers are the hosts
# the maintainer chose in issue #1139 (decisions of 2026-11-06 and 2026-11-19): socom.cc and the
# four ArenaAnywhere relays, beside the field for the user's own server. Another shipped host
# needs its own maintainer decision in that issue first.
ADHOC_RELAY_DEFAULT_SERVER = "socom.cc"
ADHOC_RELAY_PRESETS = (
    "socom.cc",
    "relay.arenaanywhere.site",
    "relay-usa.arenaanywhere.site",
    "relay-sa.arenaanywhere.site",
    "relay-asia.arenaanywhere.site",
)
ADHOC_RELAY_PORTS = (27312, 27313)
# The Online play server picker (#1139; decision of 2026-11-19) also offers PPSSPP's public list
# of ad hoc servers. It is downloaded over HTTPS from this host only, and only while Online play
# is on (src/player/adhoc_servers.h). When the download is unavailable, the copy shipped in
# src/player/adhoc_servers.c is offered instead: the relay entries of PPSSPP's
# assets/adhoc-servers.json at 3bc60270, these hosts. The downloaded list may name any host
# (maintainer decision of 2026-11-20); no entry connects by itself: a server from either list is
# reached only after the user picks it and selects TURN ON on the card that names it;
# docs/SETUP.md lists the shipped copy's hosts.
ADHOC_LIST_HOST = "metadata.ppsspp.org"
ADHOC_LIST_URL = "https://metadata.ppsspp.org/adhoc-servers.json"
# How many people play (#5842): while Online play is on, by a card that says so, the player asks
# the selected server's status address, when it is one of these.
ADHOC_STATUS_URLS = (
    "https://www.socom.cc/status.xml",
    "https://po.mgn.pub/",
    "https://adhoc.eahub.eu/data.json",
    "https://relay-sa.arenaanywhere.site/data.json",
    "https://relay.arenaanywhere.site/data.json",
    "https://relay-asia.arenaanywhere.site/data.json",
    "https://adhoc.gamesnexus.ovh/data.json",
    "https://adhoc.cvn-play.top/data.json",
    "https://cat.wjg.jp/data.json",
    "https://status-brazil-01.sprawl-relay.link?format=aemu",
    "https://pspbrasil.duckdns.org/data.json",
    "https://132.226.189.224/data.json",
)
ADHOC_SHIPPED_LIST_HOSTS = (
    "socom.cc", "psp.mgn.pub", "eahub.eu", "psi-hate.com", "jpa36a7.glddns.com",
    "relay-sa.arenaanywhere.site", "relay.arenaanywhere.site", "relay-usa.arenaanywhere.site",
    "relay-asia.arenaanywhere.site", "sayaakanlawan.my.id", "adhoc.gamesnexus.ovh",
    "cvn-play.top", "ntarena.duckdns.org", "38.54.80.95", "cat.wjg.jp",
    "brazil-01.sprawl-relay.link", "pspbrasil.duckdns.org", "jeddah-relay.ddns.net",
    "140.245.237.12", "185.183.157.234", "psp.andexplaystream.online", "132.226.189.224",
)

# The only hosts the player's consented download reaches: the "Network use" table in
# docs/SETUP.md. Every artifact pin stays on them.
PREREQUISITE_HOSTS = frozenset({"www.python.org", "repo.msys2.org"})
# Maintainer-only release staging also fetches CPython's Windows build inputs from
# GitHub tag archives. docs/SETUP.md lists these hosts under "Network use".
RELEASE_SOURCE_HOSTS = frozenset({"github.com", "codeload.github.com"})

# Check for updates (AGENTS.md section 5): the player asks GitHub's Releases API
# for this repository only, then, on a second click, fetches that release's .sha256
# file, its .sha256.minisig signature and its Windows ZIP. These are its only hosts; docs/SETUP.md lists them under
# "Network use". src/player/update_check.h holds the same list.
UPDATE_CHECK_REPOSITORY = "Jstar269/nakagawa-recomp"
UPDATE_CHECK_HOSTS = frozenset({
    "api.github.com", "github.com", "release-assets.githubusercontent.com",
})
# RetroAchievements (#1316; owner decision 2026-11-06): opt-in and off by default, and it
# reaches the RetroAchievements servers only. The bridge (src/core/nk_achievements.c) holds no
# network code: it passes rc_client's requests to a caller's transport only for this host, and
# nk_achievements.h names it. Neither the bridge nor the vendored rcheevos may use a network API;
# the transport that carries them is the existing package_builder WinHTTP implementation.
ACHIEVEMENTS_HOST = "retroachievements.org"
# Its achievement badge pictures (owner decision 2026-11-20): GET only, from the one image host
# rcheevos' own badge URLs use (RETROACHIEVEMENTS_IMAGE_HOST in the vendored rc_api_common.c),
# once Achievements is on and the person is signed in.
ACHIEVEMENTS_BADGE_HOST = "media.retroachievements.org"
ACHIEVEMENTS_NO_NETWORK_PATHS = ("src/core/nk_achievements.c", "src/core/nk_achievements.h")
ACHIEVEMENTS_VENDORED_TREE = "third_party/rcheevos"
# Discord status (#2259; owner decision 2026-11-08): opt-in and off by default, and not an
# egress. The player writes the game's title, play mode and start time to the Discord app on
# this PC through its local named pipe (nk_platform_local_pipe_*), never a network API; the
# Discord app receives them. docs/SETUP.md "Network use" says so. These files may name only
# that pipe and must stay outside the allowlist above.
DISCORD_PRESENCE_PATHS = ("src/player/discord_presence.c", "src/player/discord_presence.h")
DISCORD_PIPE_PREFIX = "discord-ipc-"
# The native transport callers: the prerequisite bootstrap (in package_builder.c), the
# update check, opt-in RetroAchievements requests from main.c, opt-in cover art (#2632), opt-in
# Steam artwork (#2810), and
# the Online play server list (#1139) and About news (#4897). Another caller is a new egress
# and must name its documented host and opt-in.
COVER_ART_HOSTS = frozenset({"thumbnails.libretro.com"})
NATIVE_TRANSPORT_CALLERS = frozenset({
    "src/player/package_builder.c",
    "src/player/update_check.c",
    "src/player/main.c",
    "src/player/cover_art.c",
    "src/player/steam_art.c",
    "src/player/adhoc_servers.c",
    "src/player/news.c",
})

# Steam artwork (#2810; owner decisions 2026-11-24 and 2026-11-30): opt-in and off by default. The
# search and the lists go to the API host with the user's own key, the picked picture comes from the
# image host without it.
STEAM_ART_API_HOST = "www.steamgriddb.com"
STEAM_ART_IMAGE_HOST = "cdn2.steamgriddb.com"

# Shipped code: everything under src/ and the Python the player runs. The player runs
# tools/nk_cli.py (report, build-package), and BUILD PACKAGE runs the Makefile's
# codegen, analysis and staging tools, all from the committed tree it ships; so every
# tools/ Python file is scanned except the unit tests and the maintainer tools below.
NETWORK_EGRESS_SCOPES = (("src", (".c", ".h", ".cpp", ".hpp")), ("tools", (".py",)))

# Maintainer and CI tools the player never runs, which name a network API: each opens a
# connection only when a maintainer or a CI job runs it, or names the API without opening one.
# The player must never invoke one (test_player_runs_no_maintainer_network_tool).
MAINTAINER_NETWORK_TOOLS = frozenset({
    "tools/audit_public_issue_links.py",  # checks issue links against the GitHub API
    "tools/check_online_services.py",  # the maintainer's check of the real services (#4759)
    "tools/ci_paths.py",  # reads a pull request's labels in CI
    "tools/ci_trust_verdict.py",  # posts the CI verdict through the GitHub API
    "tools/generate_sbom.py",  # fetches upstream release metadata for the SBOM
    "tools/library_regress.py",  # socket.gethostname() for a run label; no connection
    "tools/ppsspp_ref.py",  # drives a local PPSSPP over its loopback debugger
    "tools/verify_installer.py",  # names network DLLs to refuse them in the installer
})

NETWORK_EGRESS_PATTERN = re.compile(
    r"\bWinHttp\w*|\bwinhttp\.h\b|\bInternet(?:Open|Connect|ReadFile)\w*|\bwininet\b"
    r"|\bURLDownloadToFile\w*|\bWSAStartup\b|\bWSASocket\w*|\bwinsock2?\.h\b|\bws2tcpip\.h\b"
    r"|<sys/socket\.h>|<netdb\.h>|\bgetaddrinfo\b|\bgethostbyname\w*|\bSDL_net\b|\bcurl_easy_\w+"
    r"|\bsocket\s*\(|\bcreate_connection\b|\bopen_connection\b|\bHTTPS?Connection\b"
    r"|\burllib\.request\b|\bfrom\s+urllib\s+import\s+[^\n#]*\brequest\b|\burlopen\b"
    r"|\bhttp\.client\b|^[ \t]*from[ \t]+http[ \t]+import[ \t]+[^\n#]*\bclient\b"
    # An import of a network module anywhere in an import list: `import ssl, socket`.
    r"|^[ \t]*(?:import|from)[ \t]+(?:[\w.]+(?:[ \t]+as[ \t]+\w+)?[ \t]*,[ \t]*)*"
    r"(?:requests|socket|ssl|urllib3|httpx|aiohttp|websockets?)\b",
    re.MULTILINE,
)


def _c_code_without_comments(text: str) -> str:
    """C source without its block comments; the files read this way hold none in a string."""
    return re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)


def network_egress_scanned(rel: str) -> bool:
    """True when the egress scan reads this repository-relative path."""
    path = PurePosixPath(rel)
    for scope, suffixes in NETWORK_EGRESS_SCOPES:
        if rel.startswith(scope + "/") and path.suffix in suffixes:
            if scope == "tools" and (path.name.startswith("test_") or rel in MAINTAINER_NETWORK_TOOLS):
                return False
            return rel not in NETWORK_EGRESS_ALLOWLIST
    return False


def network_egress_offenders(root: Path) -> list[str]:
    """Every scanned file under root that names a network API, with the matching text."""
    offenders = []
    for scope, _suffixes in NETWORK_EGRESS_SCOPES:
        for path in sorted((root / scope).rglob("*")):
            rel = path.relative_to(root).as_posix()
            if not path.is_file() or not network_egress_scanned(rel):
                continue
            match = NETWORK_EGRESS_PATTERN.search(path.read_text(encoding="utf-8", errors="replace"))
            if match:
                offenders.append(f"{rel}: {match.group(0).strip()}")
    return offenders


# The transport's four declarations, in package_builder.h: the download transport, the one
# request RetroAchievements makes through it (#1316), the cheat database's GET that follows a
# redirect within its host (#5244) and the GET with the user's own key for one host (#2810). Any other mention of the names is a use.
NATIVE_TRANSPORT_PROTOTYPE = re.compile(
    r"\bPackageHttpOpen\s+package_builder_native_transport\s*\(\s*void\s*\)\s*;"
    r"|\bbool\s+package_builder_native_transport_(?:request|get_following|get_with_key)\s*\([^;{]*\)\s*;")


def native_transport_callers(root: Path) -> set[str]:
    """Every C or C++ source or header under root/src that uses the native transport."""
    callers = set()
    suffixes = NETWORK_EGRESS_SCOPES[0][1]
    for path in sorted((root / "src").rglob("*")):
        if not path.is_file() or path.suffix not in suffixes:
            continue
        text = NATIVE_TRANSPORT_PROTOTYPE.sub("", path.read_text(encoding="utf-8", errors="replace"))
        if "package_builder_native_transport" in text:
            callers.add(path.relative_to(root).as_posix())
    return callers


# The platform's credential store (Windows Credential Manager): its read, write and delete. Only the
# three player_ach_credential_* wrappers and the three player_steam_art_credential_* ones (#2810) in
# src/player/main.c call them, because in a UI regression build the first keep the token in the run's
# memory instead (#4760) and the others the key in the file the test names. The bare name counts, so a
# function pointer or a macro alias is found like a call, and so does Windows' own API.
CREDENTIAL_STORE_USE = re.compile(
    r"\b(?:nk_platform_credential_(?:read|write|delete)|Cred(?:Read|Write|Delete)[AW]?)\b")
CREDENTIAL_STORE_LAYER = frozenset({"src/core/nk_platform.h", "src/core/nk_platform_posix.c",
                                    "src/core/nk_platform_win32.c"})
CREDENTIAL_STORE_WRAPPER = re.compile(
    r"^static bool player_(?:ach|steam_art)_credential_(?:read|write|delete)\([^;{}]*\)\s*\{.*?^}\n",
    re.MULTILINE | re.DOTALL)


def credential_store_callers(root: Path) -> dict[str, list[str]]:
    """Each source under root/src or root/tests that names a credential store function outside
    main.c's wrappers, with the names it uses. CREDENTIAL_STORE_LAYER, which declares and
    defines the platform's, is not read."""
    callers = {}
    suffixes = (*NETWORK_EGRESS_SCOPES[0][1], ".inc")
    for scope in ("src", "tests"):
        for path in sorted((root / scope).rglob("*")):
            rel = path.relative_to(root).as_posix()
            if (not path.is_file() or path.suffix not in suffixes
                    or rel in CREDENTIAL_STORE_LAYER):
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            if rel == "src/player/main.c":
                text = CREDENTIAL_STORE_WRAPPER.sub("", text)
            calls = CREDENTIAL_STORE_USE.findall(text)
            if calls:
                callers[rel] = calls
    return callers


# Listening for inbound connections (#4085; maintainer decisions of 2026-12-09 on that issue): only
# Local play's LAN host listens, after its own consent card, on the one home-network address the
# user chose. Another listener is a new inbound path: it needs its own maintainer decision, a
# "Network use" row in docs/SETUP.md and a line here.
NETWORK_LISTEN_ALLOWLIST = frozenset({"src/core/nk_adhoc_lan_host.c"})
NETWORK_LISTEN_PATTERN = re.compile(
    r"\blisten\s*\(\s*[A-Za-z_][\w.>-]*\s*,"
    r"|\baccept4?\s*\(\s*[A-Za-z_][\w.>-]*\s*,\s*\(\s*struct\s+sockaddr"
    r"|\bbind\s*\(\s*[A-Za-z_][\w.>-]*\s*,\s*\(\s*(?:const\s+)?struct\s+sockaddr"
    r"|\bWSAAccept\b|\bAcceptEx\b|\bINADDR_ANY\b|\bin6addr_any\b|\bSO_BROADCAST\b|\bSOCK_DGRAM\b"
)
# What the LAN host must never do: connect out, look a name up, bind every interface, or send
# datagrams outside the card's discovery functions (decision of 2026-12-28).
LAN_HOST_FORBIDDEN = re.compile(
    r"\bconnect\s*\(|\bgetaddrinfo\b|\bgethostbyname\w*|\bINADDR_ANY\b|\bin6addr_any\b"
    r"|\bSO_BROADCAST\b|\bSOCK_DGRAM\b|\bsendto\s*\(|\bIP_ADD_MEMBERSHIP\b|\bfopen\b|\bnk_fopen\w*"
)


def network_listeners(root: Path) -> set[str]:
    """Every C or C++ source or header under root/src that listens, binds or accepts."""
    found = set()
    suffixes = NETWORK_EGRESS_SCOPES[0][1]
    for path in sorted((root / "src").rglob("*")):
        if not path.is_file() or path.suffix not in suffixes:
            continue
        if NETWORK_LISTEN_PATTERN.search(path.read_text(encoding="utf-8", errors="replace")):
            found.add(path.relative_to(root).as_posix())
    return found


class TestNetworkListenAllowlist(unittest.TestCase):
    def test_only_local_play_listens(self) -> None:
        self.assertEqual(network_listeners(REPO_ROOT), set(NETWORK_LISTEN_ALLOWLIST),
                         "a new listener is a new inbound path (AGENTS.md section 5)")
        for rel in NETWORK_LISTEN_ALLOWLIST:
            self.assertIn(rel, NETWORK_EGRESS_ALLOWLIST)

    def test_listen_pattern_catches_each_form(self) -> None:
        for sample in ("listen(fd, 16)", "listen (s->fd, SOMAXCONN)",
                       "accept(lfd, (struct sockaddr *)&sa, &len)",
                       "bind(fd, (struct sockaddr *)&sa, sizeof sa)",
                       "bind(fd, (const struct sockaddr *)&sa, len)", "AcceptEx(", "WSAAccept(",
                       "sa.sin_addr.s_addr = htonl(INADDR_ANY);", "socket(AF_INET, SOCK_DGRAM, 0)",
                       "setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &on, sizeof on)"):
            self.assertIsNotNone(NETWORK_LISTEN_PATTERN.search(sample), sample)
        for sample in ("keyboard->accept(cp, keyboard->user)", "a direct bind (below, the same",
                       "if (accept(candidate, context))", "ops->ptp_listen(t, port, 2)"):
            self.assertIsNone(NETWORK_LISTEN_PATTERN.search(sample), sample)

    def test_lan_host_never_connects_out_or_binds_every_interface(self) -> None:
        text = (REPO_ROOT / "src" / "core" / "nk_adhoc_lan_host.c").read_text(encoding="utf-8")
        functions = {m[1]: m[0] for m in C_FUNCTION.finditer(text)}
        for name, calls in (
            ("nk_lan_discovery_start", ("SOCK_DGRAM", "SO_BROADCAST")),
            ("discovery_send", ("sendto(",)),
        ):
            body = functions[name]
            for call in calls:
                self.assertEqual(body.count(call), 1)
                text = text.replace(body, body.replace(call, ""))
                body = body.replace(call, "")
        self.assertIn("SO_DONTROUTE", functions["nk_lan_discovery_start"])
        self.assertIn("IP_TTL", functions["nk_lan_discovery_start"])
        match = LAN_HOST_FORBIDDEN.search(text)
        self.assertIsNone(match, match.group(0) if match else "")
        for sample in ("connect(fd, addr, len)", "getaddrinfo(host", "htonl(INADDR_ANY)",
                       "socket(AF_INET, SOCK_DGRAM, 0)", "sendto(fd, buf", "fopen(path"):
            self.assertIsNotNone(LAN_HOST_FORBIDDEN.search(sample), sample)


# Go offline (#4959): one check, nk_offline() (src/core/nk_shared_helpers.h), stands in front of
# every connection. Each function that opens one asks it itself, before it does, so a connection
# added without the check fails here, whichever feature it is for. The HTTPS features share the two
# clients in package_builder.c; the allowlists above keep every network API in the files read here.
# Two of them are the platform layer's own functions: the local pipe, and Android's HTTPS client
# (HttpsGet.java).
PLATFORM_OPENERS = ("nk_platform_local_pipe_open", "nk_platform_android_https_get")
CONNECTION_OPENERS = re.compile(
    r"(?<![\w.>])(?:socket|connect|connectx|getaddrinfo|gethostbyname\w*|bind|listen|sendto)\s*\("
    r"|(?<![\w.>])accept4?\s*\([^,()]*,\s*(?:NULL|0|\(\s*struct\s+sockaddr)"
    r"|\bWSA(?:Socket\w*|Connect\w*|Accept)\s*\(|\bWinHttp(?:Connect|OpenRequest|SendRequest|WebSocket\w*)\s*\("
    r"|\bInternet(?:Open|Connect)\w*\s*\(|\bURLDownloadToFile\w*\s*\(|(?:->|\.)easy_init\s*\(|\bcurl_easy_init\s*\("
    r"|\b(?:" + "|".join(PLATFORM_OPENERS) + r")\s*\(")
OFFLINE_CHECK = re.compile(r"\bnk_offline\s*\(\s*\)")
C_FUNCTION = re.compile(r"^[A-Za-z_][^;{}#=]*?\b(\w+)\s*\([^;{}#]*\)\s*\{.*?^\}", re.MULTILINE | re.DOTALL)
# Where the name is not a connection: this one opens an unconnected socket only to ask Windows which
# addresses this PC has, and sends nothing.
CONNECTION_OPENER_EXEMPT = frozenset({("src/core/nk_adhoc_lan_host.c", "host_list_ipv4")})
# The platform layer defines its two openers; the one caller of each asks the check.
PLATFORM_LAYER = frozenset({"src/core/nk_platform_win32.c", "src/core/nk_platform_posix.c",
                            "src/core/nk_platform_n3ds.c", "src/core/nk_platform.h"})


def unchecked_connections(rel: str, text: str) -> list[str]:
    """Each place in the C source *text* that opens a connection with no nk_offline() before it in
    the same function, as "file:function: name". An opener outside a function is one too."""
    code = re.sub(r"//[^\n]*", "", _c_code_without_comments(text))
    code = re.sub(r'"(?:[^"\\\n]|\\.)*"', '""', code)
    functions = [(found.start(), found.end(), found.group(1)) for found in C_FUNCTION.finditer(code)]
    unchecked = []
    for opener in CONNECTION_OPENERS.finditer(code):
        inside = [(start, name) for start, end, name in functions if start <= opener.start() < end]
        start, name = inside[-1] if inside else (opener.start(), "(no function)")
        if (rel, name) in CONNECTION_OPENER_EXEMPT:
            continue
        if not OFFLINE_CHECK.search(code, start, opener.start()):
            unchecked.append(f"{rel}:{name}: {opener.group(0).strip()}")
    return unchecked


# What Android's Java and Kotlin name of the network, each file and name: a connection that starts there
# would pass nk_offline() by. HttpsGet is the client nk_platform_android_https_get starts, one of
# PLATFORM_OPENERS. AppUpdate asks Android whether the connection costs money and opens none (#5102).
ANDROID_NETWORK_NAMES = [
    "android/app/src/main/java/io/github/jstar269/nakagawa/AppUpdate.java: android.net.ConnectivityManager",
    "android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java: HttpURLConnection",
    "android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java: java.net",
    "android/app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java: openConnection(",
]
ANDROID_NETWORK_PATTERN = re.compile(
    r"\bjava(?:x)?\.net\b|\bandroid\.net\.(?:http|ConnectivityManager|wifi|nsd|vpn)|\bHttps?URLConnection\b"
    r"|\b(?:Server|Datagram|Multicast|SSL)?Socket(?:Channel|Factory)?\s*\(|\bopenConnection\s*\("
    r"|\bokhttp3?\b|\bretrofit2?\b|\bWebView\b|\bDownloadManager\b|\bBluetooth\w*|\bMediaPlayer\b")


def android_network_code(root: Path) -> list[str]:
    """Each network API that a Java or Kotlin file of the Android app names, as "file: name"."""
    found = []
    for path in sorted((root / "android").rglob("*")):
        if path.suffix in (".java", ".kt") and "test" not in path.relative_to(root).as_posix().lower():
            names = {match.group(0).strip() for match in ANDROID_NETWORK_PATTERN.finditer(
                _c_code_without_comments(path.read_text(encoding="utf-8", errors="replace")))}
            found += [f"{path.relative_to(root).as_posix()}: {name}" for name in sorted(names)]
    return found


class TestGoOffline(unittest.TestCase):
    def test_the_switch_ends_what_the_launcher_has_under_way(self) -> None:
        """What runs when the switch goes on. package_http_end_all ends every web request on Windows and
        does nothing elsewhere, so each job's own cancel ends its request too; the check of Online play
        waits for a connection of its own, which only its shutdown ends."""
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        follow = main.split("static void player_follow_go_offline(PlayerRun *run) {\n", 1)[1].split("\n}\n", 1)[0]
        turned_on = follow.split("        return;\n    }\n", 1)[1]
        for call in ("package_http_end_all();", "player_online_check_shutdown();", "player_counts_stop();",
                     "player_update_cancel(s_update_job);", "player_cheat_db_cancel_job(s_cheat_db_job);",
                     "player_app_prereq_cancel(app);", "nk_ach_set_online(run->achievements, false);"):
            self.assertIn(call, turned_on)
        # An update's request ends for good, and says so though the switch is off again by then.
        cancel = main.split("static void player_update_cancel(PlayerUpdateJob *job) {\n", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("SDL_SetAtomicInt(&job->cancel, 1);\n    package_http_cancel(job->http.cancel);", cancel)
        self.assertIn("s_update_job->went_offline = true;\n", turned_on)
        self.assertIn("if ((job->went_offline || nk_offline()) && job->kind != PLAYER_UPDATE_JOB_INSTALL) {", main)

    def test_every_connection_asks_the_one_check_first(self) -> None:
        unchecked: list[str] = []
        openers = set()
        for path in sorted((REPO_ROOT / "src").rglob("*")):
            rel = path.relative_to(REPO_ROOT).as_posix()
            if path.suffix not in NETWORK_EGRESS_SCOPES[0][1] or rel in PLATFORM_LAYER:
                continue
            text = path.read_text(encoding="utf-8", errors="replace")
            if rel not in NETWORK_EGRESS_ALLOWLIST and not any(name in text for name in PLATFORM_OPENERS):
                continue   # test_only_the_prerequisite_downloaders_use_network_apis
            if CONNECTION_OPENERS.search(_c_code_without_comments(text)):
                openers.add(rel)
            unchecked += unchecked_connections(rel, text)
        self.assertEqual(unchecked, [], "ask nk_offline() before opening a connection (#4959)")
        # Each file the allowlist lets connect, and Discord's local pipe, was really read.
        self.assertEqual(openers, {rel for rel in NETWORK_EGRESS_ALLOWLIST if rel.startswith("src/")}
                         | {"src/player/discord_presence.c"})

    def test_a_connection_without_the_check_is_found(self) -> None:
        opener = "static int add(void) {\n%s    int fd = socket(AF_INET, SOCK_STREAM, 0);\n    return fd;\n}\n"
        checked = "    if (nk_offline()) return -1;\n"
        self.assertEqual(unchecked_connections("a.c", opener % checked), [])
        for before in ("", "    /* nk_offline() */\n", "    // nk_offline()\n", '    puts("nk_offline()");\n'):
            with self.subTest(before=before):
                self.assertEqual(unchecked_connections("a.c", opener % before), ["a.c:add: socket("])
        # Asked after the connection, or by another function, it does not count.
        late = "static int add(void) {\n    connect(fd, a, n);\n    if (nk_offline()) return -1;\n}\n"
        self.assertEqual(unchecked_connections("a.c", late), ["a.c:add: connect("])
        other = "static bool ok(void) {\n    return !nk_offline();\n}\n" + opener % ""
        self.assertEqual(unchecked_connections("a.c", other), ["a.c:add: socket("])
        for call in ("getaddrinfo(host, port, &hints, &res)", "bind(fd, (struct sockaddr *)&sa, n)",
                     "WinHttpConnect(session, host, 443, 0)", "WinHttpSendRequest(request, 0, 0, 0, 0, 0, 0)",
                     "api->easy_init()", "nk_platform_local_pipe_open(&pipe, name)", "WSASocketW(2, 1, 6, 0, 0, 0)",
                     "nk_platform_android_https_get(url, agent, go_on, cancel, &head, &answer)",
                     "accept(lfd, (struct sockaddr *)&sa, &len)", "accept(lfd, NULL, NULL)"):
            with self.subTest(call=call):
                self.assertEqual(len(unchecked_connections(
                    "a.c", f"static void add(void) {{\n    {call};\n}}\n")), 1)
        # A game's own calls through a table of functions are not the host's.
        self.assertEqual(unchecked_connections(
            "a.c", "static void add(void) {\n    t->ops->connect(t, group);\n}\n"), [])

    def test_the_build_tool_download_asks_it_too(self) -> None:
        # The player runs prereq_fetcher.py for the build tools; it is the one Python file that connects.
        source = (REPO_ROOT / "tools/nk_core/prereq_fetcher.py").read_text(encoding="utf-8")
        self.assertEqual(source.count("_allow_listed_opener("), 2, "one definition, one use")
        self.assertEqual(re.findall(r"\w+\.open\(\w+, timeout", source), ["opener.open(request, timeout"])
        body = source.split("def download_verified_item(", 1)[1]
        self.assertLess(body.index("_refuse_when_offline()"), body.index("_allow_listed_opener("))
        item = {"id": "tool", "size_bytes": 4, "sha256": "0" * 64, "filename": "tool",
                "url": "https://repo.msys2.org/tool", "host": "repo.msys2.org",
                "allowed_hosts": ["repo.msys2.org"]}
        with tempfile.TemporaryDirectory() as scratch:
            switch, target = Path(scratch) / "go-offline", Path(scratch) / "tool"
            switch.write_bytes(b"")
            with patch.dict(os.environ, {"SR_OFFLINE_FILE": str(switch)}), \
                    patch("nk_core.prereq_fetcher._allow_listed_opener") as opener:
                with self.assertRaisesRegex(PrerequisiteFetchError, "Go offline is on"):
                    download_verified_item(item, target)
                opener.assert_not_called()
                # Turned on while it downloads: no more is read, and nothing is kept.
                switch.unlink()
                response = opener.return_value.open.return_value.__enter__.return_value
                response.headers.get.return_value = None

                def read(_size: int) -> bytes:
                    switch.write_bytes(b"")
                    return b"a"

                response.read.side_effect = read
                with self.assertRaisesRegex(PrerequisiteFetchError, "Go offline is on"):
                    download_verified_item(item, target)
                self.assertEqual((opener.return_value.open.call_count, response.read.call_count), (1, 1))
                self.assertEqual([path.name for path in Path(scratch).iterdir()], ["go-offline"])
            for name in ("", str(Path(scratch) / "none"), str(switch / "below")):
                with self.subTest(name=name), patch.dict(os.environ, {"SR_OFFLINE_FILE": name}):
                    _refuse_when_offline()

    def test_redirect_checks_offline_and_cancel_before_next_request(self) -> None:
        from nk_core.prereq_fetcher import _allow_listed_opener
        from urllib.request import Request

        with tempfile.TemporaryDirectory() as scratch:
            marker = Path(scratch) / "offline"
            cancelled = False
            opener = _allow_listed_opener({"one.example", "two.example"}, allow_http=False)
            handler = next(h for h in opener.handlers if hasattr(h, "redirect_request"))
            request = Request("https://one.example/item")

            def follow():
                return handler.redirect_request(request, None, 302, "Found", {},
                                                "https://two.example/item")

            with patch.dict(os.environ, {"SR_OFFLINE_FILE": str(marker)}):
                self.assertEqual(follow().full_url, "https://two.example/item")
                marker.touch()
                with self.assertRaisesRegex(PrerequisiteFetchError, "Go offline"):
                    follow()
                marker.unlink()
                opener = _allow_listed_opener({"one.example", "two.example"}, allow_http=False,
                                              cancelled=lambda: cancelled)
                handler = next(h for h in opener.handlers if hasattr(h, "redirect_request"))
                cancelled = True
                with self.assertRaisesRegex(PrerequisiteFetchError, "INSTALL_CANCELLED"):
                    follow()

    def test_redirect_rechecks_after_response_body_before_second_request(self) -> None:
        from nk_core.prereq_fetcher import _allow_listed_opener
        from urllib.request import BaseHandler, Request
        from urllib.response import addinfourl

        with tempfile.TemporaryDirectory() as scratch:
            marker = Path(scratch) / "offline"
            for mode in ("offline", "cancel"):
                with self.subTest(mode), patch.dict(os.environ, {"SR_OFFLINE_FILE": str(marker)}):
                    state = {"cancelled": False}
                    asked: list[str] = []

                    class Body(io.BytesIO):
                        msg = "Found"

                        def read(self, *args, mode=mode, state=state, **kwargs):
                            if mode == "offline":
                                marker.touch()
                            else:
                                state["cancelled"] = True
                            return super().read(*args, **kwargs)

                    class FakeHTTPS(BaseHandler):
                        handler_order = 100

                        def https_open(self, request, asked=asked):
                            asked.append(urlsplit(request.full_url).hostname or "")
                            if len(asked) == 1:
                                return addinfourl(Body(b"redirect body"),
                                                  {"location": "https://two.example/item"},
                                                  request.full_url, code=302)
                            return addinfourl(Body(b"second host"), {}, request.full_url,
                                              code=200)

                    opener = _allow_listed_opener({"one.example", "two.example"}, allow_http=False,
                                                  cancelled=lambda state=state: state["cancelled"])
                    opener.add_handler(FakeHTTPS())
                    with self.assertRaisesRegex(PrerequisiteFetchError,
                                                "Go offline|INSTALL_CANCELLED"):
                        opener.open(Request("https://one.example/item"))
                    self.assertEqual(asked, ["one.example"])
                marker.unlink(missing_ok=True)

    def test_android_code_opens_no_connection(self) -> None:
        self.assertTrue(list((REPO_ROOT / "android").rglob("*.java")), "the app's Java code is read")
        self.assertEqual(android_network_code(REPO_ROOT), ANDROID_NETWORK_NAMES,
                         "connect in C, behind nk_offline() (#4959)")
        with tempfile.TemporaryDirectory() as scratch:   # another file, or another API in one of the two
            app = Path(scratch) / "android/app/src/main/java"
            app.mkdir(parents=True)
            (app / "Third.java").write_text("import java.net.URL;\n", encoding="utf-8")
            (app / "AppUpdate.java").write_text(
                "import android.net.ConnectivityManager;\nObject o = url.openConnection();\n", encoding="utf-8")
            self.assertEqual(android_network_code(Path(scratch)), [
                "android/app/src/main/java/AppUpdate.java: android.net.ConnectivityManager",
                "android/app/src/main/java/AppUpdate.java: openConnection(",
                "android/app/src/main/java/Third.java: java.net"])
        for sample in ("import java.net.URL;", "HttpURLConnection c =", "new Socket(host, 80)", "url.openConnection()",
                       "import okhttp3.OkHttpClient;", "new DatagramSocket()", "new WebView(this)"):
            self.assertIsNotNone(ANDROID_NETWORK_PATTERN.search(sample), sample)

    def test_the_games_are_told(self) -> None:
        launch = (REPO_ROOT / "src/core/nk_launch.c").read_text(encoding="utf-8")
        self.assertIn('"SR_OFFLINE_FILE=%s", nk_offline_file()', launch)
        builder = (REPO_ROOT / "src/player/package_builder.c").read_text(encoding="utf-8")
        self.assertIn('"SR_OFFLINE_FILE=%s", nk_offline_file()', builder)
        # Written is not told: the build tools' child gets the variables of this list.
        fetch = builder.split("NkResult package_builder_start_prerequisite_fetch(", 1)[1]
        told = re.search(r"const char \*envp\[\] = \{([^}]*)\}", fetch)
        assert told is not None
        self.assertIn("offline_env", re.findall(r"\w+", told.group(1)))
        self.assertIn('getenv("SR_OFFLINE_FILE")',
                      (REPO_ROOT / "src/core/nk_shared_helpers.c").read_text(encoding="utf-8"))
        # A paused game's own threads stand still, so the pause looks for it.
        self.assertIn(".paused_pass = sr_net_paused_look,",
                      (REPO_ROOT / "src/rt/driver.c").read_text(encoding="utf-8"))


class TestNetworkEgressAllowlist(unittest.TestCase):
    def test_only_the_prerequisite_downloaders_use_network_apis(self) -> None:
        offenders = network_egress_offenders(REPO_ROOT)
        self.assertEqual(offenders, [], "network API outside the egress allowlist; see AGENTS.md section 5")

    def test_scan_reads_the_python_the_player_runs(self) -> None:
        # The player starts tools/nk_cli.py itself, and BUILD PACKAGE runs the Makefile's
        # codegen and staging tools; an egress added to any of them must fail the scan.
        with tempfile.TemporaryDirectory() as scratch:
            root = Path(scratch)
            for rel in ("tools/nk_cli.py", "tools/stage_install.py", "tools/codegen.py"):
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text("import urllib.request\n", encoding="utf-8")
            (root / "tools" / "test_nk_cli.py").write_text("import socket\n", encoding="utf-8")
            self.assertEqual(network_egress_offenders(root), [
                "tools/codegen.py: urllib.request",
                "tools/nk_cli.py: urllib.request",
                "tools/stage_install.py: urllib.request",
            ])

    def test_player_runs_no_maintainer_network_tool(self) -> None:
        # The maintainer-tool exemption holds only while the player never starts one.
        player = "\n".join(path.read_text(encoding="utf-8", errors="replace")
                           for path in sorted((REPO_ROOT / "src").rglob("*"))
                           if path.is_file() and path.suffix in NETWORK_EGRESS_SCOPES[0][1])
        for rel in sorted(MAINTAINER_NETWORK_TOOLS):
            with self.subTest(tool=rel):
                self.assertTrue((REPO_ROOT / rel).is_file(), f"stale maintainer entry: {rel}")
                self.assertNotIn(PurePosixPath(rel).name, player)

    def test_the_online_services_check_is_run_by_hand_only(self) -> None:
        """#4759: tools/check_online_services.py contacts real services, so no workflow, Makefile
        or CMake file names it, and in a CI job it stops before anything is opened."""
        name = "check_online_services"
        self.assertTrue((REPO_ROOT / "tools" / f"{name}.py").is_file())
        files = [REPO_ROOT / "Makefile", REPO_ROOT / "CMakeLists.txt",
                 *(REPO_ROOT / "mk").glob("*.mk"),
                 *(path for path in (REPO_ROOT / ".github").rglob("*") if path.is_file())]
        self.assertGreater(len(files), 10)
        for path in files:
            self.assertNotIn(name, path.read_text(encoding="utf-8", errors="replace"), str(path))
        for variable in ("CI", "GITHUB_ACTIONS"):
            with patch.dict(os.environ, {variable: "true"}), \
                    patch.object(check_online_services, "build_reader") as build, \
                    patch.object(check_online_services.tempfile, "TemporaryDirectory") as made, \
                    redirect_stderr(io.StringIO()) as said:
                self.assertEqual(check_online_services.main([]), 2)
            build.assert_not_called()
            made.assert_not_called()
            self.assertIn("never runs in CI", said.getvalue())

    def test_the_online_services_check_reports_each_feature(self) -> None:
        """#4759: one PASS or FAIL line per feature with its reason, on answers made up here. The
        player's own readers are replaced; test_..._reads_with_the_players_code runs them."""
        host = "raw.githubusercontent.com"
        database = b"_S TEST-00001\n_C0 Off\n"
        digest = hashlib.sha256(database).hexdigest()
        constants = {f"{prefix}_{key}": value for prefix, site in (
            ("cheat", host), ("cover", "thumbnails.libretro.com"), ("list", "metadata.ppsspp.org"),
            ("news", host), ("update", "api.github.com"))
            for key, value in (("host", site), ("url", f"https://{site}/{prefix}"),
                               ("client", f"Test/{prefix}"), ("max", "4096"))}
        constants.update(cheat_sources_url=f"https://{host}/sources", cheat_sources_max="4096",
                         relay_server="relay.example", relay_lobby_port="27312",
                         relay_data_port="27313")
        answers = {"constants": constants, "cover-url": {"url": "https://thumbnails.libretro.com/x"},
                   "cover": {"width": "2", "height": "3"},
                   "server-list": {"servers": "4", "dropped": "1"},
                   "cheat-sources": {"name": "Fixture", "url": f"https://{host}/db",
                                     "size": str(len(database)), "sha256": digest},
                   "cheat-database": {"games": "1", "cheats": "1"},
                   "news": {"items": "0"}, "releases": {"newest": "v9.9.9"}}
        asked: list[check_online_services.Request] = []
        connected: list[tuple[str, int]] = []

        def fetch(request: check_online_services.Request) -> bytes:
            asked.append(request)
            return (database if request.url.endswith("/db") else b'{"Success":true,"GameID":0}'
                    if request.form else b"answer")

        def check(**replaced: Any) -> tuple[bool, str]:
            asked.clear()
            connected.clear()
            out = io.StringIO()
            with tempfile.TemporaryDirectory() as folder:
                services = check_online_services.Services(
                    Path(folder), lambda name, _argument: answers[name],
                    **{"fetcher": fetch,
                       "connector": lambda *where: connected.append(where), **replaced})
                passed = check_online_services.run(services, list(check_online_services.FEATURES),
                                                   out)
            return passed, out.getvalue()

        passed, said = check()
        self.assertTrue(passed, said)
        self.assertEqual(said.splitlines(), [
            "PASS Online play: relay.example answers on both ports",
            "PASS Online play server list: 4 servers, 1 left out",
            "PASS Cover art: UCUS98711 is Patapon (USA), 2 x 3",
            "PASS Cheat database: Fixture: 1 games, 1 cheats",
            "PASS Achievements: retroachievements.org answers; signing in is not checked",
            "PASS News: 0 items",
            "PASS Update check: the latest release is v9.9.9"])
        self.assertEqual(connected, [("relay.example", 27312), ("relay.example", 27313)])
        self.assertTrue(all(check_online_services.host_allowed(request.url, request.host)
                            for request in asked))
        for request in asked:
            self.assertNotRegex(request.client + (request.form or ""), r"@|u=|t=|p=")

        def refuse(request: check_online_services.Request) -> bytes:
            raise check_online_services.CheckFailed(f"no answer from {request.host}")

        def closed(host_name: str, port: int) -> None:
            raise check_online_services.CheckFailed(f"{host_name} port {port} did not answer")

        passed, said = check(fetcher=refuse, connector=closed)
        self.assertFalse(passed)
        self.assertEqual([line.split(" ", 1)[0] for line in said.splitlines()], ["FAIL"] * 7)
        self.assertIn("FAIL Online play: relay.example port 27312 did not answer\n", said)
        answers["cheat-sources"] = {**answers["cheat-sources"], "sha256": "0" * 64}
        passed, said = check(disc_id="TEST00000")
        self.assertFalse(passed)
        self.assertIn("FAIL Cheat database: the database is not the file the list pins", said)
        self.assertIn("FAIL Cover art: the bundled Redump list has no disc TEST00000", said)

        # No full release yet is an answer, as on the player's page: GitHub's 404, or a list
        # without one. Any other HTTP error, and a 404 for another feature, is a failure.
        none_yet = "PASS Update check: api.github.com answers; there is no full release yet\n"
        for status, line in ((404, none_yet),
                             (503, "FAIL Update check: api.github.com answered HTTP 503\n")):
            def answer_error(request: check_online_services.Request, code: int = status) -> bytes:
                raise check_online_services.HttpError(request.host, code)

            with self.subTest(status=status):
                _, said = check(fetcher=answer_error)
                self.assertIn(line, said)
                self.assertIn(f"FAIL News: {host} answered HTTP {status}\n", said)
        answers["releases"] = {"newest": ""}
        self.assertIn(none_yet, check()[1])

    def test_the_online_services_check_names_a_broken_answer(self) -> None:
        """#4759: an answer cut short, one that is not HTTP and a redirect to no address each give
        a reason, not a traceback that ends the run. The answers come from 127.0.0.1."""
        head = b"HTTP/1.1 200 OK\r\nConnection: close\r\n"
        for answer, reason in (
            (head + b"Content-Length: 2\r\n\r\nok", None),
            (head + b"Content-Type: Text/HTML; charset=utf-8\r\n\r\n{}", "unexpected Content-Type"),
            (head + b"Transfer-Encoding: chunked\r\n\r\n40\r\nshort", "sent an unreadable answer"),
            (head + b"Content-Length: 40\r\n\r\nshort", "stopped after 5 of 40 bytes"),
            (b"220 not a web server\r\n", "sent an unreadable answer"),
            (b"HTTP/1.1 302 Found\r\nLocation: https://[\r\nContent-Length: 0\r\n\r\n",
             "sent an unreadable answer"),
            (b"", "no answer from"),
            (b"HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n", "answered HTTP 404"),
        ):
            with self.subTest(answer=answer), socket.create_server(("127.0.0.1", 0)) as listener:
                listener.settimeout(10)

                def serve(server: socket.socket = listener, sent: bytes = answer) -> None:
                    peer, _ = server.accept()
                    with peer:
                        peer.settimeout(10)
                        got = b""
                        while b"\r\n\r\n" not in got:
                            part = peer.recv(4096)
                            if not part:
                                break
                            got += part
                        peer.sendall(sent)

                worker = threading.Thread(target=serve, daemon=True)
                worker.start()
                host = f"127.0.0.1:{listener.getsockname()[1]}"
                request = check_online_services.Request(f"http://{host}/", host, "Test/1", 4096)
                # The tool asks over https only; the stand-in speaks plain HTTP, with no proxy.
                with patch.object(check_online_services, "host_allowed", return_value=True), \
                        patch.dict(os.environ, {"no_proxy": "*"}):
                    if reason is None:
                        self.assertEqual(check_online_services.fetch(request), b"ok")
                    else:
                        with self.assertRaises(check_online_services.CheckFailed) as failed:
                            check_online_services.fetch(request)
                        self.assertIn(reason, str(failed.exception))
                worker.join(10)
                self.assertFalse(worker.is_alive())

    def test_the_online_services_check_finds_a_disc_however_its_id_is_typed(self) -> None:
        for typed in ("UCUS98711", "UCUS-98711", "ucus98711", "ucus 98711"):
            with self.subTest(typed=typed):
                self.assertEqual(check_online_services.redump_name(typed), "Patapon (USA)")
        # "ULUS-10025GH" and "UCES-00786/E" in the list are editions of these discs.
        for typed in ("ULUS10025", "UCES00786"):
            self.assertTrue(check_online_services.redump_name(typed))
        for typed in ("U", "", "UCUS9871", "UCUS987111"):
            with self.subTest(typed=typed), \
                    self.assertRaisesRegex(check_online_services.CheckFailed, "is not a disc ID"):
                check_online_services.redump_name(typed)

    def test_the_online_services_check_follows_no_redirect_to_another_host(self) -> None:
        handler = check_online_services.SameHostRedirects("example.com")
        request = check_online_services.urllib.request.Request("https://example.com/a")
        followed = handler.redirect_request(request, io.BytesIO(), 302, "Found", {},
                                            "https://example.com/b")
        assert followed is not None
        self.assertEqual(followed.full_url, "https://example.com/b")
        for elsewhere in ("https://example.org/b", "http://example.com/b",
                          "https://example.com.example.org/b", "https://user@example.com/b"):
            with self.assertRaises(check_online_services.CheckFailed):
                handler.redirect_request(request, io.BytesIO(), 302, "Found", {}, elsewhere)

    @unittest.skipUnless(shutil.which("gcc"), "TOOLCHAIN_MISSING: the player's readers need gcc")
    def test_the_online_services_check_reads_with_the_players_code(self) -> None:
        """#4759: the tool compiles the player's own readers and gives their verdict, on files
        written here."""
        with tempfile.TemporaryDirectory() as folder:
            read = check_online_services.build_reader(Path(folder), "gcc")
            constants = read("constants", "")
            self.assertEqual({constants[f"{prefix}_host"] for prefix in
                              ("cheat", "cover", "list", "news", "update")},
                             {"raw.githubusercontent.com", ADHOC_LIST_HOST, *COVER_ART_HOSTS,
                              "api.github.com"})
            self.assertEqual(read("cheat-sources", str(REPO_ROOT / "assets" /
                                                       "cheat_db_sources.json"))["size"].isdigit(),
                             True)
            self.assertIn("items", read("news", str(REPO_ROOT / "assets" / "news.json")))
            path = Path(folder) / "answer"
            path.write_bytes(b"_S TEST-00001\r\n_G Synthetic\r\n_C1 On\r\n"
                             b"_L 0x20001000 0x00000001\r\n")
            self.assertEqual(dict(read("cheat-database", str(path))),
                             {"games": "1", "cheats": "1"})
            path.write_text(json.dumps({"servers": [{"name": "One", "host": "relay.example",
                                                     "data_mode": "AemuPostoffice"}]}),
                            encoding="utf-8")
            self.assertEqual(read("server-list", str(path))["servers"], "1")
            path.write_bytes(b"[]")
            self.assertEqual(dict(read("releases", str(path))), {"newest": ""})
            path.write_bytes(b"<!DOCTYPE html>")
            for reader in ("cheat-sources", "cheat-database", "server-list", "cover", "news",
                           "releases"):
                with self.subTest(reader=reader), \
                        self.assertRaises(check_online_services.CheckFailed):
                    read(reader, str(path))

    def test_pinned_downloads_reach_only_the_documented_hosts(self) -> None:
        # Release staging and the consented download fetch only manifest pins over
        # HTTPS; a pin on another host would be a new egress (AGENTS.md section 5).
        # Artifacts, which the player may download, stay on the player's two hosts;
        # source pins, which only release staging fetches, may also use the release hosts.
        manifest = json.loads((REPO_ROOT / "assets" / "prereq_manifest.json").read_text(encoding="utf-8"))
        for entries, hosts in ((manifest["artifacts"], PREREQUISITE_HOSTS),
                               (manifest["sources"], PREREQUISITE_HOSTS | RELEASE_SOURCE_HOSTS)):
            for entry in entries:
                with self.subTest(entry=entry["id"]):
                    url = urlsplit(entry["url"])
                    self.assertEqual(url.scheme, "https")
                    self.assertLessEqual(set(entry["allowed_hosts"]), hosts)
                    self.assertIn(url.hostname, entry["allowed_hosts"])
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for host in sorted(PREREQUISITE_HOSTS | RELEASE_SOURCE_HOSTS):
            self.assertIn(f"`{host}`", setup)

    def test_update_check_reaches_only_its_documented_github_hosts(self) -> None:
        header = (REPO_ROOT / "src" / "player" / "update_check.h").read_text(encoding="utf-8")

        def macro(name: str) -> str:
            # A macro is string literals, possibly joined with NK_UPDATE_REPOSITORY.
            match = re.search(rf"#define {name}\s+((?:[^\n]*\\\n)*[^\n]*)", header)
            self.assertIsNotNone(match, name)
            assert match is not None
            value = match.group(1).replace("\\\n", " ")
            value = value.replace("NK_UPDATE_REPOSITORY", f'"{UPDATE_CHECK_REPOSITORY}"')
            return "".join(re.findall(r'"([^"]*)"', value))

        self.assertEqual(macro("NK_UPDATE_REPOSITORY"), UPDATE_CHECK_REPOSITORY)
        hosts = set(macro("NK_UPDATE_API_HOSTS").split(";")) | set(
            macro("NK_UPDATE_DOWNLOAD_HOSTS").split(";"))
        self.assertEqual(hosts, UPDATE_CHECK_HOSTS)
        for name in ("NK_UPDATE_RELEASES_URL", "NK_UPDATE_RELEASE_PAGE_PREFIX",
                     "NK_UPDATE_DOWNLOAD_PREFIX"):
            url = urlsplit(macro(name))
            with self.subTest(macro=name):
                self.assertEqual(url.scheme, "https")
                self.assertIn(url.hostname, UPDATE_CHECK_HOSTS)
                self.assertIn(f"/{UPDATE_CHECK_REPOSITORY}/", url.path)
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for host in sorted(UPDATE_CHECK_HOSTS):
            self.assertIn(f"`{host}`", setup)
        # GitHub selects one full release as Latest, so no number of Nightlies
        # (pre-releases) hides an Early Release, as they could in a list of the ten newest (#5102).
        self.assertTrue(macro("NK_UPDATE_RELEASES_URL").endswith(
            f"/repos/{UPDATE_CHECK_REPOSITORY}/releases/latest"))

    def test_windows_transport_follows_the_users_proxy_with_its_checks_unchanged(self) -> None:
        """#5666: the one WinHTTP session uses the proxy set in Windows Settings, not only the
        machine-wide one, and sets no proxy sign-in, certificate exception or own redirects."""
        impl = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        session = re.search(r"static HINTERNET winhttp_open_session\([^)]*\)\s*\{([^}]*)\}",
                            impl)
        self.assertIsNotNone(session)
        assert session is not None
        self.assertIn("DWORD access = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;", session.group(1))
        self.assertIn("if (s_http_test_port) access = WINHTTP_ACCESS_TYPE_NO_PROXY;",
                      session.group(1))
        self.assertEqual(re.findall(r"\bWinHttpOpen\(user_agent, (\w+), (\w+),\s*(\w+),\s*"
                                    r"(\w+)\)", impl),
                         [("access", "WINHTTP_NO_PROXY_NAME", "WINHTTP_NO_PROXY_BYPASS",
                           "WINHTTP_FLAG_ASYNC")])
        self.assertEqual(len(re.findall(r"\bWinHttpOpen\(", impl)), 1)
        self.assertEqual(re.findall(r"\bWinHttpSetOption\([^;]*?(WINHTTP_OPTION_\w+)", impl),
                         ["WINHTTP_OPTION_CONTEXT_VALUE", "WINHTTP_OPTION_REDIRECT_POLICY"])
        self.assertNotIn("WinHttpSetCredentials", impl)
        self.assertIn("redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;", impl)
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        network_use = setup.split("### Network use", 1)[1].split("\n#### ", 1)[0]
        for words in ("the proxy set in Windows Settings", "configuration script"):
            self.assertIn(words, network_use)

    def test_linux_transport_is_the_system_libcurl_found_at_run_time_with_tls_on(self) -> None:
        """#5102: on Linux the native transport is the system's libcurl, loaded when a request is
        made. No build links it or reads its headers, the certificate and host-name checks are
        asked for and never turned off, only HTTPS is allowed, and libcurl follows no redirect
        of its own: the host list stays the player's rule."""
        impl = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"\bdlopen\s*\(", impl)), 1)
        names = re.search(r"k_curl_names\[\]\s*=\s*\{([^}]*)\}", impl)
        self.assertIsNotNone(names)
        assert names is not None
        self.assertEqual(re.findall(r'"([^"]*)"', names.group(1)),
                         ["libcurl.so.4", "libcurl-gnutls.so.4"])
        # Literal system paths let the transport resolve and check the origin before
        # loading libcurl, outside the player's RUNPATH and the environment's library path.
        directories = re.search(r"k_system_dirs\[\]\s*=\s*\{([^}]*)\}", impl)
        self.assertIsNotNone(directories)
        assert directories is not None
        self.assertEqual(re.findall(r'"([^"]*)"', directories.group(1)),
                         ["/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu",
                          "/usr/lib/aarch64-linux-gnu", "/lib/aarch64-linux-gnu",
                          "/usr/lib64", "/lib64", "/usr/lib", "/lib"])
        self.assertRegex(impl, r'snprintf\(path,\s*sizeof\(path\),\s*"%s/%s",\s*'
                               r"k_system_dirs\[j\],\s*k_curl_names\[i\]\)")
        self.assertRegex(impl, r"if \(!opener->resolve\(path, resolved, sizeof\(resolved\)\) \|\|\s*"
                               r"!curl_system_path_allowed\(resolved\)\) continue;\s*"
                               r"library = opener->open\(resolved\);")
        # The player's loader reaches the system through these four and nothing else (#5166).
        self.assertRegex(impl, r"static const PackageCurlOpener opener = \{nk_platform_real_path, "
                               r"curl_system_open,\s*curl_system_symbol, dlclose\};")
        self.assertIn("static void *curl_system_open(const char *path) {\n"
                      "    return dlopen(path, RTLD_NOW | RTLD_LOCAL);\n}", impl)
        self.assertEqual(len(re.findall(r"\bpackage_http_curl_load\(", impl)), 2)
        self.assertIn("return package_http_curl_load(api, &opener) ? "
                      "CURL_SYSTEM_BOUND : CURL_SYSTEM_MISSING;", impl)
        for path in sorted((REPO_ROOT / "src").rglob("*")):
            if path.is_file() and path.suffix in NETWORK_EGRESS_SCOPES[0][1]:
                self.assertNotRegex(path.read_text(encoding="utf-8", errors="replace"),
                                    r"#\s*include\s*[<\"]curl/", path.as_posix())
        builds = [REPO_ROOT / "CMakeLists.txt", REPO_ROOT / "Makefile",
                  *sorted((REPO_ROOT / "mk").glob("*.mk"))]
        for path in builds:
            self.assertNotRegex(path.read_text(encoding="utf-8"),
                                r"-lcurl\b|CURL::libcurl|find_package\(\s*CURL|pkg-config[^\n]*curl",
                                path.as_posix())
        # Each option the transport sets, by libcurl's own number. A new one (a proxy, a CA
        # file, a header list) is a change to what is sent or trusted and belongs in review.
        options = dict(re.findall(r"\bNK_CURLOPT_(\w+)\s*=\s*(\d+)", impl))
        self.assertEqual(options, {
            # Only the loopback build can map a connection or bypass the proxy (#4760).
            "PROXY": "10004", "CONNECT_TO": "10243",
            "WRITEDATA": "10001", "URL": "10002", "USERAGENT": "10018", "LOW_SPEED_LIMIT": "19",
            "LOW_SPEED_TIME": "20", "HEADERDATA": "10029", "FOLLOWLOCATION": "52",
            "SSL_VERIFYPEER": "64", "SSL_VERIFYHOST": "81", "NOSIGNAL": "99",
            # The user's own key for one named host (#2810), set for no other request.
            "HTTPAUTH": "107", "XOAUTH2_BEARER": "10220",
            "CONNECTTIMEOUT_MS": "156", "PROTOCOLS": "181", "SUPPRESS_CONNECT_HEADERS": "265",
            "PROTOCOLS_STR": "10318", "WRITEFUNCTION": "20011", "HEADERFUNCTION": "20079"})

        def set_to(option: str) -> list[str]:
            return re.findall(rf"easy_setopt\(easy,\s*NK_CURLOPT_{option},\s*([^)]*)\)", impl)

        self.assertEqual(set_to("SSL_VERIFYPEER"), ["1L"])
        self.assertEqual(set_to("SSL_VERIFYHOST"), ["2L"])
        self.assertEqual(set_to("FOLLOWLOCATION"), ["0L"])
        self.assertEqual(set_to("PROTOCOLS_STR"), ['"https"'])
        self.assertEqual(set_to("PROTOCOLS"), ["1L", "(long"])  # test HTTP, shipped HTTPS
        loopback = re.search(r"#ifdef NK_PLAYER_UI_REGRESSION_TEST\n    if \(s_http_test_port\) \{"
                             r"[^#]+NK_CURLOPT_CONNECT_TO[^#]+#endif", impl)
        self.assertIsNotNone(loopback)
        assert loopback is not None
        for option in ("NK_CURLOPT_PROXY", "NK_CURLOPT_CONNECT_TO", "NK_CURLOPT_PROTOCOLS, 1L"):
            self.assertIn(option, loopback.group())
            self.assertNotIn(option, impl.replace(loopback.group(), ""))
        self.assertRegex(impl, r"NK_CURLPROTO_HTTPS\s*=\s*2\b")
        # GET only; any other method sends nothing.
        request = impl.split("static bool curl_open_request(", 1)[1].split("\n}\n", 1)[0]
        self.assertRegex(request, r'strcmp\(method,\s*"GET"\)\s*!=\s*0\s*\|\|\s*body_size\s*!=\s*0u')
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        network_use = setup.split("### Network use", 1)[1].split("\n#### ", 1)[0]
        for words in ("`libcurl.so.4`", "certificate and host name", "beside the executable",
                      "libcurl 7.66 or newer"):
            self.assertIn(words, network_use)

    def test_linux_transport_serves_each_feature_only_behind_its_own_control(self) -> None:
        """#5102, owner decision 4: the Linux transport also carries cover art, the Online play
        server list, the cheat database and news. Each keeps its own switch or button in front of
        the request, off by default, on every host; nothing else gains a route to it."""
        impl = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        pstate = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        servers = (REPO_ROOT / "src" / "player" / "adhoc_servers.c").read_text(encoding="utf-8")
        # Desktop Linux only: Android's client is the player host's, not this one.
        self.assertRegex(impl, r"#if defined\(__linux__\) && !defined\(__ANDROID__\)\n"
                               r"#include <dlfcn\.h>")
        self.assertRegex(impl, r"#elif PACKAGE_HTTP_SYSTEM_CURL\n(?:.*\n)*?"
                               r"static const PackageHttpOpen k_native_open = curl_open;")
        # Cover art: off by default, and a tick with the switch off returns before any batch.
        self.assertIn("settings->download_cover_art = false;", pstate)
        tick = main.split("static void player_cover_art_tick(", 1)[1]
        self.assertIn("!nk_offline();", pstate.split("bool player_app_cover_downloads_on(", 1)[1]
                      .split("\n}", 1)[0])
        off = tick.index("if (!app->settings.download_cover_art) {")
        held = tick.index("if (!downloads) {")
        self.assertIn("player_cover_art_stop(app, cover_art);", tick[held:tick.index("\n    }", held)])
        self.assertLess(off, held)
        self.assertLess(held, tick.index("batch->transport = player_ui_test_cover_art_transport();"))
        # A build with no transport settles each uncached disc before any batch or worker (#5663).
        gate = tick.index("if (!app->cover_art_available) {")
        self.assertIn("app->cover_art_state[g] = PLAYER_COVER_UNAVAILABLE;\n            continue;",
                      tick[gate:tick.index("}", gate)])
        self.assertLess(gate, tick.index("batch = (PlayerCoverArtJob *)calloc("))
        # The server list: Online play is off by default, and its consent comes before the
        # one thread that downloads the list.
        self.assertIn("settings->online_play = false;", pstate)
        fetch = servers.split("NkAdhocListStatus nk_adhoc_list_fetch(", 1)[1]
        self.assertLess(fetch.index("if (!online_play_on) return NK_ADHOC_LIST_OFF;"),
                        fetch.index("package_builder_native_transport()"))
        start = main.split("static void player_online_play_list_start(", 1)[1]
        self.assertLess(start.index("if (!player_app_online_play_consented(&app->settings)) {"),
                        start.index("SDL_CreateThread(player_adhoc_list_thread_main"))
        self.assertIn("app->settings.online_play_consent_card < PLAYER_ONLINE_PLAY_CARD",
                      start[:start.index("SDL_CreateThread(player_adhoc_list_thread_main")])
        self.assertEqual(len(re.findall(r"SDL_CreateThread\(player_adhoc_list_thread_main", main)), 1)
        # The cheat database: no switch to leave on. A request starts only from its two buttons.
        calls = [found.start() for found in re.finditer(r"\bplayer_cheat_db_start\(app,", main)]
        self.assertEqual(len(calls), 2)
        for call in calls:
            label = re.findall(r"case (PLAYER_UI_SETTINGS_\w+):", main[:call])[-1]
            self.assertIn(label, {"PLAYER_UI_SETTINGS_FETCH_CHEAT_DB_SOURCES",
                                  "PLAYER_UI_SETTINGS_CONFIRM_CHEAT_DB"})
        # Its definition, the two buttons' job, and Check online features (below).
        self.assertEqual(len(re.findall(r"\bplayer_cheat_db_native_get\b", main)), 3)
        # News: off by default, and the one place that starts its thread returns first when the
        # switch is off.
        self.assertIn("settings->online_news = false;", pstate)
        news = main.split("static void player_news_start(", 1)[1]
        self.assertLess(news.index("if (!app->news_available || !app->settings.online_news || nk_offline() ||"),
                        news.index("SDL_CreateThread(player_news_thread"))
        self.assertEqual(len(re.findall(r"SDL_CreateThread\(player_news_thread", main)), 1)
        self.assertEqual(len(re.findall(r"\bplayer_news_native_get\b", main)), 3)

    def test_online_check_contacts_only_what_is_on_after_its_button(self) -> None:
        """#4759: Check online features starts a worker only after its button, and only for a
        feature that is on: the Off answer comes before any transport is looked at."""
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        pstate = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        requests = [found.start() for found in
                    re.finditer(r"online_check\.start_requested = true;", main)]
        self.assertEqual(len(requests), 1)
        self.assertEqual(re.findall(r"case (PLAYER_UI_SETTINGS_\w+):", main[:requests[0]])[-1],
                         "PLAYER_UI_SETTINGS_START_ONLINE_CHECK")
        self.assertEqual(len(re.findall(r"\bplayer_online_check_start\(app\)", main)), 1)
        self.assertIn("if (app->online_check.start_requested && !cancel) "
                      "player_online_check_start(app);", main)
        self.assertEqual(len(re.findall(r"SDL_CreateThread\(player_online_check_thread", main)), 1)
        start = main.split("static void player_online_check_start(", 1)[1]
        self.assertLess(start.index("if (ready == PLAYER_ONLINE_CHECK_READY &&"),
                        start.index("SDL_CreateThread(player_online_check_thread"))
        prepare = main.split("static PlayerOnlineCheckState player_online_check_prepare(", 1)[1]
        self.assertTrue(prepare.split("{\n", 1)[1].startswith(
            "    if (!player_app_online_check_on(app, job->feature))\n"
            "        return player_app_online_check_off(app, job->feature);\n"))
        # The cheat database is asked only once its own DOWNLOAD installed one.
        self.assertIn("return app->settings.cheats && app->settings.cheat_db_downloaded &&\n"
                      "                   app->cheat_db.installed[0] != '\\0';\n", pstate)
        marks = re.findall(r"player_app_cheat_db_replaced\(app, ([^;]+)\);", main)
        self.assertEqual(marks, ["job->kind == PLAYER_CHEAT_DB_DOWNLOAD"])
        # Each request names a host the feature already has, never one of its own.
        check = main[main.index("/* Check online features (#4759): CHECK NOW on its page."):
                     main.index("static void player_online_check_shutdown(void) {")]
        self.assertNotRegex(check, r"https?://")

    def test_adhoc_relay_defaults_stay_opt_in_and_documented(self) -> None:
        header = (REPO_ROOT / "src" / "core" / "nk_adhoc_relay.h").read_text(encoding="utf-8")
        self.assertIn(f'#define NK_ADHOC_DEFAULT_SERVER "{ADHOC_RELAY_DEFAULT_SERVER}"', header)
        for port in ADHOC_RELAY_PORTS:
            self.assertRegex(header, rf"#define NK_RELAY_(?:LOBBY|DATA)_PORT\s+{port}u\b")
        relay_src = (REPO_ROOT / "src" / "core" / "nk_adhoc_relay.c").read_text(encoding="utf-8")
        block = re.search(
            r"static const NkAdhocServerPreset s_server_presets\[\]\s*=\s*\{(.*?)\};",
            relay_src,
            re.DOTALL,
        )
        self.assertIsNotNone(block)
        assert block is not None
        found_hosts = tuple(re.findall(r'\{\s*"([^"]+)"\s*,', block.group(1)))
        self.assertEqual(found_hosts, ADHOC_RELAY_PRESETS)
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for host in ADHOC_RELAY_PRESETS:
            self.assertIn(f"`{host}`", setup)
        for port in ADHOC_RELAY_PORTS:
            self.assertIn(f"`{port}`", setup)
        # The "Network use" row names the shipped servers and no other host.
        rows = [line for line in setup.splitlines() if line.startswith("| Online play (ad hoc relay, Experimental) |")]
        self.assertEqual(len(rows), 1)
        def quoted_hosts(text: str) -> tuple[str, ...]:
            names = re.findall(r"`([a-z0-9-]+(?:\.[a-z0-9-]+)+)`", text)
            return tuple(name for name in names if not name.endswith((".json", ".md")))

        self.assertEqual(quoted_hosts(rows[0].split("|")[2]), ADHOC_RELAY_PRESETS)
        features = (REPO_ROOT / "docs" / "ONLINE_FEATURES.md").read_text(encoding="utf-8")
        servers = re.search(r"^- \*\*Servers\.\*\*(.*?)(?=^- \*\*)", features, re.DOTALL | re.MULTILINE)
        self.assertIsNotNone(servers)
        assert servers is not None
        self.assertEqual(quoted_hosts(servers.group(1)), ADHOC_RELAY_PRESETS)
        pstate = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        self.assertIn("settings->online_play = false;", pstate)

    def test_adhoc_server_list_reaches_only_ppsspp_metadata_host(self) -> None:
        header = (REPO_ROOT / "src" / "player" / "adhoc_servers.h").read_text(encoding="utf-8")
        host = re.search(r'#define NK_ADHOC_LIST_HOST\s+"([^"]*)"', header)
        url = re.search(r'#define NK_ADHOC_LIST_URL\s+"https://"\s+NK_ADHOC_LIST_HOST\s+"([^"]*)"', header)
        self.assertIsNotNone(host, "NK_ADHOC_LIST_HOST")
        self.assertIsNotNone(url, "NK_ADHOC_LIST_URL must be https://NK_ADHOC_LIST_HOST/...")
        assert host is not None and url is not None
        self.assertEqual("https://" + host.group(1) + url.group(1), ADHOC_LIST_URL)
        impl = (REPO_ROOT / "src" / "player" / "adhoc_servers.c").read_text(encoding="utf-8")
        # The only URLs in the implementation are the shipped status addresses (#5842); the
        # list's icon, web, status and Discord links are never read.
        self.assertEqual(tuple(re.findall(r'https?://[^"]+', _c_code_without_comments(impl))),
                         ADHOC_STATUS_URLS)
        for status_url in ADHOC_STATUS_URLS:
            status_host = re.split(r"[/?]", status_url.removeprefix("https://"), maxsplit=1)[0]
            self.assertRegex(impl, rf'"{re.escape(status_host)}",\s*"{re.escape(status_url)}"')
        for field in ("icon", "web", "status_xml", "status_web", "discord", "description"):
            self.assertNotIn(f'"{field}"', impl)
        shipped = re.search(r"static const char s_shipped_json\[\]\s*=\s*(.*?);", impl, re.DOTALL)
        self.assertIsNotNone(shipped)
        assert shipped is not None
        hosts = tuple(re.findall(r'host\\":\\"([^\\"]+)', shipped.group(1)))
        self.assertEqual(hosts, ADHOC_SHIPPED_LIST_HOSTS)
        self.assertLessEqual(set(ADHOC_RELAY_PRESETS), set(hosts))
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for documented in (ADHOC_LIST_HOST, *ADHOC_SHIPPED_LIST_HOSTS):
            self.assertIn(f"`{documented}`", setup)
        rows = [line for line in setup.splitlines() if line.startswith("| Online play server list |")]
        self.assertEqual(len(rows), 1)
        self.assertIn(f"`{ADHOC_LIST_HOST}` (HTTPS)", rows[0])

    def test_player_count_is_asked_only_by_its_card_and_documented(self) -> None:
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        rows = [line for line in setup.splitlines() if line.startswith("| Online player count |")]
        self.assertEqual(len(rows), 1)
        for url in ADHOC_STATUS_URLS:
            host = re.split(r"[/?]", url.removeprefix("https://"), maxsplit=1)[0]
            self.assertIn(f"`{host}`", rows[0])
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        page = main[main.index("static void player_counts_page("):]
        self.assertLess(page.index("if (!player_app_online_counts_allowed(app)) return;"),
                        page.index("SDL_CreateThread("))
        state = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        allowed = state[state.index("bool player_app_online_counts_allowed("):]
        allowed = allowed[:allowed.index("}")]
        self.assertIn("player_app_online_play_consented(&app->settings)", allowed)
        text = (REPO_ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8")
        self.assertIn("NK_UI_EN_SETTINGS_ONLINE_CONSENT_PLAYER_COUNT", text)

    def test_cover_art_reaches_only_its_documented_libretro_host(self) -> None:
        header = (REPO_ROOT / "src" / "player" / "cover_art.h").read_text(encoding="utf-8")
        host = re.search(r'#define NK_COVER_ART_HOST\s+"([^"]*)"', header)
        prefix = re.search(
            r'#define NK_COVER_ART_BOXARTS_URL_PREFIX\s+(?:\\\s*\n\s*)?"https://"\s+NK_COVER_ART_HOST\s+"([^"]*)"',
            header,
        )
        self.assertIsNotNone(host, "NK_COVER_ART_HOST")
        self.assertIsNotNone(prefix, "NK_COVER_ART_BOXARTS_URL_PREFIX")
        assert host is not None and prefix is not None
        self.assertIn(host.group(1), COVER_ART_HOSTS)
        self.assertEqual(prefix.group(1), "/Sony%20-%20PlayStation%20Portable/Named_Boxarts/")
        impl = (REPO_ROOT / "src" / "player" / "cover_art.c").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"https?://[A-Za-z0-9.-]+", impl), [])
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        for documented_host in sorted(COVER_ART_HOSTS):
            self.assertIn(f"`{documented_host}`", setup)
        pstate = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        self.assertIn("settings->download_cover_art = false;", pstate)

    def test_steam_art_reaches_only_its_two_documented_hosts(self) -> None:
        header = (REPO_ROOT / "src" / "player" / "steam_art.h").read_text(encoding="utf-8")
        impl = (REPO_ROOT / "src" / "player" / "steam_art.c").read_text(encoding="utf-8")
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        builder = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        pstate = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        hosts = dict(re.findall(r'#define NK_STEAM_ART_(API|IMAGE)_HOST "([^"]*)"', header))
        self.assertEqual(hosts, {"API": STEAM_ART_API_HOST, "IMAGE": STEAM_ART_IMAGE_HOST})
        self.assertIn('#define NK_STEAM_ART_API_URL_PREFIX "https://" NK_STEAM_ART_API_HOST "/api/v2/"',
                      header)
        self.assertEqual(re.findall(r"https?://[A-Za-z0-9.-]+", impl), [])
        # The key goes through the one keyed GET, to the API host; the picture's request has none.
        self.assertEqual(impl.count("package_builder_native_transport_get_with_key("), 1)
        self.assertRegex(impl, r"package_builder_native_transport_get_with_key\(options, url, "
                               r"NK_STEAM_ART_API_HOST,\s*key, response\)")
        self.assertRegex(impl, r'package_builder_native_transport_request\(options, url, '
                               r'NK_STEAM_ART_IMAGE_HOST, "GET",\s*NULL, NULL, 0u, response\)')
        self.assertNotIn("get_with_key", main)
        keyed = builder.split("bool package_builder_native_transport_get_with_key(", 1)[1]
        keyed = keyed.split("\n}\n", 1)[0]
        self.assertIn("strchr(key_host, ';')", keyed)
        self.assertRegex(keyed, r'k_native_request\(options, url, key_host, response, "GET", NULL, '
                                r"NULL, 0u, false, false,\s*key\)")
        # Off by default, and one place starts the worker, after the page's own check of the switch
        # and the key.
        self.assertIn("settings->steam_artwork = false;", pstate)
        self.assertEqual(len(re.findall(r"SDL_CreateThread\(player_steam_art_thread", main)), 1)
        tick = main.split("static void player_steam_art_tick(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(tick.index("if (nk_steam_art_page_take(page, app->settings.steam_artwork, key,"),
                        tick.index("SDL_CreateThread(player_steam_art_thread"))
        # No key ships, and none is printed or logged.
        for text in (impl, main, pstate):
            for call in re.findall(r"\b(?:printf|fprintf|player_dev_log_add)\([^;]*;", text):
                self.assertNotRegex(call, r"\bsteam_art_key\b|\btask(?:\.|->)key\b")
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        network_use = setup.split("### Network use", 1)[1].split("\n### ", 1)[0]
        catalog = (REPO_ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8")
        consent = "".join(re.findall(r"^#define NK_UI_EN_SETTINGS_STEAM_ART_SEND_\w+ (.+)$", catalog,
                                     re.MULTILINE))
        for host in (STEAM_ART_API_HOST, STEAM_ART_IMAGE_HOST):
            self.assertIn(f"`{host}`", network_use)
            self.assertIn(host, consent)
        # Both hosts get the program's name with every request, so the page and the guide name it.
        agents = re.findall(r'#define NK_STEAM_ART_USER_AGENT "([^"]+)"', header)
        self.assertEqual(len(agents), 1)
        self.assertIn(agents[0], consent)
        self.assertIn(f"`{agents[0]}`", network_use)

    def test_achievements_name_only_the_retroachievements_server(self) -> None:
        header = (REPO_ROOT / "src" / "core" / "nk_achievements.h").read_text(encoding="utf-8")
        host = re.search(r'#define NK_ACH_HOST\s+"([^"]*)"', header)
        prefix = re.search(r'#define NK_ACH_URL_PREFIX\s+"https://"\s+NK_ACH_HOST\s+"/"', header)
        self.assertIsNotNone(host, "NK_ACH_HOST")
        assert host is not None
        self.assertEqual(host.group(1), ACHIEVEMENTS_HOST)
        self.assertIsNotNone(prefix, "NK_ACH_URL_PREFIX must be https://NK_ACH_HOST/")
        # The badge pictures come from the image host rcheevos itself builds badge URLs for,
        # over HTTPS, under /Badge/ only.
        badge_host = re.search(r'#define NK_ACH_BADGE_HOST\s+"([^"]*)"', header)
        self.assertIsNotNone(badge_host, "NK_ACH_BADGE_HOST")
        assert badge_host is not None
        self.assertEqual(badge_host.group(1), ACHIEVEMENTS_BADGE_HOST)
        self.assertRegex(header, r'#define NK_ACH_BADGE_URL_PREFIX\s+"https://"\s+NK_ACH_BADGE_HOST'
                                 r'\s+"/Badge/"')
        rapi = (REPO_ROOT / ACHIEVEMENTS_VENDORED_TREE / "src" / "rapi" /
                "rc_api_common.c").read_text(encoding="utf-8")
        self.assertIn(f'#define RETROACHIEVEMENTS_IMAGE_HOST "https://{ACHIEVEMENTS_BADGE_HOST}"',
                      rapi)
        # docs/SETUP.md "Network use" and docs/ONLINE_FEATURES.md list both hosts and say the
        # feature is off by default.
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        online = (REPO_ROOT / "docs" / "ONLINE_FEATURES.md").read_text(encoding="utf-8")
        for documented_host in (ACHIEVEMENTS_HOST, ACHIEVEMENTS_BADGE_HOST):
            self.assertIn(f"`{documented_host}`", setup)
            self.assertIn(f"`{documented_host}`", online)
        self.assertIn("**RetroAchievements** is off by default.", setup)
        self.assertNotIn("fetches no badge image", setup + online)
        # No other host literal in the bridge: the gate is the one place a host is named.
        bridge = (REPO_ROOT / "src" / "core" / "nk_achievements.c").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"https?://[A-Za-z0-9.-]+", bridge), [])
        # Nor does it move rc_client to another host; only achievements-selftest does, to prove
        # the gate refuses it.
        self.assertEqual(re.findall(r"\brc_(?:client|api)_set_host\b", bridge), [])
        offenders = []
        for rel in ACHIEVEMENTS_NO_NETWORK_PATHS:
            match = NETWORK_EGRESS_PATTERN.search((REPO_ROOT / rel).read_text(encoding="utf-8"))
            if match:
                offenders.append(f"{rel}: {match.group(0).strip()}")
        vendored = sorted((REPO_ROOT / ACHIEVEMENTS_VENDORED_TREE).rglob("*"))
        self.assertTrue(any(path.suffix == ".c" for path in vendored), "rcheevos is vendored")
        for path in vendored:
            if path.is_file() and path.suffix in (".c", ".h"):
                text = path.read_text(encoding="utf-8", errors="replace")
                match = NETWORK_EGRESS_PATTERN.search(text)
                if match:
                    offenders.append(f"{path.relative_to(REPO_ROOT).as_posix()}: {match.group(0)}")
        self.assertEqual(offenders, [], "the achievements bridge and rcheevos open no connection")

    def test_achievements_consent_and_sign_in_are_launcher_pages(self) -> None:
        # #1316: the consent is the launcher's own card and the sign-in its own page, not SDL's
        # message box or Windows' credential dialog. The card names the two hosts through the
        # bridge's own macros, so it names exactly the hosts the client uses.
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertNotIn("RetroAchievements consent", main)
        self.assertNotIn("player_achievements_consent", main)
        self.assertIn("player_app_open_achievements_card(app)", main)
        shared = (REPO_ROOT / "src" / "player" / "ui" / "scr_shared.h").read_text(encoding="utf-8")
        self.assertRegex(shared, r"#define SCR_ACHIEVEMENTS_HOST NK_ACH_HOST\b")
        self.assertRegex(shared, r"#define SCR_ACHIEVEMENTS_BADGE_HOST NK_ACH_BADGE_HOST\b")
        card = (REPO_ROOT / "src" / "player" / "ui" / "scr_settings.c").read_text(encoding="utf-8")
        card = card[card.index("case PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD: {"):
                    card.index("case PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN: {")]
        catalog = (REPO_ROOT / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        entries = dict(re.findall(r"^#define NK_UI_EN_(\w+) (.+)$", catalog, re.MULTILINE))
        # Check the content selected by the consent card, including every displayed hostname.
        card = re.sub(r"\bNK_UI_STR\((\w+)\)", lambda match: entries[match[1]], card)
        self.assertIn("SCR_ACHIEVEMENTS_HOST", card)
        self.assertIn("SCR_ACHIEVEMENTS_BADGE_HOST", card)
        self.assertNotRegex(card, r"[A-Za-z0-9-]+\.(?:org|com|net)\b",
                            "the card names its hosts only through the bridge's macros")
        # No credential dialog is left anywhere: the password is typed in the launcher's form.
        for rel in ("src/core/nk_platform.h", "src/core/nk_platform_win32.c",
                    "src/core/nk_platform_posix.c", "src/player/main.c"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertNotIn("CredUIPrompt", text, rel)
            self.assertNotIn("credui.dll", text, rel)
            self.assertNotIn("nk_platform_credential_prompt", text, rel)
        # SIGN IN sends the password once: one password sign-in in main.c, in the form's submit,
        # which takes the password out of the form (wiping it there) and wipes its own copy.
        self.assertEqual(main.count("nk_ach_begin_login_with_password("), 1)
        submit = main[main.index("static bool player_achievements_submit_sign_in(PlayerRun *run) {"):]
        submit = submit[:submit.index("\n}\n")]
        self.assertIn("nk_ach_begin_login_with_password(run->achievements, username, password)",
                      submit)
        self.assertLess(submit.index("player_ui_nk_take_sign_in("),
                        submit.index("nk_ach_begin_login_with_password("))
        self.assertIn("nk_secure_zero(password, sizeof password);", submit)
        # Only the token the server answers with is stored, never the form's password. It goes
        # through player_ach_credential_write, to the platform's store (in a UI regression build,
        # the run's memory, #4760).
        # Steam artwork's key (#2810) has a store entry of its own.
        writes = [call for call in
                  re.findall(r"\b(?:nk_platform|player_ach)_credential_write\([^;]*\);", main)
                  if "k_steam_art_credential_target" not in call]
        self.assertTrue(writes)
        for call in writes:
            self.assertIn("token", call)
            self.assertNotIn("password", call)
        # Cancel or Back on the form while SIGN IN is on its way ends that sign-in, and its
        # answer stores nothing: LOGIN_OK checks the abandonment before it writes a credential.
        login_ok = main[main.index("case NK_ACH_EVENT_LOGIN_OK:"):
                        main.index("case NK_ACH_EVENT_LOGIN_FAILED:")]
        self.assertLess(login_ok.index("if (run->achievements_login_abandoned)"),
                        login_ok.index("player_ach_credential_write("))
        abandon = main[main.index("if (app->achievements_sign_in_abandoned)"):
                       main.index("NkAchEvent events[NK_ACH_EVENT_QUEUE];")]
        self.assertIn("nk_ach_logout(run->achievements);", abandon)
        # --view=achievements-sign-in is a preview: it never turns the switch on, so nothing is
        # saved or started, and SIGN IN refuses it before anything is sent.
        view = main[main.index('strcmp(test_view, "achievements-sign-in") == 0'):
                    main.index('strcmp(test_view, "online-play-servers") == 0')]
        self.assertNotIn("achievements_enabled", view)
        self.assertIn("app->achievements_preview = ", view)
        self.assertLess(submit.index("run->app.achievements_preview"),
                        submit.index("nk_ach_begin_login_with_password("))

    def test_achievements_use_the_player_native_transport(self) -> None:
        # rc_client's only egress is the player's already allowlisted WinHTTP facility.
        source = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertIn("package_builder_native_transport_request", source)
        self.assertIn("NK_ACH_HOST", source)
        # The achievements request has an exact API or badge host. The cheat database
        # and news each have their own tested GET and consent action.
        uses = re.findall(r"package_builder_native_transport\w*", source)
        # The leg sends through it, or in a UI regression build through the seam that answers
        # from files (#4760); the shipped player's seam is NULL.
        self.assertIn("PlayerUiTestHttpRequest send = player_ui_test_achievements_transport();\n"
                      "    if (!send) send = package_builder_native_transport_request;", source)
        calls = re.findall(
            r"\bsend\(\s*&options,\s*job->url,\s*"
            r"job->badge \? NK_ACH_BADGE_HOST : NK_ACH_HOST,", source)
        seam = (REPO_ROOT / "src" / "player" / "player_ui_test.h").read_text(encoding="utf-8")
        shipped = seam[seam.index("#else /* shipped player: the hooks do nothing */"):]
        self.assertIn("static inline PlayerUiTestHttpRequest player_ui_test_achievements_transport"
                      "(void) {\n    return NULL;\n}", shipped)
        # A UI regression build answers from files or loopback. A NULL
        # there would send the leg through WinHTTP on Windows (#5286).
        ui_test = (REPO_ROOT / "src" / "player" / "player_ui_test.c").read_text(encoding="utf-8")
        self.assertIn("PlayerUiTestHttpRequest player_ui_test_achievements_transport(void) {\n"
                      "    return player_ach_test_request;\n}", ui_test)
        self.assertRegex(ui_test, r"\nstatic bool player_ach_test_request\(void \*options, "
                                  r"const char \*url, const char \*allowed_hosts,")
        # Two package_builder_native_transport() uses only ask whether this build can fetch the
        # news (#5061) and covers (#5663) at all: they send nothing.
        # Check online features (#4759) adds its one RetroAchievements request and the native GET
        # of cover art, the cheat database and the update check.
        self.assertCountEqual(uses, ["package_builder_native_transport_request"] * 3 +
                                    ["package_builder_native_transport_get_following"] +
                                    ["package_builder_native_transport"] * 6)
        self.assertIn("run->app.news_available = player_ui_test_news_transport() != NULL ||\n"
                      "                              package_builder_native_transport() != NULL;",
                      source)
        self.assertIn("run->app.cover_art_available = !player_ui_test_cover_art_no_transport() &&\n"
                      "                                   (player_ui_test_cover_art_transport() != NULL ||\n"
                      "                                    package_builder_native_transport() != NULL);",
                      source)
        self.assertEqual(len(calls), 1)
        # Every request names this player in the form RetroAchievements documents, made once by
        # the bridge (achievements-selftest checks its text): product/version (system) rcheevos.
        self.assertIn("nk_ach_user_agent(NK_PLAYER_VERSION, system, run->achievements_user_agent,",
                      source)
        self.assertIn("nk_platform_os_description(system, sizeof system)", source)
        self.assertIn("PackageHttpOptions options = {job->user_agent, job->cancel};", source)
        # Audit F-32444050: shutdown ends the request on its way before it waits for the HTTP
        # thread, so it does not wait out WinHTTP's timeouts (test_package_builder checks that a
        # cancelled request is refused before anything is opened).
        shutdown = source[source.index("static void player_achievements_shutdown(PlayerRun *run) {"):]
        shutdown = shutdown[:shutdown.index("\n}\n")]
        self.assertLess(shutdown.index("package_http_cancel(run->ach_http_cancel);"),
                        shutdown.index("SDL_WaitThread(job->thread, NULL);"))
        self.assertIn("job->cancel = run->ach_http_cancel;", source)
        # Review of #2890: every WinHTTP call on a request starts between package_http_call_begin
        # and _end (WINHTTP_REQUEST_CALL), so none request_uses a handle the cancel closed
        # (test_package_builder runs that protocol with a fake handle).
        transport = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        windows = transport[transport.index("typedef struct WinHttpDownload {"):
                            transport.index("/* The native senders behind the two entry points")]
        request_uses: int = sum(line.count("WINHTTP_REQUEST(state)")
                                for line in windows.splitlines() if not line.startswith("#define"))
        self.assertGreater(request_uses, 0)
        wrapped = re.findall(r"WINHTTP_REQUEST_CALL\(state, WinHttp\w+\(\s*WINHTTP_REQUEST\(state\)",
                             windows)
        self.assertEqual(request_uses, len(wrapped))
        self.assertNotRegex(windows, r"WinHttp\w+\(\s*(?:state->request|\(HINTERNET\)state)")
        self.assertNotRegex(source, r'"NakagawaRecomp/%')
        header = (REPO_ROOT / "src" / "core" / "nk_achievements.h").read_text(encoding="utf-8")
        self.assertIn('#define NK_ACH_USER_AGENT_PRODUCT "NakagawaRecomp"', header)
        bridge = (REPO_ROOT / "src" / "core" / "nk_achievements.c").read_text(encoding="utf-8")
        self.assertIn("rc_client_get_user_agent_clause(", bridge)

    def test_documented_user_agent_names_the_vendored_rcheevos(self) -> None:
        # The rcheevos part of the user agent is whatever the vendored rc_version.h says
        # (achievements-selftest checks the clause against RCHEEVOS_VERSION_STRING); the examples
        # the documentation gives must name that same version, in its short form when the patch
        # number is 0, so an rcheevos update that changes it fails here until they follow.
        version_h = (REPO_ROOT / "third_party" / "rcheevos" / "src" / "rc_version.h").read_text(
            encoding="utf-8")
        parts = {}
        for name in ("MAJOR", "MINOR", "PATCH"):
            match = re.search(rf"^#define RCHEEVOS_VERSION_{name} (\d+)$", version_h, re.MULTILINE)
            self.assertIsNotNone(match, f"rc_version.h defines RCHEEVOS_VERSION_{name}")
            assert match is not None
            parts[name] = int(match.group(1))
        self.assertIn("#if RCHEEVOS_VERSION_PATCH > 0", version_h)
        expected = f"rcheevos/{parts['MAJOR']}.{parts['MINOR']}"
        if parts["PATCH"] > 0:
            expected += f".{parts['PATCH']}"
        for rel in ("docs/SETUP.md", "docs/ONLINE_FEATURES.md"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            examples = re.findall(r"NakagawaRecomp/\d[\d.]* \([^)]*\) (rcheevos/[\d.]+)", text)
            self.assertTrue(examples, f"{rel} gives an example user agent")
            self.assertEqual(sorted(set(examples)), [expected],
                             f"{rel}'s example user agent names the vendored rcheevos")

    def test_achievements_are_softcore_only_and_off_by_default(self) -> None:
        # Owner decision 2026-11-20: softcore only. Nothing turns hardcore on: the bridge only ever
        # turns it off, and neither the player nor the runtime has a setting, flag or variable
        # for it (achievements-selftest proves a hardcore request is refused and never sent).
        bridge = (REPO_ROOT / "src" / "core" / "nk_achievements.c").read_text(encoding="utf-8")
        calls = re.findall(r"rc_client_set_hardcore_enabled\(\s*[^,]+,\s*([^)]*)\)", bridge)
        self.assertTrue(calls, "the bridge turns hardcore off")
        self.assertEqual(sorted(set(calls)), ["0"])
        self.assertIn("ach_request_claims_hardcore(request->post_data)", bridge)
        for rel in ("src/player/main.c", "src/player/player_state.c", "src/player/player_state.h",
                    "src/player/ui/player_ui_nk.c", "src/player/ui/scr_settings.c", "src/rt/gui.c"):
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            self.assertNotRegex(text, r"rc_client_set_hardcore_enabled|hardcore_enabled\s*=|"
                                      r"NK_[A-Z_]*HARDCORE|--hardcore", rel)
        # Off by default: a settings file without the key, or a new install, keeps it off.
        state = (REPO_ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        self.assertIn("settings->achievements_enabled = false;", state)
        self.assertNotRegex(state, r"achievements_enabled\s*=\s*true")
        # Cheats, the 60 FPS game-logic package and a game loaded elsewhere turn it off for the
        # launch, with the reason.
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertIn("player_launch_achievements_block(work)", main)
        # That answer ends the launch's part here: nothing about the game is identified or asked
        # for before it, and the branch that refuses returns (#5659).
        launch = main.split("player_achievements_prepare_launch(PlayerRun *run, PlayerLaunchWork *work) {", 1)[1].split("\n}\n", 1)[0]
        refused = launch.index("if (blocked) {")
        for call in ("nk_ach_psp_hash_iso(", "nk_platform_guest_memory_channel_create(", "nk_ach_begin_load_game("):
            self.assertLess(refused, launch.index(call), call)
        branch = launch[refused:].split("\n    }\n", 1)[0]
        self.assertRegex(branch, r"\n        return;$", "a refused launch goes no further")
        ui = (REPO_ROOT / "src" / "player" / "ui" / "player_ui_nk.c").read_text(encoding="utf-8")
        self.assertEqual(ui.count("player_app_achievements_block(app, "), 2)
        # Switching it off stops every request: the bridge goes offline.
        self.assertIn("nk_ach_set_online(run->achievements, false);", main)

    def test_achievement_token_storage_uses_no_plain_file_fallback(self) -> None:
        win32 = (REPO_ROOT / "src" / "core" / "nk_platform_win32.c").read_text(encoding="utf-8")
        posix = (REPO_ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")

        def credential_section(source: str) -> str:
            start = source.index("bool nk_platform_credential_store_available(void)")
            end = source.index("bool nk_platform_guest_memory_channel_create", start)
            return source[start:end]

        windows_store = credential_section(win32)
        other_platform = credential_section(posix)
        self.assertIn("CredReadW(", windows_store)
        self.assertIn("CredWriteW(", windows_store)
        self.assertIn("CRED_PERSIST_LOCAL_MACHINE", windows_store)
        self.assertIn("CredDeleteW(", windows_store)
        self.assertNotRegex(windows_store, r"\b(?:fopen|_wfopen|CreateFileW|WriteFile)\s*\(")
        self.assertIn("return false;", other_platform)
        self.assertNotRegex(other_platform, r"\b(?:fopen|_wfopen|open|write)\s*\(")
        self.assertIn("nk_platform_credential_write(k_ach_credential_target", main)
        self.assertIn("nk_platform_credential_read(k_ach_credential_target", main)
        self.assertIn("nk_platform_credential_delete(k_ach_credential_target", main)
        self.assertNotIn("achievements_token", main)
        # A UI regression build keeps the token in the run's memory (#4760), never in a file.
        harness = (REPO_ROOT / "src" / "player" / "player_ui_test.c").read_text(encoding="utf-8")
        store = harness[harness.index("static char s_ui_test_ach_username["):
                        harness.index("/* One key file of NK_UI_TEST_UPDATE_DIR")]
        self.assertIn("nk_secure_zero(s_ui_test_ach_token, sizeof(s_ui_test_ach_token));", store)
        self.assertNotRegex(store, r"\b(?:fopen|nk_fopen\w*|_wfopen|open|write|fwrite)\s*\(")

    def test_offline_achievement_queue_is_private_and_token_free(self) -> None:
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        header = (REPO_ROOT / "src" / "core" / "nk_achievements.h").read_text(encoding="utf-8")
        bridge = (REPO_ROOT / "src" / "core" / "nk_achievements.c").read_text(encoding="utf-8")
        record = header.split("typedef struct NkAchPendingUnlock {", 1)[1].split("}", 1)[0]
        for field in ("char game_hash[33]", "uint32_t achievement_id", "uint64_t unlocked_at_utc"):
            self.assertIn(field, record)
        self.assertNotRegex(record, r"\b(?:username|password|token|secret)\b")
        # The player names the file, in the user's private folder, and hands the path to the
        # bridge; it formats nothing itself.
        start = main.index("static bool player_ach_queue_path(")
        end = main.index("static void player_achievements_collect_events", start)
        player_queue = main[start:end]
        for required in ("nk_platform_get_app_data_dir", "nk_platform_mkdir_p_private",
                         "nk_ach_save_queue_file(run->achievements, path)",
                         "nk_ach_load_queue_file(run->achievements, path, &report)"):
            self.assertIn(required, player_queue)
        self.assertNotRegex(player_queue, r"\b(?:fopen|nk_fopen_utf8|fwrite|fread)\s*\(")
        # The bridge reads and writes it (achievements-selftest runs that code on real files):
        # a private temporary file renamed into place, the three record fields, and for its
        # owner a tag, never an account name or a token.
        start = bridge.index("/* ---- the queue file")
        queue_code = bridge[start:]
        for required in ("nk_platform_fopen_private", "nk_rename_utf8",
                         "entries[i].game_hash", "entries[i].achievement_id",
                         "entries[i].unlocked_at_utc", "ach->pending_owner"):
            self.assertIn(required, queue_code)
        self.assertRegex(queue_code, r"\{'N', 'K', 'R', 'A', 'Q', '0', '0', '1'\}")
        encode = queue_code[queue_code.index("static uint8_t *ach_queue_encode("):
                            queue_code.index("typedef struct AchQueueFile")]
        self.assertNotRegex(encode, r"username|password|token|secret")
        self.assertIn("bool nk_ach_account_tag(const char *username", header)
        # The game never waits for the player's event loop: the guest-memory channel's own
        # thread evaluates each frame, and the loop handles no frame event.
        self.assertIn("nk_platform_guest_memory_channel_serve(&run->guest_memory_channel,", main)
        self.assertNotRegex(main, r"nk_platform_guest_memory_channel_(?:wait|ack)_frame")
        self.assertEqual(len(re.findall(r"\bnk_ach_frame\(", main)), 1)
        serve_start = main.index("static void player_ach_serve_frame(void *context) {")
        serve = main[serve_start:
                     main.index("static void player_achievements_stop_channel", serve_start)]
        self.assertIn("nk_ach_frame(run->achievements);", serve)
        self.assertNotRegex(serve, r"\bSDL_|\bapp\b")
        # A native UI regression run refuses every Achievements action that could connect or
        # read a credential before anything else; only the consent card's and the sign-in page's
        # opening and closing (player_app_* view changes, #1316) come before the refusal.
        action = main[main.index("static void player_achievements_settings_action(PlayerRun *run, "
                                 "PlayerUiSettingsOp op) {"):]
        guard = action.index("player_ui_test_active(&run->ui_test)")
        self.assertLess(guard, action.index("switch (op)"))
        before = action[action.index("{"):guard]
        self.assertEqual(sorted(set(re.findall(r"\b(player_\w+)\(", before))),
                         ["player_app_achievements_card_not_now",
                          "player_app_close_achievements_sign_in",
                          "player_app_close_achievements_sign_out",
                          "player_app_open_achievements_card",
                          "player_app_open_achievements_sign_in"])
        self.assertNotRegex(before, r"\bnk_(?:ach|platform)_")
        # NK_UI_TEST_ACH_DIR (#4760) uses files or loopback and an in-memory token store.
        # Only these wrappers reach the platform's store.
        self.assertIn("if (player_ui_test_active(&run->ui_test) && "
                      "!player_ui_test_achievements_from_files()) {", action)
        seam = (REPO_ROOT / "src" / "player" / "player_ui_test.h").read_text(encoding="utf-8")
        shipped = seam[seam.index("#else /* shipped player: the hooks do nothing */"):]
        self.assertIn("static inline bool player_ui_test_achievements_from_files(void) "
                      "{ return false; }", shipped)
        for op in ("read", "write", "delete"):
            wrapper = main[main.index(f"static bool player_ach_credential_{op}("):]
            wrapper = wrapper[:wrapper.index("\n}\n")]
            # The UI regression build takes the run's memory and the shipped player the
            # platform's store, in that order: swapped arms would write a UI run's synthetic
            # token to the PC's store (#5286).
            self.assertRegex(wrapper, rf"return PLAYER_UI_TEST_BUILD\s*"
                                      rf"\?\s*player_ui_test_credential_{op}\([^?:]*\)\s*"
                                      rf":\s*nk_platform_credential_{op}\(k_ach_credential_target")
        stores = re.findall(
            r"\bnk_platform_credential_(?:read|write|delete)\(\s*(k_\w+)", main)
        self.assertEqual(sorted(stores), ["k_ach_credential_target"] * 3 +
                         ["k_steam_art_credential_target"] * 3)
        # The queue is one account's, so the user's Sign out discards what is still waiting
        # (nk_ach_sign_out) and rewrites the file; only the switch turned off keeps the records.
        sign_out = main[main.index("static void player_achievements_end_account"):
                        main.index("static void player_achievements_collect_events")]
        self.assertIn("nk_ach_sign_out(run->achievements)", sign_out)
        self.assertIn("player_achievements_save_queue_or_report(run)", sign_out)
        action_start = main.index("static void player_achievements_sign_out(PlayerRun *run) {")
        action = main[action_start:
                      main.index("static void player_achievements_settings_action", action_start)]
        self.assertIn("player_achievements_end_account(run, removed)", action)
        self.assertNotIn("nk_ach_logout", action)

    def test_retroachievements_set_logic_is_never_written(self) -> None:
        # RetroAchievements' terms keep its trigger logic (each achievement's addresses and
        # conditions) its own: the set stays in rc_client's memory. achievements-selftest
        # (test_set_logic_stays_in_memory) checks what the bridge hands out; these read the
        # source for the places a set could otherwise reach a file or a log.
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        bridge = (REPO_ROOT / "src" / "core" / "nk_achievements.c").read_text(encoding="utf-8")
        # The bridge writes one file, the unlock queue, and prints nothing.
        writes = [m.start() for m in re.finditer(r'fopen\w*\([^;]*"[wa]b?\+?"', bridge)]
        self.assertEqual(len(writes), 1)
        self.assertGreater(writes[0], bridge.index("bool nk_ach_save_queue_file("))
        self.assertNotRegex(bridge, r"\b(?:fprintf|printf|vfprintf|fputs|puts)\s*\(")
        self.assertEqual([m.start() > writes[0] for m in re.finditer(r"\bfwrite\s*\(", bridge)],
                         [True])
        # rc_client's warnings name an address of the set: the DISABLED event carries the
        # bridge's own words instead.
        log = bridge[bridge.index("static void RC_CCONV ach_log("):]
        log = log[:log.index("\n}\n")]
        self.assertNotRegex(log, r"NULL,\s*message\)")
        self.assertIn("k_disabled_unreadable", log)
        self.assertIn("k_disabled_unparsed", log)
        # The player keeps an answer on disk only for a badge picture that decodes; the set's
        # answer is wiped from memory once rc_client has it.
        self.assertEqual(main.count("player_ach_job_cache_write(job);"), 1)
        self.assertIn("if (job->badge && body_ok && job->response_status == 200) "
                      "player_ach_job_cache_write(job);", main)
        cache = main[main.index("static void player_ach_job_cache_write(PlayerAchHttpJob *job) {"):]
        self.assertIn("player_ach_badge_decodes(", cache[:cache.index("\n}\n")])
        self.assertIn("nk_secure_zero(job->response_body, job->response_body_size);", main)

    def test_factory_reset_reports_a_credential_delete_failure(self) -> None:
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        reset = main[main.index("if (player_app_factory_reset_asked(app)) {"):
                     main.index("if (app->request_package_status_retry) {")]
        # The delete goes through the wrapper: a UI regression build confirms a factory reset
        # (test_settings_factory_reset_asks_then_moves_the_data_aside), and a direct platform
        # call there deleted the token of the PC that ran the tests (#5100).
        self.assertRegex(reset, r"const bool reset = deletes\s+"
                                r"\? player_app_factory_delete\(app, stamp, app->factory_delete_extra\)\s+"
                                r": player_app_factory_reset\(app, stamp\);")
        # Windows refuses to move a folder that the measurement still lists.
        settling = main[main.index("static bool player_factory_reset_settling(PlayerRun *run) {"):
                        main.index("static void player_frame_render(PlayerRun *run) {")]
        self.assertIn("player_storage_stop(&run->app, &run->storage, 0u)", settling)
        self.assertLess(reset.index("player_factory_reset_settling(run)"),
                        reset.index("player_app_factory_delete(app, stamp"))
        # What a reset could not delete is named to the person before the player quits.
        self.assertRegex(reset, r"if \(reset && app->factory_reset_leftover\[0\] && run->interactive_window &&"
                                r"[^{]*\{[^}]*ERROR_FACTORY_DELETE_LEFTOVER_FORMAT\),\s+"
                                r"app->factory_reset_leftover\);\s+player_host_show_simple_message_box\(")
        self.assertRegex(reset, r"if \(reset && nk_platform_credential_store_available\(\) &&\s+"
                                r"!player_ach_credential_delete\(\)\)")
        self.assertNotIn("nk_platform_credential_delete", reset)
        self.assertIn("player_host_show_simple_message_box(SDL_MESSAGEBOX_WARNING", reset)
        self.assertIn("Your RetroAchievements sign-in token could not be removed.", reset)

    def test_only_the_credential_wrappers_call_the_platform_store(self) -> None:
        # The UI regression build's player keeps the token in the run's memory (#4760), and that
        # holds only while every read, write and delete goes through main.c's three wrappers.
        # A call anywhere else, in the player or in a native test, reaches the store of the PC
        # that runs it (#5100).
        self.assertEqual(credential_store_callers(REPO_ROOT), {})
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        for op in ("read", "write", "delete"):
            wrapper = main[main.index(f"static bool player_ach_credential_{op}("):]
            wrapper = wrapper[:wrapper.index("\n}\n")]
            self.assertEqual(CREDENTIAL_STORE_USE.findall(wrapper),
                             [f"nk_platform_credential_{op}"])
            # Steam artwork's (#2810): a UI regression build takes the file its test names.
            wrapper = main[main.index(f"static bool player_steam_art_credential_{op}("):]
            wrapper = wrapper[:wrapper.index("\n}\n")]
            self.assertRegex(wrapper, rf"return PLAYER_UI_TEST_BUILD\s*"
                                      rf"\?\s*player_ui_test_steam_art_store_{op}\([^?:]*\)\s*"
                                      rf":\s*nk_platform_credential_{op}\(k_steam_art_credential_target")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for rel, text in (
                    ("src/core/nk_platform_posix.c",
                     "bool nk_platform_credential_delete(const char *target) {\n}\n"),
                    ("src/player/main.c",
                     "static bool player_ach_credential_delete(void) {\n"
                     "    return nk_platform_credential_delete(k_ach_credential_target);\n}\n"
                     "static void reset(void) {\n"
                     "    (nk_platform_credential_delete)(k_ach_credential_target);\n}\n"),
                    ("src/player/alias.h",
                     "#define STORE_DELETE nk_platform_credential_delete\n"),
                    ("src/core/nk_platform_other.c",
                     "bool (*store_delete)(const char *) = nk_platform_credential_delete;\n"),
                    ("src/player/player_state.c",
                     "bool ok = nk_platform_credential_store_available();\n"
                     "bool stored = nk_platform_credential_write(target, name, token);\n"),
                    ("tests/native/store_selftest.inc",
                     "int main(void) { return nk_platform_credential_read(t, u, 1, s, 1); }\n"),
                    ("tests/native/store_selftest.c",
                     "int main(void) { return !CredDeleteW(target, CRED_TYPE_GENERIC, 0); }\n")):
                (root / rel).parent.mkdir(parents=True, exist_ok=True)
                (root / rel).write_text(text, encoding="utf-8")
            self.assertEqual(credential_store_callers(root),
                             {"src/core/nk_platform_other.c": ["nk_platform_credential_delete"],
                              "src/player/alias.h": ["nk_platform_credential_delete"],
                              "src/player/main.c": ["nk_platform_credential_delete"],
                              "src/player/player_state.c": ["nk_platform_credential_write"],
                              "tests/native/store_selftest.c": ["CredDeleteW"],
                              "tests/native/store_selftest.inc": ["nk_platform_credential_read"]})

    @unittest.skipUnless(sys.platform.startswith("linux"), "needs Linux")
    @unittest.skipUnless(shutil.which("gcc"), "TOOLCHAIN_MISSING: no gcc on PATH")
    def test_launcher_unlock_queue(self) -> None:
        """#6397: run the launcher's queue functions with the real bridge, without SDL."""
        main = (REPO_ROOT / "src/player/main.c").read_text(encoding="utf-8")
        start = main.index("static bool player_ach_queue_path(")
        queue = main[start:main.index("static void player_achievements_rest_status(", start)]
        fields = main[main.index("bool achievements_queue_load_checked;"):
                      main.index("/* nk_ach_events_dropped when")]
        source = r"""
#include "nk_achievements.h"
#include "nk_types.h"
#include "nk_platform.h"
#include "nk_ui_text.h"
#include <assert.h>
#include <stdio.h>
typedef struct {
    NkAch *achievements;
    struct { bool factory_reset_done; } app;
""" + fields + "} PlayerRun;\n" + queue + r"""
int main(int argc, char **argv) {
    PlayerRun run = {0};
    assert(nk_platform_set_app_data_dir_override(argv[1]));
    run.achievements = nk_ach_create(NULL, NULL, NULL);
    assert(run.achievements);
    run.achievements_queue_load_checked = true;
    player_achievements_load_queue(&run);
    if (argc == 3) {
        assert(remove("achievements") == 0);
        assert(rename("saved", "achievements") == 0);
    }
    if (player_achievements_queue_saves_allowed(&run))
        assert(player_achievements_save_queue(&run));
    nk_ach_destroy(run.achievements);
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            bridge = REPO_ROOT / "third_party/rcheevos/src"
            exe = root / "queue"
            subprocess.run([
                "gcc", "-ffunction-sections", "-Wl,--gc-sections", "-Isrc/core", "-Isrc/ui",
                "-Ithird_party/rcheevos/include", "-Ithird_party/rcheevos/src", "-x", "c", "-",
                "src/core/nk_achievements.c", "src/core/nk_platform_posix.c", "src/core/nk_psp_keystore.c",
                "src/core/nk_shared_helpers.c",
                *bridge.glob("*.c"), *bridge.glob("rapi/*.c"), *bridge.glob("rcheevos/*.c"),
                bridge / "rhash/md5.c", "-lm", "-o", exe,
            ], input=source, cwd=REPO_ROOT, text=True, check=True)
            folder = root / "achievements"
            path = folder / "unlock-queue.bin"
            with self.subTest("folder returns before shutdown"):
                folder.write_bytes(b"not a directory")
                saved = root / "saved"
                saved.mkdir()
                record = b"NKRAQ001" + bytes.fromhex("02000000 01000000") + b"a" * 64 + b"\1" * 12
                (saved / path.name).write_bytes(record)
                subprocess.run([exe, root, "restore"], cwd=root, check=True)
                self.assertEqual(path.read_bytes(), record)
            with self.subTest("another damaged file"):
                path.write_bytes(b"second")
                first = folder / "unlock-queue.bin.unreadable"
                first.write_bytes(b"first")
                result = subprocess.run([exe, root], cwd=root, capture_output=True, text=True, check=True)
                self.assertTrue(path.is_file(), "saving resumes after the damaged file is safe")
                self.assertEqual(first.read_bytes(), b"first")
                self.assertEqual((folder / (first.name + ".2")).read_bytes(), b"second")
                self.assertIn(first.name + ".2", result.stderr)

    def test_achievement_account_and_channel_rules_in_the_player(self) -> None:
        # src/player/main.c has no native harness; these read its source for the rules the
        # audit of 2026-11-17 found broken (the bridge's side runs in achievements-selftest).
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        # A Sign out that waited for a sign-in's answer ends the account by the credential
        # delete's own result: a token still stored keeps its account's records.
        self.assertNotIn("(void)nk_platform_credential_delete(k_ach_credential_target)", main)
        self.assertNotIn("(void)player_ach_credential_delete()", main)
        self.assertNotIn("player_achievements_end_account(run, true)", main)
        sign_out = main[main.index("static void player_achievements_sign_out(PlayerRun *run) {"):]
        sign_out = sign_out[:sign_out.index("static void player_achievements_settings_action(")]
        self.assertEqual(sign_out.count("player_ach_credential_delete()"), 1)
        self.assertEqual(
            main.count("player_achievements_end_account(run, player_ach_credential_delete());"), 2)
        # Turning the switch off completes a pending Sign out instead of cancelling it.
        action = main[main.index("static void player_achievements_settings_action(PlayerRun *run, "
                                 "PlayerUiSettingsOp op) {"):]
        action = action[:action.index("\n}\n")]
        toggle_off = action[action.index("if (app->settings.achievements_enabled) {"):
                            action.index('"RetroAchievements is off."')]
        self.assertNotIn("run->achievements_signout_pending = false;\n            if", toggle_off)
        self.assertNotRegex(toggle_off, r"achievements_login_pending\)\s*run->achievements_"
                                        r"signout_pending = false")
        self.assertLess(toggle_off.index("if (run->achievements_signout_pending) {"),
                        toggle_off.index("player_achievements_end_account(run, removed);"))
        deletion = "player_ach_credential_delete();"
        self.assertEqual(action.count(deletion), 1)
        self.assertEqual(toggle_off.count(deletion), 1)
        self.assertLess(toggle_off.index(deletion),
                        toggle_off.index("player_achievements_end_account(run, removed);"))
        # After a factory reset no queue file is written: every save goes through the guard.
        guard = main[main.index("static bool player_achievements_queue_saves_allowed("):]
        guard = guard[:guard.index("\n}\n")]
        self.assertIn("!run->app.factory_reset_done", guard)
        calls = [m.start() for m in re.finditer(r"\(void\)player_achievements_save_queue\(run\)|"
                                                 r"player_achievements_save_queue\(run\)\)", main)]
        self.assertEqual(len(calls), 2, "the shutdown save and save_queue_or_report")
        for at in calls:
            self.assertIn("player_achievements_queue_saves_allowed(run)", main[at - 200:at])
        # A runtime that never opened the guest-memory channel by the time its window is up
        # ends the achievements for that run, by name, instead of looking live.
        frame = main[main.index("nk_platform_guest_memory_channel_serving(&run->guest_memory_"
                                "channel) < 0"):]
        frame = frame[:frame.index("player_update_poll(app);")]
        self.assertIn("app->child_window_ready", frame)
        self.assertIn("!nk_platform_guest_memory_channel_runtime_attached(&run->guest_memory_"
                      "channel)", frame)
        self.assertIn("player_achievements_stop_channel(run);", frame)

    def test_achievement_status_wipes_and_channel_end_in_the_player(self) -> None:
        # src/player/main.c has no native harness; these read its source for the rules the
        # second pass of the audit of 2026-11-17 found broken (the bridge's side of the aborted
        # sign-in and of the UTF-8 cuts runs in achievements-selftest).
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        events = main[main.index("static void player_achievements_collect_events(PlayerRun *run) {"):]
        events = events[:events.index("\n}\n")]
        # Secrets are wiped by the one shared helper, never a second loop of the player's own.
        self.assertIn('#include "nk_psp_keystore.h"', main)
        self.assertNotIn("player_secure_clear", main)
        self.assertGreaterEqual(main.count("nk_secure_zero("), 10)
        # An empty answer gets its one-byte body in one place, under finished:.
        self.assertEqual(main.count("job->response_body = (char *)calloc(1u, 1u);"), 1)
        # A sign-in that the switch turned off aborted keeps "RetroAchievements is off.".
        failed = events[events.index("case NK_ACH_EVENT_LOGIN_FAILED:"):]
        failed = failed[:failed.index("break;")]
        self.assertLess(failed.index("} else if (!app->settings.achievements_enabled) {"),
                        failed.index("event->kind == NK_ACH_EVENT_LOGIN_UNREACHABLE"))
        # A game whose set did not load stops the frame service, and keeps the arena mapped
        # for a runtime that may not have opened it yet; the game's exit closes it.
        game_failed = events[events.index("case NK_ACH_EVENT_GAME_FAILED:"):]
        game_failed = game_failed[:game_failed.index("break;")]
        self.assertIn("player_achievements_end_frames(run);", game_failed)
        end_frames = main[main.index("static void player_achievements_end_frames(PlayerRun *run) {"):]
        end_frames = end_frames[:end_frames.index("\n}\n")]
        self.assertIn("nk_platform_guest_memory_channel_stop(&run->guest_memory_channel);",
                      end_frames)
        self.assertNotIn("nk_platform_guest_memory_channel_close", end_frames)
        self.assertIn("(run->guest_memory_channel_active || run->guest_memory_channel.view)) {\n"
                      "        player_achievements_stop_channel(run);", main)
        # RetroAchievements text is cut at a UTF-8 character, never by a bare byte count.
        ra = main[main.index("static int player_utf8_fit("):
                  main.index("static void player_achievements_sign_in_stored(")]
        self.assertIsNone(re.search(r"%\.[0-9]+s", ra), "a byte-count cut of RA text")
        self.assertEqual(ra.count("player_utf8_fit("), 8,
                         "the helper, five events (a loaded set's toast, a completed set's toast "
                         "and status line among them), the dropped-notices line")
        # The list's rows hold the bridge's whole display text, already cut at a character
        # (ach_copy_text), so the player copies it and never cuts it again.
        self.assertIn("_Static_assert(PLAYER_ACHIEVEMENT_TITLE_MAX >= NK_ACH_DISPLAY_TITLE_MAX,", ra)
        self.assertIn("_Static_assert(PLAYER_ACHIEVEMENT_DESCRIPTION_MAX >= "
                      "NK_ACH_DISPLAY_DESCRIPTION_MAX,", ra)
        # The arena's size is one constant, the runtime's SR_GUEST_ARENA_SIZE, asserted equal.
        platform = (REPO_ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8")
        recomp = (REPO_ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        gui = (REPO_ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        platform_size = re.search(r"#define NK_GUEST_MEMORY_ARENA_SIZE (0x[0-9a-fA-F]+)u", platform)
        runtime_size = re.search(r"#define SR_GUEST_ARENA_SIZE (0x[0-9a-fA-F]+)u", recomp)
        self.assertIsNotNone(platform_size)
        self.assertIsNotNone(runtime_size)
        assert platform_size is not None and runtime_size is not None
        self.assertEqual(int(platform_size.group(1), 16), int(runtime_size.group(1), 16))
        self.assertIn("_Static_assert(SR_GUEST_ARENA_SIZE == NK_GUEST_MEMORY_ARENA_SIZE,", gui)
        self.assertIn("NK_GUEST_MEMORY_ARENA_SIZE)) {", main)
        self.assertNotIn("0x0c000000u", main)

    def test_achievement_game_end_drops_and_wipes_in_the_player(self) -> None:
        # src/player/main.c has no native harness (F-1993e125, F-176e1086); these read its
        # source for the rules the review of 2026-11-20 found missing (the bridge's side of each
        # runs in achievements-selftest, the transport's in test_package_builder).
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")

        def body(signature: str) -> str:
            text = main[main.index(signature):]
            return text[:text.index("\n}\n")]

        # The game's end unloads it from rc_client, so no Rich Presence ping follows it.
        for signature in ("static void player_achievements_stop_channel(PlayerRun *run) {",
                          "static void player_achievements_end_frames(PlayerRun *run) {"):
            self.assertIn("nk_ach_unload_game(run->achievements);", body(signature), signature)
        # Notices the bridge dropped are counted, logged by name once per change and shown.
        events = body("static void player_achievements_collect_events(PlayerRun *run) {")
        self.assertIn("player_achievements_report_dropped_events(run);", events)
        dropped = body("static void player_achievements_report_dropped_events(PlayerRun *run) {")
        self.assertIn("nk_ach_events_dropped(run->achievements)", dropped)
        self.assertIn("run->achievements_events_dropped_seen", dropped)
        self.assertIn("nk_ach_events_dropped=%u", dropped)
        self.assertIn("app->achievements_status", dropped)
        # The worker's read buffer and every outgrown answer buffer are wiped before release.
        worker = body("static int SDLCALL player_ach_http_thread_main(void *userdata) {")
        self.assertIn("nk_secure_zero(chunk, sizeof chunk);",
                      worker[worker.index("finished:"):])
        self.assertLess(worker.index("unsigned char chunk["), worker.index("goto finished;"))
        append = body("static bool player_ach_response_append(")
        self.assertNotIn("realloc(", append)
        self.assertIn("nk_secure_zero(job->response_body, *capacity);", append)
        # A request the transport refused before sending is a named client error, not a retry.
        refused = worker[worker.index("if (response.refused) {"):]
        refused = refused[:refused.index("goto finished;")]
        self.assertIn("job->response_status = NK_ACH_HTTP_CLIENT_ERROR;", refused)
        self.assertIn("response.refused", refused[refused.index("player_ach_response_append("):])
        # The shutdown save's failure is reported by name, never discarded.
        self.assertNotIn("(void)player_achievements_save_queue(run)", main)
        shutdown = body("static void player_achievements_shutdown(PlayerRun *run) {")
        self.assertIn("!player_achievements_save_queue(run))", shutdown)
        self.assertIn("unlock-queue.bin could not be saved at", shutdown)

    def test_achievements_selftest_declares_rcheevos_libc_on_linux(self) -> None:
        # The selftest builds the vendored rcheevos with the core's strict -std=c99. glibc then
        # declares no strdup, strcasecmp or strncasecmp; GCC 13 only warns and takes strdup to
        # return int, cutting its pointer on 64-bit hosts. Linux gets the declarations, as the
        # CMake player build does, and an implicit declaration fails the gate everywhere.
        mk = (REPO_ROOT / "mk" / "native_ui_tests.mk").read_text(encoding="utf-8")
        recipe = mk[mk.index("define ACHIEVEMENTS_SELFTEST_CMD"):]
        recipe = recipe[:recipe.index("endef")]
        self.assertIn("-Werror=implicit-function-declaration", recipe)
        self.assertIn("$(ACHIEVEMENTS_SELFTEST_LIBC_FLAGS)", recipe)
        self.assertRegex(mk, r"ifeq \(\$\(OS\),Windows_NT\)\nACHIEVEMENTS_SELFTEST_LIBC_FLAGS :=\n"
                             r"else\nACHIEVEMENTS_SELFTEST_LIBC_FLAGS := -D_DEFAULT_SOURCE "
                             r"-include strings\.h\nendif\n")
        self.assertNotIn("gnu99, not c99", mk)

    def test_achievements_channel_cases_not_run_are_not_a_pass(self) -> None:
        # #4973: the guest-memory channel exists only on Windows. Elsewhere its three cases do
        # not run, and the selftest used to print SKIP for each and then PASS, exit 0. Each now
        # says NOT_RUN and the run ends in exit 77, which the recipe (run alone and by
        # native-core-tests) reports as SKIP; any other failing exit stays a failure.
        test = (REPO_ROOT / "tests" / "native" / "test_nk_achievements.c").read_text(
            encoding="utf-8")
        self.assertNotIn('"test_nk_achievements: SKIP', test)
        self.assertEqual(test.count("note_no_channel(\""), 3)
        note = test[test.index("static void note_no_channel("):]
        self.assertIn("g_not_run++;", note[:note.index("\n}")])
        tail = test[test.index("if (g_failures) {"):]
        self.assertLess(tail.index("return 1;"), tail.index("if (g_not_run) {"))
        self.assertLess(tail.index("return 77;"), tail.index('"test_nk_achievements: PASS'))
        mk = (REPO_ROOT / "mk" / "native_ui_tests.mk").read_text(encoding="utf-8")
        recipe = mk[mk.index("define ACHIEVEMENTS_SELFTEST_CMD"):]
        recipe = recipe[:recipe.index("endef")]
        self.assertIn("rc=0; $(BUILD_ROOT_RUN)/test_nk_achievements$(EXE_EXT) || rc=$$?;", recipe)
        self.assertIn('if [ $$rc -eq 77 ]; then echo "SKIP achievements-selftest', recipe)
        self.assertIn("elif [ $$rc -ne 0 ]; then", recipe)
        self.assertIn("exit $$rc; fi", recipe)
        self.assertEqual(mk.count("$(call ACHIEVEMENTS_SELFTEST_CMD)"), 2)

    def test_runtime_host_toast_captions_unlocks_without_retroachievements_code(self) -> None:
        runtime = REPO_ROOT / "src" / "rt"
        shipped = [path for path in runtime.rglob("*")
                   if path.is_file() and path.suffix in {".c", ".h"}]
        texts = {path.relative_to(REPO_ROOT).as_posix(): path.read_text(
            encoding="utf-8", errors="replace") for path in shipped}
        gui = texts["src/rt/gui.c"]
        self.assertIn("sr_host_notification", gui)
        # The player writes an unlock with the shared prefix, then its points and badge name
        # (achievements-selftest checks nk_guest_memory_notification_unlock); the runtime reads
        # those fields from the message and makes the toast of them, "Achievement unlocked" over
        # the title, and captions any other message "Host notification".
        self.assertIn("nk_guest_memory_notification_unlock(s_host_toast_text, &s_host_toast_unlock)",
                      gui)
        self.assertIn("f.host_toast_head = nk_guest_memory_notification_caption(s_host_toast_text);",
                      gui)
        words = dict(re.findall(r'^#define NK_UI_EN_RUNTIME_(TOAST_\w+) "(.*)"$', (
            REPO_ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8"), re.M))
        self.assertEqual([words[name] for name in re.findall(
                              r"f\.host_toast_head = NK_UI_STR\(RUNTIME_(\w+)\)", gui)],
                         ["Achievement unlocked", "Set completed"])
        player = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertIn('NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED "%.*s\\n%u\\n%s"', player)
        self.assertNotIn('"Achievement unlocked: ', player)
        # A completed set: the player writes the game's title after the shared prefix, the
        # runtime reads it back (achievements-selftest checks the parser).
        self.assertIn('NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED "%.*s"', player)
        self.assertNotIn('snprintf(toast, sizeof toast, "Set completed: ', player)
        self.assertIn("nk_guest_memory_notification_set_completed(", gui)
        # A loaded set: the player writes the game's title, then what this account has unlocked
        # and the set's size (achievements-selftest checks the parser), when the set loads; the
        # runtime's toast says "Achievements active" over the title and "N of M unlocked".
        self.assertIn('NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED "%.*s\\n%u\\n%u"', player)
        game_loaded = player[player.index("case NK_ACH_EVENT_GAME_LOADED:"):]
        game_loaded = game_loaded[:game_loaded.index("break;")]
        self.assertIn("nk_platform_guest_memory_channel_notify(&run->guest_memory_channel,",
                      game_loaded)
        self.assertIn("nk_guest_memory_notification_set_loaded(s_host_toast_text, &loaded)", gui)
        self.assertRegex(gui, r'f\.host_toast_head = s_host_toast_loaded_empty \? '
                              r'NK_UI_STR\(RUNTIME_TOAST_SERVICE\)\s*: NK_UI_STR\(RUNTIME_TOAST_LOADED\);')
        self.assertEqual((words["TOAST_SERVICE"], words["TOAST_LOADED"]),
                         ("RetroAchievements", "Achievements active"))
        # The notice's last line: "N points" ("1 point"), or "Every achievement unlocked" for a
        # completed set. The mode (Casual) is said once, on the game's page heading and in
        # Settings, not on every notice.
        begin = gui[gui.index("static void gui_host_toast_begin(void) {"):]
        begin = begin[:begin.index("\n}\n")]
        self.assertIn('"%u %s"', begin)
        self.assertRegex(begin, r"== 1u \? NK_UI_STR\(RUNTIME_TOAST_POINT\)\s*: NK_UI_STR\(RUNTIME_TOAST_POINTS\)")
        self.assertEqual((words["TOAST_POINT"], words["TOAST_POINTS"]), ("point", "points"))
        for name, text in (("TOAST_COMPLETED_DETAIL", "Every achievement unlocked"),
                           ("TOAST_LOADED_COUNT", "%u of %u unlocked")):
            self.assertIn(f"NK_UI_STR(RUNTIME_{name})", begin)
            self.assertEqual(words[name], text)
        self.assertNotIn("Softcore", begin)
        self.assertNotIn("Casual", begin)
        # RetroAchievements now calls the mode Casual (rcheevos 13.0 Upgrade Guide, "Rebranding":
        # Softcore -> Casual Mode). No string a user reads says Softcore; the heading says Casual.
        title_page = (REPO_ROOT / "src" / "player" / "ui" / "scr_title.c").read_text(
            encoding="utf-8")
        catalog = REPO_ROOT / "src" / "ui" / "nk_ui_text.h"
        self.assertIn('nk_ui_eyebrow(ui, TITLE_ID_ACHIEVEMENTS_HEAD, '
                      'NK_UI_STR(TITLE_ACHIEVEMENTS_HEADING));', title_page)
        self.assertIn('#define NK_UI_EN_TITLE_ACHIEVEMENTS_HEADING '
                      '"RetroAchievements \\xC2\\xB7 Casual"', catalog.read_text(encoding="utf-8"))
        for path in sorted((REPO_ROOT / "src" / "player").rglob("*.[ch]")) + [
                REPO_ROOT / "src" / "rt" / "gui.c", catalog]:
            for literal in re.findall(r'"(?:[^"\\\n]|\\.)*"', path.read_text(encoding="utf-8")):
                with self.subTest(path=path.name, literal=literal[:40]):
                    self.assertNotIn("softcore", literal.lower())
        # The message is read before the present (gui_host_toast_poll), never inside the UI
        # pass, which only draws it.
        ui_pass = gui[gui.index("static int gui_ace_ui_pass(const Sdl3VkUiPass *p) {"):]
        ui_pass = ui_pass[:ui_pass.index("\n}\n")]
        for name in ("sr_host_notification(", "gui_host_toast_begin(", "gui_host_toast_poll(",
                     "gui_host_toast_badge_", "fopen(", "nk_ui_image_decode_png("):
            with self.subTest(pass_calls=name):
                self.assertNotIn(name, ui_pass)
        # The runtime toast selftest also polls directly to drive its fixture.
        production_gui = re.sub(
            r"(?ms)^static void selftest_runtime_toast\(void\) \{\n.*?^\}\n", "", gui,
        )
        self.assertEqual(production_gui.count("gui_host_toast_poll();"), 2,
                         "before the frame's present and before the held frame's")
        # Review 2026-11-20 (#2847, item 4): the badge was read and decoded on the presenting
        # thread. Its file is opened and decoded only in the host worker's job
        # (gui_host_toast_badge_run, handed to sched_host_work_submit and called nowhere else);
        # the presenting side only collects the result.
        def body(name: str) -> str:
            start = gui.index(name)
            return gui[start:gui.index("\n}\n", start)]
        run = body("static void gui_host_toast_badge_run(void *ctx) {")
        self.assertIn("nk_fopen_utf8(job->path, \"rb\")", run)
        self.assertIn("nk_ui_image_decode_png(bytes, size, &limits, &job->image)", run)
        toast = gui[gui.index("static NkGuestUnlockNotice s_host_toast_unlock;"):
                    gui.index("/* ---- The player's local guest-memory channel")]
        self.assertEqual(toast.count("nk_fopen_utf8("), 1)
        self.assertEqual(toast.count("nk_ui_image_decode_png("), 1)
        self.assertEqual(gui.count("gui_host_toast_badge_run"), 2,
                         "its definition and the one sched_host_work_submit call")
        self.assertIn("sched_host_work_submit(gui_host_toast_badge_run, "
                      "gui_host_toast_badge_job_free, job)", gui)
        for name in ("static void gui_host_toast_poll(void) {",
                     "static void gui_host_toast_begin(void) {",
                     "static void gui_host_toast_badge_take(void) {"):
            with self.subTest(presenting_side=name):
                self.assertNotIn("fopen", body(name))
                self.assertNotIn("nk_ui_image_decode_png(", body(name))
        # The UI's release leaves a read on its way to the worker, which frees it.
        self.assertIn("sched_host_work_abandon(s_host_toast_badge_work);",
                      body("static void gui_host_toast_release(void) {"))
        self.assertIn("gui_host_toast_release();",
                      body("static void gui_ace_ui_release(void) {"))
        # The badge picture comes from the player's badge folder on this PC: the runtime opens
        # no connection for it (NETWORK_EGRESS_PATTERN, below) and names no host.
        self.assertIn('#define HOST_TOAST_BADGE_DIR "achievements-badges"', gui)
        # Both sides name a badge's file through the one helper (no device name, case kept
        # apart; achievements-selftest checks it), never from the badge name itself.
        self.assertIn("nk_achievement_badge_file_name(name, false, leaf, sizeof leaf)", gui)
        self.assertIn("nk_achievement_badge_file_name(name, locked, job->cache_file,", player)
        self.assertIsNone(NETWORK_EGRESS_PATTERN.search(gui))
        self.assertEqual(re.findall(r"https?://", gui), [])
        for rel, source in texts.items():
            with self.subTest(path=rel):
                self.assertNotIn("retroachievements.org", source.lower())
                self.assertNotIn("rc_client", source)

    def test_discord_status_is_local_ipc_only(self) -> None:
        for rel in DISCORD_PRESENCE_PATHS:
            self.assertNotIn(rel, NETWORK_EGRESS_ALLOWLIST)
            text = (REPO_ROOT / rel).read_text(encoding="utf-8")
            match = NETWORK_EGRESS_PATTERN.search(text)
            self.assertIsNone(match, f"{rel}: {match.group(0) if match else ''}")
            self.assertEqual(re.findall(r"https?://", text), [], rel)
        header = (REPO_ROOT / "src/player/discord_presence.h").read_text(encoding="utf-8")
        self.assertIn(f'#define NK_DISCORD_PIPE_PREFIX "{DISCORD_PIPE_PREFIX}"', header)
        # The local pipe seam opens pipes in this PC's own pipe namespace only, nothing remote.
        # The game's output pipe (#3750) is the only other one, in the same local namespace.
        win32 = (REPO_ROOT / "src/core/nk_platform_win32.c").read_text(encoding="utf-8")
        pipe_paths = re.findall(r'"(\\\\\\\\[^"]*pipe[^"]*)"', win32)
        self.assertEqual(pipe_paths, ["\\\\\\\\.\\\\pipe\\\\%s",
                                      "\\\\\\\\.\\\\pipe\\\\nakagawa-game-output-%lu-%ld-%llu"])
        self.assertIn("PIPE_REJECT_REMOTE_CLIENTS", win32)
        # The pipe's server, whoever created it, may identify the player but never act as it.
        self.assertIn("SECURITY_SQOS_PRESENT", win32)
        self.assertIn("SECURITY_IDENTIFICATION", win32)
        setup = (REPO_ROOT / "docs/SETUP.md").read_text(encoding="utf-8")
        self.assertIn("**Discord status**", setup)

    def test_only_the_known_callers_use_the_native_transport(self) -> None:
        self.assertEqual(native_transport_callers(REPO_ROOT), NATIVE_TRANSPORT_CALLERS,
                         "a new caller of the native transport is a new egress (AGENTS.md section 5)")

    def test_native_transport_use_in_a_header_or_cpp_file_is_a_caller(self) -> None:
        with tempfile.TemporaryDirectory() as scratch:
            player = Path(scratch) / "src" / "player"
            player.mkdir(parents=True)
            (player / "package_builder.h").write_text(
                "PackageHttpOpen package_builder_native_transport(void);\n"
                "bool package_builder_native_transport_request(\n"
                "    void *options, const char *url, const char *allowed_hosts,\n"
                "    const void *body, size_t body_size, PackageHttpResponse *response);\n"
                "bool package_builder_native_transport_get_following(\n"
                "    void *options, const char *url, const char *allowed_hosts,\n"
                "    PackageHttpResponse *response);\n",
                encoding="utf-8")
            (player / "wrapper.h").write_text(
                "static inline PackageHttpOpen open(void) { return package_builder_native_transport(); }\n",
                encoding="utf-8")
            (player / "fetch.cpp").write_text(
                "PackageHttpOpen t = package_builder_native_transport();\n", encoding="utf-8")
            (player / "post.h").write_text(
                "static inline bool post(void) {\n"
                "    return package_builder_native_transport_request(0, 0, 0, 0, 0, 0);\n}\n",
                encoding="utf-8")
            (player / "follow.h").write_text(
                "static inline bool follow(void) {\n"
                "    return package_builder_native_transport_get_following(0, 0, 0, 0);\n}\n",
                encoding="utf-8")
            self.assertEqual(native_transport_callers(Path(scratch)),
                             {"src/player/wrapper.h", "src/player/fetch.cpp", "src/player/post.h",
                              "src/player/follow.h"})

    def test_allowlisted_downloaders_still_exist(self) -> None:
        for rel in sorted(NETWORK_EGRESS_ALLOWLIST):
            self.assertTrue((REPO_ROOT / rel).is_file(), f"stale allowlist entry: {rel}")

    def test_pattern_catches_each_api_family(self) -> None:
        for sample in ("WinHttpOpen(", "#include <winsock2.h>", "#include <sys/socket.h>",
                       "getaddrinfo(", "socket (AF_INET", "import urllib.request",
                       "from urllib import request", "import requests", "import socket",
                       "http.client.HTTPSConnection", "InternetOpenW(",
                       # The forms the original pattern missed (audit 2026-11-17).
                       "import ssl, socket", "import os, socket as s",
                       "s = socket.create_connection((host, 443))",
                       "from http import client", "conn = client.HTTPSConnection(host)",
                       "await asyncio.open_connection(host, 443)", "import urllib3",
                       "from urllib import parse, request", "#include <ws2tcpip.h>",
                       "WSASocketW(AF_INET, SOCK_STREAM, 0, NULL, 0, 0)",
                       "gethostbyname(host); connect(fd, addr, len)", "#include <netdb.h>"):
            self.assertIsNotNone(NETWORK_EGRESS_PATTERN.search(sample), sample)
        for sample in ("from urllib.parse import quote", "sceNetAdhocInit", "s_socket_count",
                       "from http import HTTPStatus", "import os, sys", "sslice_count = 0"):
            self.assertIsNone(NETWORK_EGRESS_PATTERN.search(sample), sample)


# Download cheat database (#2639; owner decision 2026-11-21): off until the person presses the
# button, and it reaches one host. The list of sources is this repository's own file, read from
# its main branch; each source it names is pinned to one commit with its size and SHA-256.
# src/player/cheat_db.c holds no network API and does not pick the transport itself: main.c
# passes the native one from the click.
CHEAT_DB_HOST = "raw.githubusercontent.com"
CHEAT_DB_SOURCES_PATH = "Jstar269/nakagawa-recomp/main/assets/cheat_db_sources.json"


class TestNewsEgress(unittest.TestCase):
    def test_player_news_get_has_no_body_or_identifier(self) -> None:
        main = (REPO_ROOT / "src/player/main.c").read_text(encoding="utf-8")
        self.assertRegex(main, r'package_builder_native_transport_request\(\s*options,\s*url,\s*'
                               r'NK_NEWS_HOST,\s*"GET",\s*NULL,\s*NULL,\s*0u,\s*response\)')
        self.assertIn("PackageHttpOptions options = {NK_NEWS_USER_AGENT, job->cancel};", main)
        self.assertIn("job->transport = player_news_native_get;", main)
        strings = (REPO_ROOT / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        self.assertIn('NK_UI_EN_SETTINGS_SHOW_NEWS "Show news"', strings)
        # The host the opt-in contacts is named in the switch's consent text, its details line
        # (docs/SETUP.md, Adding an opt-in host or feature).
        self.assertIn('NK_UI_EN_SETTINGS_SHOW_NEWS_DETAILS "Reads the news from raw.githubusercontent.com."\n',
                      strings)
        settings = (REPO_ROOT / "src/player/ui/scr_settings.c").read_text(encoding="utf-8")
        self.assertIn('NK_UI_STR(SETTINGS_SHOW_NEWS_SENTENCE) "\\n" NK_UI_STR(SETTINGS_SHOW_NEWS_DETAILS)',
                      settings)

    def test_news_uses_only_the_documented_get(self) -> None:
        header = (REPO_ROOT / "src/player/news.h").read_text(encoding="utf-8")
        impl = (REPO_ROOT / "src/player/news.c").read_text(encoding="utf-8")
        host = re.findall(r'^#define NK_NEWS_HOST\s+"([^"]+)"$', header, re.M)
        self.assertEqual(host, ["raw.githubusercontent.com"])
        self.assertEqual(re.findall(r'^#define NK_NEWS_USER_AGENT\s+"([^"]+)"$', header, re.M),
                         ["NakagawaRecomp/News"])
        path = "/Jstar269/nakagawa-recomp/main/assets/news.json"
        self.assertEqual(re.findall(r'^#define NK_NEWS_URL\s+"https://"\s+NK_NEWS_HOST\s+"([^"]+)"$',
                                    header, re.M), [path])
        self.assertEqual(re.findall(r'\b(?:[\w-]+\.)+[a-zA-Z]{2,}\b', header),
                         [host[0], "news.json"])
        self.assertIsNone(NETWORK_EGRESS_PATTERN.search(impl))
        self.assertIn("transport(ctx, NK_NEWS_URL, NK_NEWS_HOST, &response)", impl)
        self.assertIn("PackageHttpOptions options = {NK_NEWS_USER_AGENT, NULL}", impl)
        setup = (REPO_ROOT / "docs/SETUP.md").read_text(encoding="utf-8")
        network = setup.split("### Network use", 1)[1].split("\n### ", 1)[0]
        for value in ("Show news", "https://" + host[0] + path, "NakagawaRecomp/News"):
            self.assertIn(value, network)


class TestCheatDatabaseEgress(unittest.TestCase):
    def test_cheat_database_reaches_only_its_documented_host(self) -> None:
        header = (REPO_ROOT / "src" / "player" / "cheat_db.h").read_text(encoding="utf-8")
        host = re.search(r'#define NK_CHEAT_DB_HOST\s+"([^"]*)"', header)
        self.assertIsNotNone(host, "NK_CHEAT_DB_HOST")
        assert host is not None
        self.assertEqual(host.group(1), CHEAT_DB_HOST)
        self.assertRegex(header, r'#define NK_CHEAT_DB_SOURCES_URL\s+\\\s*\n\s*"https://"\s+'
                                 r'NK_CHEAT_DB_HOST\s+"/' + re.escape(CHEAT_DB_SOURCES_PATH) + '"')
        impl = (REPO_ROOT / "src" / "player" / "cheat_db.c").read_text(encoding="utf-8")
        self.assertEqual(re.findall(r"https?://[A-Za-z0-9.-]+", impl), [])
        self.assertNotIn("package_builder_native_transport", impl)
        self.assertNotIn("src/player/cheat_db.c", NATIVE_TRANSPORT_CALLERS)
        setup = (REPO_ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        network_use = setup.split("### Network use", 1)[1].split("\n### ", 1)[0]
        self.assertIn(f"`{CHEAT_DB_HOST}`", network_use)
        self.assertIn("Download cheat database", network_use)

    def test_native_get_is_anonymous_and_uses_the_documented_host(self) -> None:
        main = (REPO_ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        header = (REPO_ROOT / "src" / "player" / "cheat_db.h").read_text(encoding="utf-8")
        self.assertIn('#define NK_CHEAT_DB_USER_AGENT "NakagawaRecomp/CheatDatabase"', header)
        # A redirect within the host is followed (#5244); the sender checks every hop against
        # the one allowed host, and fetch_body refuses an answer from any other.
        self.assertRegex(main, r'package_builder_native_transport_get_following\(\s*options,\s*url,'
                               r'\s*NK_CHEAT_DB_HOST,\s*response\)')
        builder = (REPO_ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        following = builder.split("bool package_builder_native_transport_get_following(", 1)[1]
        following = following.split("\n}\n", 1)[0]
        self.assertRegex(following, r'k_native_request\(options,\s*url,\s*allowed_hosts,\s*response,'
                                    r'\s*"GET",\s*NULL,\s*NULL,\s*0u,\s*true,\s*false,\s*NULL\)')
        # The single request, which News and achievements use, still follows none.
        single = builder.split("bool package_builder_native_transport_request(", 1)[1]
        single = single.split("\n}\n", 1)[0]
        self.assertRegex(single, r'k_native_request\(options,\s*url,\s*allowed_hosts,\s*response,'
                                 r'\s*method,\s*content_type,\s*body,\s*body_size,\s*false,'
                                 r'\s*false,\s*NULL\)')
        self.assertIn("PackageHttpOptions options = {NK_CHEAT_DB_USER_AGENT, job->http_cancel};",
                      main)

    def test_every_listed_source_is_pinned_on_that_host(self) -> None:
        import json

        sources = json.loads((REPO_ROOT / "assets" / "cheat_db_sources.json").read_text(encoding="utf-8"))
        self.assertEqual(sources["format"], "nakagawa-cheat-db-sources")
        self.assertEqual(sources["schema_version"], 1)
        self.assertTrue(sources["sources"])
        for source in sources["sources"]:
            commit = source["commit"]
            self.assertRegex(commit, r"^[0-9a-f]{40}$")
            self.assertRegex(source["sha256"], r"^[0-9a-f]{64}$")
            self.assertGreater(source["size"], 0)
            parts = urlsplit(source["url"])
            self.assertEqual((parts.scheme, parts.netloc, parts.query, parts.fragment),
                             ("https", CHEAT_DB_HOST, "", ""))
            self.assertEqual(parts.path.split("/")[3], commit, "the URL carries the pinned commit")
            for shown in ("name", "maintainer", "licence"):
                self.assertTrue(source[shown].strip(), shown)


if __name__ == "__main__":
    unittest.main()
