# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Headless SDL regressions for the native player's real event/render loop."""

from __future__ import annotations

import atexit
import base64
from contextlib import contextmanager, nullcontext
import os
import platform
import hashlib
import hmac
import itertools
import json
import math
from pathlib import Path
import queue
import re
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from typing import Callable, Iterator, Sequence
from urllib.parse import parse_qs, quote, urlsplit
import zipfile
import zlib


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))
from nk_core import package_cache  # noqa: E402  (the package-layer epochs the fixture must spell)
from test_player_package_route import (  # noqa: E402
    build_homebrew_eboot,
    build_plain_mips_elf,
    build_psp_container,
    create_test_iso_with_executables,
)
PLAYER_EXE = Path(
    os.environ.get("NAKAGAWA_PLAYER_UI_TEST_EXE", "build/nakagawa_player_ui_test.exe")
)
if not PLAYER_EXE.is_absolute():
    PLAYER_EXE = ROOT / PLAYER_EXE

# The UI tests must not discover showcase packages from ``build/demos``.  Keep
# the test executable in a short-lived sibling directory with its runtime DLLs,
# so its executable directory has no demos folder even after ``make showcase``.
_PLAYER_EXE_BUILD_PATH = PLAYER_EXE
_PLAYER_EXE_SANDBOX = None
if _PLAYER_EXE_BUILD_PATH.is_file():
    _PLAYER_EXE_SANDBOX = tempfile.TemporaryDirectory(
        prefix=".player-ui-regressions-", dir=_PLAYER_EXE_BUILD_PATH.parent,
        ignore_cleanup_errors=True,
    )
    # Remove the sandbox copy when the test process exits; a player still holding
    # the executable open on Windows must not turn cleanup into a test failure.
    atexit.register(_PLAYER_EXE_SANDBOX.cleanup)
    PLAYER_EXE = Path(_PLAYER_EXE_SANDBOX.name) / _PLAYER_EXE_BUILD_PATH.name
    shutil.copy2(_PLAYER_EXE_BUILD_PATH, PLAYER_EXE)
    for runtime_dll in _PLAYER_EXE_BUILD_PATH.parent.glob("*.dll"):
        shutil.copy2(runtime_dll, PLAYER_EXE.parent / runtime_dll.name)
    if (PLAYER_EXE.parent / "demos").exists():
        raise RuntimeError("player UI regression executable sandbox contains demos/")

# Starts argv[1] (with the rest of argv) with no console and null standard handles, as
# Explorer starts the GUI player, and exits with its exit code. A child still running after
# the wait (CONSOLE_LESS_WAIT_ENV milliseconds, 60 s unless set) is a hang: the launcher ends
# it, so it does not outlive the test in its scratch folder, and exits CONSOLE_LESS_HUNG.
CONSOLE_LESS_WAIT_ENV = "NAKAGAWA_PLAYER_UI_CONSOLE_LESS_WAIT_MS"
CONSOLE_LESS_HUNG = 101
CONSOLE_LESS_LAUNCHER = """
import ctypes, os, subprocess, sys
from ctypes import wintypes
class STARTUPINFOW(ctypes.Structure):
    _fields_ = [("cb", wintypes.DWORD), ("lpReserved", wintypes.LPWSTR),
                ("lpDesktop", wintypes.LPWSTR), ("lpTitle", wintypes.LPWSTR)] + [
                (name, wintypes.DWORD) for name in ("dwX", "dwY", "dwXSize", "dwYSize",
                "dwXCountChars", "dwYCountChars", "dwFillAttribute", "dwFlags")] + [
                ("wShowWindow", wintypes.WORD), ("cbReserved2", wintypes.WORD),
                ("lpReserved2", ctypes.c_void_p), ("hStdInput", wintypes.HANDLE),
                ("hStdOutput", wintypes.HANDLE), ("hStdError", wintypes.HANDLE)]
class PROCESS_INFORMATION(ctypes.Structure):
    _fields_ = [("hProcess", wintypes.HANDLE), ("hThread", wintypes.HANDLE),
                ("dwProcessId", wintypes.DWORD), ("dwThreadId", wintypes.DWORD)]
kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
kernel32.CreateProcessW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p,
    ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD, ctypes.c_void_p, wintypes.LPCWSTR,
    ctypes.POINTER(STARTUPINFOW), ctypes.POINTER(PROCESS_INFORMATION)]
info = STARTUPINFOW()
info.cb = ctypes.sizeof(info)
info.dwFlags = 0x00000100  # STARTF_USESTDHANDLES with every handle left null
process = PROCESS_INFORMATION()
command = ctypes.create_unicode_buffer(subprocess.list2cmdline(sys.argv[1:]))
if not kernel32.CreateProcessW(None, command, None, None, False, 0x00000008,  # DETACHED_PROCESS
                               None, None, ctypes.byref(info), ctypes.byref(process)):
    sys.exit(100)
kernel32.WaitForSingleObject.restype = wintypes.DWORD
wait_ms = int(os.environ.get("NAKAGAWA_PLAYER_UI_CONSOLE_LESS_WAIT_MS", "60000"))
if kernel32.WaitForSingleObject(process.hProcess, wait_ms) != 0:  # not WAIT_OBJECT_0: hung
    kernel32.TerminateProcess(process.hProcess, 101)
    kernel32.WaitForSingleObject(process.hProcess, 10000)
    kernel32.CloseHandle(process.hThread)
    kernel32.CloseHandle(process.hProcess)
    sys.exit(101)
code = wintypes.DWORD()
kernel32.GetExitCodeProcess(process.hProcess, ctypes.byref(code))
kernel32.CloseHandle(process.hThread)
kernel32.CloseHandle(process.hProcess)
sys.exit(code.value)
"""

# The player prints this once its launcher (the next UI) has started in a --ui-test-* run
# (src/player/player_ui_test.c); without the launcher it exits 4 instead.
NEXT_UI_MARKER = "[PLAYER_UI_TEST] UI_NEXT_ACTIVE"

# NAKAGAWA_PLAYER_UI_SHARD=<k>/<n> runs only the tests whose position in test-id order
# is k modulo n. The Makefile's player-ui-regressions runs all n shards side by side,
# so together they run every test exactly once; unset, every test runs here.
PLAYER_UI_SHARD_ENV = "NAKAGAWA_PLAYER_UI_SHARD"
# NAKAGAWA_PLAYER_UI_ECHO=1 copies each player run's own output to stderr, so a
# repeat check can see the player's markers (UI_NEXT_ACTIVE) on passing runs too.
PLAYER_UI_ECHO_ENV = "NAKAGAWA_PLAYER_UI_ECHO"

# The check package_builder.c's python_candidate_runs_required_version runs on a candidate
# when no 3.15 is found first: CPython 3.14 or 3.15, and not an MSYS2 mingw build.
PLAYER_PYTHON_PROBE = (
    "import sys, sysconfig; sys.exit(sys.implementation.name != 'cpython' or "
    "sysconfig.get_platform().startswith('mingw') or "
    "not ((3, 14) <= sys.version_info[:2] <= (3, 15)))"
)


def player_accepted_python() -> str | None:
    """An interpreter the player's own search (package_builder_find_python) should accept,
    found here without the player: PYTHON, MSYS2's UCRT64 paths on Windows, python3 and
    python on PATH, then the POSIX fallbacks. None when this host has none."""
    windows = os.name == "nt"
    candidates = [os.environ["PYTHON"]] if os.environ.get("PYTHON") else []
    if windows:
        candidates += ["C:/msys64/ucrt64/bin/python3.exe", "C:/msys64/ucrt64/bin/python.exe"]
    names = ("python3.exe", "python.exe") if windows else ("python3", "python")
    for directory in os.environ.get("PATH", "").split(";" if windows else ":"):
        if directory:
            candidates += [os.path.join(directory, name) for name in names]
    if not windows:
        candidates += ["/usr/bin/python3", "/usr/local/bin/python3", "/usr/bin/python"]
    for candidate in candidates:
        if not os.path.isfile(candidate):
            continue
        try:
            probe = subprocess.run([candidate, "-c", PLAYER_PYTHON_PROBE], capture_output=True,
                                   timeout=30, check=False)
        except (OSError, subprocess.TimeoutExpired):
            continue
        if probe.returncode == 0:
            return candidate
    return None


def parse_shard(spec: str) -> tuple[int, int]:
    match = re.fullmatch(r"(0|[1-9][0-9]{0,3})/([1-9][0-9]{0,3})", spec)
    if match is None or int(match.group(1)) >= int(match.group(2)):
        raise ValueError(f"{PLAYER_UI_SHARD_ENV} must be k/n with 0 <= k < n, not {spec!r}")
    return int(match.group(1)), int(match.group(2))


def _flatten(suite: unittest.TestSuite):
    for test in suite:
        if isinstance(test, unittest.TestSuite):
            yield from _flatten(test)
        else:
            yield test


def select_shard(tests: unittest.TestSuite, spec: str) -> unittest.TestSuite:
    """The tests of shard k/n in test-id order. A shard that admits nothing is refused."""
    shard, count = parse_shard(spec)
    ordered = sorted(_flatten(tests), key=lambda test: test.id())
    selected = [test for index, test in enumerate(ordered) if index % count == shard]
    if not selected:
        raise ValueError(f"{PLAYER_UI_SHARD_ENV}={spec} admits none of {len(ordered)} tests")
    return unittest.TestSuite(selected)


def load_tests(loader: unittest.TestLoader, standard_tests: unittest.TestSuite,
               pattern: str | None) -> unittest.TestSuite:
    spec = os.environ.get(PLAYER_UI_SHARD_ENV, "").strip()
    return select_shard(standard_tests, spec) if spec else standard_tests


# The player accepts a package only for the CpuState ABI it was compiled with, so a
# synthetic ready package must name that same version (src/rt/recomp.h).
CPU_STATE_ABI_VERSION = int(
    re.search(
        r"#define SR_CPUSTATE_ABI_VERSION (\d+)u",
        (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8"),
    ).group(1)
)


def catalog_text(name: str) -> str:
    """The English text of NK_UI_EN_<name> in src/ui/nk_ui_text.h, so a test names the string
    the screen is meant to show and not a copy of its words."""
    header = (ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8")
    match = re.search(r"^#define NK_UI_EN_" + re.escape(name) + r" (.*)$", header, re.M)
    assert match, f"NK_UI_EN_{name} is not in the catalog"
    return "".join(json.loads(part) for part in re.findall(r'"(?:[^"\\]|\\.)*"', match.group(1)))


def primary_label_token(name: str) -> str:
    """How the player's test hook reports a title page button: the catalog label with its spaces
    as underscores."""
    return catalog_text(name).replace(" ", "_")


def read_bmp(path: Path) -> tuple[int, int, int, bytes]:
    data = path.read_bytes()
    if len(data) < 54 or data[:2] != b"BM":
        raise AssertionError("SDL did not save a Windows BMP frame")
    pixel_offset = struct.unpack_from("<I", data, 10)[0]
    dib_size = struct.unpack_from("<I", data, 14)[0]
    if dib_size < 40:
        raise AssertionError(f"unsupported BMP DIB header size {dib_size}")
    width, signed_height = struct.unpack_from("<ii", data, 18)
    bits_per_pixel = struct.unpack_from("<H", data, 28)[0]
    compression = struct.unpack_from("<I", data, 30)[0]
    if (
        width <= 0
        or signed_height == 0
        or bits_per_pixel not in (24, 32)
        or compression not in (0, 3)
        or (compression == 3 and bits_per_pixel != 32)
    ):
        raise AssertionError("SDL BMP has an unsupported pixel layout")
    if compression == 3:
        red_mask, green_mask, blue_mask, _alpha_mask = struct.unpack_from("<IIII", data, 54)
        if (red_mask, green_mask, blue_mask) != (0x00FF0000, 0x0000FF00, 0x000000FF):
            raise AssertionError("SDL BMP uses unexpected channel masks")
    return width, abs(signed_height), bits_per_pixel, data[pixel_offset:]


def png_chunk(kind: bytes, payload: bytes) -> bytes:
    body = kind + payload
    return struct.pack(">I", len(payload)) + body + struct.pack(">I", zlib.crc32(body))


def png_pixel(red: int, green: int, blue: int) -> bytes:
    return (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0))
        + png_chunk(b"IDAT", zlib.compress(b"\x00" + bytes((red, green, blue, 255))))
        + png_chunk(b"IEND", b"")
    )


def synthetic_snd0_at3(frames: int = 16) -> bytes:
    """A synthetic PSP_GAME/SND0.AT3: RIFF WAVE, ATRAC3+ (WAVE_FORMAT_EXTENSIBLE), mono,
    44100 Hz, `frames` copies of a 9-byte frame whose coded spectrum is not empty, so it
    decodes to sound (SPECTRUM_UNIT_FRAME of tests/native/atrac3p_selftest.c). No game data."""
    frame = bytes((0x10, 0x5B, 0x7F, 0xCF, 0xF6, 0x7F, 0x67, 0xCB, 0x40))
    data = frame * frames
    fmt = struct.pack("<HHIIHH", 0xFFFE, 1, 44100, 44100 // 8, len(frame), 0)
    body = b"WAVE" + b"fmt " + struct.pack("<I", len(fmt)) + fmt
    body += b"data" + struct.pack("<I", len(data)) + data + (bytes(1) if len(data) & 1 else b"")
    return b"RIFF" + struct.pack("<I", len(body)) + body


def synthetic_art_iso(
    path: Path, *, include_picture: bool = True, icon_bytes: bytes | None = None,
    source_executable: bytes | None = None, clip: bytes | None = None,
) -> None:
    sector_size = 2048
    icon_image = png_pixel(50, 190, 120) if icon_bytes is None else icon_bytes
    assert len(icon_image) <= sector_size, "the synthetic icon must fit one sector"
    image = bytearray((23 if source_executable is not None else 22) * sector_size)
    clip_lba = len(image) // sector_size
    if clip is not None:
        assert len(clip) <= sector_size, "the synthetic SND0.AT3 must fit one sector"
        image += bytearray(sector_size)
    if source_executable is not None:
        assert len(source_executable) <= sector_size, "the synthetic executable must fit one sector"

    def both_endian(value: int) -> bytes:
        return struct.pack("<I", value) + struct.pack(">I", value)

    def record(name: bytes, lba: int, size: int, directory: bool) -> bytes:
        record_size = 33 + len(name)
        if record_size & 1:
            record_size += 1
        result = bytearray(record_size)
        result[0] = record_size
        result[2:10] = both_endian(lba)
        result[10:18] = both_endian(size)
        result[25] = 2 if directory else 0
        result[28] = 1
        result[31] = 1
        result[32] = len(name)
        result[33 : 33 + len(name)] = name
        return bytes(result)

    pvd = memoryview(image)[16 * sector_size : 17 * sector_size]
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[158:166] = both_endian(17)
    pvd[166:174] = both_endian(sector_size)
    pvd[156:190] = record(b"\x00", 17, sector_size, True)

    root_records = (
        record(b"\x00", 17, sector_size, True)
        + record(b"\x01", 17, sector_size, True)
        + record(b"PSP_GAME", 18, sector_size, True)
    )
    game_records = (
        record(b"\x00", 18, sector_size, True)
        + record(b"\x01", 17, sector_size, True)
        + record(b"ICON0.PNG;1", 19, len(icon_image), False)
    )
    picture_size = 0
    if include_picture:
        game_records += record(b"PIC1.PNG;1", 20, len(png_pixel(50, 100, 190)), False)
        picture_size = len(png_pixel(50, 100, 190))
    if clip is not None:
        game_records += record(b"SND0.AT3;1", clip_lba, len(clip), False)
    if source_executable is not None:
        game_records += record(b"SYSDIR", 21, sector_size, True)
    image[17 * sector_size : 17 * sector_size + len(root_records)] = root_records
    image[18 * sector_size : 18 * sector_size + len(game_records)] = game_records
    image[19 * sector_size : 19 * sector_size + len(icon_image)] = icon_image
    if picture_size:
        image[20 * sector_size : 20 * sector_size + picture_size] = png_pixel(50, 100, 190)
    if source_executable is not None:
        sysdir_records = (
            record(b"\x00", 21, sector_size, True)
            + record(b"\x01", 18, sector_size, True)
            + record(b"EBOOT.BIN;1", 22, len(source_executable), False)
        )
        image[21 * sector_size : 21 * sector_size + len(sysdir_records)] = sysdir_records
        image[22 * sector_size : 22 * sector_size + len(source_executable)] = source_executable
    if clip is not None:
        image[clip_lba * sector_size : clip_lba * sector_size + len(clip)] = clip
    path.write_bytes(image)


def write_large_library(scratch: Path, data: Path, count: int,
                        first_title_name: str | None = None,
                        first_disc_id: str | None = None,
                        missing_sources: tuple[int, ...] = (),
                        first_fields: dict[str, object] | None = None) -> None:
    """A saved library of `count` experimental titles, each on its own synthetic
    disc with its own one-pixel ICON0.PNG, in the player's data folder `data`.
    The first title can have a specific name and disc ID for compatibility checks, and other
    saved fields (`first_fields`), such as the status a launch leaves."""
    discs = scratch / "large-library"
    discs.mkdir()
    games = []
    for index in range(count):
        disc_id = first_disc_id if index == 0 and first_disc_id else f"SCAL{index:05d}"
        iso = discs / f"{disc_id}.iso"
        if iso.exists():  # A second image can carry the same disc ID.
            iso = discs / f"{disc_id}-{index}.iso"
        if index not in missing_sources:
            synthetic_art_iso(iso, include_picture=False,
                              icon_bytes=png_pixel(index % 251, (index * 7) % 251, 90))
        games.append({
            "disc_id": disc_id,
            "title_name": (first_title_name if index == 0 and first_title_name is not None
                           else f"Synthetic title {index}"),
            "iso_path": str(iso), "title_id": f"experimental-{disc_id.lower()}",
            "is_experimental": True, "selected_executable": "EBOOT.BIN",
            **((first_fields or {}) if index == 0 else {}),
        })
    if first_fields:
        games[0].update(first_fields)
    data.mkdir(parents=True)
    (data / "library.json").write_text(
        json.dumps({"schema_version": 1, "games": games}), encoding="utf-8")


def synthetic_pbp_package(path: Path, *, disc_id: str = "TEST00424",
                          title: str = "Store Package", program: bytes = b"",
                          archive: bytes = b"") -> None:
    """Write a synthetic PBP with PARAM.SFO and optional DATA.PSP and DATA.PSAR."""
    entries = sorted([
        ("DISC_ID", disc_id.encode("utf-8") + b"\0"),
        ("TITLE", title.encode("utf-8") + b"\0"),
    ])
    key_table = bytearray()
    data_table = bytearray()
    entry_table = bytearray()
    for key, value in entries:
        key_offset = len(key_table)
        key_table.extend(key.encode("utf-8") + b"\0")
        data_offset = len(data_table)
        data_table.extend(value)
        while len(data_table) % 4:
            data_table.append(0)
        entry_table.extend(
            struct.pack("<HHIII", key_offset, 0x0204, len(value), len(value), data_offset)
        )
    key_table_start = 20 + len(entry_table)
    data_table_start = key_table_start + len(key_table)
    while data_table_start % 4:
        key_table.append(0)
        data_table_start += 1
    sfo = bytes(
        struct.pack("<4s4sIII", b"\x00PSF", b"\x01\x01\x00\x00",
                    key_table_start, data_table_start, len(entries))
    ) + bytes(entry_table) + bytes(key_table) + bytes(data_table)

    header = bytearray(40)
    header[:4] = b"\x00PBP"
    struct.pack_into("<I", header, 4, 0x00010000)
    offsets = [40] + [40 + len(sfo)] * 7
    offsets[7] += len(program)
    for index, value in enumerate(offsets):
        struct.pack_into("<I", header, 8 + index * 4, value)
    path.write_bytes(bytes(header) + sfo + program + archive)


def synthetic_stale_package(runtime_root: Path) -> None:
    package = runtime_root / "packages" / "TEST00006"
    package.mkdir(parents=True)
    package_json = {
        "format": "nakagawa-aot-package",
        "schema_version": 1,
        "title": {
            "id": "stale-synthetic-title",
            "display_name": "Synthetic stale package",
            "kind": "retail",
            "manifest_sha256": "0" * 64,
            "protected_digest": "0" * 64,
        },
        "inputs": {},
        "runtime": {},
        "executable": {"path": "stale-synthetic.exe"},
        "cache": {},
        "generated_objects": [],
        "required_local_assets": [],
        "build_report": "build-report.json",
    }
    (package / "package.json").write_text(json.dumps(package_json), encoding="utf-8")
    (package / "build-report.json").write_text("{}", encoding="utf-8")
    (package / "stale-synthetic.exe").write_bytes(b"synthetic stale executable")


def break_package_manifest(runtime_root: Path) -> None:
    """Make a built package unreadable, as an upgrade would: the validator calls it incompatible."""
    package = runtime_root / "packages" / "TEST00006" / "package.json"
    assert package.is_file()
    package.write_text("{ not a package manifest", encoding="utf-8")


# The runtime source digest package_cache.source_tree_digest gives the v0.0.1 tag:
# what every package v0.0.1 built records in cache.key.native.components.
V001_RUNTIME_SOURCE_DIGEST = "d1de93861db9fa8c572e2ff473bc6aab1245e8338469d488e5cebbe0fce80beb"


def current_build_identity() -> dict[str, str]:
    """What a package build from this checkout records about its Nakagawa
    (NkPackageBuildIdentity in src/core/nk_title_manifest.h)."""
    return {
        "runtime_source_digest": package_cache.source_tree_digest(ROOT),
        "analyzer_sha256": package_cache.analyzer_sources_sha256(ROOT / "tools"),
        "codegen_sha256": package_cache.sha256_file(ROOT / "tools" / "codegen.py"),
        "planner_sha256": package_cache.sha256_file(ROOT / "tools" / "title_codegen_plan.py"),
    }


def synthetic_ready_package(
    runtime_root: Path,
    source_executable: bytes,
    *,
    data_root_present: bool = True,
    disc_id: str = "TEST00006",
    title_id: str = "display-smoke-v1",
    built_by: str | None = None,
    ace: bool = False,
) -> None:
    """Write a source-owned package accepted by the real native validator.

    ``built_by`` names the Nakagawa the package records as its builder:
    ``"current"`` for this checkout, ``"v0.0.1"`` for the same checkout with
    v0.0.1's runtime sources, and None for no build identity at all (all-zero
    tool digests and no planner digest), which the player does not judge."""
    variant = f"{disc_id}-enhanced-fixture-60hz" if ace else disc_id
    package = runtime_root / "packages" / variant
    package.mkdir(parents=True)
    executable_name = f"{title_id}.exe"
    image_name = f"{title_id}_image.bin"
    executable_bytes = b"synthetic ready package executable\n"
    input_executable_hash = hashlib.sha256(source_executable).hexdigest()
    executable_hash = hashlib.sha256(executable_bytes).hexdigest()
    zero_hash = "0" * 64

    def write_json(path: Path, value: object) -> None:
        path.write_text(json.dumps(value, separators=(",", ":")) + "\n", encoding="utf-8")

    def canonical_hash(value: object) -> str:
        canonical = json.dumps(value, sort_keys=True, separators=(",", ":")) + "\n"
        return hashlib.sha256(canonical.encode("utf-8")).hexdigest()

    identity = {
        "container": None,
        "disc": {"disc_version": None, "id": disc_id, "region": "TEST"},
        "format": "nakagawa-title-input-identity",
        "main_executable": {"name": "EBOOT.BIN", "sha256": input_executable_hash},
        "manifest": {"id": title_id, "schema_version": 1},
        "modules": [],
        "param_sfo": None,
        "psp_header": None,
        "schema_version": 2,
        "source_media": {
            "executable": {
                "path": "PSP_GAME/SYSDIR/EBOOT.BIN",
                "sha256": input_executable_hash,
            },
            "modules": [],
        },
    }
    identity_text = json.dumps(identity, separators=(",", ":")) + "\n"
    identity_digest = canonical_hash(identity)
    identity_path = runtime_root / "title-input-identities" / disc_id / "title-input-identity.json"
    identity_path.parent.mkdir(parents=True, exist_ok=True)
    identity_path.write_text(identity_text, encoding="utf-8")

    builder: dict[str, str | None] = {
        "runtime_source_digest": zero_hash, "analyzer_sha256": zero_hash,
        "codegen_sha256": zero_hash, "planner_sha256": None,
    }
    if built_by is not None:
        builder = dict(current_build_identity())
        if built_by == "v0.0.1":
            builder["runtime_source_digest"] = V001_RUNTIME_SOURCE_DIGEST
        elif built_by != "current":
            raise ValueError(f"unknown package builder: {built_by}")
    codegen_options = (
        {} if builder["planner_sha256"] is None
        else {"planner_sha256": builder["planner_sha256"]}
    )
    if ace:
        path = runtime_root / "enhancements" / f"{disc_id.lower()}-60hz.json"
        declaration = json.loads(path.read_text(encoding="utf-8"))
        codegen_options.update({
            "enhancement_declaration_sha256_v1":
                package_cache.enhancement_declaration_fingerprint(declaration),
            "enhancement_package_epoch": "aot-enhancement-package-v1",
            "enhancement_package_id": declaration["id"],
            "enhancement_package_sha256": zero_hash,
        })
    aot_components = {
        "analyzer_codegen_epoch": "analyzer-codegen-v1",
        "analyzer_sha256": builder["analyzer_sha256"],
        "codegen_options_sha256": canonical_hash(codegen_options),
        "codegen_sha256": builder["codegen_sha256"],
        "executable_sha256": input_executable_hash,
        "generated_code_abi_epoch": package_cache.GENERATED_CODE_ABI_EPOCH,
        "manifest_sha256": zero_hash,
        "modules_sha256": canonical_hash([]),
        "psp_header_sha256": None,
        "runtime_abi_epoch": package_cache.RUNTIME_ABI_EPOCH,
        "title_input_identity_sha256": identity_digest,
    }
    native_components = {
        "compile_flags": "",
        "compiler_identity": "gcc-fixture",
        "compiler_target": "fixture-target",
        "generated_code_digest": zero_hash,
        "link_flags": "",
        "runtime_abi_epoch": package_cache.RUNTIME_ABI_EPOCH,
        "runtime_source_digest": builder["runtime_source_digest"],
    }
    cache_key = {
        "schema_version": 2,
        "aot": {"digest": canonical_hash(aot_components), "components": aot_components},
        "native": {"digest": canonical_hash(native_components), "components": native_components},
    }
    cache = {
        "format": "nakagawa-aot-cache",
        "schema_version": 2,
        "key": cache_key,
        "codegen_options": codegen_options,
        "runtime_abi_compatibility": {
            "current_epoch": package_cache.RUNTIME_ABI_EPOCH, "generated_code_reusable": True,
        },
    }
    inputs = {
        "manifest": {"sha256": zero_hash},
        "executable": {"sha256": input_executable_hash},
        "modules": [],
        "psp_header": None,
    }
    report = {
        "format": "nakagawa-build-report",
        "schema_version": 1,
        "title_id": title_id,
        "runtime_abi": {"name": "CpuState", "version": CPU_STATE_ABI_VERSION},
        "cache": cache,
        "input_hashes": inputs,
        "tools": {},
        "coverage": {},
        "unsupported": {"imports": [], "instructions": [], "regions": []},
        "analysis_diagnostics": [],
        "artifacts": {},
    }
    package_json = {
        "format": "nakagawa-aot-package",
        "schema_version": 2,
        "cache": cache,
        "title": {
            "id": title_id,
            "display_name": "Synthetic fixture",
            "kind": "retail",
            "manifest_sha256": zero_hash,
            "protected_digest": zero_hash,
        },
        "inputs": inputs,
        "title_input_identity": identity,
        "runtime": {
            "abi": "CpuState",
            "abi_version": CPU_STATE_ABI_VERSION,
            "abi_header_sha256": zero_hash,
            "run_entry": "0x00000000",
            "runtime_contract": None,
            "runtime_bindings": {},
            "required_runtime_bindings": [],
        },
        "executable": {
            "path": executable_name,
            "sha256": executable_hash,
            "guest_entry": "0x00000000",
        },
        "generated_objects": [],
        "required_local_assets": [],
        "build_report": "build-report.json",
    }

    executable = package / executable_name
    image = package / image_name
    executable.write_bytes(executable_bytes)
    image.write_bytes(b"synthetic runtime image\n")
    write_json(package / "build-report.json", report)
    write_json(package / "package.json", package_json)

    completion = {
        "format": "nakagawa-aot-cache-completion",
        "schema_version": 2,
        "status": "complete",
        "cache_key": cache_key,
        "title_input_identity": identity,
        "artifacts": [
            {"path": "package.json", "sha256": hashlib.sha256((package / "package.json").read_bytes()).hexdigest()},
            {"path": "build-report.json", "sha256": hashlib.sha256((package / "build-report.json").read_bytes()).hexdigest()},
            {"path": executable_name, "sha256": hashlib.sha256(executable.read_bytes()).hexdigest()},
            {"path": image_name, "sha256": hashlib.sha256(image.read_bytes()).hexdigest()},
        ],
    }
    write_json(package / "completion-manifest.json", completion)
    if data_root_present:
        (runtime_root / "tests" / "fixtures" / "display_smoke").mkdir(parents=True, exist_ok=True)


def synthetic_experimental_profile(
    runtime_root: Path, disc_id: str, source_executable: bytes | None
) -> None:
    """Write a synthetic experimental profile for an imported or built title.

    ``None`` is the valid imported state when EBOOT.BIN was encrypted and no
    executable has been selected. Bytes model a profile after a passing build.
    """
    title_id = f"experimental-{disc_id.lower()}"
    executable_hash = (
        hashlib.sha256(source_executable).hexdigest()
        if source_executable is not None else None
    )
    profile = {
        "schema_version": 1,
        "manifest": {
            "schema_version": 1,
            "id": title_id,
            "game_name": title_id,
            "display_name": "Synthetic experiment",
            "kind": "retail",
            "disc": {"id": disc_id, "region": "NA", "revision_policy": "exact-disc-id"},
            "executable": {
                "base": 0,
                "entry": 0,
                "bss_metadata_source": "none",
                "extra_executable_spans": [],
            },
            "modules": [],
            "filesystem": {
                "data_root": "",
                "memory_stick_root": "savedata",
                "device_prefixes": ["disc0:", "ms0:"],
            },
            "hle_profile": "generic",
            "feature_requirements": [],
            "verification_profile": "experimental-unverified",
        },
        "input_identity": {
            "disc_id": disc_id,
            "selected_executable": (
                "PSP_GAME/SYSDIR/EBOOT.BIN" if source_executable is not None else ""
            ),
            "executable_sha256": executable_hash,
            "elf_sha256": executable_hash,
        },
    }
    profile_path = runtime_root / "experimental" / disc_id / "profile.json"
    profile_path.parent.mkdir(parents=True)
    profile_path.write_text(json.dumps(profile, separators=(",", ":")) + "\n", encoding="utf-8")


def parse_frames(output: str) -> list[dict[str, str]]:
    frames = []
    for line in output.splitlines():
        if not line.startswith("[PLAYER_UI_TEST] frame="):
            continue
        fields = dict(re.findall(r"([a-z_]+)=(\S+)", line))
        if "frame" not in fields or "view" not in fields:
            raise AssertionError(f"malformed player frame record: {line}")
        frames.append(fields)
    return frames


def source_number(relative: str, pattern: str, what: str) -> int:
    """One number read from a product source, so a test does not write it a second time.
    `pattern` has one group, the digits; fails loudly when the source no longer has it."""
    found = re.search(pattern, (ROOT / relative).read_text(encoding="utf-8"))
    if found is None:
        raise AssertionError(f"{relative} no longer {what}")
    return int(found.group(1))


# The launcher music's fade-out when a game starts (#2207).
LAUNCHER_MUSIC_FADE_OUT_MS = source_number(
    "src/player/ui/player_ui_music.h", r"#define\s+PLAYER_UI_MUSIC_FADE_OUT_MS\s+(\d+)u?\b",
    "defines PLAYER_UI_MUSIC_FADE_OUT_MS")
# How much sooner than the fade's length the launch may start. The fade ends when the audio
# callback has rendered the ramp's last sample (player_ui_music_mix_render), and the device
# asks for about one buffer ahead of the clock (SDL's dummy driver in these runs), with a
# little clock slack on top. Nothing in the test output reports the device's buffer, so
# the 50 ms is an upper bound from the dummy driver's buffer of about 1024 sample frames
# (some 21 to 23 ms) plus timer drift, not a measured one. What was measured is the whole
# PLAY-to-worker span: its smallest value in ten Windows runs on 2026-11-13 was 635 ms
# (the worker starts on the first frame after the release, so the spans run above the
# fade), which shows the floor is not tight but does not measure the buffer. The slack does
# not follow the UI's frame rate: the floor stays the fade less this, however often the
# launcher draws.
LAUNCHER_MUSIC_FADE_SLACK_MS = 50
LAUNCH_WORKER_START = "[PLAYER_UI_TEST] launch_worker_start "


def assert_launch_waits_for_the_music(case: unittest.TestCase, stdout: str) -> None:
    """#2207: the launch worker, which starts the game's process, starts only once the
    launcher music has faded out and let go of the audio device.

    Timed from the PLAY press frame (the first with launch_pending=1; PLAY is taken in its
    draw, so the fade begins on the next frame) to the first frame printed after the
    worker's start line, the frame on which it started: at least the fade, less
    LAUNCHER_MUSIC_FADE_SLACK_MS for the device rendering the fade's end ahead of the
    clock. The frame before PLAY shows the music playing. The frames
    drawn during the fade are not what is timed: a slow runner draws few of them, so the
    first and last can be much closer together than the fade although the launch waited
    it out. From the worker's frame to the launch's card no music is heard while the
    launch is pending."""
    lines = stdout.splitlines()
    workers = [i for i, line in enumerate(lines) if line.startswith(LAUNCH_WORKER_START)]
    case.assertEqual(len(workers), 1, stdout)
    before = parse_frames("\n".join(lines[:workers[0]]))
    frames = before + parse_frames("\n".join(lines[workers[0]:]))
    pending = [i for i, frame in enumerate(frames) if frame["launch_pending"] == "1"]
    case.assertTrue(pending, stdout)
    press, started = pending[0], len(before)
    case.assertGreater(press, 0, "a frame is drawn before PLAY")
    case.assertEqual(frames[press - 1]["music"], "playing", "the music played before PLAY")
    case.assertLess(started, len(frames), "a frame is drawn after the worker starts")
    span_ms = int(frames[started]["ticks_ms"]) - int(frames[press]["ticks_ms"])
    case.assertGreaterEqual(
        span_ms, LAUNCHER_MUSIC_FADE_OUT_MS - LAUNCHER_MUSIC_FADE_SLACK_MS,
        f"the launch worker started {span_ms} ms after PLAY (frame {frames[press]['frame']} "
        f"to frame {frames[started]['frame']}): it waits out the music's "
        f"{LAUNCHER_MUSIC_FADE_OUT_MS} ms fade, less {LAUNCHER_MUSIC_FADE_SLACK_MS} ms of "
        "audio-buffer slack")
    case.assertEqual(frames[started]["launch_pending"], "1",
                     "the worker's frame shows the launch pending")
    card = next((i for i in range(started, len(frames)) if frames[i]["view"] == "error"),
                len(frames))
    heard = [f"frame {frame['frame']} music={frame['music']}" for frame in frames[started:card]
             if frame["launch_pending"] == "1" and frame["music"] in ("playing", "fading_out")]
    case.assertEqual(heard, [], "no music is heard once the launch worker has started")


DEFAULT_BASE_TIMEOUT_SECONDS: float = 30.0
TIMEOUT_BUFFER_SECONDS: float = 15.0


def compute_effective_timeout(
    event_script: Sequence[str],
    explicit_timeout: float | None = None,
) -> float:
    """Compute adaptive subprocess timeout based on scripted UI test events.

    Scripted wait events parse as:
      - WAIT_MS=<duration_ms>: waits for explicit millisecond duration.
      - WAIT_VIEW=<view_mask>,<timeout_ms>: waits up to timeout_ms for view match.
      - WAIT_PACKAGE_STATUS=<status>,<timeout_ms>: waits for package validation.
      - WAIT_UPDATE=<phase>,<timeout_ms>: waits until the update phase is <phase>, by its
        "update=" name (available, downloaded, installed, failed, idle, ...); the run fails,
        naming the phase it last saw, when timeout_ms passes first.
      - WAIT_NEWS=<ready or failed>,<timeout_ms>: waits for the news worker's result.
      - WAIT_REPORT=<phase>,<timeout_ms>: waits for the Problem report phase number.
      - WAIT_MUSIC=<state>,<timeout_ms>: waits until the launcher music is in <state>, by
        its "music=" name (loading, playing, fading_out, paused, stopped, missing, ...).
      - WAIT_PACKAGE_FAILURE=<disc>,<failures>,<timeout_ms>: waits until that title's
        package worker failed to start <failures> times; the run fails when timeout_ms
        passes first.
      - WAIT_OUTDATED_SCAN=<timeout_ms>: waits until the scan for games an older Nakagawa
        built has been applied; the run fails, naming how far the scan got, when timeout_ms
        passes first.

    When explicit_timeout is None, sums all wait event bounds and adds
    TIMEOUT_BUFFER_SECONDS over DEFAULT_BASE_TIMEOUT_SECONDS to ensure slow
    or heavily loaded test runners do not trigger premature TimeoutExpired.
    run_scripted_player applies the result to each step of the script, not to the
    whole run.
    """
    if explicit_timeout is not None:
        return explicit_timeout
    effective = DEFAULT_BASE_TIMEOUT_SECONDS
    for ev in event_script:
        if ev.startswith("WAIT_MS="):
            try:
                effective += int(ev.split("=", 1)[1]) / 1000.0
            except ValueError:
                pass
        elif ev.startswith("WAIT_OUTDATED_SCAN="):
            try:
                effective += int(ev.split("=", 1)[1]) / 1000.0
            except ValueError:
                pass
        elif ev.startswith(("WAIT_VIEW=", "WAIT_REPORT=", "WAIT_MUSIC=")) and "," in ev:
            try:
                effective += int(ev.split(",", 1)[1]) / 1000.0
            except ValueError:
                pass
        elif ev.startswith(("WAIT_PACKAGE_STATUS=", "WAIT_UPDATE=", "WAIT_NEWS=",
                            "WAIT_PACKAGE_FAILURE=")) and "," in ev:
            try:
                effective += int(ev.rsplit(",", 1)[1]) / 1000.0
            except ValueError:
                pass
    return effective + TIMEOUT_BUFFER_SECONDS


# A frame record's count of the script's steps taken (player_ui_test_report_frame).
SCRIPT_STEP_RE = re.compile(r"^\[PLAYER_UI_TEST\] frame=\S+ .*\bscript_step=(\d+)")


class PlayerScriptStalled(subprocess.TimeoutExpired):
    """The player took no new step of its script for `timeout` seconds: a hang, which a
    slow runner is not."""

    def __init__(self, cmd: Sequence[str], timeout: float, output: str, stderr: str,
                 step: int | None) -> None:
        super().__init__(list(cmd), timeout, output=output, stderr=stderr)
        self.step = step

    def __str__(self) -> str:
        where = ("before its first frame" if self.step is None
                 else f"after script step {self.step}")
        return (f"the player made no progress for {self.timeout:.1f} s {where}: "
                f"{self.cmd!r}")


class PlayerOutputHeldOpen(PlayerScriptStalled):
    """The player ended, but its output stayed open `drain_timeout` seconds later: a process
    it started still holds the pipe, so the run cannot be read to its end."""

    def __init__(self, cmd: Sequence[str], drain_timeout: float, output: str, stderr: str,
                 step: int | None, streams: Sequence[str]) -> None:
        super().__init__(cmd, drain_timeout, output, stderr, step)
        self.streams = tuple(streams)

    def __str__(self) -> str:
        return (f"the player's {' and '.join(self.streams)} stayed open {self.timeout:.1f} s "
                f"after it ended (a process it started still holds it): {self.cmd!r}")


def run_scripted_player(
    args: Sequence[str],
    *,
    cwd: Path,
    env: dict[str, str] | None,
    stall_timeout: float,
    clock: Callable[[], float] = time.monotonic,
    drain_timeout: float = 30.0,
) -> subprocess.CompletedProcess[str]:
    """Runs the player to its end, stopping it only when its script stops advancing.

    The bound is on each step, not on the whole run (#3735). Every frame record says how
    many steps of its script the player has taken (script_step); the run is stopped when
    stall_timeout seconds pass without a new one, or without the player exiting once its
    output ends. A slow runner draws each frame later, but takes each step all the same, so
    it is never stopped for its pace; a script held on one step, or a run that never ends
    after its last step, is stopped as a whole-run limit stopped it, with
    PlayerScriptStalled carrying the output so far. `clock` is read once at the start,
    before each wait, at each new step and when the output ends.

    Once the player has ended, its output is read to its end within drain_timeout seconds
    of the real clock. A process the player started can keep a pipe open after the player
    exits; then the run stops with PlayerOutputHeldOpen (or, on a stall, the
    PlayerScriptStalled already due) and the output read so far, leaving that reader to
    end and close its pipe when the holder lets go. Bytes
    the text encoding cannot decode are kept as backslash escapes rather than ending a
    reader."""
    command = list(args)
    process = subprocess.Popen(command, cwd=cwd, env=env, stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True, errors="backslashreplace")
    lines: queue.Queue[str | None] = queue.Queue()
    stderr_parts: list[str] = []

    # Each reader closes its own pipe at its end, so a pipe held open is closed by its
    # reader once the holder lets go, and no other thread waits on it.
    def read_stdout() -> None:
        assert process.stdout is not None
        with process.stdout:
            for line in process.stdout:
                lines.put(line)
        lines.put(None)

    def read_stderr() -> None:
        # By line, so what was written is kept even if the pipe never ends.
        assert process.stderr is not None
        with process.stderr:
            for line in process.stderr:
                stderr_parts.append(line)

    readers = {"stdout": threading.Thread(target=read_stdout, daemon=True),
               "stderr": threading.Thread(target=read_stderr, daemon=True)}
    for reader in readers.values():
        reader.start()
    stdout_parts: list[str] = []

    def collected() -> tuple[str, str, list[str]]:
        """The output read by now, and the streams still held open past drain_timeout."""
        deadline = time.monotonic() + drain_timeout
        for reader in readers.values():
            reader.join(max(0.0, deadline - time.monotonic()))
        held = [name for name, reader in readers.items() if reader.is_alive()]
        while True:
            try:
                line = lines.get_nowait()
            except queue.Empty:
                break
            if line is not None:
                stdout_parts.append(line)
        return "".join(stdout_parts), "".join(stderr_parts), held

    step: int | None = None
    progressed = clock()
    output_ended = False
    try:
        while True:
            remaining = progressed + stall_timeout - clock()
            if remaining <= 0:
                break
            if output_ended:
                try:
                    process.wait(timeout=remaining)
                except subprocess.TimeoutExpired:
                    continue
                stdout, stderr, held = collected()
                if held:
                    raise PlayerOutputHeldOpen(command, drain_timeout, stdout, stderr, step, held)
                return subprocess.CompletedProcess(command, process.returncode, stdout, stderr)
            try:
                line = lines.get(timeout=remaining)
            except queue.Empty:
                continue
            if line is None:
                # The end of the output is the last step: the player then has the
                # same time to exit.
                output_ended = True
                progressed = clock()
                continue
            stdout_parts.append(line)
            match = SCRIPT_STEP_RE.match(line)
            if match and int(match.group(1)) != step:
                step = int(match.group(1))
                progressed = clock()
    except PlayerOutputHeldOpen:
        raise
    except BaseException:
        process.kill()
        process.wait()
        collected()
        raise
    process.kill()
    process.wait()
    stdout, stderr, _ = collected()
    raise PlayerScriptStalled(command, stall_timeout, stdout, stderr, step)


class PlayerRunGuardTests(unittest.TestCase):
    """run_scripted_player on a stand-in player (this Python, printing frame records), with
    no SDL: what it lets finish and what it stops, whatever the runner's pace (#3735)."""

    @staticmethod
    def stand_in(body: str) -> list[str]:
        return [sys.executable, "-c", body]

    @staticmethod
    def frames(steps: Sequence[int]) -> str:
        records = "".join(f"[PLAYER_UI_TEST] frame={number} ticks_ms={number} view=library "
                          f"script_step={step}\n" for number, step in enumerate(steps))
        return f"import sys; sys.stdout.write({records!r}); sys.stdout.flush()"

    @staticmethod
    def stepped_clock() -> Callable[[], float]:
        """Each reading is 100 s after the one before: a runner far slower than any limit."""
        readings = itertools.count(start=100.0, step=100.0)
        return lambda: next(readings)

    def test_a_slow_run_that_keeps_taking_steps_finishes(self) -> None:
        """Ten steps, each 200 s of this clock after the one before, against a 150 s
        limit: 2000 s in all, over thirteen times the limit, and the run is not stopped.
        Failing-before: subprocess.run's one limit for the whole run stopped it."""
        body = (self.frames(range(10)) +
                "; sys.stderr.write('stderr kept'); sys.exit(3)")
        completed = run_scripted_player(self.stand_in(body), cwd=ROOT, env=None,
                                        stall_timeout=150.0, clock=self.stepped_clock())
        self.assertEqual(completed.returncode, 3, "the player's own exit code")
        self.assertEqual([frame["script_step"] for frame in parse_frames(completed.stdout)],
                         [str(step) for step in range(10)])
        self.assertEqual(completed.stderr, "stderr kept")

    def test_frames_without_a_new_step_are_a_stall(self) -> None:
        """A player that keeps drawing frames on one step (a background job that never
        ends after the script's last step) is stopped, naming that step. It is stopped by
        this clock while the repeated frames arrive, not after a real wait: a guard that
        took every frame for progress would wait out the last frame's limit in real time."""
        body = self.frames((0, 1, 1, 1, 1)) + "; import threading; threading.Event().wait()"
        started = time.monotonic()
        with self.assertRaises(PlayerScriptStalled) as raised:
            run_scripted_player(self.stand_in(body), cwd=ROOT, env=None,
                                stall_timeout=150.0, clock=self.stepped_clock())
        self.assertLess(time.monotonic() - started, 20.0)
        self.assertEqual(raised.exception.step, 1)
        self.assertIn("after script step 1", str(raised.exception))
        output = raised.exception.output
        assert isinstance(output, str)
        self.assertIn("script_step=1", output, "the output so far is kept")

    def test_a_silent_player_is_stopped(self) -> None:
        """No frame at all: the limit runs from the start, on the real clock."""
        body = "import threading; threading.Event().wait()"
        started = time.monotonic()
        with self.assertRaises(PlayerScriptStalled) as raised:
            run_scripted_player(self.stand_in(body), cwd=ROOT, env=None, stall_timeout=1.0)
        self.assertGreaterEqual(time.monotonic() - started, 1.0)
        self.assertIsNone(raised.exception.step)
        self.assertIn("before its first frame", str(raised.exception))

    def holder(self, stream: str) -> str:
        """Stand-in code that starts a process holding `stream` open for 30 s and records
        its pid, which this test then stops."""
        folder = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, folder, ignore_errors=True)
        pid_file = folder / "holder.pid"

        def stop_holder() -> None:
            if pid_file.is_file():
                try:
                    # SIGTERM; on Windows, os.kill terminates the process with it.
                    os.kill(int(pid_file.read_text(encoding="ascii")), signal.SIGTERM)
                except OSError:
                    pass
        self.addCleanup(stop_holder)
        held = {"stdout": "stdout=sys.stdout, stderr=subprocess.DEVNULL",
                "stderr": "stdout=subprocess.DEVNULL, stderr=sys.stderr"}[stream]
        return ("; import subprocess; holder = subprocess.Popen([sys.executable, '-c', "
                "'import time; time.sleep(30)'], stdin=subprocess.DEVNULL, " + held + "); "
                f"open({str(pid_file)!r}, 'w').write(str(holder.pid))")

    def test_a_process_holding_stderr_after_the_player_exits_is_bounded(self) -> None:
        """The player exits, but a process it started keeps stderr open: the run stops
        within drain_timeout, naming the held stream and keeping what was read.
        Failing-before: the final drain joined the stderr reader with no limit, so the
        run lasted as long as the holder (30 s here) and then reported success."""
        body = (self.frames((0, 1)) + "; sys.stderr.write('written first\\n'); sys.stderr.flush()"
                + self.holder("stderr") + "; sys.exit(0)")
        started = time.monotonic()
        with self.assertRaises(PlayerOutputHeldOpen) as raised:
            run_scripted_player(self.stand_in(body), cwd=ROOT, env=None, stall_timeout=150.0,
                                drain_timeout=2.0)
        self.assertLess(time.monotonic() - started, 20.0)
        self.assertEqual(raised.exception.streams, ("stderr",))
        self.assertEqual(raised.exception.step, 1)
        self.assertIn("stderr stayed open", str(raised.exception))
        self.assertIn("script_step=1", str(raised.exception.output))
        self.assertEqual(raised.exception.stderr, "written first\n")

    def test_a_stall_whose_stdout_a_process_still_holds_is_bounded(self) -> None:
        """The script stalls and a process the player started holds stdout: stopping the
        player does not end the output, and the stall is still reported within
        drain_timeout with the frames read. Failing-before: the stall's drain waited on
        the stdout reader until the holder ended."""
        # The repeated step comes after the holder starts, so the stall is seen only then.
        body = (self.frames((0, 1)) + self.holder("stdout") + "; " + self.frames((1,))
                + "; import threading; threading.Event().wait()")
        started = time.monotonic()
        with self.assertRaises(PlayerScriptStalled) as raised:
            run_scripted_player(self.stand_in(body), cwd=ROOT, env=None, stall_timeout=150.0,
                                clock=self.stepped_clock(), drain_timeout=2.0)
        self.assertLess(time.monotonic() - started, 20.0)
        self.assertNotIsInstance(raised.exception, PlayerOutputHeldOpen)
        self.assertEqual(raised.exception.step, 1)
        self.assertIn("script_step=1", str(raised.exception.output))

    def test_undecodable_output_is_kept_as_escapes(self) -> None:
        """A byte the text encoding cannot decode neither ends a reader (which made a
        stdout error look like a stall and lost stderr) nor is dropped."""
        body = (self.frames((0,)) + "; sys.stdout.buffer.write(b'bad \\x81\\n'); "
                "sys.stderr.buffer.write(b'err \\x81\\n'); sys.exit(0)")
        completed = run_scripted_player(self.stand_in(body), cwd=ROOT, env=None,
                                        stall_timeout=150.0)
        self.assertEqual(completed.returncode, 0)
        self.assertIn("bad \\x81", completed.stdout)
        self.assertIn("err \\x81", completed.stderr)


class PlayerUiIdSourceTests(unittest.TestCase):
    """Two controls with one PLAYER_UI_ID value share a layout element, and the second
    one's screen lays out empty (the title page's Report a problem and Rebuild once did)."""

    def test_every_scripted_step_has_a_number_of_its_own(self) -> None:
        """Two steps of the UI test script with one number run the first one's action for both.
        Failing before: "Add this game build?" and "Build already running" shared one."""
        header = (ROOT / "src" / "player" / "player_ui_test.h").read_text(encoding="utf-8")
        steps = re.findall(r"(PLAYER_UI_TEST_ACTION_\w+)\s*=\s*(-?\d+)", header)
        self.assertGreater(len(steps), 10)
        numbers = [number for _, number in steps]
        self.assertEqual([step for step in steps if numbers.count(step[1]) > 1], [])

    def test_every_player_ui_id_value_is_unique(self) -> None:
        header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
        seen: dict[int, str] = {}
        for name, value in re.findall(r"\b(PLAYER_UI_ID_\w+)\s*=\s*(0x[0-9A-Fa-f]+)u", header):
            number = int(value, 16)
            self.assertNotIn(number, seen, f"{name} reuses {value} from {seen.get(number)}")
            seen[number] = name
        self.assertGreater(len(seen), 50)

    # nk_ui.h's id scheme: the files that allocate element ids, each through its
    # screen's macro.
    ID_FILES = ("src/player/ui/*.c", "src/player/ui/scr_*.h", "src/rt/overlay/*.c",
                "src/rt/overlay/*.h")

    @staticmethod
    def check_families(owner: str, ids: dict[str, int], spans: dict[str, int]) -> list[str]:
        """Problems with one screen's ids: a value used twice, an id inside a family
        that is not its own, or two families that overlap."""
        problems = []
        by_value: dict[int, str] = {}
        for name, value in sorted(ids.items()):
            if value in by_value:
                problems.append(f"{owner}: {name} and {by_value[value]} are both {value:#x}")
            by_value[value] = name
        ranges = sorted((ids[name], ids[name] + span, name) for name, span in spans.items())
        for (_, end, name), (next_start, _, next_name) in zip(ranges, ranges[1:], strict=False):
            if next_start < end:
                problems.append(f"{owner}: families {name} and {next_name} overlap")
        for start, end, family in ranges:
            for name, value in ids.items():
                if name != family and start <= value < end:
                    problems.append(f"{owner}: {name} ({value:#x}) is inside family {family}")
        return problems

    def test_every_screen_id_comes_from_the_central_table(self) -> None:
        """One allocation scheme for every element id (nk_ui.h): a screen's ids are
        NK_UI_ID(screen, offset) through one macro per screen, with the screen's
        byte from the table; each id family made by adding to a base declares a
        _SPAN that holds every id made from it, literal offsets included; no id
        falls inside another's family, and no screen uses one value twice."""
        header = (ROOT / "src" / "ui" / "nk_ui.h").read_text(encoding="utf-8")
        table = {name: int(value, 16) for name, value in
                 re.findall(r"^#define NK_UI_ID_SCREEN_(\w+) (0x[0-9A-Fa-f]+)u", header, re.M)}
        self.assertEqual(table.pop("SHARED"), 0, "screen 0x00 is the shared ids'")
        self.assertEqual(len(set(table.values())), len(table), "two screens share a byte")
        self.assertTrue(all(0 < byte < 0x80 for byte in table.values()),
                        "0x80 and up belong to nk_ui_child_id")
        ids: dict[str, dict[str, int]] = {}
        spans: dict[str, dict[str, int]] = {}
        problems: list[str] = []
        sources: list[tuple[Path, str]] = []
        for pattern in self.ID_FILES:
            for path in sorted(ROOT.glob(pattern)):
                text = path.read_text(encoding="utf-8")
                sources.append((path, text))
                where = path.relative_to(ROOT).as_posix()
                macros = {}
                for prefix, screen in re.findall(
                        r"^#define (\w+)_ID\(offset\) NK_UI_ID\(NK_UI_ID_SCREEN_(\w+), \(offset\)\)",
                        text, re.M):
                    self.assertIn(screen, table, f"{where}: {prefix}_ID names screen {screen}, "
                                  "which nk_ui.h's table does not have")
                    macros[prefix] = screen
                for name in re.findall(r"^#define (\w+_ID_\w+)\s+0x[0-9A-Fa-f]+u?\b", text, re.M):
                    if not name.endswith("_SPAN"):
                        problems.append(f"{where}: {name} is a raw value; make it with its "
                                        "screen's _ID(offset) macro")
                for name, prefix, offset in re.findall(
                        r"^#define (\w+_ID_\w+)\s+(\w+)_ID\(0x([0-9A-Fa-f]{6})u\)", text, re.M):
                    self.assertIn(prefix, macros, f"{where}: {name} uses {prefix}_ID, which "
                                  "this file does not define")
                    screen = macros[prefix]
                    ids.setdefault(screen, {})[name] = (table[screen] << 24) + int(offset, 16)
                for name, span in re.findall(r"^#define (\w+_ID_\w+)_SPAN (0x[0-9A-Fa-f]+|\d+)u",
                                             text, re.M):
                    owner = next((s for s, named in ids.items() if name in named), None)
                    self.assertIsNotNone(owner, f"{where}: {name}_SPAN has no id {name}")
                    spans.setdefault(str(owner), {})[name] = int(span, 0)
        self.assertGreater(sum(len(named) for named in ids.values()), 200)
        every = {name: screen for screen, named in ids.items() for name in named}
        for path, text in sources:
            where = path.relative_to(ROOT).as_posix()
            for name, literal in re.findall(r"\b(\w+_ID_\w+)\s*\+\s*(0x[0-9A-Fa-f]+|\d+)?", text):
                if name not in every or name.endswith("_SPAN"):
                    continue
                span = spans.get(every[name], {}).get(name)
                if span is None:
                    problems.append(f"{where}: ids are made by adding to {name}, "
                                    f"which declares no {name}_SPAN")
                elif literal and int(literal, 0) >= span:
                    problems.append(f"{where}: {name} + {literal} is past its span {span:#x}")
        for screen, named in ids.items():
            problems += self.check_families(screen, named, spans.get(screen, {}))

        shared_header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
        shared = {name: int(value, 16) for name, value in
                  re.findall(r"\b(PLAYER_UI_ID_\w+)\s*=\s*(0x[0-9A-Fa-f]+)u", shared_header)}
        shared_spans = {name: int(span, 0) for name, span in
                        re.findall(r"^#define (PLAYER_UI_ID_\w+)_SPAN (0x[0-9A-Fa-f]+)u",
                                   shared_header, re.M)}
        self.assertTrue(all(value < 0x01000000 for value in shared.values()),
                        "the shared ids are screen 0x00's")
        problems += self.check_families("shared", shared, shared_spans)
        self.assertEqual(problems, [])

    def test_segmented_rows_declare_the_span_their_options_use(self) -> None:
        """overlay_quick.c's segmented_row makes one id per option by adding to the id
        it is given (id + 1 + option), which the literal `NAME + n` scan above cannot
        see; so each base it is given declares a _SPAN that holds 1 + its option count."""
        header = (ROOT / "src" / "rt" / "overlay" / "nk_overlay.h").read_text(encoding="utf-8")
        quick = (ROOT / "src" / "rt" / "overlay" / "overlay_quick.c").read_text(encoding="utf-8")
        spans = {name: int(span, 0) for name, span in
                 re.findall(r"^#define (NK_OVERLAY_ID_\w+)_SPAN (0x[0-9A-Fa-f]+|\d+)u", header, re.M)}
        counts: dict[str, int] = {}
        for body in re.findall(r"enum \{([^}]*)\}", header):
            members = re.findall(r"^\s*(NK_OVERLAY_\w+)", body, re.M)
            for index, member in enumerate(members):
                if member.endswith("_COUNT"):
                    counts[member] = index
        calls = re.findall(r"segmented_row\(ui, (NK_OVERLAY_ID_\w+),.*?,\s*(NK_OVERLAY_\w+_COUNT),",
                           quick, re.S)
        self.assertGreaterEqual(len(calls), 2, "the scan found no segmented rows")
        for base, count in calls:
            self.assertIn(count, counts, f"{count} is not an enum count in nk_overlay.h")
            self.assertIn(base, spans, f"segmented_row adds to {base}, which declares no {base}_SPAN")
            self.assertGreaterEqual(spans[base], 1 + counts[count],
                                    f"{base}_SPAN {spans[base]:#x} cannot hold 1 + {count}")


class ErrorCodeSourceTests(unittest.TestCase):
    """#2007: every code the player raises as a card has a badge, so none falls through to a
    bare "Problem". The codes are read from the source, so a new one fails here until
    player_error_badge (player_state.c) knows it. The UI's own sources (src/player/ui) and a
    code chosen into err_code first count too."""

    RAISERS = re.compile(
        r"player_app_(?:set_error|set_pick_again_error|set_error_with_details|prereq_fail)\(\s*&?\w+\s*,"
        r"\s*\"([A-Z][A-Z0-9_]+)\"")
    CHOSEN = re.compile(r"\berr_code\s*=\s*\"([A-Z][A-Z0-9_]+)\"")

    def test_every_literal_error_code_has_a_badge(self) -> None:
        state = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        table = state[state.index("k_error_badges[]"):state.index("const char *player_error_badge")]
        codes_part, families_part = table.split("k_error_badge_families")
        exact = set(re.findall(r'\{"([A-Z][A-Z0-9_]+)",\s*"', codes_part))
        prefixes = re.findall(r'\{"([A-Z][A-Z0-9_]*_)",\s*"', families_part)
        self.assertGreater(len(exact), 30)
        codes: dict[str, str] = {}
        for path in sorted((ROOT / "src" / "player").rglob("*.c")):
            text = path.read_text(encoding="utf-8")
            for code in self.RAISERS.findall(text) + self.CHOSEN.findall(text):
                codes.setdefault(code, path.name)
        self.assertGreater(len(codes), 20, codes)
        missing = sorted(f"{code} ({path})" for code, path in codes.items()
                         if code not in exact and not any(code.startswith(p) for p in prefixes))
        self.assertEqual(missing, [], "codes raised as cards with no badge in player_error_badge")

    def test_each_code_has_one_badge_row(self) -> None:
        """The first row that matches wins, so a second row for a code is never shown (#2744)."""
        state = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        table = state[state.index("k_error_badges[]"):state.index("const char *player_error_badge")]
        codes_part = table.split("k_error_badge_families")[0]
        rows = re.findall(r'\{"([A-Z][A-Z0-9_]+)",', codes_part)
        self.assertGreater(len(rows), 30)
        repeated = sorted({code for code in rows if rows.count(code) > 1})
        self.assertEqual(repeated, [], "codes with more than one row in k_error_badges")


def _c_code(relative: str) -> str:
    """A C source with its comments blanked, so a call named only in a comment does not count."""
    text = (ROOT / relative).read_text(encoding="utf-8")
    return re.sub(r"/\*.*?\*/|//[^\n]*", " ", text, flags=re.DOTALL)


def _c_function_body(code: str, name: str) -> str:
    """The body of the C function `name` defined at the start of a line in `code`."""
    found = re.search(r"^[A-Za-z][^;{}\n]*\b" + re.escape(name) + r"\([^)]*\)\s*\{\n(.*?)^\}",
                      code, re.MULTILINE | re.DOTALL)
    if found is None:
        raise AssertionError(f"no definition of {name} found")
    return found.group(1)


class PaceAndPlayPausedWiringSourceTests(unittest.TestCase):
    """#3937: two pieces of wiring no harness reaches. The UI tests run the launcher without an
    interactive window, where its pace is left as it is, and no test opens the runtime's pause
    menu with the display's sleep rule attached. These pins read the sources, so removing either
    call fails here. The rules themselves are tested elsewhere: player_launcher_pace in
    test_player_state.c (#3740), and sdl3vk_set_play_paused in the sdl3vk selftest (#3750)."""

    def assert_has(self, body: str, pattern: str, message: str) -> None:
        """Fails with `message` alone: the function's whole body would bury it."""
        if re.search(pattern, body) is None:
            self.fail(message)

    def test_the_launcher_loop_waits_and_draws_by_its_pace(self) -> None:
        main = _c_code("src/player/main.c")
        loop = _c_function_body(main, "main")
        loop = loop[loop.index("while (run.running"):]
        for step in ("player_frame_events(&run);", "player_frame_render(&run);"):
            self.assertIn(step, loop, f"the launcher's loop no longer calls {step}")
        pace = _c_function_body(main, "player_run_pace")
        self.assert_has(pace, r"return player_launcher_pace\(run->interactive_window, "
                              r"player_run_window_seen\(run\), focused,"
                              r"\s*run->app\.is_game_running, ui_wait_ms\);",
                        "player_run_pace no longer asks player_launcher_pace")
        events = _c_function_body(main, "player_frame_events")
        self.assert_has(events, r"SDL_WaitEventTimeout\(\s*&event,\s*\(Sint32\)"
                                r"player_run_pace\(run, ui_wait_ms\)\.wait_ms\)",
                        "the loop's wait no longer follows the pace")
        self.assertEqual(events.count("SDL_WaitEventTimeout("), 1,
                         "the loop waits somewhere the pace does not set")
        render = _c_function_body(main, "player_frame_render")
        self.assert_has(render, r"if \(player_run_pace\(run, 0u\)\.draw\)\s*"
                                r"player_render_active_ui\(",
                        "the loop no longer skips the draw when the pace says not to draw")
        self.assertEqual(render.count("player_render_active_ui("), 1,
                         "the loop draws somewhere the pace does not gate")

    def test_the_pause_menu_lets_the_display_sleep_while_it_is_open(self) -> None:
        gui = _c_code("src/rt/gui.c")
        enter = _c_function_body(gui, "gui_pause_enter")
        self.assert_has(enter, r"s_pause_open = 1;\s*sdl3vk_set_play_paused\(1\);",
                        "opening the pause menu no longer lets the display sleep")
        # The setter only runs if the entry guard lets a closed menu through.
        self.assert_has(enter, r"if \(!s_sdl3 \|\| s_pause_open\) return;\s*"
                               r"s_pause_open = 1;\s*sdl3vk_set_play_paused\(1\);",
                        "opening a closed pause menu no longer reaches the play-paused setter")
        leave = _c_function_body(gui, "gui_pause_leave")
        self.assert_has(leave, r"s_pause_open = 0;\s*sdl3vk_set_play_paused\(0\);",
                        "closing the pause menu no longer keeps the display awake")
        # The exit guard lets an open menu through, and nothing else returns before the setter.
        self.assert_has(leave, r"\A\s*#ifdef SR_SDL3VK\s+if \(!s_sdl3 \|\| !s_pause_open\) return;",
                        "closing an open pause menu no longer reaches the play-paused setter")
        self.assertEqual(leave[:leave.index("sdl3vk_set_play_paused(0);")].count("return"), 1,
                         "closing the pause menu can return before the play-paused setter")
        callers = sorted(path.relative_to(ROOT).as_posix() for path in (ROOT / "src").rglob("*.c")
                         if path.name != "sdl3vk.c" and
                         "sdl3vk_set_play_paused(" in _c_code(path.relative_to(ROOT).as_posix()))
        self.assertEqual(callers, ["src/rt/gui.c"],
                         "the play-paused state is set outside the pause menu")
        self.assertEqual(gui.count("sdl3vk_set_play_paused("), 2,
                         "gui.c sets the play-paused state outside enter and leave")


class LauncherControllerSelectionWiringSourceTests(unittest.TestCase):
    """#4287 with #4481: the launcher chooses a controller over a remote and labels the pad it
    chose with its recognised name. No harness attaches SDL devices to the launcher, so these
    pins read src/player/main.c. The rules are tested elsewhere: nk_pad_should_select in
    test_input_profile.c and input_settings_controller_name in test_input_settings.c."""

    def assert_has(self, body: str, pattern: str, message: str) -> None:
        if re.search(pattern, body) is None:
            self.fail(message)

    def test_the_chosen_pad_carries_the_recognised_name(self) -> None:
        main = _c_code("src/player/main.c")
        named = _c_function_body(main, "player_controller_connected")
        self.assert_has(named, r"input_settings_controller_name\(SDL_GetGamepadName\(gamepad\),\s*"
                               r"SDL_GetGamepadVendor\(gamepad\),\s*SDL_GetGamepadProduct\(gamepad\)\)",
                        "the launcher no longer names a pad from its name, vendor and product")
        publish = _c_function_body(main, "player_pad_publish")
        self.assert_has(publish, r"player_controller_connected\(settings, run->gamepad\);",
                        "the chosen pad is not published with its recognised name (#4481)")
        self.assertNotIn("SDL_GetGamepadName(", publish,
                         "the chosen pad is labelled with SDL's raw name, not the recognised one")
        self.assert_has(publish, r"if \(!run->gamepad\) \{\s*settings->controller_connected = false;"
                                 r"\s*settings->controller_name\[0\] = '\\0';\s*return;",
                        "losing every pad no longer clears the controller badge and name")
        self.assertEqual(main.count("player_controller_connected("), 2,
                         "a pad is named outside the one publication of the final choice")

    def test_every_pad_change_goes_through_the_controller_choice(self) -> None:
        main = _c_code("src/player/main.c")
        events = _c_function_body(main, "player_frame_events")
        self.assert_has(events, r"if \(event\.type == SDL_EVENT_GAMEPAD_ADDED \|\| "
                                r"event\.type == SDL_EVENT_GAMEPAD_REMOVED\)\s*"
                                r"player_pad_event\(run, &event\);",
                        "the launcher's events no longer reach the controller choice")
        start = _c_function_body(main, "player_loop_start")
        self.assert_has(start, r"player_pad_rescan\(run, 0\);",
                        "the launcher no longer chooses among the pads present at start")
        for name, body in (("player_frame_events", events), ("player_loop_start", start)):
            self.assertNotIn("SDL_OpenGamepad(", body,
                             f"{name} opens a pad itself, so a remote can hold a controller off")
        added = _c_function_body(main, "player_pad_event")
        self.assert_has(added, r"player_pad_consider\(run, id\);",
                        "a pad that connects while a remote is open is not considered")
        self.assert_has(added, r"player_pad_rescan\(run, id\);",
                        "losing the chosen pad no longer chooses among the pads left")

    def test_a_press_queued_by_the_replaced_device_is_dropped(self) -> None:
        """#4517: nk_pad_event_is_stale (test_input_profile.c) is the rule; the launcher must
        apply it to every pad button event before the event reaches the UI."""
        main = _c_code("src/player/main.c")
        stale = _c_function_body(main, "player_pad_button_is_stale")
        self.assert_has(stale, r"SDL_EVENT_GAMEPAD_BUTTON_DOWN\s*&&\s*event->type\s*!=\s*"
                               r"SDL_EVENT_GAMEPAD_BUTTON_UP\)\s*return false;",
                        "the stale check no longer covers both the press and the release")
        self.assert_has(stale, r"nk_pad_event_is_stale\(run->gamepad \? SDL_GetGamepadID\(run->gamepad\) "
                               r": 0,\s*event->gbutton\.which\)",
                        "the stale check no longer compares the event's device with the selected pad")
        events = _c_function_body(main, "player_frame_events")
        self.assert_has(events, r"if \(!player_pad_button_is_stale\(run, &event\) &&\s*"
                                r"!player_dispatch_ui_event\(",
                        "a button event from the replaced device still reaches the launcher")
        self.assertEqual(main.count("player_dispatch_ui_event("), 2,
                         "the launcher dispatches events somewhere the stale check does not guard")


class ControlsPadWordsWiringSourceTests(unittest.TestCase):
    """#4987: the Controls page names pad inputs in the words of the pad its glyphs show. No
    harness attaches a pad of a known family to the launcher, so this pin reads the adapter. The
    words are tested in test_input_settings.c (test_binding_words_follow_the_pad)."""

    def test_the_page_names_inputs_in_the_pads_words(self) -> None:
        adapter = _c_code("src/player/ui/player_ui_nk.c")
        render = _c_function_body(adapter, "player_ui_render_controller")
        call = re.search(r"input_settings_set_pad_names\(&app->input_settings,\s*player_ui_pad_names\("
                         r"nk_ui_input_pad_prompt_style\(&player->input\.input\)\)\);", render)
        if call is None:
            self.fail("the Controls page no longer gives the input settings the pad's family")
        self.assertLess(call.start(), render.index("input_settings_format_binding("),
                        "the binding words are formatted before the page names the pad")

    def test_live_input_names_held_buttons_plainly(self) -> None:
        """#5091: the held buttons in Live input read as the pad prints them ("Cross", "LB"),
        not by their profile names ("south", "left_shoulder"). The names are tested in
        test_input_settings.c (test_pad_button_names_are_plain)."""
        adapter = _c_code("src/player/ui/player_ui_nk.c")
        render = _c_function_body(adapter, "player_ui_render_controller")
        held = render[render.index("ADAPTER_CONTROL_BUTTONS_DOWN"):
                      render.index("ADAPTER_CONTROL_NO_BUTTONS_DOWN")]
        self.assertIn("input_settings_pad_button_name(input, b)", held,
                      "Live input no longer names a held button in the pad's words")
        self.assertNotIn("nk_host_button_name(", adapter,
                         "the launcher shows a pad button by its profile name")


class LegacyRendererSourceTests(unittest.TestCase):
    """The old renderer is gone (#2071): nk_ui is the launcher, with no switch back."""

    def test_shipped_player_has_no_legacy_switch(self) -> None:
        main = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertNotIn('getenv("NK_UI")', main)
        # --ui= is named once, in the notice that the switch is gone: it selects nothing.
        self.assertEqual(main.count('"--ui="'), 1)
        self.assertNotIn("--ui=legacy", main)
        self.assertIn("launcher is the only launcher.", main)
        self.assertFalse((ROOT / "src" / "player" / "ui_renderer.c").exists())
        self.assertFalse((ROOT / "src" / "player" / "ui_renderer.h").exists())
        for source in sorted((ROOT / "src" / "player").rglob("*.[ch]")):
            text = source.read_text(encoding="utf-8")
            self.assertNotIn('#include "ui_renderer.h"', text, source.name)
            self.assertNotIn("ui_render_frame(", text, source.name)


def wcag_luminance(rgb: Sequence[float]) -> float:
    """WCAG 2.x relative luminance of sRGB channel values in 0..255."""
    linear = []
    for value in rgb:
        channel = value / 255.0
        linear.append(channel / 12.92 if channel <= 0.04045 else ((channel + 0.055) / 1.055) ** 2.4)
    return 0.2126 * linear[0] + 0.7152 * linear[1] + 0.0722 * linear[2]


def wcag_contrast(first: float, second: float) -> float:
    """WCAG 2.x contrast ratio of two relative luminances."""
    lighter, darker = max(first, second), min(first, second)
    return (lighter + 0.05) / (darker + 0.05)


class PlayerUiDesignTokenTests(unittest.TestCase):
    """docs/PLAYER_UI_DESIGN.md's token record against the C source it describes, and the WCAG
    contrast of every text-on-background pair it lists. The record cannot drift from the
    theme, a colour literal cannot be added to the UI source without being recorded, and a
    pair below its target fails unless it is a known shortfall with its exact ratio."""

    DOC = ROOT / "docs" / "PLAYER_UI_DESIGN.md"
    RECORD = re.compile(r"<!-- player-ui-tokens -->\s*```json\n(.*?)\n```", re.S)
    # The UI's drawing source: every opaque 0xRRGGBBFFu literal in it must be recorded.
    COLOUR_SOURCES = ("src/ui/*.c", "src/ui/*.h", "src/player/ui/*.c", "src/player/ui/*.h",
                      "src/rt/overlay/*.c", "src/rt/overlay/*.h")
    # Opaque-looking literals that are masks, not colours.
    NOT_COLOURS = {
        ("src/ui/nk_ui_widgets.c", "7FFFFF"),   # nk_ui_child_id's id mask
        ("src/ui/nk_ui_ttf.c", "00FFFF"),       # the glyph index mask
        ("src/rt/overlay/overlay_dev.c", "1FFFFF"),  # the PSP physical address mask
    }
    DEFINE_SOURCES = ("src/ui/nk_ui_theme.h", "src/ui/nk_ui_waves.h")
    # WCAG large text is 24 px, or 18.66 px (14 pt) bold; these slots count as bold.
    BOLD_FONTS = {"NK_UI_FONT_BODY_SEMIBOLD", "NK_UI_FONT_DISPLAY_BOLD"}
    TARGETS = {"text": 4.5, "large_text": 3.0, "focus": 3.0, "edge": 3.0}
    # Pairs drawn today below their target. The owner decides what changes; until then each
    # is pinned at its measured ratio, so a better or a worse colour fails here.
    KNOWN_SHORTFALLS = {
        ("dim", "ground"): (4.16, "the update link, disabled labels and a dimmed row's chips on the page"),
        ("dim", "panel"): (3.86, "notes in cards and disabled buttons on a card"),
        ("dim", "control"): (3.55, "a disabled primary button"),
        ("selected_neutral_edge_dimmed", "control"): (
            2.64, "a dimmed row's value edge against its own box, accepted as the row is inert"),
    }

    @classmethod
    def setUpClass(cls) -> None:
        text = cls.DOC.read_text(encoding="utf-8")
        match = cls.RECORD.search(text)
        if match is None:
            raise AssertionError(f"{cls.DOC.name} has no <!-- player-ui-tokens --> json block")
        cls.doc_text = text
        cls.record = json.loads(match.group(1))

    @staticmethod
    def read(path: str) -> str:
        return (ROOT / path).read_text(encoding="utf-8")

    @staticmethod
    def rgba(value: str) -> tuple[int, int, int, int]:
        digits = value.lstrip("#")
        if len(digits) == 6:
            digits += "FF"
        if not re.fullmatch(r"[0-9A-Fa-f]{8}", digits):
            raise AssertionError(f"not a #RRGGBB or #RRGGBBAA colour: {value!r}")
        return tuple(int(digits[i:i + 2], 16) for i in range(0, 8, 2))  # type: ignore[return-value]

    @staticmethod
    def c_value(text: str) -> float | str:
        """A #define body as a number when it is one (or one number over another), else its
        text with the spacing and outer parentheses normalised."""
        body = text.strip()
        while body.startswith("(") and body.endswith(")"):
            body = body[1:-1].strip()
        number = r"([0-9]+(?:\.[0-9]*)?)[fFuU]?"
        match = re.fullmatch(number, body)
        if match:
            return float(match.group(1))
        match = re.fullmatch(number + r"\s*/\s*" + number, body)
        if match:
            return float(match.group(1)) / float(match.group(2))
        return re.sub(r"\s+", " ", body)

    def section(self, heading: str) -> str:
        start = self.doc_text.index(heading + "\n")
        end = self.doc_text.find("\n#", start + len(heading))
        return self.doc_text[start:end if end >= 0 else len(self.doc_text)]

    def theme_values(self) -> dict[str, str]:
        header = self.read("src/ui/nk_ui_theme.h")
        source = self.read("src/ui/nk_ui_theme.c")
        struct_body = header[header.index("struct NkUiTheme {"):]
        fields = re.findall(r"uint32_t\s+(\w+);", struct_body[:struct_body.index("};")])
        init = source[source.index("g_n1_theme = {"):]
        values = re.findall(r"0x([0-9A-Fa-f]{8})u", init[:init.index("};")])
        self.assertEqual(len(fields), len(values), "NkUiTheme fields and g_n1_theme values")
        self.assertGreater(len(fields), 20)
        return {name: value.upper() for name, value in zip(fields, values, strict=True)}

    def colours(self) -> dict[str, tuple[int, int, int, int]]:
        named = {entry["name"]: self.rgba(entry["value"]) for entry in self.record["colours"]}
        for entry in self.record["outside_theme"]:
            self.assertNotIn(entry["name"], named, "a colour name is used twice")
            named[entry["name"]] = self.rgba(entry["value"])
        return named

    def test_colours_match_the_theme(self) -> None:
        theme = self.theme_values()
        recorded = {entry["name"]: "%02X%02X%02X%02X" % self.rgba(entry["value"])
                    for entry in self.record["colours"]}
        self.assertEqual(recorded, theme, "the record's colours against g_n1_theme")

    def test_colour_table_matches_the_theme(self) -> None:
        theme = self.theme_values()
        rows = 0
        for line in self.section("### Colour").splitlines():
            if not line.startswith("| `"):
                continue
            cells = line.split("|")
            names = re.findall(r"`(\w+)`", cells[1])
            values = re.findall(r"`#([0-9A-Fa-f]{6})`", cells[2])
            if not values:
                continue  # a value given in words (the scrims)
            self.assertEqual(len(names), len(values), line)
            for name, value in zip(names, values, strict=True):
                self.assertEqual(theme.get(name), value.upper() + "FF", f"Colour table: {name}")
                rows += 1
        self.assertGreater(rows, 20)

    def test_every_colour_literal_is_recorded(self) -> None:
        theme = set(self.theme_values().values())
        recorded = {(entry["source"], "%02X%02X%02X" % self.rgba(entry["value"])[:3])
                    for entry in self.record["outside_theme"]}
        found: set[tuple[str, str]] = set()
        for pattern in self.COLOUR_SOURCES:
            for path in sorted(ROOT.glob(pattern)):
                rel = path.relative_to(ROOT).as_posix()
                for rgb in re.findall(r"\b0x([0-9A-Fa-f]{6})[Ff]{2}u\b", path.read_text(encoding="utf-8")):
                    found.add((rel, rgb.upper()))
        found -= self.NOT_COLOURS
        missing = sorted(item for item in found - recorded
                         if not (item[0] == "src/ui/nk_ui_theme.c" and item[1] + "FF" in theme))
        self.assertEqual(missing, [], "colour literals in the UI source missing from the record")
        gone = sorted(recorded - found)
        self.assertEqual(gone, [], "outside_theme entries no longer in their source file")

    def test_metrics_match_the_defines(self) -> None:
        defines: dict[str, float | str] = {}
        for path in self.DEFINE_SOURCES:
            for name, body in re.findall(r"^#define\s+(NK_UI_\w+)[ \t]+([^\n]+)", self.read(path), re.M):
                defines[name] = self.c_value(re.sub(r"/\*.*", "", body))
        recorded = {entry["name"]: self.c_value(str(entry["value"])) for entry in self.record["metrics"]}
        self.assertEqual(sorted(recorded), sorted(defines), "metrics against the #defines")
        for name, value in defines.items():
            if isinstance(value, float):
                self.assertIsInstance(recorded[name], float, name)
                self.assertTrue(math.isclose(value, recorded[name], rel_tol=1e-9),  # type: ignore[arg-type]
                                f"{name}: {value} in the source, {recorded[name]} in the record")
            else:
                self.assertEqual(recorded[name], value, name)

    def test_type_scale_and_fonts_match(self) -> None:
        header = self.read("src/ui/nk_ui_theme.h")
        source = self.read("src/ui/nk_ui_theme.c")
        enum = header[header.index("typedef enum {\n    NK_UI_TYPE_"):header.index("} NkUiTypeRole;")]
        roles = [r for r in re.findall(r"NK_UI_TYPE_(\w+)", enum) if r != "COUNT"]
        scale = source[source.index("g_type_scale[NK_UI_TYPE_COUNT] = {"):]
        rows = re.findall(r"\{(NK_UI_FONT_\w+),\s*(\d+),\s*([0-9.]+)f,\s*([0-9.]+)f\}",
                          scale[:scale.index("};")])
        wrap = re.search(r"style\.wrap = role >= NK_UI_TYPE_(\w+) && role <= NK_UI_TYPE_(\w+);", source)
        self.assertIsNotNone(wrap, "nk_ui_type's wrap rule")
        assert wrap is not None
        first, last = roles.index(wrap.group(1)), roles.index(wrap.group(2))
        self.assertEqual(len(rows), len(roles), "g_type_scale rows against NkUiTypeRole")
        expected = [{"name": role, "font": font, "size_px": int(size), "line_px": float(line),
                     "tracking_em": float(tracking), "wraps": first <= i <= last}
                    for i, (role, (font, size, tracking, line)) in enumerate(zip(roles, rows, strict=True))]
        recorded = [{key: (float(entry[key]) if key in ("line_px", "tracking_em") else entry[key])
                     for key in ("name", "font", "size_px", "line_px", "tracking_em", "wraps")}
                    for entry in self.record["type"]]
        self.assertEqual(recorded, expected, "the record's type against g_type_scale")
        table = {}
        for line in self.section("### Type").splitlines():
            match = re.match(r"\| `(\w+)` \|[^|]*\| (\d+) / (\d+) \|", line)
            if match:
                table[match.group(1)] = (int(match.group(2)), float(match.group(3)))
        self.assertEqual(table, {e["name"]: (e["size_px"], e["line_px"]) for e in expected},
                         "the Type table's size / line against g_type_scale")
        slots = {name: int(slot) for name, slot in re.findall(r"(NK_UI_FONT_\w+) = (\d+),", header)}
        paths = re.findall(r'"(assets/fonts/ui/[^"]+)"', source)
        expected_fonts = sorted((slot, name, paths[slot]) for name, slot in slots.items())
        recorded_fonts = sorted((e["slot"], e["name"], e["file"]) for e in self.record["fonts"])
        self.assertEqual(recorded_fonts, expected_fonts, "fonts against NK_UI_FONT_* and g_font_paths")

    def background_luminance(self, entry: dict, colours: dict, metrics: dict) -> float:
        if "luminance" in entry:
            return float(metrics[entry["luminance"]])
        r, g, b, a = colours[entry["colour"]]
        under = self.rgba(entry.get("over", "#000000"))
        alpha = a / 255.0
        # Composited channel by channel in sRGB bytes, as nk_ui_composite_luminance does.
        rgb = [c * alpha + u * (1.0 - alpha) for c, u in zip((r, g, b), under[:3], strict=True)]
        if a != 255 and "over" not in entry:
            raise AssertionError(f"background {entry['name']} has alpha but nothing under it")
        return wcag_luminance(rgb)

    def measured_pairs(self) -> dict[tuple[str, str], tuple[float, float, dict]]:
        colours = self.colours()
        metrics = {e["name"]: self.c_value(str(e["value"])) for e in self.record["metrics"]}
        type_roles = {e["name"]: e for e in self.record["type"]}
        backgrounds = {e["name"]: self.background_luminance(e, colours, metrics)
                       for e in self.record["backgrounds"]}
        measured = {}
        for pair in self.record["pairs"]:
            key = (pair["text"], pair["on"])
            self.assertNotIn(key, measured, f"pair listed twice: {key}")
            self.assertIn(pair["kind"], ("text", "focus", "edge"), key)
            kind = pair["kind"]
            if kind == "text":
                self.assertTrue(pair.get("roles"), f"a text pair names its roles: {key}")
                if all(type_roles[r]["size_px"] >= 24 or (type_roles[r]["font"] in self.BOLD_FONTS and
                                                          type_roles[r]["size_px"] >= 18.66)
                       for r in pair["roles"]):
                    kind = "large_text"
            r, g, b, a = colours[pair["text"]]
            self.assertEqual(a, 255, f"a pair's text or edge colour is opaque: {key}")
            ratio = wcag_contrast(wcag_luminance((r, g, b)), backgrounds[pair["on"]])
            measured[key] = (ratio, self.TARGETS[kind], pair)
        return measured

    def test_contrast_meets_targets_or_is_a_known_shortfall(self) -> None:
        measured = self.measured_pairs()
        self.assertGreater(len(measured), 40)
        below = {key: round(ratio, 2) for key, (ratio, target, _) in measured.items() if ratio < target}
        unexpected = sorted(f"{text} on {on}: {below[(text, on)]}:1"
                            for text, on in below if (text, on) not in self.KNOWN_SHORTFALLS)
        self.assertEqual(unexpected, [], "pairs below their contrast target")
        for key, (ratio, reason) in self.KNOWN_SHORTFALLS.items():
            self.assertIn(key, measured, f"known shortfall no longer listed in the record: {key}")
            self.assertEqual(round(measured[key][0], 2), ratio,
                             f"{key} ({reason}) measures {measured[key][0]:.2f}:1, recorded {ratio}:1")

    def test_disc_id_art_caption_and_overlay_footnotes_meet_the_text_target(self) -> None:
        """#4543: a game card's disc ID, the art placeholder's caption and the in-game overlay's
        footnotes are text a player needs, so each meets 4.5:1 on every fill the source draws
        under it, with the colour each site names in the source. tests/native/test_launcher_secret.c
        draws the card in every launcher theme and state."""
        theme = self.theme_values()

        def luminance(rgba: str) -> float:
            return wcag_luminance(self.rgba(rgba)[:3])

        widgets = _c_code("src/ui/nk_ui_widgets.c")
        tile = _c_function_body(widgets, "nk_ui_tile")
        disc = re.search(r"NkUiTextStyle id_style\s*=\s*nk_ui_type\(NK_UI_TYPE_LABEL_S,\s*theme->(\w+)\)", tile)
        self.assertRegex(tile, r"nk_ui_text\(ui, nk_ui_child_id\(id, 10u\),\s*"
                               r"nk_ui_text_clamp\(ui, spec->disc_id, &id_style,[^,]+,\s*1\), &id_style\)")
        card = re.search(r"style = nk_ui_fill\((.*?),\s*focused \|\|", tile, re.S)
        caption = re.search(r"placeholder, NK_UI_TYPE_MICRO,\s*theme->(\w+)\)",
                            _c_function_body(widgets, "nk_ui_art_content"))
        dialog = re.search(r"nk_ui_fill\(theme->(\w+),",
                           _c_function_body(widgets, "nk_ui_dialog_begin_scroll"))
        self.assertIsNotNone(disc, "nk_ui_tile's disc ID")
        self.assertIsNotNone(card, "nk_ui_tile's card fill")
        self.assertIsNotNone(caption, "nk_ui_art_content's placeholder caption")
        self.assertIsNotNone(dialog, "nk_ui_dialog_begin_scroll's card fill")
        assert disc and card and caption and dialog
        card_fills = re.findall(r"theme->(\w+)", card.group(1))
        self.assertEqual(sorted(card_fills), ["pressed", "surface_high", "surface_raised"],
                         "a card is filled at rest, hovered and pressed")
        art_fills = re.findall(r"0x([0-9A-Fa-f]{6})FFu",
                               _c_function_body(widgets, "nk_ui_art_tint") +
                               _c_function_body(widgets, "nk_ui_art_fill"))
        self.assertEqual(len(art_fills), 6, "the four art tints and the two showcase fills")
        self.assertIn("nk_ui_dialog_begin_scroll(",
                      _c_function_body(_c_code("src/rt/overlay/nk_overlay.c"), "nk_overlay_page_begin"),
                      "the overlay's pages sit on the dialog card")
        sites = [(f"a game card's disc ID (theme->{disc.group(1)})", disc.group(1),
                  [(name, theme[name]) for name in card_fills]),
                 (f"the art placeholder's caption (theme->{caption.group(1)})", caption.group(1),
                  [("#" + rgb, rgb + "FF") for rgb in art_fills])]
        footnotes = 0
        for path in sorted((ROOT / "src" / "rt" / "overlay").glob("*.c")):
            rel = path.relative_to(ROOT).as_posix()
            for colour in re.findall(r"nk_ui_type\(NK_UI_TYPE_FOOTNOTE,\s*theme->(\w+)\)", _c_code(rel)):
                footnotes += 1
                sites.append((f"a footnote in {path.name} (theme->{colour})", colour,
                              [(dialog.group(1), theme[dialog.group(1)])]))
        self.assertEqual(footnotes, 4, "the overlay's footnotes: Controls, Settings, VRAM and Profile")
        short = []
        for what, colour, fills in sites:
            for name, fill in fills:
                ratio = wcag_contrast(luminance(theme[colour]), luminance(fill))
                if ratio < self.TARGETS["text"]:
                    short.append(f"{what} on {name}: {ratio:.2f}:1")
        self.assertEqual(short, [], "text a player needs below 4.5:1")

    def test_about_footnotes_meet_the_text_target(self) -> None:
        """#4773: About's footnotes over the waves (source commit and data folder) and its
        credits note inside the card meet 4.5:1 on their backgrounds. test_player_screens.c
        draws About in every launcher theme."""
        theme = self.theme_values()
        metrics = {e["name"]: self.c_value(str(e["value"])) for e in self.record["metrics"]}
        wave_lum = float(metrics["NK_UI_WAVES_LUMINANCE_MAX"])

        def luminance(rgba: str) -> float:
            return wcag_luminance(self.rgba(rgba)[:3])

        about = _c_function_body(_c_code("src/player/ui/scr_about.c"), "player_ui_screen_about")
        found = re.findall(
            r"nk_ui_text_role\(\s*ui,\s*(\w+),[^;]*?NK_UI_TYPE_FOOTNOTE,\s*theme->(\w+)\)",
            about,
            re.S,
        )
        by_id = dict(found)
        self.assertEqual(
            sorted(by_id),
            ["0x500003F0u", "ABOUT_ID_BUILD", "ABOUT_ID_DATA_ROOT"],
            "About's three footnotes: credits note, source commit and data folder",
        )
        short = []
        for elem_id in ("ABOUT_ID_BUILD", "ABOUT_ID_DATA_ROOT"):
            colour = by_id[elem_id]
            fg_lum = luminance(theme[colour])
            wave_ratio = wcag_contrast(fg_lum, wave_lum)
            if wave_ratio < self.TARGETS["text"]:
                short.append(f"{elem_id} (theme->{colour}) over wave_limit: {wave_ratio:.2f}:1")
            ground_ratio = wcag_contrast(fg_lum, luminance(theme["surface"]))
            if ground_ratio < self.TARGETS["text"]:
                short.append(f"{elem_id} (theme->{colour}) on surface: {ground_ratio:.2f}:1")
        credits_colour = by_id["0x500003F0u"]
        card_ratio = wcag_contrast(luminance(theme[credits_colour]), luminance(theme["surface_raised"]))
        if card_ratio < self.TARGETS["text"]:
            short.append(f"0x500003F0u (theme->{credits_colour}) on surface_raised: {card_ratio:.2f}:1")
        self.assertEqual(short, [], "About footnotes below 4.5:1")

    def test_empty_library_hint_meets_the_text_target(self) -> None:
        """#5358: the empty library's drop hint is a note a player needs, so it meets 4.5:1 on
        the card it is drawn in, with the colour the source names. test_player_screens.c draws
        the empty library in every launcher theme."""
        theme = self.theme_values()

        def luminance(rgba: str) -> float:
            return wcag_luminance(self.rgba(rgba)[:3])

        empty = _c_function_body(_c_code("src/player/ui/scr_library.c"), "library_empty")
        hint = re.search(
            r"nk_ui_text_role\(\s*ui,\s*LIBRARY_ID_EMPTY_NOTE,[^;]*?NK_UI_TYPE_CAPTION,\s*theme->(\w+)\)",
            empty,
            re.S,
        )
        card = re.search(r"nk_ui_fill\(theme->(\w+),",
                         _c_function_body(_c_code("src/ui/nk_ui_widgets.c"), "nk_ui_card_begin"))
        self.assertIsNotNone(hint, "library_empty's drop hint")
        self.assertIsNotNone(card, "nk_ui_card_begin's card fill")
        assert hint and card
        self.assertIn("nk_ui_card_begin(ui, LIBRARY_ID_EMPTY,", empty,
                      "the empty library's hint sits in its card")
        ratio = wcag_contrast(luminance(theme[hint.group(1)]), luminance(theme[card.group(1)]))
        self.assertGreaterEqual(
            ratio, self.TARGETS["text"],
            f"the empty library's drop hint (theme->{hint.group(1)}) on {card.group(1)}: {ratio:.2f}:1")

    def test_known_shortfalls_table_matches(self) -> None:
        measured = self.measured_pairs()
        rows = {}
        for line in self.section("### Known shortfalls").splitlines():
            match = re.match(r"\| `(\w+)` \| `(\w+)` \| ([0-9.]+) \| ([0-9.]+) \|", line)
            if match:
                rows[(match.group(1), match.group(2))] = (float(match.group(3)), float(match.group(4)))
        expected = {key: (ratio, measured[key][1]) for key, (ratio, _) in self.KNOWN_SHORTFALLS.items()}
        self.assertEqual(rows, expected, "the Known shortfalls table against KNOWN_SHORTFALLS")

    def test_wcag_formula(self) -> None:
        self.assertAlmostEqual(wcag_contrast(wcag_luminance((255, 255, 255)),
                                             wcag_luminance((0, 0, 0))), 21.0)
        self.assertAlmostEqual(wcag_contrast(wcag_luminance((119, 119, 119)),
                                             wcag_luminance((255, 255, 255))), 4.48, places=2)


class LaunchMusicTimingTests(unittest.TestCase):
    """assert_launch_waits_for_the_music on synthetic frame records, with no player: what
    it accepts and what it refuses, whatever the runner's frame pace (#2207)."""

    @staticmethod
    def frame(number: int, ticks: int, music: str, pending: int = 1,
              view: str = "ready_library") -> str:
        return (f"[PLAYER_UI_TEST] frame={number} ticks_ms={ticks} view={view} "
                f"launch_pending={pending} music={music}")

    # The title page before PLAY, with the music playing.
    TITLE = frame(0, 930, "playing", pending=0)
    WORKER = LAUNCH_WORKER_START + "launcher_audio=closed music=stopped decoder=idle"

    def test_few_frames_during_the_fade(self) -> None:
        """A slow runner draws one frame while the music fades: the PLAY frame, that frame
        and the worker's frame. The fading frames alone span 0 ms (the hosted Windows run
        measured 219 ms); from PLAY to the worker the launch waited the whole fade."""
        fade = LAUNCHER_MUSIC_FADE_OUT_MS
        stdout = "\n".join((self.TITLE,
                            self.frame(1, 1000, "playing"),
                            self.frame(2, 1000 + fade // 2, "fading_out"),
                            self.WORKER,
                            self.frame(3, 1000 + fade + 20, "stopped")))
        assert_launch_waits_for_the_music(self, stdout)

    def test_a_worker_that_does_not_wait_for_the_fade_fails(self) -> None:
        """The worker starts on the frame after PLAY, as the fade begins."""
        stdout = "\n".join((self.TITLE,
                            self.frame(1, 1000, "playing"),
                            self.WORKER,
                            self.frame(2, 1070, "fading_out")))
        with self.assertRaisesRegex(AssertionError, "waits out the music's"):
            assert_launch_waits_for_the_music(self, stdout)

    def test_music_still_heard_after_the_worker_starts_fails(self) -> None:
        fade = LAUNCHER_MUSIC_FADE_OUT_MS
        stdout = "\n".join((self.TITLE,
                            self.frame(1, 1000, "playing"),
                            self.WORKER,
                            self.frame(2, 1000 + fade + 20, "stopped"),
                            self.frame(3, 1000 + fade + 90, "fading_out")))
        with self.assertRaisesRegex(AssertionError, "no music is heard"):
            assert_launch_waits_for_the_music(self, stdout)

    def test_play_before_the_music_plays_fails(self) -> None:
        """A PLAY with no music playing proves no wait for it."""
        fade = LAUNCHER_MUSIC_FADE_OUT_MS
        stdout = "\n".join((self.frame(0, 930, "loading", pending=0),
                            self.frame(1, 1000, "loading"),
                            self.WORKER,
                            self.frame(2, 1000 + fade + 20, "stopped")))
        with self.assertRaisesRegex(AssertionError, "the music played before PLAY"):
            assert_launch_waits_for_the_music(self, stdout)


UPDATE_RELEASES_URL = "https://api.github.com/repos/Jstar269/nakagawa-recomp/releases/latest"
UPDATE_DOWNLOAD_PREFIX = "https://github.com/Jstar269/nakagawa-recomp/releases/download/"
# The most one update step (check, download, install) may take in a WAIT_UPDATE step. A
# ceiling, not a sleep: the script moves on as soon as the phase is reached.
UPDATE_STEP_TIMEOUT_MS = 60000


def _release_newer_than_player() -> str:
    """One minor step past the player's own NK_PLAYER_VERSION, so the fixture release stays newer.

    A fixed number goes stale at the next version bump: the player then rightly calls the
    fixture's release current, and every update test reads "current" instead of "available".
    """
    header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
    found = re.search(r'#define\s+NK_PLAYER_VERSION\s+"(\d+)\.(\d+)\.(\d+)', header)
    if found is None:
        raise AssertionError("src/player/ui/player_ui_nk.h no longer defines NK_PLAYER_VERSION as x.y.z")
    return f"{int(found[1])}.{int(found[2]) + 1}.0"


# The release the update fixture serves as the newest one.
UPDATE_NEWER_VERSION = _release_newer_than_player()
# The release file a player on this host takes (update_check.h, nk_update_asset_name).
UPDATE_PLATFORM_FILE = (f"nakagawa-recomp-{UPDATE_NEWER_VERSION}-"
                        + ("windows-x64.zip" if sys.platform == "win32" else "linux-x64.tar.gz"))

# A TEST-ONLY minisign signer for the synthetic releases: Ed25519 (RFC 8032) in plain
# Python, so no package is needed. Its key pair is derived from a fixed label at run
# time, so no key is stored anywhere. It is not the update-signing key: the player
# accepts it only in the regression build, from NK_UI_TEST_UPDATE_DIR's
# update_signing_key.pub, which these tests write. Output of this signer was checked
# with `minisign -V` (minisign 0.12) when it was written.
_ED_P = 2**255 - 19
_ED_L = 2**252 + 27742317777372353535851937790883648493
_ED_D = -121665 * pow(121666, _ED_P - 2, _ED_P) % _ED_P
TEST_ONLY_SIGNER_LABEL = b"Nakagawa Recomp TEST-ONLY update signing key; never for releases"


def _ed_add(a: tuple[int, int, int, int], b: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    p = _ED_P
    x1, y1, z1, t1 = a
    x2, y2, z2, t2 = b
    aa = (y1 - x1) * (y2 - x2) % p
    bb = (y1 + x1) * (y2 + x2) % p
    cc = 2 * t1 * t2 * _ED_D % p
    dd = 2 * z1 * z2 % p
    e, f, g, h = bb - aa, dd - cc, dd + cc, bb + aa
    return (e * f % p, g * h % p, f * g % p, e * h % p)


def _ed_mul(scalar: int, point: tuple[int, int, int, int]) -> tuple[int, int, int, int]:
    result = (0, 1, 1, 0)
    while scalar:
        if scalar & 1:
            result = _ed_add(result, point)
        point = _ed_add(point, point)
        scalar >>= 1
    return result


def _ed_encode(point: tuple[int, int, int, int]) -> bytes:
    x, y, z, _ = point
    inverse = pow(z, _ED_P - 2, _ED_P)
    x, y = x * inverse % _ED_P, y * inverse % _ED_P
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _ed_base() -> tuple[int, int, int, int]:
    y = 4 * pow(5, _ED_P - 2, _ED_P) % _ED_P
    xx = (y * y - 1) * pow(_ED_D * y * y + 1, _ED_P - 2, _ED_P) % _ED_P
    x = pow(xx, (_ED_P + 3) // 8, _ED_P)
    if (x * x - xx) % _ED_P:
        x = x * pow(2, (_ED_P - 1) // 4, _ED_P) % _ED_P
    if x & 1:
        x = _ED_P - x
    return (x, y, 1, x * y % _ED_P)


class TestOnlyMinisigner:
    """minisign's formats (src/core/nk_sig.h) over a key derived from label."""

    def __init__(self, label: bytes = TEST_ONLY_SIGNER_LABEL) -> None:
        seed = hashlib.blake2b(label, digest_size=32).digest()
        # minisign calls these 8 bytes the key ID; they are public.
        self.signer_id = hashlib.blake2b(label, digest_size=64).digest()[:8]
        digest = hashlib.sha512(seed).digest()
        scalar = int.from_bytes(digest[:32], "little")
        self._scalar = (scalar & ((1 << 254) - 8)) | (1 << 254)
        self._prefix = digest[32:]
        self._base = _ed_base()
        self.public = _ed_encode(_ed_mul(self._scalar, self._base))

    def _sign(self, message: bytes) -> bytes:
        r = int.from_bytes(hashlib.sha512(self._prefix + message).digest(), "little") % _ED_L
        big_r = _ed_encode(_ed_mul(r, self._base))
        k = int.from_bytes(hashlib.sha512(big_r + self.public + message).digest(),
                           "little") % _ED_L
        return big_r + ((r + k * self._scalar) % _ED_L).to_bytes(32, "little")

    def public_file(self) -> bytes:
        import base64
        number = int.from_bytes(self.signer_id, "little")
        line = base64.b64encode(b"Ed" + self.signer_id + self.public).decode("ascii")
        return f"untrusted comment: minisign public key {number:016X}\n{line}\n".encode("ascii")

    def minisig(self, data: bytes, comment_text: str) -> bytes:
        """What `minisign -S -t comment_text` writes: the prehashed (ED) form."""
        import base64
        signature = self._sign(hashlib.blake2b(data, digest_size=64).digest())
        comment = comment_text.encode("utf-8")
        global_signature = self._sign(signature + comment)
        line = base64.b64encode(b"ED" + self.signer_id + signature).decode("ascii")
        return (f"untrusted comment: signature from minisign secret key\n{line}\n"
                f"trusted comment: {comment_text}\n"
                f"{base64.b64encode(global_signature).decode('ascii')}\n").encode("utf-8")


# A TEST-ONLY minisign 2 signer for the synthetic releases' post-quantum .minisig2:
# SLH-DSA-SHA2-128s key generation and signing (FIPS 205, Algorithms 18 and 19 with
# the SHA2 functions of its section 11.2.1), in plain Python with hashlib only. Its key
# is derived from a fixed label at run time, the same one tests/native/test_nk_sig.c
# uses, which checks the public key line below with the C signer. It is not the
# update-signing key: the player accepts it only in the regression build, from
# NK_UI_TEST_UPDATE_DIR's update_signing_key_pq.pub. One signing takes a few seconds,
# so signatures are kept per message for the run.
TEST_ONLY_PQ_SIGNER_LABEL = b"Nakagawa Recomp TEST-ONLY post-quantum update signing key; never for releases"
TEST_ONLY_PQ_PUBLIC_KEY_LINE = "U0z7SEbtFknfl8IE+9TtdBSuyfqGxBStgKIL1LMB4q7hFr5uzBzoXoJQ"
_SLH_N, _SLH_H, _SLH_D, _SLH_HP, _SLH_A, _SLH_K, _SLH_W, _SLH_LEN = 16, 63, 7, 9, 12, 14, 16, 35
_SLH_WOTS_HASH, _SLH_WOTS_PK, _SLH_TREE, _SLH_FORS_TREE, _SLH_FORS_ROOTS, _SLH_WOTS_PRF, _SLH_FORS_PRF = range(7)


class _SlhAddress:
    """The compressed 22-byte ADRS of FIPS 205 section 11.2."""

    def __init__(self, layer: int = 0, tree: int = 0) -> None:
        self.layer, self.tree, self.kind, self.key_pair, self.word1, self.word2 = layer, tree, 0, 0, 0, 0

    def typed(self, kind: int) -> "_SlhAddress":
        """A copy of this address with another type, keeping layer, tree and key pair."""
        other = _SlhAddress(self.layer, self.tree)
        other.kind, other.key_pair = kind, self.key_pair
        return other

    def set_type(self, kind: int) -> None:
        self.kind, self.key_pair, self.word1, self.word2 = kind, 0, 0, 0

    def encode(self) -> bytes:
        return (bytes([self.layer]) + self.tree.to_bytes(8, "big") + bytes([self.kind])
                + self.key_pair.to_bytes(4, "big") + self.word1.to_bytes(4, "big")
                + self.word2.to_bytes(4, "big"))


def _slh_base_2b(data: bytes, bits: int, count: int) -> list[int]:
    out, index, held, total = [], 0, 0, 0
    for _ in range(count):
        while held < bits:
            total, index, held = (total << 8) | data[index], index + 1, held + 8
        held -= bits
        out.append((total >> held) & ((1 << bits) - 1))
    return out


class _SlhKey:
    def __init__(self, sk_seed: bytes, sk_prf: bytes, pk_seed: bytes) -> None:
        self.sk_seed, self.sk_prf, self.pk_seed = sk_seed, sk_prf, pk_seed
        self._seeded = hashlib.sha256(pk_seed + bytes(64 - _SLH_N))
        self.pk_root = self._xmss_node(0, _SLH_HP, _SlhAddress(_SLH_D - 1))

    def _hash(self, address: _SlhAddress, data: bytes) -> bytes:
        h = self._seeded.copy()
        h.update(address.encode() + data)
        return h.digest()[:_SLH_N]

    def _wots_digits(self, message: bytes) -> list[int]:
        digits = _slh_base_2b(message, 4, 32)
        checksum = sum(_SLH_W - 1 - d for d in digits) << 4
        return digits + _slh_base_2b(checksum.to_bytes(2, "big"), 4, 3)

    def _wots(self, address: _SlhAddress, steps: Callable[[int], int]) -> list[bytes]:
        """Each WOTS+ chain from its secret value, steps(i) steps up."""
        secret_address = address.typed(_SLH_WOTS_PRF)
        out = []
        for i in range(_SLH_LEN):
            secret_address.word1 = address.word1 = i
            value = self._hash(secret_address, self.sk_seed)
            for j in range(steps(i)):
                address.word2 = j
                value = self._hash(address, value)
            out.append(value)
        return out

    def _xmss_node(self, i: int, z: int, address: _SlhAddress) -> bytes:
        if z == 0:
            address.set_type(_SLH_WOTS_HASH)
            address.key_pair = i
            return self._hash(address.typed(_SLH_WOTS_PK), b"".join(self._wots(address, lambda _: _SLH_W - 1)))
        left = self._xmss_node(2 * i, z - 1, address)
        right = self._xmss_node(2 * i + 1, z - 1, address)
        address.set_type(_SLH_TREE)
        address.word1, address.word2 = z, i
        return self._hash(address, left + right)

    def _xmss_sign(self, message: bytes, leaf: int, address: _SlhAddress) -> tuple[bytes, bytes]:
        """The XMSS signature of message at leaf, and the tree's root."""
        auth = [self._xmss_node((leaf >> j) ^ 1, j, address) for j in range(_SLH_HP)]
        address.set_type(_SLH_WOTS_HASH)
        address.key_pair = leaf
        digits = self._wots_digits(message)
        signature = b"".join(self._wots(address, lambda i: digits[i])) + b"".join(auth)
        node = self._xmss_node(leaf, 0, address)
        address.set_type(_SLH_TREE)
        for j in range(_SLH_HP):
            address.word1, address.word2 = j + 1, leaf >> (j + 1)
            node = self._hash(address, auth[j] + node if (leaf >> j) & 1 else node + auth[j])
        return signature, node

    def _fors_leaf(self, address: _SlhAddress, index: int) -> bytes:
        secret_address = address.typed(_SLH_FORS_PRF)
        secret_address.word2 = index
        return self._hash(secret_address, self.sk_seed)

    def _fors_node(self, i: int, z: int, address: _SlhAddress) -> bytes:
        if z == 0:
            secret = self._fors_leaf(address, i)
            address.word1, address.word2 = 0, i
            return self._hash(address, secret)
        left = self._fors_node(2 * i, z - 1, address)
        right = self._fors_node(2 * i + 1, z - 1, address)
        address.word1, address.word2 = z, i
        return self._hash(address, left + right)

    def sign(self, message: bytes, context: bytes, hedge: bytes) -> bytes:
        """slh_sign (FIPS 205 Algorithm 22) over message with context, hedged with hedge."""
        mprime = bytes([0, len(context)]) + context + message
        r = hmac.new(self.sk_prf, hedge + mprime, hashlib.sha256).digest()[:_SLH_N]
        inner = hashlib.sha256(r + self.pk_seed + self.pk_root + mprime).digest()
        digest = hashlib.sha256(r + self.pk_seed + inner + bytes(4)).digest()[:30]
        tree = int.from_bytes(digest[21:28], "big") & ((1 << (_SLH_H - _SLH_HP)) - 1)
        leaf = int.from_bytes(digest[28:30], "big") & ((1 << _SLH_HP) - 1)
        address = _SlhAddress(0, tree)
        address.set_type(_SLH_FORS_TREE)
        address.key_pair = leaf
        fors, roots = [], []
        for i, index in enumerate(_slh_base_2b(digest[:21], _SLH_A, _SLH_K)):
            fors.append(self._fors_leaf(address, (i << _SLH_A) + index))
            auth = [self._fors_node((i << (_SLH_A - j)) + ((index >> j) ^ 1), j, address) for j in range(_SLH_A)]
            fors.extend(auth)
            node = self._fors_node((i << _SLH_A) + index, 0, address)
            for j in range(_SLH_A):
                address.word1, address.word2 = j + 1, ((i << _SLH_A) + index) >> (j + 1)
                node = self._hash(address, auth[j] + node if (index >> j) & 1 else node + auth[j])
            roots.append(node)
        root = self._hash(address.typed(_SLH_FORS_ROOTS), b"".join(roots))
        out = [r, *fors]
        for layer in range(_SLH_D):
            signature, root = self._xmss_sign(root, leaf, _SlhAddress(layer, tree))
            out.append(signature)
            leaf, tree = tree & ((1 << _SLH_HP) - 1), tree >> _SLH_HP
        return b"".join(out)


class TestOnlyMinisigner2:
    """minisign 2.0.0's SLH-DSA formats (src/core/nk_sig.h) over the TEST-ONLY key."""

    _key: _SlhKey | None = None
    _signatures: dict[tuple[bytes, str], bytes] = {}

    def __init__(self) -> None:
        label = TEST_ONLY_PQ_SIGNER_LABEL
        seed = hashlib.sha256(label + b"|seed").digest() + hashlib.sha256(label + b"|seed2").digest()[:16]
        # minisign calls these 8 bytes the key ID; they are public.
        self.signer_id = hashlib.sha256(label + b"|id").digest()[:8]
        if TestOnlyMinisigner2._key is None:
            TestOnlyMinisigner2._key = _SlhKey(seed[:16], seed[16:32], seed[32:])
        self._slh = TestOnlyMinisigner2._key

    def public_line(self) -> str:
        import base64
        return base64.b64encode(b"SL" + self.signer_id + self._slh.pk_seed + self._slh.pk_root).decode("ascii")

    def public_file(self) -> bytes:
        number = int.from_bytes(self.signer_id, "little")
        return f"untrusted comment: minisign2 public key {number:016X}\n{self.public_line()}\n".encode("ascii")

    def minisig2(self, data: bytes, comment_text: str) -> bytes:
        """What `minisign -S -t comment_text` (2.0.0) writes with an SLH-DSA key: SHA-256
        of the file and the trusted comment signed under the context "minisign". A fixed
        TEST-ONLY hedge stands in for minisign's 16 random bytes."""
        import base64
        cached = TestOnlyMinisigner2._signatures.get((data, comment_text))
        if cached is None:
            message = hashlib.sha256(data).digest() + comment_text.encode("utf-8")
            signature = self._slh.sign(message, b"minisign", b"TEST-ONLY hedge!")
            line = base64.b64encode(b"SL" + self.signer_id + signature).decode("ascii")
            cached = (f"untrusted comment: signature from minisign2 secret key\n{line}\n"
                      f"trusted comment: {comment_text}\n").encode("utf-8")
            TestOnlyMinisigner2._signatures[(data, comment_text)] = cached
        return cached


def write_update_fixture(
    folder: Path, version: str = UPDATE_NEWER_VERSION, *, wrong_checksum: bool = False,
    missing_file: bool = False, signed: bool = True, bad_signature: bool = False,
    player_key: bool = True, signed_pq: bool = True, bad_signature_pq: bool = False,
    player_key_pq: bool = True, unknown_key: bool = False, digest_conflict: bool = False,
) -> None:
    """Synthetic GitHub answers for Check for updates, as the regression build's
    transport reads them from NK_UI_TEST_UPDATE_DIR: releases.json for
    the Releases API's latest release, then each asset by its file name. On Windows the ZIP
    has the release ZIP's layout (bin/nakagawa_player.exe and SHA256SUMS.txt); elsewhere the
    .tar.gz has the Linux archive's (one folder named after it, holding the program
    bin/nakagawa_player and SHA256SUMS.txt, #5102). Fixed dates keep one release's files
    the same bytes in every run. The checksum file is signed
    both ways with the TEST-ONLY signers: a .minisig (unless signed is False;
    bad_signature signs other bytes) and a post-quantum .minisig2 (unless signed or
    signed_pq is False; bad_signature_pq signs other bytes). update_signing_key.pub
    and update_signing_key_pq.pub give the regression player those signers' public
    keys (unless player_key is False: a build with no keys; player_key_pq False
    leaves out the second, which the player treats the same way; unknown_key gives the
    player another classic key). digest_conflict lists another SHA-256 for the release file,
    as GitHub's own digest."""
    import gzip
    import io
    import tarfile
    import zipfile

    # The release file a player on this host takes (update_check.h, nk_update_asset_name):
    # the Windows ZIP on Windows, the Linux archive on Linux.
    windows = sys.platform == "win32"
    platform_file = "windows-x64.zip" if windows else "linux-x64.tar.gz"
    name = f"nakagawa-recomp-{version}-{platform_file}"
    player = "bin/nakagawa_player.exe" if windows else "bin/nakagawa_player"
    files = {player: b"synthetic player\n", "START HERE.txt": b"synthetic\n"}
    listed = dict(files)
    if missing_file:
        listed["bin/SDL3.dll" if windows else "bin/libSDL3.so.0"] = b"listed but left out\n"
    sums = "".join(f"{hashlib.sha256(data).hexdigest()}  {path}\n" for path, data in listed.items())
    entries = [*files.items(), ("SHA256SUMS.txt", sums.encode("ascii"))]
    archive = io.BytesIO()
    if windows:
        with zipfile.ZipFile(archive, "w") as package:
            for path, data in entries:
                package.writestr(zipfile.ZipInfo(path, date_time=(2026, 11, 4, 12, 0, 0)), data)
        data = archive.getvalue()
    else:
        # tools/stage_install.py's layout: every entry under one folder named after the
        # archive, each folder with its own entry, the player a program; gzip with no name
        # or time in its header.
        top = name.removesuffix(".tar.gz")
        with tarfile.TarFile(fileobj=archive, mode="w", format=tarfile.PAX_FORMAT) as package:
            for folder_name in (top, f"{top}/bin"):
                info = tarfile.TarInfo(folder_name)
                info.type, info.mode, info.mtime = tarfile.DIRTYPE, 0o755, 1793793600
                package.addfile(info)
            for path, data in entries:
                info = tarfile.TarInfo(f"{top}/{path}")
                info.size, info.mtime = len(data), 1793793600
                info.mode = 0o755 if path == player else 0o644
                package.addfile(info, io.BytesIO(data))
        data = gzip.compress(archive.getvalue(), mtime=0)
    (folder / name).write_bytes(data)
    digest = "0" * 64 if wrong_checksum else hashlib.sha256(data).hexdigest()
    checksum = f"{digest}  {name}".encode("ascii") + b"\r\n"
    (folder / f"{name}.sha256").write_bytes(checksum)
    signer = TestOnlyMinisigner()
    signer_pq = TestOnlyMinisigner2()
    if player_key:
        public = signer.public_file()
        if unknown_key:
            # The player's own key is then another one: the key ID follows the two algorithm bytes.
            comment_line, key_line = public.decode("ascii").splitlines()
            key = bytearray(base64.b64decode(key_line))
            key[2] ^= 1
            public = f"{comment_line}\n{base64.b64encode(key).decode('ascii')}\n".encode("ascii")
        (folder / "update_signing_key.pub").write_bytes(public)
        if player_key_pq:
            (folder / "update_signing_key_pq.pub").write_bytes(signer_pq.public_file())
    comment = f"nakagawa-recomp {version} windows-x64 zip checksum"
    signature = signer.minisig(checksum + (b"tampered" if bad_signature else b""), comment)
    if signed:
        (folder / f"{name}.sha256.minisig").write_bytes(signature)
    signed_pq = signed and signed_pq
    signature_pq = b""
    if signed_pq:
        signature_pq = signer_pq.minisig2(checksum + (b"tampered" if bad_signature_pq else b""), comment)
        (folder / f"{name}.sha256.minisig2").write_bytes(signature_pq)
    tag = f"v{version}"
    release = {
        "tag_name": tag,
        "html_url": f"https://github.com/Jstar269/nakagawa-recomp/releases/tag/{tag}",
        "draft": False,
        # A full release, as an Early Release is published: a pre-release is a Nightly,
        # which the player never offers (decision on #5102).
        "prerelease": False,
        "published_at": "2026-11-04T12:00:00Z",
        "body": "Second preview. Faster builds.",
        "assets": [
            {"name": name, "size": len(data), "state": "uploaded",
             **({"digest": "sha256:" + "0" * 64} if digest_conflict else {}),
             "browser_download_url": f"{UPDATE_DOWNLOAD_PREFIX}{tag}/{name}"},
            {"name": f"{name}.sha256", "size": 105, "state": "uploaded",
             "browser_download_url": f"{UPDATE_DOWNLOAD_PREFIX}{tag}/{name}.sha256"},
        ],
    }
    if signed:
        release["assets"].append(  # type: ignore[union-attr]
            {"name": f"{name}.sha256.minisig", "size": len(signature), "state": "uploaded",
             "browser_download_url": f"{UPDATE_DOWNLOAD_PREFIX}{tag}/{name}.sha256.minisig"})
    if signed_pq:
        release["assets"].append(  # type: ignore[union-attr]
            {"name": f"{name}.sha256.minisig2", "size": len(signature_pq), "state": "uploaded",
             "browser_download_url": f"{UPDATE_DOWNLOAD_PREFIX}{tag}/{name}.sha256.minisig2"})
    # One release, not a list: what "releases/latest" answers with.
    (folder / "releases.json").write_text(json.dumps(release), encoding="utf-8")


def update_report(stdout: str) -> tuple[list[dict[str, str]], list[str]]:
    """The update steps the player settled on, and the URLs it asked for. A step
    in progress (checking, downloading, installing) and the quiet return to idle
    after a failed check at start are seen only when a frame falls inside them,
    so they are left out. zip= and install= are paths, which may hold spaces: each
    runs to the next field, the last one to the end of the line (#4583)."""
    steps = []
    requests = []
    for line in stdout.splitlines():
        if line.startswith("[PLAYER_UI_TEST] update="):
            head, _, install = line.rpartition(" install=")
            head, _, zip_path = head.partition(" zip=")
            step = dict(re.findall(r"([a-z_]+)=(\S+)", head))
            step["zip"] = zip_path
            step["install"] = install
            if step["update"] not in ("checking", "downloading", "installing", "idle"):
                steps.append(step)
        elif line.startswith("[PLAYER_UI_TEST] update_request="):
            requests.append(line.split("=", 1)[1])
    return steps, requests


@contextmanager
def hold_test_stick_lock(path: Path) -> Iterator[None]:
    """Hold the same OS lock the player uses, on its synthetic root."""
    with path.open("r+b") as lock:
        if os.name == "nt":
            import msvcrt

            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl

            fcntl.flock(lock.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
        yield


class UpdateReportTests(unittest.TestCase):
    def test_path_fields_keep_their_spaces(self) -> None:
        """#4583 review: in a checkout whose path holds a space, update_report kept only the
        part of zip= and install= before it, and the update tests compared that part.
        Failing-before: both fields ended at the first space."""
        line = ("[PLAYER_UI_TEST] update=installed error=none notice=0 newest=v9.9.9 "
                r"zip=C:\r2 spaces\dl\nakagawa-recomp.zip "
                r"install=C:\r2 spaces\nakagawa-recomp-9.9.9-windows-x64")
        steps, requests = update_report(line + "\n[PLAYER_UI_TEST] update_request=x\n")
        self.assertEqual(requests, ["x"])
        self.assertEqual(steps, [{"update": "installed", "error": "none", "notice": "0",
                                  "newest": "v9.9.9",
                                  "zip": r"C:\r2 spaces\dl\nakagawa-recomp.zip",
                                  "install": r"C:\r2 spaces\nakagawa-recomp-9.9.9-windows-x64"}])


class NativePlayerUiTests(unittest.TestCase):
    # The executable runs from a sandbox folder under build/, where none of the folders
    # beside it holds tools/nk_cli.py, and the working folder is never searched
    # (package_builder_cli_candidate_paths). A test that needs the CLI (the problem
    # report, a package rebuild) names the checkout as the install root with this.
    CLI_INSTALL_ROOT = {"NK_INSTALL_ROOT": str(ROOT)}

    def run_player(
        self,
        view: str,
        events: tuple[str, ...] = (),
        *,
        error_code: str | None = None,
        runtime_ready: bool = False,
        invalid_profile: bool = False,
        invalid_font_cache: bool = False,
        drop_invalid_iso: bool = False,
        drop_pbp_iso: bool = False,
        drop_bytes: tuple[str, bytes] | None = None,
        art_iso: str | None = None,
        stale_package: bool = False,
        incompatible_package: bool = False,
        rebuildable_package: bool = False,
        wait_background: bool = False,
        catalog_reload_count: int = 0,
        build_ready_test: bool = False,
        experimental_build_ready: bool = False,
        post_build_ready: bool = False,
        ace_ready: bool | None = None,
        downloaded_tool_payload: bool = False,
        shared_cache: dict[str, bytes] | None = None,
        shared_cache_hard_links: dict[str, str] | None = None,
        shared_cache_outside_link: str | None = None,
        data_root_present: bool = True,
        profile_refusal: bool = False,
        build_preflight: str | None = None,
        legacy_data: bool = False,
        env_extra: dict[str, str] | None = None,
        width: int = 1280,
        height: int = 720,
        timeout: float | None = None,
        library_titles: int = 0,
        library_first_title_name: str | None = None,
        library_first_disc_id: str | None = None,
        library_missing_sources: tuple[int, ...] = (),
        library_first_fields: dict[str, object] | None = None,
        dedicated_data_root: bool = False,
        settings: dict[str, object] | None = None,
        package_built_by: str | None = None,
        disc_list: str | None = None,
        enhancement_packages: dict[str, str] | None = None,
        enhancement_package_fields: dict[str, object] | None = None,
        culling_packages: dict[str, dict[str, object]] | None = None,
        screenshot_path: Path | None = None,
        cover_cache: dict[str, bytes] | None = None,
        save_backups: dict[str, tuple[str, ...]] | None = None,
        save_fixture: dict[str, bytes] | None = None,
        hold_stick_lock: bool = False,
        expect_failure: bool = False,
        runtime_root_arg: str | None = None,
        library_unwritable: bool = False,
        config_files: dict[str, str] | None = None,
        cheat_db_seed: bytes | None = None,
        shared_library_cache: bool = False,
        extra_args: tuple[str, ...] = (),
        portable_layout: str | None = None,
        move_portable_marker: bool = False,
        data_root_in_scratch: str | None = None,
    ) -> dict[str, object]:
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            # A portable copy (#1850): this player and its DLLs in <scratch>/Nakagawa/bin with
            # portable.txt beside it, and START HERE.txt in Nakagawa for the release layout
            # ("release") or not ("bare"); or all of them in <scratch>/Nakagawa itself, with
            # no bin folder ("flat"). Its data is then the data folder beside the player.
            # "copy" is the release layout without portable.txt, a copy whose data root
            # data_root_in_scratch may name.
            player_exe = PLAYER_EXE
            portable_bin = scratch / "Nakagawa" / "bin"
            if portable_layout is not None:
                if portable_layout not in ("release", "bare", "flat", "copy"):
                    raise ValueError(f"unknown portable layout {portable_layout!r}")
                if portable_layout == "flat":
                    portable_bin = portable_bin.parent
                portable_bin.mkdir(parents=True)
                player_exe = portable_bin / PLAYER_EXE.name
                shutil.copy2(PLAYER_EXE, player_exe)
                for runtime_dll in PLAYER_EXE.parent.glob("*.dll"):
                    shutil.copy2(runtime_dll, portable_bin / runtime_dll.name)
                if portable_layout != "copy":
                    (portable_bin / "portable.txt").write_bytes(b"")
                if portable_layout in ("release", "copy"):
                    (scratch / "Nakagawa" / "START HERE.txt").write_text("synthetic\n", encoding="utf-8")
            elif move_portable_marker:
                raise ValueError("Moving the portable marker needs a portable copy")
            appdata = scratch / "appdata"
            localappdata = scratch / "localappdata"
            userprofile = scratch / "profile"
            for directory in (appdata, localappdata, userprofile):
                directory.mkdir()
            legacy_root = userprofile / "Nakagawa" / "data"
            if legacy_data:
                legacy_root.mkdir(parents=True)
            # The player's data folder (LOCALAPPDATA on Windows, XDG_DATA_HOME elsewhere), with
            # a disc list the user imported (nk_disc_verify.h).
            data_folder = (localappdata / "Nakagawa" / "data" if os.name == "nt"
                           else userprofile / "data" / "Nakagawa" / "data")
            cheat_db = data_folder / "cheats" / "cheat.db"
            if invalid_font_cache:
                manifest = data_folder / "fonts" / "v2" / "manifest.json"
                manifest.parent.mkdir(parents=True)
                manifest.write_text("not a font manifest", encoding="utf-8")
            if cheat_db_seed is not None:
                cheat_db.parent.mkdir(parents=True)
                cheat_db.write_bytes(cheat_db_seed)
            if library_unwritable:
                # library.json loads (there is none) but is never written: its temporary
                # file's name is taken by a folder that is not empty (nk_library_save).
                (data_folder / "library.json.tmp").mkdir(parents=True)
                (data_folder / "library.json.tmp" / "keep").write_text("x", encoding="utf-8")
            if disc_list is not None:
                (data_folder / "verification").mkdir(parents=True, exist_ok=True)
                (data_folder / "verification" / "redump.dat").write_text(disc_list,
                                                                        encoding="utf-8")
            for disc, names in (save_backups or {}).items():
                # A title's save backups (player_app_save_backup_folder), so Saves lists a
                # Restore for each; only the names are read until one is restored.
                backups = data_folder / "titles" / disc / "save-backups"
                backups.mkdir(parents=True, exist_ok=True)
                for name in names:
                    (backups / name).write_bytes(b"")
            if cover_cache is not None:
                (data_folder / "cache" / "cover-art").mkdir(parents=True, exist_ok=True)
                for cache_name, cache_bytes in cover_cache.items():
                    (data_folder / "cache" / "cover-art" / cache_name).write_bytes(cache_bytes)
            profile = scratch / "controller-profile.json"
            if invalid_profile:
                profile.write_text("{ definitely not a valid controller profile", encoding="utf-8")
            runtime_root = scratch / "runtime"
            runtime_root.mkdir()
            for disc, title_id in (enhancement_packages or {}).items():
                # A title's own enhancement package (docs/ENHANCEMENT_CONTRACT.md section 9.4):
                # the player reads its id, target title and experimental flag, so Ace is offered for it.
                enhancements = runtime_root / "enhancements"
                enhancements.mkdir(exist_ok=True)
                (enhancements / f"{disc.lower()}-60hz.json").write_text(
                    json.dumps({"id": "fixture-60hz", "target_title_id": title_id,
                                **(enhancement_package_fields or {})}),
                    encoding="utf-8")
            for disc, package in (culling_packages or {}).items():
                # A title's culling package (contract 11.3.6), read beside its -60hz.json.
                enhancements = runtime_root / "enhancements"
                enhancements.mkdir(exist_ok=True)
                (enhancements / f"{disc.lower()}-cull.json").write_text(
                    json.dumps(package), encoding="utf-8")
            for name, contents in (shared_cache or {}).items():
                item = runtime_root / "cache" / "shared-libraries" / name
                item.parent.mkdir(parents=True, exist_ok=True)
                item.write_bytes(contents)
            shared_root = runtime_root / "cache" / "shared-libraries"
            for name, existing in (shared_cache_hard_links or {}).items():
                # A second name for a file already in the cache, as the tools download makes.
                (shared_root / name).parent.mkdir(parents=True, exist_ok=True)
                os.link(shared_root / existing, shared_root / name)
            if shared_cache_outside_link is not None:
                # A folder link to 8 KB outside the data folder: a junction on Windows,
                # which needs no privilege, else a symlink.
                outside = scratch / "outside-the-data-folder"
                outside.mkdir()
                (outside / "outside.bin").write_bytes(bytes(8192))
                link = shared_root / shared_cache_outside_link
                link.parent.mkdir(parents=True, exist_ok=True)
                if os.name == "nt":
                    # mklink takes backslashes only; an MSYS2 Python spells paths with "/".
                    subprocess.run(["cmd", "/c", "mklink", "/J", str(link).replace("/", "\\"),
                                    str(outside).replace("/", "\\")],
                                   check=True, capture_output=True)
                else:
                    link.symlink_to(outside, target_is_directory=True)
            tool_marker: Path | None = None
            if downloaded_tool_payload:
                tool_marker = runtime_root / "prerequisites" / "synthetic-tool" / "marker.txt"
                tool_marker.parent.mkdir(parents=True)
                tool_marker.write_text("synthetic downloaded tool", encoding="utf-8")
            library_marker: Path | None = None
            if shared_library_cache:
                # A compiled library the shared library cache holds (Build tools and cache).
                library_marker = runtime_root / "cache" / "shared-libraries" / "synthetic.o"
                library_marker.parent.mkdir(parents=True)
                library_marker.write_bytes(b"x")
            if profile_refusal:
                manifest_dir = runtime_root / "manifests"
                manifest_dir.mkdir()
                (manifest_dir / "retired-binding.json").write_text(
                    json.dumps({
                        "schema_version": 1,
                        "id": "retired-profile-fixture-v1",
                        "display_name": "Retired Profile Fixture",
                        "kind": "retail",
                        "disc": {
                            "id": "TEST00001",
                            "region": "NA",
                            "revision_policy": "exact-disc-id",
                        },
                        "executable": {
                            "base": 142606336,
                            "entry": 142622720,
                            "bss_metadata_source": "elf",
                            "extra_executable_spans": [],
                        },
                        "modules": [],
                        "filesystem": {
                            "data_root": "tests/fixtures/profile_zero",
                            "memory_stick_root": "savedata",
                            "device_prefixes": ["disc0:", "ms0:"],
                        },
                        "hle_profile": "generic",
                        "feature_requirements": [],
                        "verification_profile": "unverified",
                        "runtime_bindings": {
                            "schema_version": 1,
                            "vblank_frame_counter_addr": 142622720,
                        },
                    }, separators=(",", ":")) + "\n",
                    encoding="utf-8",
                )
            ready_source_iso: Path | None = None
            ready_source_has_clip = post_build_ready and not incompatible_package and art_iso == "clip"
            if build_ready_test:
                source_executable = b"synthetic input executable\n"
                ready_source_iso = scratch / "ready-source.iso"
                synthetic_art_iso(
                    ready_source_iso, source_executable=source_executable
                )
                synthetic_ready_package(
                    runtime_root, source_executable,
                    data_root_present=data_root_present,
                )
            elif experimental_build_ready:
                source_executable = b"synthetic input executable\n"
                ready_source_iso = scratch / "ready-source.iso"
                synthetic_art_iso(
                    ready_source_iso, source_executable=source_executable
                )
                synthetic_experimental_profile(runtime_root, "TEST00009", source_executable)
                synthetic_ready_package(
                    runtime_root, source_executable,
                    disc_id="TEST00009", title_id="experimental-test00009",
                )
            elif post_build_ready or incompatible_package or rebuildable_package:
                ready_source_iso = scratch / "ready-source.iso"
                if incompatible_package or rebuildable_package or ace_ready is not None:
                    source_executable = build_plain_mips_elf()
                    create_test_iso_with_executables(
                        ready_source_iso, source_executable, disc_id="TEST00006",
                        title="Synthetic Rebuild" if rebuildable_package
                        else "Synthetic Incompatible Package" if incompatible_package
                        else "Synthetic Package",
                    )
                else:
                    source_executable = b"synthetic input executable\n"
                    synthetic_art_iso(
                        ready_source_iso, source_executable=source_executable,
                        clip=synthetic_snd0_at3() if ready_source_has_clip else None,
                    )
                if incompatible_package:
                    synthetic_ready_package(
                        runtime_root, source_executable,
                        disc_id="TEST00006", title_id="experimental-test00006",
                        data_root_present=data_root_present,
                    )
                else:
                    synthetic_ready_package(
                        runtime_root, source_executable,
                        data_root_present=data_root_present,
                        built_by=package_built_by,
                    )
                if ace_ready:
                    synthetic_ready_package(runtime_root, source_executable, ace=True)
            catalog_overlay: Path | None = None
            if catalog_reload_count:
                catalog_overlay = scratch / "catalog-overlay.json"
                catalog_overlay.write_text(
                    json.dumps(
                        {
                            "schema_version": 1,
                            "id": "synthetic-ui-catalog-reload-v1",
                            "display_name": "Synthetic UI catalog reload fixture",
                            "kind": "retail",
                            "disc": {
                                "id": "TEST00999",
                                "region": "NA",
                                "revision_policy": "exact-disc-id",
                            },
                            "executable": {
                                "base": 142606336,
                                "entry": 142606336,
                                "bss_metadata_source": "elf",
                                "extra_executable_spans": [],
                            },
                            "modules": [],
                            "filesystem": {
                                "data_root": "data",
                                "memory_stick_root": "ms",
                                "device_prefixes": ["host0:"],
                            },
                            "hle_profile": "standard",
                            "feature_requirements": ["allegrex"],
                            "verification_profile": "smoke",
                        },
                        separators=(",", ":"),
                    ),
                    encoding="utf-8",
                )
            ui_iso_path: Path | None = None
            if build_preflight is not None:
                if build_preflight == "encrypted":
                    executable = build_psp_container()
                elif build_preflight == "missing-manifest":
                    executable = build_plain_mips_elf()
                else:
                    raise ValueError(f"unknown build preflight fixture: {build_preflight}")
                ui_iso_path = scratch / "build-preflight.iso"
                create_test_iso_with_executables(
                    ui_iso_path, executable, disc_id="TEST00009",
                    title="Synthetic Build Preflight",
                )
                if build_preflight == "encrypted":
                    synthetic_experimental_profile(runtime_root, "TEST00009", None)
            if art_iso is not None and not ready_source_has_clip:
                if art_iso not in ("available", "unavailable", "icon-only", "clip"):
                    raise ValueError(f"unknown synthetic ISO mode: {art_iso}")
                ui_iso_path = scratch / "source-owned-synthetic.iso"
                synthetic_art_iso(ui_iso_path, include_picture=art_iso != "icon-only",
                                  clip=synthetic_snd0_at3() if art_iso == "clip" else None)
                if art_iso == "unavailable":
                    ui_iso_path.rename(scratch / "source-owned-synthetic.iso.offline")
            if ready_source_iso is not None:
                ui_iso_path = ready_source_iso
            if library_titles:
                # Where this run's player reads its library (LOCALAPPDATA on Windows,
                # XDG_DATA_HOME elsewhere; both point into the scratch folder below).
                write_large_library(
                    scratch,
                    localappdata / "Nakagawa" / "data" if os.name == "nt"
                    else userprofile / "data" / "Nakagawa" / "data",
                    library_titles,
                    library_first_title_name,
                    library_first_disc_id,
                    library_missing_sources,
                    library_first_fields,
                )
            if settings is not None:
                # A settings.json saved before this run, where the player reads it.
                config = (localappdata / "Nakagawa" / "config" if os.name == "nt"
                          else userprofile / "data" / "Nakagawa" / "config")
                config.mkdir(parents=True, exist_ok=True)
                (config / "settings.json").write_text(
                    json.dumps({"schema_version": 2, **settings}), encoding="utf-8")
            if config_files:
                # Other files in the player's settings folder (the report tool lists every
                # *.json there), written beside settings.json.
                config = (localappdata / "Nakagawa" / "config" if os.name == "nt"
                          else userprofile / "data" / "Nakagawa" / "config")
                config.mkdir(parents=True, exist_ok=True)
                for name, text in config_files.items():
                    (config / name).write_text(text, encoding="utf-8")
            if stale_package:
                synthetic_stale_package(runtime_root)
            if incompatible_package:
                break_package_manifest(runtime_root)

            env = os.environ.copy()
            env.update(
                {
                    "SDL_VIDEODRIVER": "dummy",
                    "SDL_RENDER_DRIVER": "software",
                    "APPDATA": str(appdata),
                    "LOCALAPPDATA": str(localappdata),
                    "USERPROFILE": str(userprofile),
                    "HOME": str(userprofile),
                    "XDG_CONFIG_HOME": str(userprofile / "config"),
                    "XDG_DATA_HOME": str(userprofile / "data"),
                    "XDG_CACHE_HOME": str(userprofile / "cache"),
                    "NK_INPUT_PROFILE": str(profile),
                }
            )
            # No install root unless the test names one (env_extra, CLI_INSTALL_ROOT): a
            # player that finds tools/nk_cli.py starts its CLI-backed startup work, which a
            # test of something else must not wait on.
            env.pop("NK_INSTALL_ROOT", None)
            if env_extra:
                env.update(env_extra)
            if incompatible_package or rebuildable_package or ace_ready is not None:
                env["NK_UI_TEST_BIND_EBOOT"] = "1"
            if build_ready_test:
                view = "build-ready"
            elif experimental_build_ready:
                view = "build-ready-experimental"
            args = [str(player_exe), f"--view={view}"]
            event_script = list(events)
            if drop_invalid_iso:
                invalid_iso = scratch / "source-owned-invalid.iso"
                invalid_iso.write_bytes(b"synthetic invalid PSP disc image\n")
                event_script.insert(0, f"DROP_FILE={invalid_iso}")
            elif drop_pbp_iso:
                package_iso = scratch / "source-owned-store-package.iso"
                synthetic_pbp_package(package_iso)
                event_script.insert(0, f"DROP_FILE={package_iso}")
            elif drop_bytes is not None:
                dropped = scratch / drop_bytes[0]
                dropped.parent.mkdir(parents=True, exist_ok=True)
                dropped.write_bytes(drop_bytes[1])
                event_script.insert(0, f"DROP_FILE={dropped}")
            args.append("--ui-test-events=" + ";".join(event_script))
            screenshot = scratch / "last-frame.bmp"
            if screenshot_path is not None:
                screenshot_path.parent.mkdir(parents=True, exist_ok=True)
                screenshot = screenshot_path
            args.append(f"--ui-test-screenshot={screenshot}")
            if ui_iso_path is not None:
                args.append(f"--ui-test-iso-path={ui_iso_path}")
            if wait_background:
                args.append("--ui-test-wait-background")
            if catalog_overlay is not None:
                args.extend(
                    (
                        f"--ui-test-catalog-reload-path={catalog_overlay}",
                        f"--ui-test-catalog-reload-count={catalog_reload_count}",
                    )
                )
            args.append(f"--width={width}")
            args.append(f"--height={height}")
            if error_code:
                args.append(f"--ui-test-error-code={error_code}")

            if runtime_ready:
                package = runtime_root / "build" / "display-smoke-v1"
                package.mkdir(parents=True)
                # The launcher resolves a developer package by path existence;
                # these empty files are synthetic sentinels, never executed.
                (package / "display-smoke-v1.exe").write_bytes(b"")
                (package / "display-smoke-v1").write_bytes(b"")
                (package / "display-smoke-v1_image.bin").write_bytes(b"")
                (runtime_root / "tests" / "fixtures" / "display_smoke").mkdir(parents=True, exist_ok=True)
            # runtime_root_arg stands in for a runtime root the run names but never creates.
            args.append(f"--runtime-root={runtime_root_arg or runtime_root}")
            dedicated = scratch / "dedicated-data-root"
            if dedicated_data_root:
                args.append(f"--user-data-root={dedicated}")
            if data_root_in_scratch is not None:
                # Joined as text, so a trailing separator reaches the player (Path drops it).
                args.append(f"--user-data-root={scratch}{os.sep}{data_root_in_scratch}")
            saves = dedicated / "saves"
            if save_fixture is not None:
                if not dedicated_data_root:
                    raise ValueError("A save fixture needs an explicit synthetic data root")
                for name, data in save_fixture.items():
                    path = saves / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(data)

            # Arguments a shortcut, "Open with" or a dragged file put on the command line.
            args.extend(extra_args)
            effective_timeout = compute_effective_timeout(event_script, timeout)

            started = time.perf_counter()
            # The player keeps the data root it started with: once the update's download has
            # begun (its downloads folder exists), portable.txt is moved aside, as a player
            # might while the launcher is open (#4583).
            marker_moved = threading.Event()
            marker_stop = threading.Event()

            def move_marker_once_downloading() -> None:
                downloads = portable_bin / "data" / "downloads"
                while not marker_stop.is_set():
                    if downloads.is_dir():
                        (portable_bin / "portable.txt").rename(portable_bin / "portable.txt.moved")
                        marker_moved.set()
                        return
                    marker_stop.wait(0.01)

            mover = threading.Thread(target=move_marker_once_downloading, daemon=True) \
                if move_portable_marker else None
            if mover is not None:
                mover.start()
            try:
                with hold_test_stick_lock(saves / ".nakagawa-stick.lock") if hold_stick_lock else nullcontext():
                    completed = run_scripted_player(args, cwd=ROOT, env=env,
                                                    stall_timeout=effective_timeout)
            finally:
                marker_stop.set()
                if mover is not None:
                    mover.join(5.0)
            wall_seconds = time.perf_counter() - started
            if os.environ.get(PLAYER_UI_ECHO_ENV) == "1":
                sys.stderr.write(completed.stdout)
            if expect_failure:
                # A script the harness must stop: only the exit code and output count.
                self.assertNotEqual(completed.returncode, 0,
                                    completed.stdout + completed.stderr)
                return {"stdout": completed.stdout, "stderr": completed.stderr,
                        "returncode": completed.returncode}
            if completed.returncode != 0:
                self.fail(
                    f"player returned {completed.returncode}\n"
                    f"stdout:\n{completed.stdout}\nstderr:\n{completed.stderr}"
                )
            frames = parse_frames(completed.stdout)
            screenshot_line = next(
                (line for line in completed.stdout.splitlines() if line.startswith("[PLAYER_UI_TEST] screenshot=")),
                "",
            )
            self.assertIn("screenshot=PASS", screenshot_line, completed.stdout)
            self.assertGreaterEqual(len(frames), 2, completed.stdout)
            self.assertTrue(all(int(frame["pixels"], 16) != 0 for frame in frames))
            self.assertTrue(screenshot.is_file())
            bmp = read_bmp(screenshot)
            self.assertEqual((bmp[0], bmp[1]), (width, height))
            persisted_settings = None
            persisted_settings_json = None
            for settings_path in scratch.rglob("settings.json"):
                try:
                    candidate = json.loads(settings_path.read_text(encoding="utf-8"))
                except (OSError, json.JSONDecodeError):
                    continue
                if isinstance(candidate, dict) and "fps_cap" in candidate:
                    persisted_settings = candidate
                    persisted_settings_json = settings_path.read_bytes()
                    break

            library_file = data_folder / "library.json"
            persisted_library = (json.loads(library_file.read_text(encoding="utf-8"))
                                 if library_file.is_file() else None)

            def files_under(folder: Path) -> list[str]:
                return sorted(path.relative_to(folder).as_posix()
                              for path in folder.rglob("*") if path.is_file())

            def default_profile_files() -> list[str]:
                # Every file in a Nakagawa folder of the default profile, on either platform:
                # %APPDATA% and %LOCALAPPDATA% on Windows; on POSIX $XDG_CONFIG_HOME,
                # $XDG_DATA_HOME and $XDG_CACHE_HOME (all under the profile here) and the
                # $HOME fallbacks such as ~/.local/state, whose folders are named Nakagawa,
                # nakagawa-recomp or NakagawaRecomp (src/core/nk_platform_*.c). Another
                # program's cache in the profile is not the player's.
                return sorted(
                    f"{root.name}/{path.relative_to(root).as_posix()}"
                    for root in (appdata, localappdata, userprofile)
                    for path in root.rglob("*")
                    if path.is_file() and any(part.casefold().startswith("nakagawa")
                                              for part in path.relative_to(root).parts)
                )
            return {
                "frames": frames,
                "bmp": bmp,
                "scratch": str(scratch),
                "portable_marker_moved": marker_moved.is_set(),
                "profile_exists": profile.is_file(),
                "profile_text": profile.read_text(encoding="utf-8") if profile.is_file() else "",
                "stdout": completed.stdout,
                "wall_seconds": wall_seconds,
                "stderr": completed.stderr,
                "legacy_root": legacy_root,
                "legacy_root_exists": legacy_root.is_dir(),
                "settings": persisted_settings,
                "settings_json": persisted_settings_json,
                "library": persisted_library,
                "default_profile_files": default_profile_files(),
                "data_folder_files": files_under(data_folder),
                "cheat_db_bytes": cheat_db.read_bytes() if cheat_db.is_file() else None,
                "dedicated_files": files_under(dedicated),
                "save_fixture": ({name: (saves / name).read_bytes() for name in files_under(saves)}
                                 if save_fixture is not None else None),
                "downloaded_tool_marker_exists": (
                    tool_marker.is_file() if tool_marker is not None else None
                ),
                "shared_library_cache_exists": (
                    library_marker.is_file() if library_marker is not None else None
                ),
            }

    def test_compute_effective_timeout(self) -> None:
        """Effective timeout scales with scripted wait events and respects explicit bounds."""
        self.assertEqual(compute_effective_timeout([], explicit_timeout=12.5), 12.5)
        self.assertEqual(
            compute_effective_timeout([]),
            DEFAULT_BASE_TIMEOUT_SECONDS + TIMEOUT_BUFFER_SECONDS,
        )
        events = [
            "WAIT_MS=2500",
            "WAIT_VIEW=ready_library,10000",
            "WAIT_PACKAGE_STATUS=INCOMPATIBLE,3000",
            "WAIT_VIEW=error,5000",
            "WAIT_OUTDATED_SCAN=7000",
            "QUIT",
        ]
        expected = (DEFAULT_BASE_TIMEOUT_SECONDS + 2.5 + 10.0 + 3.0 + 5.0 + 7.0 +
                    TIMEOUT_BUFFER_SECONDS)
        self.assertEqual(compute_effective_timeout(events), expected)

    @unittest.skipUnless(sys.platform == "win32", "legacy %USERPROFILE%\\Nakagawa\\data migration warning is Windows-only")
    def test_legacy_data_root_is_reported_once_without_moving_it(self) -> None:
        run = self.run_player("empty", legacy_data=True)
        stderr = run["stderr"]
        legacy_root = run["legacy_root"]
        assert isinstance(stderr, str)
        assert isinstance(legacy_root, Path)
        expected_old_path = str(legacy_root.parent.parent) + "\\Nakagawa\\data"
        marker = f'LEGACY_DATA_DIR_FOUND: old_path="{expected_old_path}"'
        self.assertEqual(stderr.count(marker), 1, stderr)
        self.assertTrue(run["legacy_root_exists"])

    @unittest.skipUnless(sys.platform == "win32", "player-output.txt is the Windows GUI player's console stand-in")
    def test_player_output_file_holds_the_output_of_a_console_less_launch(self) -> None:
        """A double-click start has no console and no standard handles, so the player writes
        its output to logs/player-output.txt. Started like that (no console to attach to, null
        standard handles), the file must hold what the player printed."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            env = os.environ.copy()
            for name in ("APPDATA", "LOCALAPPDATA", "USERPROFILE"):
                folder = scratch / name.lower()
                folder.mkdir()
                env[name] = str(folder)
            env["SDL_VIDEODRIVER"] = "dummy"
            env["SDL_AUDIO_DRIVER"] = "dummy"
            # The launcher runs detached, so there is no parent console the player could
            # attach to, and it starts the player detached with null standard handles: what
            # Explorer gives the GUI-subsystem player (the test build is console-subsystem).
            completed = subprocess.run(
                [sys.executable, "-I", "-c", CONSOLE_LESS_LAUNCHER, str(PLAYER_EXE), "--help"],
                cwd=scratch,
                env=env,
                creationflags=subprocess.DETACHED_PROCESS,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=90,
                check=False,
            )
            self.assertNotEqual(completed.returncode, CONSOLE_LESS_HUNG,
                                "the player was still running 60 s after --help")
            self.assertEqual(completed.returncode, 0)
            outputs = list(scratch.rglob("player-output.txt"))
            self.assertEqual(len(outputs), 1, outputs)
            text = outputs[0].read_text(encoding="utf-8", errors="replace")
            self.assertIn("Usage: nakagawa_player", text)

    @unittest.skipUnless(sys.platform == "win32", "the console-less launcher is Windows-only")
    def test_console_less_launcher_ends_a_child_that_outlives_its_wait(self) -> None:
        """A child still running when the console-less launcher's wait ends is a hang: the
        launcher ends it and exits CONSOLE_LESS_HUNG. Failing-before: it ignored the wait's
        result, exited STILL_ACTIVE (259) and left the child running in the scratch folder."""
        import ctypes
        from ctypes import wintypes
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            pid_file = Path(tmp) / "child.pid"
            env = {**os.environ, CONSOLE_LESS_WAIT_ENV: "500"}
            completed = subprocess.run(
                [sys.executable, "-I", "-c", CONSOLE_LESS_LAUNCHER, sys.executable, "-I", "-c",
                 "import os, sys, time; open(sys.argv[1], 'w').write(str(os.getpid())); "
                 "time.sleep(60)", str(pid_file)],
                env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=30, check=False,
            )
            self.assertEqual(completed.returncode, CONSOLE_LESS_HUNG, completed.stderr)
            self.assertTrue(pid_file.is_file(), "the child started")
            pid = int(pid_file.read_text(encoding="utf-8"))
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            kernel32.OpenProcess.restype = wintypes.HANDLE
            kernel32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
            kernel32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
            kernel32.CloseHandle.argtypes = [wintypes.HANDLE]
            handle = kernel32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
            if handle:
                code = wintypes.DWORD()
                kernel32.GetExitCodeProcess(handle, ctypes.byref(code))
                kernel32.CloseHandle(handle)
                self.assertNotEqual(code.value, 259, "the hung child is still running")

    def test_empty_library_wizard_picker_and_font_confirmation(self) -> None:
        run = self.run_player("empty", ("KEY_RETURN", "KEY_RETURN", "KEY_RETURN", "KEY_RETURN"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "library")
        self.assertEqual(frames[1]["view"], "wizard")
        self.assertEqual(frames[1]["wizard_step"], "welcome")
        self.assertEqual(frames[2]["wizard_step"], "online_options")
        self.assertEqual(frames[3]["wizard_step"], "select_game")
        self.assertEqual(frames[4]["picker"], "1")
        self.assertNotEqual(frames[0]["pixels"], frames[1]["pixels"])

        fonts = self.run_player("wizard4", ("KEY_RETURN",))
        font_frames = fonts["frames"]
        assert isinstance(font_frames, list)
        self.assertEqual(font_frames[1]["wizard_step"], "ready_launch")
        self.assertEqual(font_frames[1]["font_confirmed"], "1")

    def test_wizard_ready_step_buttons_report_a_title_not_saved(self) -> None:
        """Audit 2026-11-17 (F-e7f8730a): the Ready step's Play / Save to library and Go to
        library buttons ignored player_app_add_game's result, then showed the library or
        closed the wizard, so a title library.json did not take vanished with no card.

        Failing before: both buttons ended on the library. Now each raises the
        LIBRARY_WRITE_FAILED card; with a library that can be written, both still end on
        the library."""
        presses = {
            "Save to library": ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100"),
            "Go to library": ("WAIT_MS=100", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100"),
        }
        for button, events in presses.items():
            with self.subTest(button=button, library="not writable"):
                run = self.next_ui_run("wizard5", events, library_unwritable=True)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["wizard_step"], "ready_launch")
                self.assertEqual(frames[-1]["view"], "error", run["stdout"])
                self.assertEqual(frames[-1]["error"], "LIBRARY_WRITE_FAILED")
            with self.subTest(button=button, library="writable"):
                run = self.next_ui_run("wizard5", events)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[-1]["view"], "library", run["stdout"])
                self.assertNotIn("LIBRARY_WRITE_FAILED", [frame["error"] for frame in frames])

    def test_developer_log_panel_needs_developer_mode(self) -> None:
        panel = self.run_player("developer-log", ("KEY_F12",))
        frames = panel["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "developer_log")
        self.assertNotEqual(frames[0]["dev_log_lines"], "0")
        self.assertEqual(frames[1]["view"], "library", "F12 closes the panel")
        closed = self.run_player("developer-log", ("KEY_ESCAPE",))
        frames = closed["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[1]["view"], "library", "Esc closes the panel")
        off = self.run_player("library", ("KEY_F12",))
        frames = off["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "library",
                         "without developer mode F12 does nothing")

    def test_online_settings_open_from_settings_and_back(self) -> None:
        run = self.run_player("online-settings", ("KEY_ESCAPE",))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "online_settings")
        self.assertEqual(frames[1]["view"], "settings")

    def test_online_settings_focuses_developer_mode(self) -> None:
        """Audit F-b88babaa: the page opens on Developer mode, the first row it draws
        (0x4515), and an Enter on the page's first frame toggles it.
        Failing-before: the page asked for the Online mode switch, which it does not
        draw, so that Enter reached no control and developer mode stayed off."""
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS +
            ("KEY_LEFT", "KEY_RETURN", "KEY_RETURN", "WAIT_MS=200"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["settings", "online_settings"])
        self.assertEqual(frames[-1]["next_focus"], self.SETTINGS_FOCUS["developer"])
        self.assertEqual(frames[-1]["developer_mode"], "1",
                         "the Enter on the page's first frame reached Developer mode")

    @unittest.skipUnless(sys.platform == "win32",
                         "Discord status needs local pipes, which only Windows has here")
    def test_online_settings_discord_status_switch_is_on_the_page_and_works(self) -> None:
        """#4896: with the project's Discord application ID set, a Windows build shows the
        Discord status switch on Settings > Online and developer. It is off by default, a
        click turns it on and a second click turns it off, and the setting is saved each time.
        No game runs, so nothing is shown and no pipe is opened. Failing-before: the page's
        model took the switch's two fields only on the Updates page, so the page never drew
        the row and a stored On had no way to be turned off."""
        discord = int(self.SETTINGS_DISCORD)

        def click() -> tuple[str, ...]:
            return ("WAIT_LAID_OUT=5000", f"MOUSE_ON={discord}", "WAIT_MS=60", "MOUSE_DOWN",
                    "WAIT_MS=60", "MOUSE_UP", "WAIT_MS=400")

        untouched = self.next_ui_run("online-settings", ("WAIT_LAID_OUT=5000", "WAIT_MS=100"))
        before = untouched["settings"]
        if isinstance(before, dict):
            self.assertIsNot(before.get("discord_presence"), True, "Discord status is off by default")
        turned_on = self.next_ui_run("online-settings", click())
        saved_on = turned_on["settings"]
        assert isinstance(saved_on, dict)
        self.assertIs(saved_on.get("discord_presence"), True, "a click on the switch turns it on")
        turned_off = self.next_ui_run("online-settings", click(),
                                      settings={"discord_presence": True})
        saved_off = turned_off["settings"]
        assert isinstance(saved_off, dict)
        self.assertIs(saved_off.get("discord_presence"), False,
                      "a click on the switch turns a stored On off")

    def test_build_cache_page_leads_to_tool_removal_and_back(self) -> None:
        """#1306: Settings > Build tools and cache holds the shared-library switch, the
        clear button and tool removal; cancelling a removal returns to the page."""
        # Build speed sits between the switch and the clear button, one more Tab before
        # Remove build tools.
        run = self.run_player(
            "build-cache",
            ("KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_RETURN", "KEY_ESCAPE", "KEY_ESCAPE"),
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        views = [frame["view"] for frame in frames]
        visited = [view for i, view in enumerate(views) if i == 0 or views[i - 1] != view]
        self.assertEqual(
            visited, ["build_cache", "confirm_remove_tools", "build_cache", "settings"], views
        )

    @staticmethod
    def cache_page_notices(run: dict[str, object]) -> list[str]:
        """The notice Build tools and cache showed each time it changed, in order."""
        prefix = "[PLAYER_UI_TEST] next_ui_cover_cache size="
        # The line also carries the measured sizes (|shared=, |tools=); a size settling prints
        # the same notice again, which is not a change of notice.
        notices: list[str] = []
        for line in str(run["stdout"]).splitlines():
            if line.startswith(prefix):
                notice = line.split("|notice=", 1)[1].split("|shared=", 1)[0]
                if not notices or notices[-1] != notice:
                    notices.append(notice)
        return notices

    def test_build_cache_notices_are_said_once_and_warnings_show_on_settings(self) -> None:
        """#4762 and #4763: Remove build tools says so on the page it returns to; Clear shared
        library cache's notice goes when the player leaves the page; a settings-file warning
        shows on Settings, and on this page after the result (#4560: a newer Nakagawa's file
        too)."""
        reopen = ("KEY_ESCAPE", "WAIT_VIEW=settings,5000", "KEY_RETURN",
                  "WAIT_VIEW=build_cache,5000", "WAIT_LAID_OUT=5000", "WAIT_MS=200")
        # Share libraries, Build speed, Clear: two Tabs, Return. Opened from Settings.
        to_page = ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS + (
            "KEY_RIGHT", "KEY_RETURN", "WAIT_VIEW=build_cache,5000", "WAIT_LAID_OUT=5000")
        cleared = self.next_ui_run(
            "settings", to_page + ("KEY_TAB", "KEY_TAB", "KEY_RETURN", "WAIT_MS=200") + reopen)
        notices = self.cache_page_notices(cleared)
        self.assertEqual(
            notices[-2:],
            ["Shared library cache cleared. The next build compiles its libraries again.", ""],
            notices)

        removed = self.next_ui_run(
            "settings",
            to_page + ("KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_RETURN",
                       "WAIT_VIEW=confirm_remove_tools,5000", "WAIT_LAID_OUT=5000",
                       "KEY_RIGHT", "KEY_RETURN", "WAIT_VIEW=build_cache,5000", "WAIT_MS=200")
            + reopen,
            downloaded_tool_payload=True,
        )
        self.assertFalse(removed["downloaded_tool_marker_exists"])
        notices = self.cache_page_notices(removed)
        self.assertEqual(
            notices[-2:],
            ["Build tools removed. The next build asks before downloading them again.", ""],
            notices)

        # A warning about the settings file is on Settings, and after a result on this page:
        # one the player restored defaults for, and (#4560) one a newer Nakagawa's file gives,
        # which Clear once overwrote for the rest of the session.
        header = (ROOT / "src" / "player" / "player_state.h").read_text(encoding="utf-8")
        found = re.search(r"#define\s+NK_PLAYER_SETTINGS_SCHEMA_VERSION\s+(\d+)", header)
        self.assertIsNotNone(found, "player_state.h no longer defines NK_PLAYER_SETTINGS_SCHEMA_VERSION")
        assert found is not None
        newer = int(found[1]) + 1
        cases = (
            ({"schema_version": 0}, "Unsupported settings schema version; defaults restored."),
            ({"schema_version": newer, "fps_cap": 30},
             f"Settings are from a newer Nakagawa (format {newer}); they are kept as they are, "
             "and changes here are not saved."),
        )
        for settings, warning in cases:
            with self.subTest(schema_version=settings["schema_version"]):
                warned = self.next_ui_run(
                    "settings",
                    ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS
                    + ("KEY_RIGHT", "KEY_RETURN", "WAIT_VIEW=build_cache,5000",
                       "WAIT_LAID_OUT=5000", "KEY_TAB", "KEY_TAB", "KEY_RETURN", "WAIT_MS=200"),
                    settings=settings,
                )
                self.assertIn(f"[PLAYER_UI_TEST] next_ui_settings_notice {warning}",
                              str(warned["stdout"]))
                notices = self.cache_page_notices(warned)
                self.assertEqual(notices[0], warning, notices)
                self.assertEqual(
                    notices[-1],
                    "Shared library cache cleared. The next build compiles its libraries again. "
                    + warning,
                    notices)
        # The newer file itself is still there as it was when the session ends.
        self.assertIsInstance(warned["settings_json"], bytes, warned["stdout"])
        assert isinstance(warned["settings_json"], bytes)
        self.assertEqual(json.loads(warned["settings_json"])["schema_version"], newer)

    def test_next_ui_library_card_shows_the_disc_icon_once_read(self) -> None:
        """The next UI reads ICON0.PNG from the disc in the background and shows
        it on the card; a disc that cannot be read keeps the placeholder."""
        shown = self.run_player("ready", ("WAIT_MS=1500",), art_iso="available")
        missing = self.run_player("ready", ("WAIT_MS=1500",), art_iso="unavailable")
        self.assert_next_ui_active(shown["stdout"])
        self.assertIn("[PLAYER_UI_TEST] next_ui_disc_icon index=0 width=1 height=1", shown["stdout"],
                      "the disc's 1 x 1 ICON0.PNG is decoded and shown on its card")
        self.assertNotIn("next_ui_disc_icon", missing["stdout"],
                         "an unreadable disc keeps the placeholder")

    def game_music_by_route(self, run: dict[str, object]) -> list[tuple[str, str]]:
        """Each frame's (next_route, game_music state): route 1 is the library, 2 a game's page."""
        frames = run["frames"]
        assert isinstance(frames, list)
        return [(frame["next_route"], frame["game_music"]) for frame in frames]

    def test_next_ui_game_page_plays_its_own_startup_clip(self) -> None:
        """A game's own startup clip on its page (PSP_GAME/SND0.AT3, player_ui_snd0.h): the
        library list stays silent; opening the game's page reads the synthetic clip from the
        synthetic disc image, decodes it with the ATRAC3+ decoder and plays it, on SDL's dummy
        audio device (never a speaker); going back to the library fades it out and lets go. A
        disc without a clip stays silent with no message, and with the setting off nothing is
        read."""
        audio = {"SDL_AUDIO_DRIVER": "dummy"}
        steps = ("FOCUS_GAINED", "WAIT_MS=1500", "KEY_RETURN", "WAIT_MS=2000", "KEY_ESCAPE",
                 "WAIT_MS=1500")
        played = self.run_player("ready", steps, art_iso="clip", env_extra=audio)
        self.assert_next_ui_active(str(played["stdout"]))
        frames = self.game_music_by_route(played)
        routes = [route for route, _ in frames]
        self.assertIn("2", routes, f"Enter opens the game's page: {routes}")
        page = routes.index("2")
        listed = {state for route, state in frames[:page]}
        self.assertLessEqual(listed, {"off", "idle"},
                             f"the library list, its card focused, stays silent: {listed}")
        on_page = [state for route, state in frames if route == "2"]
        self.assertIn("playing", on_page, f"the game's page plays its clip: {on_page}")
        back = len(routes) - 1 - routes[::-1].index("2")
        after = [state for route, state in frames[back + 1:] if route == "1"]
        self.assertTrue(after, f"Escape goes back to the library: {routes}")
        self.assertIn("fading_out", after, f"Escape starts a fade in the library: {after}")
        self.assertEqual(after[-1], "idle", f"the fade releases the clip: {after}")
        fade = after.index("fading_out")
        self.assertLess(fade, after.index("idle"), after)
        self.assertNotIn("GAME_MUSIC_", str(played["stdout"]) + str(played["stderr"]))

        silent = self.run_player("ready", steps, art_iso="available", env_extra=audio)
        seen = {state for _, state in self.game_music_by_route(silent)}
        self.assertIn("no_clip", seen, "a disc without SND0.AT3 is looked at on its page")
        self.assertFalse(seen & {"playing", "damaged"}, seen)
        self.assertNotIn("GAME_MUSIC_", str(silent["stdout"]) + str(silent["stderr"]),
                         "a disc without a clip is not an error")

        off = self.run_player("ready", steps, art_iso="clip",
                              settings={"launcher_game_music": False}, env_extra=audio)
        self.assertEqual({state for _, state in self.game_music_by_route(off)}, {"off"},
                         "with the setting off the clip is never read")

    def test_next_ui_play_releases_game_page_clip_before_launch(self) -> None:
        """Play fades the synthetic disc clip and releases audio before launch."""
        # Give the dummy device time to pull audio so Play fades from nonzero gain.
        run = self.run_player(
            "ready",
            ("FOCUS_GAINED", "WAIT_MS=1500", "KEY_RETURN", "WAIT_MS=2000",
             "KEY_RETURN", "WAIT_MS=1500"),
            post_build_ready=True, art_iso="clip", wait_background=True,
            env_extra={"SDL_AUDIO_DRIVER": "dummy"},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        frames = self.game_music_by_route(run)
        page_states = [state for route, state in frames if route == "2"]
        self.assertIn("playing", page_states,
                      f"the ready disc must play SND0.AT3 before Play: {page_states}")

        lines = stdout.splitlines()
        workers = [line for line in lines if line.startswith(LAUNCH_WORKER_START)]
        self.assertEqual(workers, [LAUNCH_WORKER_START + "launcher_audio=closed "
                                   "music=off decoder=idle sounds=closed"], stdout)
        worker_at = lines.index(workers[0])
        before_worker = parse_frames("\n".join(lines[:worker_at]))
        states = [(frame["next_route"], frame["game_music"]) for frame in before_worker]
        self.assertIn(("2", "playing"), states, states)
        self.assertIn(("2", "fading_out"), states, states)
        self.assertLess(states.index(("2", "playing")), states.index(("2", "fading_out")), states)
        after_worker = parse_frames("\n".join(lines[worker_at + 1:]))
        self.assertTrue(after_worker, "the launcher draws after the worker starts")
        self.assertEqual(after_worker[0]["game_music"], "stopped",
                         "the first frame at worker start must show the SND0 clip released")
        self.assertEqual(frames[-1][1], "idle", frames[-10:])

    def test_next_ui_wait_wakes_each_frame_while_disc_art_is_read(self) -> None:
        """Audit 2026-11-17 (F-8100ccc0): the launcher loop's wait (player_ui_nk_wait_ms)
        ignored the disc-art loader, so with a read waiting to start the loop slept the
        full 50 ms idle wait and a library page filled in one card per idle wake.

        Failing before: busy_ms=50. The wait is now at most PLAYER_UI_ART_POLL_MS (16 ms)
        while a read runs or waits, and the full idle wait when nothing is wanted."""
        with tempfile.TemporaryDirectory(prefix=".art-wait-", dir=ROOT) as tmp:
            probe = Path(tmp) / "never-read.iso"
            run = self.next_ui_run("library", ("WAIT_MS=50",),
                                   env_extra={"NK_UI_TEST_ART_WAIT_PROBE": str(probe)})
        match = re.search(r"\[PLAYER_UI_TEST\] art_wait idle_ms=(\d+) busy=(\d) busy_ms=(\d+)",
                          str(run["stdout"]))
        self.assertIsNotNone(match, run["stdout"])
        assert match is not None
        idle_ms, busy, busy_ms = (int(group) for group in match.groups())
        self.assertEqual(idle_ms, 50, "nothing wanted: the loop sleeps the idle wait")
        self.assertEqual(busy, 1, "the probe's read waits to start")
        self.assertLessEqual(busy_ms, 16, "a read waiting to start wakes the loop each frame")

    @staticmethod
    def backdrops(run: dict[str, object]) -> list[tuple[int, str, str]]:
        """Each frame's (ticks, backdrop game, shown) on the library."""
        frames = run["frames"]
        assert isinstance(frames, list)
        return [(int(frame["ticks_ms"]), frame["backdrop"], frame["backdrop_shown"])
                for frame in frames if frame["view"] in ("library", "ready_library")]

    def test_next_ui_art_rest_shows_the_rested_cards_picture_behind_the_library(self) -> None:
        """The 0.6 s art rest: focus resting on a game's card for 0.6 s brings its
        PIC1 in behind the library; focus that moves on sooner reads no picture, and
        moving on fades the picture out. Reduce motion leaves it out altogether."""
        motion = {"reduce_motion_choice": "off"}
        # Scripted runs cut motion unless NK_UI_TEST_MOTION keeps the settings' choice.
        keep = {"NK_UI_TEST_MOTION": "1"}
        # The waits only bound how long the picture may take to be read on a busy machine.
        rest = self.run_player("ready", ("WAIT_MS=4000",), art_iso="available",
                               settings=motion, env_extra=keep, wait_background=True)
        self.assert_next_ui_active(str(rest["stdout"]))
        frames = self.backdrops(rest)
        start = frames[0][0]
        self.assertTrue(all(game == "-1" for ticks, game, _ in frames if ticks - start < 550),
                        f"nothing behind the library before the rest: {frames[:6]}")
        self.assertIn(("0", "1"), [(game, shown) for _, game, shown in frames],
                      "after resting on the first card, its picture is behind the library")

        browse = self.run_player("ready", ("WAIT_MS=300", "KEY_RIGHT", "WAIT_MS=1500"),
                                 art_iso="available", settings=motion,
                                 env_extra=keep)
        self.assertNotIn("0", [game for _, game, _ in self.backdrops(browse)],
                         "focus that moved on before the rest brings no picture in")

        leave = self.run_player("ready", ("WAIT_MS=4000", "KEY_RIGHT", "WAIT_MS=1500"),
                                art_iso="available", settings=motion,
                                env_extra=keep)
        states = [(game, shown) for _, game, shown in self.backdrops(leave)]
        if ("0", "1") in states:
            # Once focus moves on the picture is never shown again (it fades out, which
            # test_backdrop_rests_and_fades times; a busy machine may draw no frame of
            # the fade), and it is gone at the end.
            last_shown = len(states) - 1 - states[::-1].index(("0", "1"))
            self.assertNotIn(("0", "1"), states[last_shown + 1:])
            self.assertEqual(states[-1], ("-1", "0"), "moving on takes the picture away")

        bare = self.run_player("ready", ("WAIT_MS=1500",), art_iso="icon-only",
                               settings=motion, env_extra=keep)
        bare_frames = self.backdrops(bare)
        self.assertEqual({game for _, game, _ in bare_frames}, {"-1"},
                         "a disc with no picture has nothing to show")
        self.assertLess(len(bare_frames), 100,
                        "after the rest on a disc with no picture the loop sleeps between frames")

        still = self.run_player("ready", ("WAIT_MS=1500",), art_iso="available",
                                settings={"reduce_motion_choice": "on"}, env_extra=keep)
        self.assertEqual({game for _, game, _ in self.backdrops(still)}, {"-1"},
                         "Reduce motion: no picture behind the library")

    def test_a_library_of_hundreds_of_titles_loads_pages_and_checks_what_it_shows(self) -> None:
        """A library of 300 titles: every one loads (the player held 64, and one
        more made the whole library load empty); the first card, not NEXT, has the
        first focus; while the first page shows, only its titles get a package
        check (a full check reads the disc, and every title was checked in turn);
        Page Down turns pages, focus keeps its place, and the page shown gets its
        disc icons (the art cache was filled by the first 64 titles)."""
        events = (("WAIT_MS=4000", "KEY_RIGHT", "WAIT_MS=300")
                  + ("KEY_PAGEDOWN", "WAIT_MS=100") * 9 + ("WAIT_MS=3000",))
        run = self.run_player("library", events, library_titles=300, timeout=180.0)
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        self.assert_next_ui_active(stdout)
        statuses = {int(i) for i in re.findall(r"next_ui_library_status index=(\d+)", stdout)}
        self.assertTrue(set(range(300)) <= statuses, "every saved title is in the launcher")

        first_page = stdout.split("[PLAYER_UI_TEST] wait_ms result=PASS", 1)[0]
        checked_first = {int(i) for i in re.findall(r"package_check index=(\d+)", first_page)}
        self.assertIn(0, checked_first, "the first page's titles are checked")
        self.assertLess(max(checked_first), 16,
                        "no title off the first page is checked while it shows")

        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn("1", {frame["selected"] for frame in frames},
                      "Right from the first card reaches the second card")
        selected = int(frames[-1]["selected"])
        self.assertGreaterEqual(selected, 64, "nine pages on, past the old 64-title limit")
        icons = {int(i) for i in re.findall(r"next_ui_disc_icon index=(\d+)", stdout)}
        self.assertIn(selected, icons, "the page turned to shows its disc icons")
        checked = {int(i) for i in re.findall(r"package_check index=(\d+)", stdout)}
        self.assertIn(selected, checked)
        self.assertNotIn(299, checked, "the last page was never shown, so never checked")

    def test_next_ui_backspace_and_the_mouse_back_button_go_back(self) -> None:
        """Backspace and the mouse's back button (X1) are Back, as Esc is: from
        Settings each returns to the library."""
        for events in (("WAIT_MS=100", "KEY_BACKSPACE", "WAIT_MS=100"),
                       ("WAIT_MS=100", "MOUSE_X1_DOWN", "MOUSE_X1_UP", "WAIT_MS=100")):
            with self.subTest(events=events[1]):
                run = self.next_ui_run("settings", events)
                self.assertEqual([view for view, _ in self.screens(run)],
                                 ["settings", "library"])

    def test_next_ui_touch_opens_settings_and_android_back_returns(self) -> None:
        """With touch only, the library's prompt bar has a SETTINGS button to tap (at the
        bar's right end, 1156-1248 x 670-714 at 1280 x 720; a first tap on the bar's empty
        left end makes touch the active input), and Android's back button (SDLK_AC_BACK) is
        Back: it returns to the library."""
        run = self.next_ui_run("library", ("WAIT_MS=200", "MOUSE_MOVE=100,692", "TOUCH_DOWN",
                                           "TOUCH_UP", "WAIT_MS=200", "MOUSE_MOVE=1202,692",
                                           "TOUCH_DOWN", "TOUCH_UP", "WAIT_MS=300",
                                           "KEY_AC_BACK", "WAIT_MS=200"))
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["library", "settings", "library"])

    @staticmethod
    def touch_states(run: dict[str, object]) -> list[str]:
        """Whether touch was the active input, each time it changed (1 while no focus ring
        is drawn)."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        return re.findall(r"^\[PLAYER_UI_TEST\] touch frame=\d+ active=([01])\r?$", stdout, re.M)

    def test_next_ui_a_press_the_player_answers_first_ends_touch(self) -> None:
        """#4629: after a tap, a key or pad press the player answers before the launcher sees it
        (Esc or the pad's B leaving Settings, Start in the library) ends touch, so the focus
        ring shows again. Android's back button keeps touch. Failing before: touch stayed on
        until the next arrow key."""
        tap = ("WAIT_MS=200", "MOUSE_MOVE=100,692", "TOUCH_DOWN", "TOUCH_UP", "WAIT_MS=200")
        to_settings = tap + ("MOUSE_MOVE=1202,692", "TOUCH_DOWN", "TOUCH_UP", "WAIT_MS=300")
        for press, touch in (("KEY_ESCAPE", ["0", "1", "0"]), ("PAD_EAST", ["0", "1", "0"]),
                             ("KEY_AC_BACK", ["0", "1"])):
            with self.subTest(press=press):
                run = self.next_ui_run("library", to_settings + (press, "WAIT_MS=200"))
                self.assertEqual([view for view, _ in self.screens(run)],
                                 ["library", "settings", "library"])
                self.assertEqual(self.touch_states(run), touch)
        run = self.next_ui_run("library", tap + ("PAD_START", "WAIT_MS=200"))
        self.assertEqual([view for view, _ in self.screens(run)], ["library", "settings"])
        self.assertEqual(self.touch_states(run), ["0", "1", "0"])

    def test_next_ui_letters_typed_after_a_tap_keep_touch(self) -> None:
        """#4629: the find box and the nickname editor take the letters typed into them, so a
        letter typed after a tap there keeps the touch prompts; it is no press the player
        answers itself."""
        tap = ("MOUSE_MOVE=100,692", "TOUCH_DOWN", "TOUCH_UP", "WAIT_MS=200")
        letter = ("KEY_X", "TEXT=x", "WAIT_MS=200")
        with self.subTest(editor="find box"):
            run = self.next_ui_run(
                "library", ("WAIT_MS=1000", "KEY_SLASH", "WAIT_MS=200") + tap + letter,
                library_titles=4)
            self.assertEqual(self.find_states(run), ["", "x"], "the letter reached the box")
            self.assertEqual(self.touch_states(run), ["0", "1"])
        with self.subTest(editor="nickname"):
            run = self.next_ui_run("nickname-prompt", ("WAIT_MS=300",) + tap + letter)
            self.assertEqual([text for text, _ in self.nickname_states(run)], ["", "x"],
                             "the letter reached the editor")
            self.assertEqual(self.touch_states(run), ["0", "1"])

    def test_next_ui_home_and_end_reach_the_first_and_last_game(self) -> None:
        """Home and End in a library of several pages: End focuses the last game on
        the last page, Home the first game on the first."""
        run = self.run_player(
            "library",
            ("WAIT_MS=2000", "KEY_END", "WAIT_MS=200", "KEY_HOME", "WAIT_MS=200"),
            library_titles=40, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        selected = [frame["selected"] for frame in frames]
        self.assertIn("39", selected, "End reaches the last game")
        self.assertEqual(selected[-1], "0", "Home comes back to the first game")
        self.assertLess(selected.index("39"), len(selected) - 1)

    def test_the_launcher_lets_the_display_sleep(self) -> None:
        """#3750: SDL keeps the display awake from video start; the launcher, a menu that can
        stay open for hours, gives the system its screen saver and display sleep back."""
        run = self.next_ui_run("library", ("WAIT_MS=50",))
        self.assertIn("[PLAYER_UI_TEST] display_may_sleep=1", str(run["stdout"]),
                      "the launcher keeps the display awake")

    def test_next_ui_library_follows_the_saved_sort(self) -> None:
        """The library's grid follows the saved sort: Recently added puts the last
        game added first, where the first focus lands."""
        added = self.run_player("library", ("WAIT_MS=1000",), library_titles=12,
                                settings={"library_sort": "added"}, timeout=120.0)
        self.assert_next_ui_active(added["stdout"])
        frames = added["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["selected"], "11", "the last game added is first")
        played = self.run_player("library", ("WAIT_MS=1000",), library_titles=12,
                                 timeout=120.0)
        frames = played["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["selected"], "0",
                         "with nothing played yet, Recently played keeps the library's order")

    # The library's find box (player_ui_nk.h).
    FIND = str(0x1007)
    FIND_DONE = str(0x1008)
    FIND_KEY_Q = str(0x1080 + 10)

    def test_next_ui_find_from_the_keyboard(self) -> None:
        """'/' opens the find box on DONE; typing filters the library (D is typed,
        not Details); Enter moves to the first match and opens it."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "KEY_SLASH", "WAIT_MS=100", "TEXT=title 1", "KEY_D", "TEXT=1",
             "KEY_BACKSPACE", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN",
             "WAIT_MS=200"),
            library_titles=12, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.FIND_DONE, [frame["next_focus"] for frame in frames],
                      "'/' opens the box on DONE")
        # "title 1" + "1" then Backspace is "title 1": titles 1, 10 and 11 match, 1 first.
        self.assertEqual(frames[-1]["next_route"], "2", "Enter, Enter opens a match")
        self.assertEqual(frames[-1]["selected"], "1", "the first match is Synthetic title 1")

    def test_next_ui_find_opened_on_q_then_typed_on_a_keyboard(self) -> None:
        """Audit F-4a5a7ad2: Space (the pad's west button) opens the box on the on-screen
        q. Text typed on the hardware keyboard then moves focus to DONE, so Enter moves on
        to the matches. Failing-before: focus stayed on q and Enter typed it ("title 1q")."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "KEY_SPACE", "WAIT_MS=100", "TEXT=title 1", "WAIT_MS=100",
             "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200"),
            library_titles=12, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        trail = self.focus_trail(run)
        self.assertIn(self.FIND_KEY_Q, trail, "Space opens the box on q")
        self.assertIn(self.FIND_DONE, trail[trail.index(self.FIND_KEY_Q):],
                      "typing on the keyboard moves focus to DONE")
        self.assertEqual(self.find_states(run)[-1], "title 1", "Enter types nothing")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[-1]["next_route"], frames[-1]["selected"]), ("2", "1"),
                         "Enter, Enter opens the first match")

    def test_next_ui_find_with_a_controller_and_esc_clears_it(self) -> None:
        """The pad's west button opens the box on the on-screen keyboard's Q, and the
        east button (B) clears and closes it; Esc does too, without asking to quit."""
        pad = self.run_player(
            "library", ("WAIT_MS=1000", "PAD_WEST", "WAIT_MS=100", "PAD_EAST", "WAIT_MS=100"),
            library_titles=4, timeout=120.0,
        )
        self.assert_next_ui_active(pad["stdout"])
        trail = self.focus_trail(pad)
        self.assertIn(self.FIND_KEY_Q, trail, "the pad opens the box on Q")
        self.assertEqual(trail[-1], self.FIND, "B closes it and focus returns to FIND")
        keyboard = self.run_player(
            "library", ("WAIT_MS=1000", "KEY_SLASH", "TEXT=zzz", "KEY_ESCAPE", "WAIT_MS=100"),
            library_titles=4, timeout=120.0,
        )
        self.assertNotIn("QUIT_DIALOG", keyboard["stdout"], "Esc closes the box, not the player")
        self.assertEqual(self.focus_trail(keyboard)[-1], self.FIND)

    def test_next_ui_find_page_turn_keeps_focus_on_the_last_match(self) -> None:
        """Audit F-315e7fa5: while finding, the grid is the matches alone, with no add
        card. End focuses the last match; Page Up then Page Down turns back to its page,
        and focus returns to that match. Failing-before: the last slot was taken for the
        add card, which find mode does not draw, so focus left the matches."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "KEY_SLASH", "WAIT_MS=100", "TEXT=title", "WAIT_MS=100",
             "KEY_RETURN", "WAIT_MS=100", "KEY_END", "WAIT_MS=100", "KEY_PAGEUP",
             "WAIT_MS=100", "KEY_PAGEDOWN", "WAIT_MS=200"),
            library_titles=40, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        self.assertEqual(self.find_states(run)[-1], "title", "the box stays open")
        # The trail ends: the last match (End), a match on the page before (Page Up),
        # then Page Down's focus.
        trail = self.focus_trail(run)
        self.assertGreaterEqual(len(trail), 3, trail)
        last_match, page_before = trail[-3], trail[-2]
        self.assertGreaterEqual(int(last_match), 0x10000, trail)
        self.assertGreaterEqual(int(page_before), 0x10000, trail)
        self.assertEqual(trail[-1], last_match,
                         f"Page Down returns focus to the last match, not the add card: {trail}")

    @staticmethod
    def find_states(run: dict[str, object]) -> list[str]:
        """What the find box held while it was open, frame by frame, with repeats collapsed."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        states: list[str] = []
        for text_hex in re.findall(
                r"^\[PLAYER_UI_TEST\] find_box frame=\d+ text_hex=([0-9a-f]*)\r?$", stdout, re.M):
            state = bytes.fromhex(text_hex).decode("utf-8")
            if not states or states[-1] != state:
                states.append(state)
        return states

    def test_next_ui_find_opens_only_on_the_library_itself(self) -> None:
        """#5024: "/" and Ctrl+F open the find box only on the library itself. Settings and the
        build tools download are drawn over the library route, and the box never opens behind
        them; O on a game's page opens no disc picker. Failing before: "/" on Settings opened
        the box behind the page, and what was typed next went into it."""
        for key in ("KEY_SLASH", "KEY_CTRL_F"):
            with self.subTest(view="settings", key=key):
                run = self.run_player(
                    "library", ("WAIT_MS=1000", "KEY_S", "WAIT_MS=200", key, "WAIT_MS=100",
                                "TEXT=zz", "WAIT_MS=100"),
                    library_titles=4, timeout=120.0)
                self.assert_next_ui_active(run["stdout"])
                self.assertEqual([view for view, _ in self.screens(run)][-1], "settings")
                self.assertEqual(self.find_states(run), [])
            with self.subTest(view="prereq_progress", key=key):
                run = self.run_player(
                    "library", ("WAIT_VIEW=prereq_progress,5000", "WAIT_LAID_OUT=5000",
                                key, "WAIT_MS=100"), library_titles=4, timeout=120.0,
                    env_extra={"NK_UI_TEST_TOOLS": "progress-after-library"})
                self.assert_next_ui_active(run["stdout"])
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["view"], "library")
                self.assertRegex(
                    run["stdout"], r"(?m)^\[PLAYER_UI_TEST\] library_grid frame=0 "
                    r"matches=[1-9]\d* total=[1-9]\d* shown=\S+")
                self.assertEqual({frame["view"] for frame in frames[1:]}, {"prereq_progress"})
                self.assertEqual(self.find_states(run), [])
        with self.subTest(view="title", key="KEY_O"):
            run = self.run_player("library", ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=300", "KEY_O",
                                              "WAIT_MS=100"),
                                  library_titles=4, timeout=120.0)
            frames = run["frames"]
            assert isinstance(frames, list)
            self.assertEqual(frames[-1]["next_route"], "2", "the game's page is open")
            self.assertTrue(all(frame["picker"] == "0" for frame in frames))

    def test_next_ui_find_stops_at_its_cap(self) -> None:
        """#2206: what a hardware keyboard types into the find box goes through the shared
        keyboard's cap: 40 characters typed twice (the second time into a box that holds
        text), 63 bytes kept."""
        run = self.run_player(
            "library", ("WAIT_MS=1000", "KEY_SLASH", "TEXT=" + "x" * 40, "WAIT_MS=200",
                        "TEXT=" + "x" * 40, "WAIT_MS=200"),
            library_titles=4, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        states = self.find_states(run)
        self.assertTrue(states, run["stdout"])
        self.assertEqual(states[-1], "x" * 63)

    @staticmethod
    def paste_notes(run: dict[str, object]) -> list[str]:
        """What the open box said of the last paste (#4542), each time it changed."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        return re.findall(r"^\[PLAYER_UI_TEST\] paste frame=\d+ note=(\w+)\r?$", stdout, re.M)

    def test_next_ui_find_pastes_through_its_filter_and_cap(self) -> None:
        """#4542: Ctrl+V pastes into the find box through the same filter and cap as typing.
        A line break is left out (the rest is kept: "ab;cd"), and the box says so; text past
        the 63-byte cap is cut, never in the middle of a character, and the box says so. The
        harness's clipboard stands in for the system's (CLIPBOARD_HEX). Failing before: Ctrl+V
        did nothing, and the box held only what was typed."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "KEY_SLASH", "WAIT_MS=100",
             "CLIPBOARD_HEX=" + "ab;c\nd".encode().hex(), "KEY_CTRL_V", "WAIT_MS=100",
             "KEY_BACKSPACE", "KEY_BACKSPACE", "KEY_BACKSPACE", "KEY_BACKSPACE",
             "KEY_BACKSPACE", "WAIT_MS=100",
             "CLIPBOARD_HEX=" + ("x" * 62 + "éz").encode().hex(), "KEY_CTRL_V",
             "WAIT_MS=200"),
            library_titles=4, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        states = self.find_states(run)
        self.assertEqual(states[:2], ["", "ab;cd"], "the line break is left out")
        self.assertEqual(states[-2:], ["", "x" * 62],
                         "Backspace emptied the box; the 2-byte e-acute does not fit in byte 63")
        self.assertEqual(self.paste_notes(run), ["none", "part", "none", "part"],
                         "each paste that left something out says so; typing clears it")

    def test_next_ui_find_types_with_a_controller_alone(self) -> None:
        """#2206: the find box's keys are the shared on-screen keyboard, so a controller
        alone searches: the d-pad moves, A types the focused key, X deletes, Start is Done
        (focus goes to the first match) and A opens it. Failing-before: the box had its own
        grid, X did nothing while it was open, and Start left the library for Settings."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "PAD_WEST", "WAIT_MS=100", "PAD_DPAD_UP", "PAD_SOUTH",
             "PAD_DPAD_RIGHT", "PAD_SOUTH", "WAIT_MS=100", "PAD_WEST", "WAIT_MS=100",
             "PAD_DPAD_LEFT", "PAD_SOUTH", "WAIT_MS=100", "PAD_START", "WAIT_MS=100",
             "PAD_SOUTH", "WAIT_MS=200"),
            library_titles=12, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.FIND_KEY_Q, self.focus_trail(run), "the pad opens the box on q")
        # 1, 2, X deletes the 2, 1: "11" is in Synthetic title 11 and its disc ID alone.
        self.assertEqual((frames[-1]["next_route"], frames[-1]["selected"]), ("2", "11"),
                         "Start is Done, and A opens the one match")
        self.assertEqual(self.find_states(run), ["", "1", "12", "1", "11"],
                         "the keys typed 1 and 2, X deleted the 2, and 1 was typed again")

    @staticmethod
    def find_grid_trail(run: dict[str, object]) -> list[tuple[str | None, int, int, tuple[str, ...]]]:
        """The library grid for each thing the find box held, in order: (the box's text,
        or None while it is closed; the grid's games; the library's games; the disc IDs
        the page drew). Each is the grid on the last frame of that text, so a keystroke's
        own frame, which may still draw the grid of the text before, does not count."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        finds = {int(frame): bytes.fromhex(text_hex).decode("utf-8") for frame, text_hex in
                 re.findall(r"^\[PLAYER_UI_TEST\] find_box frame=(\d+) text_hex=([0-9a-f]*)\r?$",
                            stdout, re.M)}
        grids = {int(frame): (int(matches), int(total), tuple(filter(None, shown.split(","))))
                 for frame, matches, total, shown in re.findall(
                     r"^\[PLAYER_UI_TEST\] library_grid frame=(\d+) matches=(\d+) total=(\d+)"
                     r" shown=(\S*)\r?$", stdout, re.M)}
        frames = run["frames"]
        assert isinstance(frames, list)
        trail: list[tuple[str | None, int, int, tuple[str, ...]]] = []
        grid: tuple[int, int, tuple[str, ...]] | None = None
        for frame in frames:
            number = int(frame["frame"])
            grid = grids.get(number, grid)
            if grid is None:
                continue
            text = finds.get(number)
            if trail and trail[-1][0] == text:
                trail[-1] = (text, *grid)
            else:
                trail.append((text, *grid))
        return trail

    def test_next_ui_find_filters_the_grid_with_a_controller_alone(self) -> None:
        """#2206: a controller alone searches the library by name, and the grid follows
        the box. The pad opens the box on q, the d-pad moves to e and A types it, Y types
        a space, the d-pad moves to 1 and A types it twice ("e 11"), X deletes back to an
        empty box, A types 1, and B clears and closes the box. Each step's grid is the
        games whose name or disc ID holds the text: "e 1" is in the names "Synthetic
        title 1", "10" and "11" and in no disc ID (SCAL000nn), so it shows the name
        search; the empty box and the cleared one give back the whole library."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "PAD_WEST", "WAIT_MS=100", "PAD_DPAD_RIGHT", "PAD_DPAD_RIGHT",
             "PAD_SOUTH", "WAIT_MS=100", "PAD_NORTH", "WAIT_MS=100", "PAD_DPAD_UP",
             "PAD_DPAD_LEFT", "PAD_DPAD_LEFT", "PAD_SOUTH", "WAIT_MS=100", "PAD_SOUTH",
             "WAIT_MS=100", "PAD_WEST", "WAIT_MS=100", "PAD_WEST", "WAIT_MS=100", "PAD_WEST",
             "WAIT_MS=100", "PAD_WEST", "WAIT_MS=100", "PAD_SOUTH", "WAIT_MS=100", "PAD_EAST",
             "WAIT_MS=200"),
            library_titles=12, timeout=120.0,
        )
        self.assert_next_ui_active(run["stdout"])
        trail = self.find_grid_trail(run)
        self.assertEqual([text for text, *_ in trail],
                         [None, "", "e", "e ", "e 1", "e 11", "e 1", "e ", "e", "", "1", None],
                         run["stdout"][-4000:])
        full = {f"SCAL{index:05d}" for index in range(12)}
        ones = {"SCAL00001", "SCAL00010", "SCAL00011"}  # Synthetic title 1, 10 and 11
        for text, matches, total, shown in trail:
            self.assertEqual(total, 12, f"the library holds 12 games ({text!r})")
            self.assertTrue(set(shown) <= full, f"the page draws library games ({text!r})")
            if text in ("e 1", "1"):
                self.assertEqual((matches, set(shown)), (3, ones),
                                 f"{text!r} keeps titles 1, 10 and 11")
            elif text == "e 11":
                self.assertEqual((matches, shown), (1, ("SCAL00011",)), "'e 11' keeps title 11")
            else:
                self.assertEqual(matches, 12, f"{text!r} keeps every game")
                self.assertGreater(len(shown), len(ones), f"{text!r} draws a full page")
        self.assertEqual(trail[-1][3], trail[0][3],
                         "B clears the box, and the first page draws what it drew at the start")
        self.assertEqual(self.focus_trail(run)[-1], self.FIND, "B returns focus to FIND")

    def test_next_ui_is_the_only_launcher(self) -> None:
        """The owner's rule for v0.0.1: the new launcher or nothing.

        A player whose launcher cannot start (an extraction that lost
        assets/fonts/ui) says why and exits; it never draws the old renderer."""
        marker = NEXT_UI_MARKER
        default_ui = self.run_player("empty")
        self.assert_next_ui_active(default_ui["stdout"])
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            env = os.environ.copy()
            env.update({
                # The same headless drivers as run_player: a hosted Linux runner has no display,
                # and SDL must start for the player to reach its launcher check.
                "SDL_VIDEODRIVER": "dummy",
                "SDL_RENDER_DRIVER": "software",
                "SDL_AUDIO_DRIVER": "dummy",
                "LOCALAPPDATA": str(scratch),
                "APPDATA": str(scratch),
                "NK_UI_TEST_HIDE_UI_FONTS": "1",
            })
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={scratch / 'data'}",
                 "--ui-test-events=WAIT_MS=100;QUIT",
                 f"--ui-test-screenshot={scratch / 'shot.bmp'}"],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=60, check=False,
            )
        self.assertEqual(completed.returncode, 4, completed.stderr)
        self.assertIn("LAUNCHER_UNAVAILABLE", completed.stderr)
        if sys.platform == "win32":
            self.assertIn("Extract the ZIP again", completed.stderr)
        else:
            # No release ZIP or nakagawa_player.exe off Windows (#306).
            self.assertNotIn("ZIP", completed.stderr)
            self.assertIn("tools/stage_install.py", completed.stderr)
        self.assertNotIn("compiled without", completed.stderr)
        # The folder is named the way this platform writes paths (#306).
        if sys.platform == "win32":
            self.assertIn("assets\\fonts\\ui", completed.stderr)
        else:
            self.assertIn("assets/fonts/ui", completed.stderr)
            self.assertNotIn("assets\\fonts", completed.stderr)
        self.assertNotIn(marker, completed.stdout)
        self.assertNotIn("frame=", completed.stdout, "nothing is drawn after the message")

    def test_launcher_finds_its_fonts_in_a_non_ascii_player_folder(self) -> None:
        """Audit F-93c2dd4b: a player folder whose name is not ASCII (an accented user
        name), started from another working folder, still finds assets/fonts/ui beside
        it. Failing-before: the font probe opened the UTF-8 path with the narrow fopen,
        which Windows reads in the ANSI code page, so the launcher was unavailable."""
        marker = NEXT_UI_MARKER
        default_ui = self.run_player("empty")
        self.assert_next_ui_active(default_ui["stdout"])
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            folder = scratch / "José プレイヤー"
            folder.mkdir()
            exe = folder / PLAYER_EXE.name
            shutil.copy2(PLAYER_EXE, exe)
            for runtime_dll in PLAYER_EXE.parent.glob("*.dll"):
                shutil.copy2(runtime_dll, folder / runtime_dll.name)
            shutil.copytree(ROOT / "assets" / "fonts" / "ui", folder / "assets" / "fonts" / "ui")
            elsewhere = scratch / "elsewhere"
            elsewhere.mkdir()
            env = os.environ.copy()
            env.update({
                "SDL_VIDEODRIVER": "dummy",
                "SDL_RENDER_DRIVER": "software",
                "SDL_AUDIO_DRIVER": "dummy",
                "LOCALAPPDATA": str(scratch),
                "APPDATA": str(scratch),
            })
            completed = subprocess.run(
                [str(exe), f"--user-data-root={scratch / 'data'}",
                 "--ui-test-events=WAIT_MS=100;QUIT",
                 f"--ui-test-screenshot={scratch / 'shot.bmp'}"],
                cwd=elsewhere, env=env, capture_output=True, text=True, encoding="utf-8",
                errors="replace", timeout=60, check=False,
            )
        self.assertNotIn("LAUNCHER_UNAVAILABLE", completed.stderr)
        self.assertIn(marker, completed.stdout, completed.stderr)

    def test_release_player_reads_no_fonts_from_its_working_folder(self) -> None:
        """Audit F-28726b2e: a player whose folder lacks assets/fonts/ui, started from a
        working folder that has them (a shortcut may set any folder), does not parse the
        working folder's fonts: it says its fonts are missing. Only the regression build,
        run from the source tree, reads them there; NK_UI_TEST_ASSETS_BESIDE_ONLY makes
        it look as a release build does. Failing-before: the font lookup fell back to
        the working folder in every build, so the launcher started on those fonts."""
        marker = NEXT_UI_MARKER
        default_ui = self.run_player("empty")
        self.assert_next_ui_active(default_ui["stdout"])
        self.assertFalse((PLAYER_EXE.parent / "assets").exists(),
                         "the regression player has no assets beside it")
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            env = os.environ.copy()
            env.update({
                "SDL_VIDEODRIVER": "dummy",
                "SDL_RENDER_DRIVER": "software",
                "SDL_AUDIO_DRIVER": "dummy",
                "LOCALAPPDATA": str(scratch),
                "APPDATA": str(scratch),
                "NK_UI_TEST_ASSETS_BESIDE_ONLY": "1",
            })
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={scratch / 'data'}",
                 "--ui-test-events=WAIT_MS=100;QUIT",
                 f"--ui-test-screenshot={scratch / 'shot.bmp'}"],
                cwd=ROOT, env=env, capture_output=True, text=True, encoding="utf-8",
                errors="replace", timeout=60, check=False,
            )
        self.assertTrue((ROOT / "assets" / "fonts" / "ui").is_dir())
        self.assertEqual(completed.returncode, 4, completed.stderr)
        self.assertIn("LAUNCHER_UNAVAILABLE", completed.stderr)
        self.assertNotIn(marker, completed.stdout)

    def test_removed_ui_switch_is_named_not_fatal(self) -> None:
        """Shortcuts made before the old renderer went still pass --ui=next. The
        switch is gone, so the player says it ignores it, then starts the launcher
        as usual. (Any other option it does not know is named in the launcher, or refused
        beside an unattended option: see test_interactive_start_ignores_a_dragged_disc_image
        and test_command_line_refuses_what_it_does_not_understand.)"""
        default_ui = self.run_player("empty")
        self.assert_next_ui_active(default_ui["stdout"])
        # The harness's own --ui-test-* options are taken first: none is unknown.
        self.assertNotIn("Ignoring", str(default_ui["stderr"]))
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            shot = scratch / "shot.bmp"
            completed = self.run_player_args(
                scratch, f"--user-data-root={scratch / 'data'}",
                "--ui=legacy", "--view=library", f"--screenshot={shot}")
            self.assertEqual(completed.returncode, 0, completed.stderr)
            self.assertTrue(shot.is_file(), completed.stdout + completed.stderr)
            self.assertGreater(shot.stat().st_size, 0)
        self.assertIn("Ignoring --ui=legacy", completed.stderr)
        self.assertIn("the nk launcher is the only launcher", completed.stderr)
        self.assertNotIn("Unknown option", completed.stderr)

    def run_player_args(self, scratch: Path, *args: str) -> "subprocess.CompletedProcess[str]":
        """Runs the regression player with the given command line, headless, in `scratch`."""
        env = os.environ.copy()
        env.update({
            "SDL_VIDEODRIVER": "dummy",
            "SDL_RENDER_DRIVER": "software",
            "SDL_AUDIO_DRIVER": "dummy",
            "LOCALAPPDATA": str(scratch),
            "APPDATA": str(scratch),
        })
        return subprocess.run(
            [str(PLAYER_EXE), *args], cwd=ROOT, env=env, capture_output=True, text=True,
            encoding="utf-8", errors="replace", timeout=60, check=False,
        )

    def test_value_options_take_a_space_or_an_equals_sign(self) -> None:
        """Pegasus, ES-DE, LaunchBox and Steam ROM Manager templates write `--iso <path>`
        as often as `--iso=<path>`. Both forms mean the same for every value option,
        --user-data-root (read before anything else) and a path with spaces included."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for index, spelling in enumerate((("=", "="), (" ", " "))):
                data = scratch / f"data {index}"
                shot = scratch / f"shot {index}.bmp"
                if spelling[0] == "=":
                    args = [f"--user-data-root={data}", "--view=library", f"--screenshot={shot}",
                            "--width=640", "--height=360"]
                else:
                    args = ["--user-data-root", str(data), "--view", "library",
                            "--screenshot", str(shot), "--width", "640", "--height", "360"]
                completed = self.run_player_args(scratch, *args)
                self.assertEqual(completed.returncode, 0, completed.stderr)
                self.assertTrue(shot.is_file(), completed.stdout + completed.stderr)
                self.assertTrue(data.is_dir(), "--user-data-root was not applied: " + completed.stderr)
                self.assertNotIn("nknown", completed.stderr)

    # Each option that runs without the launcher window (k_player_cli_options' unattended rows),
    # with a value that passes the parser: a script or launcher that passes a wrong option beside
    # one of these is refused with exit code 2 and never gets a window.
    UNATTENDED_OPTIONS = (
        ("--help",), ("--version",), ("--stage-only",), ("--prepare",),
        ("--expect-disc=UCUS98701",), ("--launch-now",), ("--launch-title=UCUS98701",),
        ("--launch-index=0",), ("--screenshot=never-written.bmp",), ("--headless-launch",),
        ("--headless-accept-presented-frames=1",), ("--headless-timeout-ms=1",),
    )

    def test_command_line_refuses_what_it_does_not_understand(self) -> None:
        """A value option with no value and a value on a switch are each refused by name with
        exit code 2, and nothing starts. So are an unknown option and a stray argument beside an
        unattended option, before it or after it."""
        cases: list[tuple[tuple[str, ...], str]] = []
        for unattended in self.UNATTENDED_OPTIONS:
            cases.append(((*unattended, "--no-such-option"), "Unknown option: --no-such-option"))
            cases.append((("game.iso", *unattended), "Unexpected argument 'game.iso'"))
        cases += [
            (("--iso", "--stage-only"), "--iso needs a value"),
            (("--iso=",), "--iso needs a value"),
            (("--launch-title",), "--launch-title needs a value"),
            (("--user-data-root",), "--user-data-root needs a value"),
            (("--stage-only=yes",), "--stage-only takes no value"),
            (("--prepare=yes",), "--prepare takes no value"),
            (("--expect-disc",), "--expect-disc needs a value"),
            (("--game",), "--game needs a value"),
            # A missing value stays fatal in a start that would open the launcher.
            (("game.iso", "--user-data-root"), "--user-data-root needs a value"),
        ]
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for args, message in cases:
                with self.subTest(args=args):
                    completed = self.run_player_args(scratch, *args)
                    self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                    self.assertIn(message, completed.stderr)
                    self.assertIn("--help", completed.stderr)
                    self.assertNotIn("[PLAYER_UI_TEST] frame=", completed.stdout)

    def test_a_misspelt_ui_test_option_fails_the_run(self) -> None:
        """#3781: in the UI-test build an unknown --ui-test-* option is refused by name with exit
        code 2, even in a start that opens the launcher. Failing before: it was ignored like any
        unknown option, so a test with a typo in it ran the launcher and tested nothing."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for args in (("--ui-test-evnets=QUIT",), ("--ui-test-screnshot", "shot.bmp"),
                         ("--view=library", "--ui-test-")):
                with self.subTest(args=args):
                    completed = self.run_player_args(scratch, *args)
                    self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                    name = next(arg for arg in args if arg.startswith("--ui-test-")).split("=")[0]
                    self.assertIn(f"Unknown option: {name}.", completed.stderr)
                    self.assertNotIn("[PLAYER_UI_TEST] frame=", completed.stdout)

    @staticmethod
    def library_notices(stdout: object) -> list[str]:
        """The library's notice line, word for word, each time a frame drew a new one."""
        return re.findall(r"^\[PLAYER_UI_TEST\] library_notice frame=\d+ text=(.*)$",
                          str(stdout), re.M)

    def test_interactive_start_ignores_a_dragged_disc_image(self) -> None:
        """A disc image dragged onto the player, or passed by "Open with", is a bare path. A
        start that opens the launcher ignores it as v0.0.3 did, and does not import it: the
        launcher opens on its first frame with no input, and the library's notice line says in
        words what was ignored, by its file name only, and the way to add a game (O, or a drop
        on the window). The same words are in the log, where a screen reader can read them, since
        the launcher has no accessibility tree (ACCESSIBILITY.md)."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            folder = Path(tmp) / "Private Folder Name"
            folder.mkdir()
            disc = folder / "My Game (USA).iso"
            disc.write_bytes(b"synthetic disc image bytes\n" * 64)
            run = self.run_player("empty", extra_args=(str(disc),))
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "library", frames[0])
        notices = self.library_notices(run["stdout"])
        self.assertTrue(notices, run["stdout"])
        expected = ("Nakagawa did not use what it was started with: 'My Game (USA).iso'. "
                    "To add a game, press O or drag its disc image onto this window.")
        self.assertEqual(notices[0], expected)
        # Shown on the first frame, before any input: nothing needs focus, a pointer or a key.
        self.assertIn(f"library_notice frame={frames[0]['frame']} ", str(run["stdout"]))
        self.assertEqual(notices[-1], expected)  # and kept for the whole run
        for output in (str(run["stdout"]), str(run["stderr"])):
            self.assertNotIn("Private Folder Name", output)
        self.assertIn("[PLAYER] Ignoring what this player does not use: 'My Game (USA).iso'.",
                      str(run["stderr"]))
        self.assertIsNone(run["library"], "the dragged image is not imported")

    def test_interactive_start_ignores_an_unknown_option(self) -> None:
        """An old or wrong option in a shortcut, in a start that opens the launcher: named in
        the library's notice line by its name only (never its value) and in the log, then
        ignored; the launcher opens as v0.0.3 did."""
        run = self.run_player("empty",
                              extra_args=("--no-such-option", "--old-switch=C:/secret/value",
                                          "--old-token", "SECRET-VALUE-123"))
        self.assert_next_ui_active(run["stdout"])
        notices = self.library_notices(run["stdout"])
        expected = ("Nakagawa did not use what it was started with: '--no-such-option', "
                    "'--old-switch', '--old-token'. Check the shortcut that starts it "
                    "(nakagawa_player --help lists the options).")
        self.assertEqual(notices, [expected], run["stdout"])
        self.assertIn("[PLAYER] Ignoring what this player does not use: '--no-such-option', "
                      "'--old-switch', '--old-token'.", str(run["stderr"]))
        # Neither value is shown, in the `=` form or the space form.
        for value in ("secret", "SECRET-VALUE-123"):
            self.assertNotIn(value, str(run["stdout"]) + str(run["stderr"]))

    def test_a_long_unbroken_ignored_name_wraps_inside_the_window(self) -> None:
        """A dragged file's name with no space to wrap at, at text size 150 %: the library's
        notice breaks the word inside the page instead of widening the page past the window,
        which would push the empty library's card and the prompt bar out of view for the whole
        run (the notice stays)."""
        name = "UCUS98701_" + "Long_Unbroken_Disc_Image_Name_" * 6 + "USA.iso"
        self.assertGreater(len(name), 190)
        self.assertNotIn(" ", name)
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            disc = Path(tmp) / name
            disc.write_bytes(b"synthetic disc image bytes\n")
            run = self.run_player("empty", ("WAIT_MS=200",), extra_args=(str(disc),),
                                  settings={"text_size": 150})
        self.assert_next_ui_active(run["stdout"])
        self.assertIn(name, self.library_notices(run["stdout"])[-1])
        fits = re.findall(r"^\[PLAYER_UI_TEST\] library_notice_fit frame=\d+ right=([0-9.]+) "
                          r"width=([0-9.]+)$", str(run["stdout"]), re.M)
        self.assertTrue(fits, run["stdout"])
        for right, width in fits:
            self.assertLessEqual(float(right), float(width) + 0.5, fits)

    def test_prepare_refuses_a_command_line_it_cannot_finish(self) -> None:
        """--prepare is a launcher's headless setup step (RecompLauncher's prepare): it needs a
        disc image, sets one game up and exits, so a second route on the same command line, a
        second disc image or an --expect-disc without it is refused with code 2 before anything
        is read or written."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            data = scratch / "data"
            cases = (
                (("--prepare",), "--prepare requires --game=<path>"),
                (("--iso=one.iso", "--stage-only", "--expect-disc=UCUS98701"),
                 "--expect-disc is read only with --prepare"),
                (("--prepare", "--game=one.iso", "--launch-title=UCUS98701"),
                 "--prepare sets a game up and exits"),
                (("--prepare", "--game=one.iso", "--launch-now"),
                 "--prepare sets a game up and exits"),
                (("--prepare", "--iso=one.iso", "--game=two.iso"),
                 "--iso and --game name different files"),
            )
            for args, message in cases:
                with self.subTest(args=args):
                    completed = self.run_player_args(scratch, f"--user-data-root={data}", *args)
                    self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                    self.assertIn(message, completed.stderr)
                    self.assertFalse((data / "library.json").exists())

    def test_prepare_reports_progress_and_a_file_that_is_no_disc_image(self) -> None:
        """--prepare prints `progress <0..1> <text>` lines on stdout from its first step, and a
        file that is no disc image ends it with code 1 and the reason last, with the library
        untouched. --game is --iso's other name."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            data = scratch / "data"
            not_a_disc = scratch / "not a disc.iso"
            not_a_disc.write_bytes(b"\0" * 4096)
            completed = self.run_player_args(scratch, "--prepare", f"--user-data-root={data}",
                                             "--expect-disc=UCUS98701", "--game", str(not_a_disc))
        self.assertEqual(completed.returncode, 1, completed.stdout + completed.stderr)
        progress = re.findall(r"^progress (\d\.\d{3}) (.+)$", completed.stdout, re.M)
        self.assertEqual(progress[0], ("0.000", "Reading your disc image"), completed.stdout)
        self.assertIn("Failed to inspect ISO", completed.stderr)
        self.assertNotIn("Unknown option", completed.stderr)
        self.assertFalse((data / "library.json").exists())

    def test_version_prints_one_line_and_exits_zero(self) -> None:
        """--version names the version and, when the build knows it, the commit, on one line;
        it opens no window and wins over an unrelated option."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            completed = self.run_player_args(Path(tmp), "--version")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        lines = completed.stdout.strip().splitlines()
        self.assertEqual(len(lines), 1, completed.stdout)
        self.assertRegex(lines[0], r"^Nakagawa Recomp v\d+\.\d+\.\d+")

    def test_a_bad_argument_is_refused_in_either_order_with_help_or_version(self) -> None:
        """--help and --version never hide a bad argument: both orders exit 2."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for flag in ("--help", "--version"):
                for args in ((flag, "--bogus"), ("--bogus", flag), (flag, "--iso")):
                    with self.subTest(args=args):
                        completed = self.run_player_args(scratch, *args)
                        self.assertEqual(completed.returncode, 2,
                                         completed.stdout + completed.stderr)
                        self.assertEqual(completed.stdout, "")
                        self.assertIn("--help", completed.stderr)

    def test_help_prints_the_exit_code_table_in_main_c(self) -> None:
        """The exit-code table in main.c is the one source: --help prints it row for row, and
        every literal exit code main.c returns is in it. (docs/SETUP.md is checked against the
        same table by tools/test_lint_docs.py, which needs no built player.)"""
        source = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        block = source.split("k_player_exit_codes[] = {", 1)[1].split("};", 1)[0]
        table = re.findall(r'\{(\d+), "([^"]*)"\}', block)
        self.assertGreaterEqual(len(table), 10, table)
        table = [(int(code), meaning) for code, meaning in table]
        self.assertEqual([code for code, _ in table], list(range(len(table))))
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            helped = self.run_player_args(Path(tmp), "--help").stdout
        for code, meaning in table:
            self.assertIn(f"  {code}  {meaning}\n", helped)
        self.assertEqual(len(re.findall(r"^  \d  ", helped, re.M)), len(table))
        # (a plain `return N;`, and each arm of `return cond ? N : M;`)
        literal = {int(n) for n in re.findall(r"\breturn (\d+);", source)}
        for arms in re.findall(r"\breturn [^;\n]*\? (\d+) : (\d+);", source):
            literal.update(int(n) for n in arms)
        self.assertIn(9, literal)
        self.assertLessEqual(literal, {code for code, _ in table})

    def test_help_lists_every_documented_option_and_the_exit_codes(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            completed = self.run_player_args(Path(tmp), "--help")
        self.assertEqual(completed.returncode, 0, completed.stderr)
        self.assertTrue(completed.stdout.startswith("Usage: nakagawa_player"), completed.stdout)
        for option in ("--user-data-root", "--iso", "--launch-now", "--launch-title",
                       "--launch-index", "--version", "--help", "--cheats-file", "--prepare",
                       "--game", "--expect-disc"):
            self.assertIn(option, completed.stdout)
        self.assertIn("Exit codes", completed.stdout)

    def test_every_view_is_drawn_by_the_launcher(self) -> None:
        """Every PlayerView in player_state.h is drawn by the nk_ui launcher."""
        header = (ROOT / "src" / "player" / "player_state.h").read_text(encoding="utf-8")
        body = header[header.index("typedef enum {\n    VIEW_LIBRARY"):]
        body = body[:body.index("} PlayerView;")]
        body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
        declared = re.findall(r"\b((?:PLAYER_)?VIEW_[A-Z_]+)\b", body)
        run = self.run_player("library", ("WAIT_MS=50",),
                              env_extra={"NK_UI_TEST_REPORT_VIEWS": "1"})
        self.assert_next_ui_active(run["stdout"])
        coverage = re.findall(r"\[PLAYER_UI_TEST\] view_coverage value=(\d+) name=(\S+) nk=(\d)",
                              str(run["stdout"]))
        self.assertEqual(len(coverage), len(declared), (coverage, declared))
        self.assertEqual([name for _, name, nk in coverage if nk != "1"], [],
                         "views the launcher does not draw")

    def test_settings_psp_fonts_imports_and_removes(self) -> None:
        """Walkthrough blocker: the PSP font import is reachable from Settings."""
        run = self.run_player("psp-fonts", ("WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100"))
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "psp_fonts")
        trail = self.focus_trail(run)
        self.assertIn(str(0x452B), trail, "Get fonts from my PSP has focus first")
        self.assertIn(str(0x451E), trail, "Right reaches Choose font files")
        self.assertLess(trail.index(str(0x452B)), trail.index(str(0x451E)), trail)
        back = self.run_player("psp-fonts", ("WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"))
        self.assertEqual(self.screens(back)[-1][0], "settings", "Esc goes back to Settings")

    @unittest.skipUnless(sys.platform == "win32", "the Windows shell's Open folder (player_host.c)")
    def test_open_folder_reports_a_folder_the_shell_could_not_open(self) -> None:
        """Audit 2026-11-17: Open folder handed the UTF-8 path to ShellExecuteA, which reads
        the ANSI code page, threw its result away and returned true, so a folder the shell
        could not open (a non-ASCII profile path read wrong, or a missing folder) never
        reached player_app_set_folder_open_error.

        Failing before: a missing folder read as opened (ok=1). The host now converts the
        path to UTF-16 for ShellExecuteW and reports the shell's failure."""
        with tempfile.TemporaryDirectory(prefix=".open-folder-", dir=ROOT) as tmp:
            missing = Path(tmp) / "never-made" / "saves"
            run = self.run_player(
                "library", ("WAIT_MS=50",),
                env_extra={"NK_UI_TEST_OPEN_FOLDER": str(missing)})
        stdout = str(run["stdout"])
        self.assertIn("[PLAYER_UI_TEST] open_folder ok=0 ", stdout)
        self.assertIn("Windows could not open the folder (shell error", stdout)

    @unittest.skipUnless(sys.platform == "win32", "the Windows shell's Open folder (player_host.c)")
    def test_open_folder_hands_the_shell_folders_only(self) -> None:
        """Open folder passes an existing folder on as a folder, its path ending in a separator.
        A file is refused as a missing folder is. SR_WINDOW_HIDDEN=1: the host prints what it would open and opens nothing."""
        with tempfile.TemporaryDirectory(prefix=".open-folder-", dir=ROOT) as tmp:
            folder = Path(tmp) / "update-0.2.0"
            folder.mkdir()
            program = Path(tmp) / "update-0.2.0.exe"
            program.write_bytes(b"synthetic, not a program\n")
            for target, opened in ((str(folder), True), (str(folder) + "\\", True),
                                   (str(program), False), (str(program)[:-4] + "-gone", False)):
                with self.subTest(target=Path(target).name, opened=opened):
                    run = self.run_player(
                        "library", ("WAIT_MS=50",),
                        env_extra={"NK_UI_TEST_OPEN_FOLDER": target, "SR_WINDOW_HIDDEN": "1"})
                    output = str(run["stdout"]) + str(run["stderr"])
                    self.assertIn(f"[PLAYER_UI_TEST] open_folder ok={int(opened)} ", output)
                    if opened:
                        self.assertIn(f"no window opened): {folder}\\\n", output)
                    else:
                        self.assertNotIn("FOLDER_HIDDEN", output)
                        self.assertIn("Windows could not open the folder (shell error", output)

    def test_picked_disc_and_fonts_are_taken_on_the_main_thread(self) -> None:
        """Audit 2026-11-17: SDL may call a file picker's callback on a thread of its own
        (player_host.h; on Windows it always does). The regression build answers the picker
        from such a thread too (PICK_FILE).

        Failing before: the disc and fonts callbacks inspected the disc, changed the view and
        the settings, and imported fonts right there, on SDL's thread, while the main loop
        drew and changed the same state. The pick must reach the player on the main thread,
        as the save and texture pack pickers already hand theirs over."""
        with tempfile.TemporaryDirectory(prefix=".picker-thread-", dir=ROOT) as tmp:
            picked = Path(tmp) / "picked.iso"
            picked.write_bytes(b"synthetic invalid PSP disc image\n")
            disc = self.run_player(
                "library",
                ("KEY_O", "WAIT_MS=100", f"PICK_FILE={picked}", "WAIT_VIEW=error,5000",
                 "WAIT_MS=100"))
            stdout = str(disc["stdout"])
            self.assertIn("[PLAYER_UI_TEST] pick_file answered", stdout)
            self.assertIn("[PLAYER_UI_TEST] pick_taken what=disc main_thread=1", stdout)
            self.assertNotIn("main_thread=0", stdout)
            frames = disc["frames"]
            assert isinstance(frames, list)
            self.assertEqual(frames[-1]["view"], "error", stdout)
            self.assertEqual(frames[-1]["error"], "ISO_CORRUPT", stdout)
            self.assertEqual(frames[-1]["picker"], "0", "the answered picker is closed")

            font_folder = Path(tmp) / "fonts"
            font_folder.mkdir()
            font = font_folder / "ltn0.pgf"
            font.write_bytes(b"synthetic PGF stand-in, not a font\n")
            fonts = self.run_player(
                "psp-fonts",
                ("WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
                 f"PICK_FILE={font}", "WAIT_MS=300"))
        self.assert_next_ui_active(str(fonts["stdout"]))
        stdout = str(fonts["stdout"])
        self.assertIn("[PLAYER_UI_TEST] pick_file answered", stdout)
        self.assertIn("[PLAYER_UI_TEST] pick_taken what=fonts main_thread=1", stdout)
        self.assertNotIn("main_thread=0", stdout)

    def test_a_disc_picker_that_cannot_open_shows_a_card(self) -> None:
        """#5055: when the desktop disc picker cannot open, its callback gets no file list.
        The player shows a card that says so, with SDL's reason in the log and the details.
        Failing before: the reason went to the console only and the library stayed as it was,
        so pressing Choose a disc image seemed to do nothing."""
        run = self.run_player(
            "library", ("KEY_O", "WAIT_MS=100", "PICK_FAIL=No portal is available",
                        "WAIT_VIEW=error,5000", "WAIT_MS=100"))
        stdout = str(run["stdout"])
        self.assertIn("[PLAYER_UI_TEST] pick_file answered", stdout)
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "error", stdout)
        self.assertEqual(frames[-1]["error"], "DISC_PICKER_FAILED", stdout)
        self.assertEqual(frames[-1]["picker"], "0", "the answered picker is closed")
        self.assertIn("DISC_PICKER_FAILED: the file picker could not open: No portal is available",
                      str(run["stderr"]))

    # A picked document whose provider is slow (#5923): its copy runs until CONTENT_RELEASE.
    DOCUMENT = "content://com.example/document/"
    CARD = ("WAIT_VIEW=supported|experimental|error,15000", "WAIT_LAID_OUT=5000")

    def slow_document_run(self, *events: str, view: str = "library", titles: int = 1,
                          **env: str) -> tuple[dict[str, object], list[str]]:
        """The run, and the text of each page it drew. Documents first.iso (TEST00002), second.iso
        (TEST00003) and broken.iso are on offer, with an Android game's page and package inbox."""
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import create_test_iso

        with tempfile.TemporaryDirectory(prefix=".slow-document-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            (scratch / "inbox").mkdir()
            (scratch / "hold").write_bytes(b"")
            for name, disc_id in (("first", "TEST00002"), ("second", "TEST00003")):
                create_test_iso(scratch / f"{name}.iso", disc_id=disc_id, title=f"The {name} game",
                                volume_id="TEST00001")
            (scratch / "broken.iso").write_bytes(b"synthetic, not a disc image")
            (scratch / "broken.nkandroid").write_bytes(b"synthetic, not an exported file")
            run = self.run_player(
                view, ("WAIT_MS=1000", *events), wait_background=True, library_titles=titles,
                timeout=120.0, dedicated_data_root=True,
                env_extra={"NK_UI_TEST_ANDROID_TITLE": "1", "NK_UI_TEST_PAGE_TEXT": "1",
                           "NK_UI_TEST_CONTENT_DIR": str(scratch),
                           "NK_UI_TEST_CONTENT_HOLD": str(scratch / "hold"),
                           "NK_UI_TEST_PACKAGE_INBOX": str(scratch / "inbox"), **env})
        left = [name for name in run["dedicated_files"]  # type: ignore[attr-defined]
                if name.endswith((".iso", ".tmp"))]
        self.assertEqual(left, [], "no copy stays that no game uses")
        return run, [" ".join(text.split()) for text in re.findall(
            r"^\[PLAYER_UI_TEST\] page_text (.*)$", str(run["stdout"]), re.MULTILINE)]

    def last_frame(self, run: dict[str, object]) -> dict[str, str]:
        frames = run["frames"]
        assert isinstance(frames, list)
        return frames[-1]

    def test_the_last_picked_disc_wins_over_the_one_being_copied(self) -> None:
        """#5923: a disc is picked by mistake and the right one while the first is still copied. The
        first copy is cancelled and the second disc's card opens, whether the answer comes during
        the copy or after it, when the copy ended under the open picker. A picker closed with
        nothing chosen leaves the first disc its card.
        Failing before: the first disc's card opened and the second pick was forgotten."""
        first = ("KEY_O", "WAIT_MS=100", f"PICK_FILE={self.DOCUMENT}first.iso", "WAIT_MS=300",
                 "KEY_O", "WAIT_MS=100")
        second = f"PICK_FILE={self.DOCUMENT}second.iso"
        for name, answer, expected in (
                ("during the copy", (second, "WAIT_MS=300", "CONTENT_RELEASE"), "TEST00003"),
                ("after it", ("CONTENT_RELEASE", "WAIT_MS=1000", second), "TEST00003"),
                ("nothing chosen", ("CONTENT_RELEASE", "WAIT_MS=1000", "PICK_CANCEL"), "TEST00002")):
            with self.subTest(answer=name):
                run, texts = self.slow_document_run(*first, *answer, *self.CARD)
                self.assertIn(expected, texts[-1], run["stderr"])
                other = "TEST00002" if expected == "TEST00003" else "TEST00003"
                self.assertFalse(any(other in text for text in texts), "only one card opens")

    def test_a_second_tap_while_the_disc_picker_is_open_changes_nothing(self) -> None:
        """#5923: Android opens one file picker at a time. A double tap on Add a disc opens one, no
        card says it did not open, and the disc then chosen is used.
        Failing before: the card came at once and the chosen disc was ignored."""
        run, texts = self.slow_document_run(
            "CONTENT_RELEASE", "KEY_O", "KEY_O", "WAIT_MS=200", "ASSERT_VIEW=library",
            f"PICK_FILE={self.DOCUMENT}first.iso", *self.CARD)
        self.assertNotIn("DISC_PICKER_FAILED", str(run["stderr"]))
        self.assertNotIn("PICK_DROPPED", str(run["stderr"]))
        self.assertEqual(self.last_frame(run)["view"], "supported", run["stderr"])
        self.assertIn("TEST00002", texts[-1])

    def test_a_copy_goes_on_while_another_page_is_open(self) -> None:
        """#5923: Settings is opened while a picked disc is copied. The copy goes on, nothing opens
        over Settings, and back in the library its card comes: the disc's, or why it can't be used.
        Failing before: opening Settings ended the copy without a word."""
        for document, view in (("first.iso", "supported"), ("missing.iso", "error")):
            with self.subTest(document=document):
                run, texts = self.slow_document_run(
                    "KEY_O", "WAIT_MS=100", f"PICK_FILE={self.DOCUMENT}{document}", "WAIT_MS=300",
                    "KEY_S", "WAIT_VIEW=settings,5000", "CONTENT_RELEASE", "WAIT_MS=1000",
                    "ASSERT_VIEW=settings", "KEY_ESCAPE", *self.CARD)
                self.assertEqual(self.last_frame(run)["view"], view, run["stderr"])
                self.assertFalse(any("Copying the picked file" in text for text in texts[-1:]))

    def test_fonts_picked_during_a_disc_copy_come_after_it(self) -> None:
        """#5923: the disc's copy goes on while the PSP fonts page is open, so fonts picked there
        wait for it. The page says so, and they are imported before the disc's card is seen.
        Failing before: opening Settings ended the disc's copy."""
        font = ROOT / "build" / "synthetic-picked-font" / "ltn0.pgf"
        run, texts = self.slow_document_run(
            "KEY_O", "WAIT_MS=100", f"PICK_FILE={self.DOCUMENT}first.iso", "WAIT_MS=300", "KEY_S",
            "WAIT_VIEW=settings,5000", "WAIT_LAID_OUT=5000", *self.TO_SETTINGS_BUTTONS,
            *("KEY_RIGHT",) * 2, "KEY_RETURN", "WAIT_VIEW=psp_fonts,5000", "WAIT_MS=100",
            "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", f"PICK_FILE={font}",
            "WAIT_MS=300", "CONTENT_RELEASE", "WAIT_MS=1000", "ASSERT_VIEW=psp_fonts", "KEY_ESCAPE",
            "WAIT_VIEW=settings,5000", "KEY_ESCAPE", *self.CARD)
        waits = "Your fonts are added when the disc you picked has been copied."
        self.assertTrue(any(waits in text for text in texts), texts[-1])
        stdout = str(run["stdout"])
        self.assertLess(0, stdout.find("pick_taken what=fonts"), stdout)
        self.assertLess(stdout.find("pick_taken what=fonts"), stdout.find("pick_taken what=disc"))
        self.assertIn("TEST00002", texts[-1])

    def test_a_copy_ended_by_leaving_the_setup_step_says_so(self) -> None:
        """#5923: Back in the setup ends the copy that its disc step started. Next shows the step
        again: the copy's line is gone and it says that the import was canceled.
        Failing before: "Copying the picked file..." stayed on the step."""
        run, texts = self.slow_document_run(
            "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
            "KEY_RETURN", "WAIT_MS=100", f"PICK_FILE={self.DOCUMENT}first.iso", "WAIT_MS=300",
            "KEY_ESCAPE", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "WAIT_LAID_OUT=5000",
            view="empty", titles=0)
        self.assertEqual(self.last_frame(run)["wizard_step"], "select_game", run["stdout"])
        self.assertTrue(any("Copying the picked file" in text for text in texts))
        self.assertNotIn("Copying the picked file", texts[-1])
        self.assertIn("Import canceled.", texts[-1])

    def test_an_exported_file_that_fails_says_so_on_another_page(self) -> None:
        """#5923: the exported file picked on a game's page can't be added. The card comes on
        whatever page the player is by then, but a question about another game is answered first.
        Failing before: nothing was said once the game's page was left."""
        pick = ("KEY_RETURN", "WAIT_MS=500", "KEY_LEFT", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200",
                f"PICK_FILE={self.DOCUMENT}broken.nkandroid", "WAIT_MS=300", "KEY_ESCAPE",
                "WAIT_MS=200")
        settings, _ = self.slow_document_run(
            *pick, "KEY_S", "WAIT_VIEW=settings,5000", "CONTENT_RELEASE", *self.CARD)
        asked, _ = self.slow_document_run(
            *pick, "KEY_RIGHT", "WAIT_MS=200", "ASK_ADD_BUILD=import", "WAIT_MS=200",
            "CONTENT_RELEASE", "WAIT_MS=1000", "ASSERT_VIEW=library", "KEY_ESCAPE", *self.CARD,
            titles=2)
        for run in (settings, asked):
            self.assertEqual((self.last_frame(run)["view"], self.last_frame(run)["error"]),
                             ("error", "ANDROID_FILE_FAILED"), run["stderr"])

    def test_a_font_pick_of_several_documents_reaches_the_import_whole(self) -> None:
        """#4031: Android's picker answers Choose font files with several content://
        documents, and the launcher imported only the first. The regression build answers
        the picker with three (PICK_FILES), through the launcher's own callback, queue and
        import worker.

        A desktop cannot open a content:// document, so each of the three is reported as
        not imported, by name, and nothing is imported: that every one is reported is the
        check. Failing before: one line, for the first document only."""
        documents = ("ltn0.pgf", "jpn0.pgf", "kr0.pgf")
        picked = "|".join(f"content://com.example/document/primary%3AFonts%2F{name}"
                          for name in documents)
        run = self.run_player(
            "psp-fonts",
            ("WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
             f"PICK_FILES={picked}", "WAIT_MS=2000"))
        stdout, stderr = str(run["stdout"]), str(run["stderr"])
        self.assert_next_ui_active(stdout)
        self.assertIn("[PLAYER_UI_TEST] pick_file answered", stdout)
        reported = re.findall(r"^\[PLAYER\] FONT_NOT_IMPORTED: (\S+): not imported: "
                              r"Nakagawa could not open the picked file", stderr, re.MULTILINE)
        self.assertEqual(reported, list(documents), stderr)

    def test_settings_factory_reset_asks_then_moves_the_data_aside(self) -> None:
        """Owner 2026-10-29: Factory reset asks first, with Keep everything focused.

        Keep everything and Esc go back to Settings with nothing moved. Reset
        renames this run's scratch user data folders to "-backup-<stamp>" and
        quits; the test build skips starting the fresh copy and says so.

        #5100: Reset also deletes the RetroAchievements sign-in token, where the PC has a
        credential store (Windows). In this build the delete goes to the run's own store
        (player_ui_test_credential_delete), never the PC's.

        Failing before: the reset called nk_platform_credential_delete itself, so on Windows
        this test deleted the token of the PC that ran it and the run's store saw no delete."""
        keep = self.run_player("factory-reset", ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100"))
        self.assert_next_ui_active(keep["stdout"])
        frames = keep["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "confirm_factory_reset")
        self.assertEqual(self.focus_trail(keep)[0], str(0x4517), "Keep everything has focus")
        self.assertEqual(self.screens(keep)[-1][0], "settings")
        self.assertNotIn("Factory reset: moved", keep["stdout"])
        self.assertNotIn("ach_credential delete", keep["stdout"])
        escape = self.run_player("factory-reset", ("WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"))
        self.assertEqual(self.screens(escape)[-1][0], "settings", "Esc goes back to Settings")
        self.assertNotIn("Factory reset: moved", escape["stdout"])
        self.assertNotIn("ach_credential delete", escape["stdout"])

        reset = self.run_player("factory-reset",
                                ("WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=50", "KEY_RETURN",
                                 "WAIT_MS=300"))
        stdout = str(reset["stdout"])
        self.assertIn(str(0x452A), self.focus_trail(reset), "Right reaches Reset")
        moved = re.findall(r"\[PLAYER\] Factory reset: moved (.+) to (.+)$", stdout, re.M)
        self.assertTrue(moved, stdout)
        for before, after in moved:
            self.assertRegex(after, r"-backup-\d{8}-\d{6}(-\d+)?$")
            self.assertTrue(after.startswith(before), (before, after))
        self.assertIn("[PLAYER_UI_TEST] factory_reset restart=skipped", stdout)
        self.assertEqual(stdout.count("[PLAYER_UI_TEST] ach_credential delete=1"),
                         1 if sys.platform == "win32" else 0,
                         "the token is deleted once, from the run's own store, where the PC "
                         "has a credential store")

    def test_factory_reset_view_refuses_an_explicit_data_root(self) -> None:
        refused = self.run_player("factory-reset", dedicated_data_root=True)
        frames = refused["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "error")
        self.assertEqual(frames[0]["error"], "FACTORY_RESET_UNVERIFIED_ROOT")
        self.assertNotIn("Factory reset: moved", refused["stdout"])

    def test_next_ui_mouse_and_keyboard_reach_the_add_card(self) -> None:
        click = self.run_player("library", ("MOUSE_MOVE=794,257", "MOUSE_DOWN", "MOUSE_UP"))
        self.assert_next_ui_active(click["stdout"])
        frames = click["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["picker"], "1", "a click on the add card opens the picker")
        # The focus graph needs one laid-out frame before arrows can move.
        keys = self.run_player("library", ("WAIT_MS=100", "KEY_RIGHT", "KEY_RIGHT", "KEY_RETURN"))
        frames = keys["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["picker"], "1", "arrow keys reach the add card")

    @staticmethod
    def screens(run: dict[str, object]) -> list[tuple[str, str]]:
        """The (view, next UI route) a run showed, with repeats collapsed."""
        frames = run["frames"]
        assert isinstance(frames, list)
        shown: list[tuple[str, str]] = []
        for frame in frames:
            screen = (frame["view"], frame["next_route"])
            if not shown or shown[-1] != screen:
                shown.append(screen)
        return shown

    def test_the_title_page_warns_only_for_a_recorded_no_start(self) -> None:
        """#5355: the line that the game may not start up shows for a game whose record says it
        does not start, never for one rated Won't boot from its status alone or recorded as
        playable."""
        events = ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=1000")
        cases: tuple[tuple[str, dict[str, object], str, str, str], ...] = (
            ("recorded", {}, "TEST00005", "1",
             "A_small_test_program_from_the_Nakagawa_project."),
            ("unrecorded",
             {"library_titles": 1,
              "library_first_fields": {"status": 6, "is_experimental": False}},
             "SCAL00000", "0", "It_doesn't_start_yet."),
            ("recorded as playable", {"library_titles": 1, "library_first_disc_id": "UCUS98701"},
             "UCUS98701", "0", "Plays_full_matches_and_Story_Mode."),
        )
        for name, library, disc, note, line in cases:
            with self.subTest(name=name):
                run = self.next_ui_run("library", events, wait_background=True,
                                       **library)
                frames = run["frames"]
                assert isinstance(frames, list)
                last = frames[-1]
                self.assertEqual((last["selected_disc"], last["next_route"]), (disc, "2"))
                self.assertTrue(last["next_expect"].startswith(line), last["next_expect"])
                # Both pages have the build button the line sits above, a rebuild on one.
                self.assertRegex(last["next_primary_label"], "BUILD_GAME$", run["stdout"])
                self.assertEqual(last["no_start_note"], note)

    def test_next_ui_about_tab_opens_by_mouse_keyboard_and_controller(self) -> None:
        """#1281: the ABOUT tab opens About, and Back returns where it came from."""
        library, about, title = ("library", "1"), ("library", "3"), ("library", "2")
        runs = {
            "mouse": ("WAIT_MS=100", "MOUSE_MOVE=400,30", "MOUSE_DOWN", "MOUSE_UP",
                      "KEY_ESCAPE"),
            "keyboard": ("WAIT_MS=100", "KEY_UP", "KEY_RIGHT", "KEY_RETURN", "KEY_ESCAPE"),
            "d-pad": ("WAIT_MS=100", "PAD_DPAD_UP", "PAD_DPAD_RIGHT", "PAD_SOUTH",
                      "PAD_EAST"),
            "shoulder": ("WAIT_MS=100", "PAD_RIGHT_SHOULDER", "PAD_LEFT_SHOULDER"),
        }
        for name, events in runs.items():
            run = self.run_player("library", events)
            self.assert_next_ui_active(run["stdout"])
            with self.subTest(input=name):
                self.assertEqual(self.screens(run), [library, about, library])
        empty = self.run_player("empty", runs["mouse"])
        self.assertEqual(self.screens(empty), [library, about, library],
                         "ABOUT opens with an empty library too")
        from_title = self.run_player(
            "library",
            ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "MOUSE_MOVE=400,30", "MOUSE_DOWN",
             "MOUSE_UP", "KEY_ESCAPE", "KEY_ESCAPE"),
        )
        self.assertEqual(self.screens(from_title), [library, title, about, title, library],
                         "Back from About returns to the title page it was opened from")

    NEWS_GET = ("url=https://raw.githubusercontent.com/Jstar269/nakagawa-recomp/main/assets/news.json "
                "allow=raw.githubusercontent.com user_agent=NakagawaRecomp/News")
    NEWS_LINK = "https://github.com/Jstar269/nakagawa-recomp/releases"
    NEWS_FAILURE = "Couldn't load the news."

    @staticmethod
    def news_click(control: str | int) -> tuple[str, ...]:
        return ("WAIT_LAID_OUT=5000", f"MOUSE_ON={control}",
                "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP")

    @staticmethod
    def news_requests(run: dict[str, object]) -> list[str]:
        return re.findall(r"\[PLAYER_UI_TEST\] news_get (.+)", str(run["stdout"]))

    @staticmethod
    def about_text(run: dict[str, object]) -> list[str]:
        return re.findall(r"\[PLAYER_UI_TEST\] about_text text=(.*)", str(run["stdout"]))

    def test_next_ui_news_consent_about_refresh_and_turn_off(self) -> None:
        """#4897: the Settings switch saves consent, About fetches once, and Refresh retries."""
        feed = {
            "format": "nakagawa-news", "schema_version": 1,
            "items": [
                {"kind": "news", "date": "2026-12-18", "title": "One offline headline",
                 "text": "The first item is shown.", "link": self.NEWS_LINK},
                {"date": "2026-12-17", "title": "Two offline headlines",
                 "text": "The second item is shown."},
            ],
        }
        with tempfile.TemporaryDirectory(prefix=".news-", dir=ROOT) as tmp:
            fixture = Path(tmp) / "news.json"
            fixture.write_text(json.dumps(feed), encoding="utf-8")
            env = {"NK_UI_TEST_NEWS_FILE": str(fixture)}
            show_news = self.news_click(self.SETTINGS_NEWS)
            about = self.news_click(0x0F02)
            ready = ("WAIT_NEWS=ready,5000", "WAIT_LAID_OUT=5000")
            enabled = self.next_ui_run("online-settings", show_news + ("WAIT_MS=150",),
                                       env_extra=env, **self.TALL)
            saved = enabled["settings"]
            assert isinstance(saved, dict)
            self.assertIs(saved.get("online_news"), True)
            self.assertEqual(saved.get("news_area_version"), 1)
            self.assertEqual(self.news_requests(enabled), [], "consent alone starts no request")

            run = self.next_ui_run(
                "online-settings",
                show_news + ("KEY_ESCAPE", "WAIT_VIEW=settings,5000") + about + ready
                + self.news_click(0x3005) + self.news_click(0x3004) + ready
                + self.news_click(0x0F03) + ("WAIT_VIEW=settings,5000",)
                + ("WAIT_LAID_OUT=5000",) + self.TO_SETTINGS_BUTTONS
                + ("KEY_LEFT", "KEY_RETURN", "WAIT_VIEW=online_settings,5000")
                + show_news + ("KEY_ESCAPE", "WAIT_VIEW=settings,5000") + about
                + ("WAIT_MS=150",),
                env_extra=env, **self.TALL,
            )
            stdout = str(run["stdout"])
            self.assertEqual(self.news_requests(run), [self.NEWS_GET, self.NEWS_GET])
            self.assertEqual(stdout.partition("wait_news result=PASS")[0].count("news_get "), 1)
            self.assertEqual(re.findall(r"\[PLAYER_UI_TEST\] open_url=(\S+)", stdout),
                             [self.NEWS_LINK])
            shown = self.about_text(run)
            self.assertTrue(any(
                "2026-12-18 One offline headline The first item is shown." in page
                and "2026-12-17 Two offline headlines The second item is shown." in page
                for page in shown
            ), shown)
            self.assertNotIn("One offline headline", shown[-1], "no News card after turn-off")
            self.assertNotIn("Refresh", shown[-1], shown[-1])
            self.assertEqual(self.screens(run)[-1], ("library", "3"))
            frames = run["frames"]
            assert isinstance(frames, list)
            self.assertIn("2", [frame["news_count"] for frame in frames])
            self.assertEqual((frames[-1]["news"], frames[-1]["news_count"]), ("0", "0"))
            saved = run["settings"]
            assert isinstance(saved, dict)
            self.assertIs(saved.get("online_news"), False)

    def test_next_ui_news_waits_while_settings_covers_about(self) -> None:
        """Settings keeps the About route underneath it. The switch alone cannot fetch."""
        run = self.next_ui_run(
            "library", self.news_click(0x0F02) + self.news_click(0x0F03)
            + ("WAIT_VIEW=settings,5000", "WAIT_LAID_OUT=5000") + self.TO_SETTINGS_BUTTONS
            + ("KEY_LEFT", "KEY_RETURN", "WAIT_VIEW=online_settings,5000")
            + self.news_click(self.SETTINGS_NEWS) + ("WAIT_MS=150",),
            **self.TALL,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[-1]["view"], frames[-1]["news"]), ("online_settings", "1"))
        self.assertEqual(self.news_requests(run), [])

    def test_next_ui_news_off_makes_no_request(self) -> None:
        """Opening About in an offline profile cannot start a news request."""
        for settings in (None, {"online_news": True},
                         {"online_news": False, "news_area_version": 1}):
            with self.subTest(settings=settings):
                run = self.next_ui_run("library", self.news_click(0x0F02) + ("WAIT_MS=150",),
                                       settings=settings)
                self.assertEqual(self.screens(run)[-1], ("library", "3"))
                self.assertEqual(self.news_requests(run), [])
                shown = self.about_text(run)
                self.assertTrue(shown)
                self.assertNotIn("Refresh", shown[-1])
                self.assertNotIn(self.NEWS_FAILURE, shown[-1])

    def test_next_ui_news_malformed_feed_shows_failure(self) -> None:
        """A malformed answer draws the failure line and leaves About usable."""
        with tempfile.TemporaryDirectory(prefix=".news-", dir=ROOT) as tmp:
            fixture = Path(tmp) / "news.json"
            fixture.write_text('{"format":"nakagawa-news","schema_version":1,"items":[', encoding="utf-8")
            run = self.next_ui_run(
                "library", self.news_click(0x0F02) + ("WAIT_NEWS=failed,5000", "WAIT_LAID_OUT=5000"),
                settings={"online_news": True, "news_area_version": 1},
                env_extra={"NK_UI_TEST_NEWS_FILE": str(fixture)},
            )
        self.assertEqual(self.news_requests(run), [self.NEWS_GET])
        self.assertEqual(self.screens(run)[-1], ("library", "3"))
        shown = self.about_text(run)
        self.assertIn(self.NEWS_FAILURE, shown[-1])
        self.assertIn("Refresh", shown[-1])

    def test_next_ui_news_failed_refresh_drops_old_headlines(self) -> None:
        """#5061: a Refresh that fails shows its line with no headlines from the earlier fetch.
        Failing-before: the failure line was drawn under the stale items."""
        feed = {"format": "nakagawa-news", "schema_version": 1,
                "items": [{"date": "2026-12-18", "title": "Earlier offline headline",
                           "text": "Shown before the Refresh."}]}
        with tempfile.TemporaryDirectory(prefix=".news-", dir=ROOT) as tmp:
            fixture = Path(tmp) / "news.json"
            fixture.write_text(json.dumps(feed), encoding="utf-8")
            run = self.next_ui_run(
                "library", self.news_click(0x0F02) + ("WAIT_NEWS=ready,5000",)
                + self.news_click(0x3004) + ("WAIT_NEWS=failed,5000", "WAIT_LAID_OUT=5000",
                                             "WAIT_MS=150"),
                settings={"online_news": True, "news_area_version": 1},
                env_extra={"NK_UI_TEST_NEWS_FILE": str(fixture), "NK_UI_TEST_NEWS_ANSWERS": "1"},
            )
        self.assertEqual(self.news_requests(run), [self.NEWS_GET, self.NEWS_GET])
        shown = self.about_text(run)
        self.assertTrue(any("Earlier offline headline" in page for page in shown), shown)
        self.assertIn(self.NEWS_FAILURE, shown[-1])
        self.assertNotIn("Earlier offline headline", shown[-1], shown[-1])
        self.assertIn("Refresh", shown[-1])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["news_count"], "0")

    def test_next_ui_saves_back_answers_the_question_first(self) -> None:
        """Audit 2026-11-17: B or Esc while the Saves card asks Restore answers it with Cancel
        and keeps the card (docs/PLAYER_UI_DESIGN.md); the next Back closes it. Failing-before:
        the router closed the card on the first Back and dropped the question."""
        header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")

        def number(name: str) -> int:
            found = re.search(rf"\b{name} = (0x[0-9A-Fa-f]+|\d+)u?\b", header)
            self.assertIsNotNone(found, f"player_ui_nk.h no longer defines {name}")
            assert found is not None
            return int(found.group(1), 0)

        title, saves = number("PLAYER_UI_ROUTE_TITLE"), number("PLAYER_UI_ROUTE_SAVES")
        restore = number("PLAYER_UI_ID_SAVES_RESTORE_BASE")
        cancel, add = number("PLAYER_UI_ID_SAVES_CANCEL"), number("PLAYER_UI_ID_SAVES_ADD")
        # The library opens on TEST00005; Enter opens its page, whose focus is Saves, and Enter
        # opens the card on Add a save (no saves yet). Down reaches the backup's Restore.
        run = self.next_ui_run(
            "library",
            ("WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200",
             "KEY_DOWN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200", "KEY_ESCAPE",
             "WAIT_MS=200", "KEY_ESCAPE", "WAIT_MS=200"),
            save_backups={"TEST00005": ("TEST00005-saves-20261104-140501.zip",)})
        frames = run["frames"]
        assert isinstance(frames, list)
        shown: list[tuple[int, int]] = []
        for frame in frames:
            if frame["selected_disc"] != "TEST00005":
                continue
            screen = (int(frame["next_route"]), int(frame["next_focus"]))
            if not shown or shown[-1] != screen:
                shown.append(screen)
        self.assertIn((saves, restore), shown, run["stdout"])
        asked = shown.index((saves, restore)) + 1
        self.assertEqual(shown[asked:asked + 2], [(saves, cancel), (saves, add)],
                         "Restore asks (Cancel focused), and Back answers it with Cancel while "
                         f"the card stays: {shown}")
        self.assertEqual(shown[asked + 2][0], title,
                         f"the next Back closes the card to the title page: {shown}")

    def test_next_ui_saves_names_where_a_swap_recovery_failed(self) -> None:
        """#5028: the Saves page says where the swap was and draws the whole path. The copy each
        marker names is missing, so its recovery fails."""
        long_unit = "TEST00005" + "W" * 180
        cases = {
            "own folder": (
                "TEST00005-backup-20261217-120000",
                "Couldn't recover your save in this game's saves folder. Check {}."),
            "own save": (
                "TEST00005/PSP/SAVEDATA/.TEST00005_SLOT-replaced-20261217-120000",
                "Couldn't recover your save in this game's saves folder. Check {}."),
            "another game": (
                "TEST00006-backup-20261217-120000",
                "Couldn't recover your save. Check {}."),
            "shared": (
                f"Kept copies/TEST00005-restore-20261217-120000/PSP/SAVEDATA/{long_unit}",
                "Couldn't recover your save on the shared Memory Stick. Check {}."),
        }
        prefix = "[PLAYER_UI_TEST] saves_problem text="
        for name, (record, sentence) in cases.items():
            with self.subTest(name=name):
                run = self.next_ui_run(
                    "library",
                    ("WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=300"),
                    dedicated_data_root=True,
                    save_fixture={".nakagawa-save-swap": f"{record}\n".encode()})
                stdout = run["stdout"]
                assert isinstance(stdout, str)
                drawn = {"".join(line[len(prefix):].split()) for line in stdout.splitlines()
                         if line.startswith(prefix)}
                self.assertEqual(len(drawn), 1, stdout)
                before, after = "".join(sentence.split()).split("{}")
                shown = drawn.pop()
                self.assertTrue(shown.startswith(before) and shown.endswith(after), shown)
                path = shown[len(before):-len(after)].replace("\\", "/")
                self.assertTrue(path.endswith("/dedicated-data-root/saves/" + "".join(record.split())), path)

    def test_next_ui_add_save_picker_and_replacement(self) -> None:
        """A desktop pick is borrowed through the entire confirmation and survives either answer."""
        name = "TEST00005_SLOT"
        unit = f"TEST00005/PSP/SAVEDATA/{name}"
        files = {"PARAM.SFO": b"metadata", "nested/data.bin": b"new contents", "empty": b""}
        with tempfile.TemporaryDirectory(prefix="picked-save-") as folder:
            picked = Path(folder) / name
            for relative, data in files.items():
                path = picked / relative
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(data)
            for answer in ("add", "cancel", "replace"):
                with self.subTest(answer=answer):
                    initial = {} if answer == "add" else {f"{unit}/PARAM.SFO": b"original"}
                    focus_add = () if not initial else ("KEY_RIGHT", "WAIT_MS=100")
                    confirm = {"add": (), "cancel": ("KEY_ESCAPE",),
                               "replace": ("KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN")}[answer]
                    run = self.next_ui_run(
                        "library",
                        ("WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200",
                         *focus_add, "KEY_RETURN", "WAIT_MS=100", f"PICK_FILE={picked}",
                         "WAIT_MS=300", *confirm, "WAIT_MS=200"),
                        dedicated_data_root=True, save_fixture=initial,
                    )
                    expected = initial if answer == "cancel" else {
                        f"{unit}/{relative}": data for relative, data in files.items()}
                    self.assertEqual(run["save_fixture"], {".nakagawa-stick.lock": b"", **expected})
                    self.assertEqual({p.relative_to(picked).as_posix(): p.read_bytes()
                                      for p in picked.rglob("*") if p.is_file()}, files)
                    if initial:
                        frames = run["frames"]
                        assert isinstance(frames, list)
                        self.assertIn((8, 0x4426), [(int(f["next_route"]), int(f["next_focus"]))
                                                   for f in frames], "Cancel must have first focus")

    def test_next_ui_save_pick_completion_respects_same_frame_input(self) -> None:
        """Back wins even if the first complete copy arrives on that input frame."""
        with tempfile.TemporaryDirectory(prefix="save-input-") as folder:
            picked = Path(folder) / "TEST00005_SLOT"
            picked.mkdir()
            (picked / "PARAM.SFO").write_bytes(b"new")
            for key in ("KEY_AC_BACK", "TOUCH_UP", "KEY_RETURN"):
                with self.subTest(key=key):
                    touch = ("MOUSE_MOVE=100,692", "TOUCH_DOWN", "TOUCH_UP", "WAIT_MS=200",
                             "MOUSE_MOVE=1202,692", "TOUCH_DOWN") if key == "TOUCH_UP" else ()
                    run = self.next_ui_run(
                        "library",
                        ("WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=200",
                         "KEY_RETURN", "WAIT_MS=100", *touch, f"PICK_WITH_INPUT={picked}", key,
                         "WAIT_MS=300", f"PICK_FILE={picked}", "WAIT_MS=200"),
                        dedicated_data_root=True, save_fixture={},
                    )
                    if key == "KEY_RETURN":
                        self.assertEqual(run["save_fixture"], {
                            ".nakagawa-stick.lock": b"", "TEST00005/PSP/SAVEDATA/TEST00005_SLOT/PARAM.SFO": b"new"})
                        self.assertEqual(str(run["stdout"]).count("pick_file answered"), 1)
                    else:
                        self.assertEqual(run["save_fixture"], {})
                        self.assertEqual(self.screens(run)[-1], ("library", "2"))

    @staticmethod
    def ready_stick_bring_in_fixture() -> dict[str, bytes]:
        unit = "PSP/SAVEDATA/TEST00005_SLOT"
        return {
            "nakagawa-saves.json": json.dumps({
                "schema_version": 1, "layout": "shared-memory-stick", "stick": "Memory Stick",
                "state": "ready", "written_by": "0.1.0-dev", "sources": [],
            }).encode("utf-8"),
            f"TEST00005/{unit}/DATA.BIN": b"older edit",
            f"TEST00005/{unit}/PARAM.SFO": b"old metadata",
            f"Memory Stick/{unit}/DATA.BIN": b"shared edit",
            f"Memory Stick/{unit}/PARAM.SFO": b"shared metadata",
            f"Kept copies/TEST00005/{unit}/DATA.BIN": b"earlier kept",
        }

    def test_next_ui_bring_in_cancel_preserves_ready_stick(self) -> None:
        """The real Saves route offers Bring In and defaults its question to Cancel."""
        fixture = self.ready_stick_bring_in_fixture()
        for activate, back in (("KEY_RETURN", "KEY_ESCAPE"), ("PAD_SOUTH", "PAD_EAST")):
            with self.subTest(activate=activate):
                run = self.next_ui_run(
                    "library",
                    ("WAIT_MS=200", activate, "WAIT_MS=200", activate, "WAIT_MS=200",
                     activate, "WAIT_MS=200", back, "WAIT_MS=200"),
                    dedicated_data_root=True, save_fixture=fixture,
                )
                frames = run["frames"]
                assert isinstance(frames, list)
                states = [(int(frame["next_route"]), int(frame["next_focus"])) for frame in frames
                          if frame["selected_disc"] == "TEST00005"]
                saves, bring_in, cancel = 8, 0x4429, 0x4426
                self.assertIn((saves, bring_in), states, run["stdout"])
                self.assertIn((saves, cancel), states, run["stdout"])
                self.assertEqual(states[-1], (saves, bring_in), run["stdout"])
                self.assertEqual(run["save_fixture"], fixture)

    def test_next_ui_bring_in_confirm_keeps_legacy_whole_and_refuses_busy_stick(self) -> None:
        """Confirm is the write boundary and the real interprocess lock applies there."""
        fixture = self.ready_stick_bring_in_fixture()
        fixture[".nakagawa-stick.lock"] = b""
        for held, activate, right in ((True, "KEY_RETURN", "KEY_RIGHT"),
                                       (False, "PAD_SOUTH", "PAD_DPAD_RIGHT")):
            with self.subTest(held=held):
                run = self.next_ui_run(
                    "library",
                    ("WAIT_MS=200", activate, "WAIT_MS=200", activate, "WAIT_MS=200",
                     activate, "WAIT_MS=200", right, "WAIT_MS=200", activate, "WAIT_MS=200"),
                    dedicated_data_root=True, save_fixture=fixture, hold_stick_lock=held,
                )
                observed = run["save_fixture"]
                assert isinstance(observed, dict)
                if held:
                    self.assertIn("SAVES_BRING_IN STICK_IN_USE", run["stderr"])
                    self.assertEqual(observed, fixture)
                    continue
                self.assertIn("SAVES_BRING_IN BRING_IN_OK", run["stderr"])
                self.assertIn("Put the older Nakagawa's copy of TEST00005_SLOT in Kept copies.",
                              run["stderr"])
                for name, data in fixture.items():
                    self.assertEqual(observed[name], data)
                journal = ".nakagawa-migration/bring-in/test00005/"
                intent = f"{journal}intent.json"
                receipts = [name for name in observed if name.startswith(journal) and name != intent]
                self.assertEqual(len(receipts), 1)
                self.assertEqual(observed[intent], observed[receipts[0]])
                generation = Path(receipts[0]).stem
                retained = f"Kept copies/TEST00005/Bring In/{generation}/PSP/SAVEDATA/TEST00005_SLOT"
                self.assertEqual(observed[f"{retained}/DATA.BIN"], b"older edit")
                self.assertEqual(observed[f"{retained}/PARAM.SFO"], b"old metadata")
                self.assertEqual(set(observed) - set(fixture),
                                 {intent, receipts[0], f"{retained}/DATA.BIN", f"{retained}/PARAM.SFO"})

    def test_next_ui_settings_tab_opens_by_mouse_keyboard_and_controller(self) -> None:
        """#1281: Settings has a visible SETTINGS tab, and the menu prompt opens it."""
        library, settings = ("library", "1"), ("settings", "1")
        runs = {
            "mouse": ("WAIT_MS=100", "MOUSE_MOVE=470,30", "MOUSE_DOWN", "MOUSE_UP",
                      "KEY_ESCAPE"),
            "keyboard": ("WAIT_MS=100", "KEY_UP", "KEY_RIGHT", "KEY_RIGHT", "KEY_RETURN",
                         "KEY_ESCAPE"),
            "menu key": ("WAIT_MS=100", "KEY_F1", "KEY_ESCAPE"),
            "d-pad": ("WAIT_MS=100", "PAD_DPAD_UP", "PAD_DPAD_RIGHT", "PAD_DPAD_RIGHT",
                      "PAD_SOUTH", "PAD_EAST"),
            "start": ("WAIT_MS=100", "PAD_START", "PAD_EAST"),
        }
        for name, events in runs.items():
            run = self.run_player("library", events)
            self.assert_next_ui_active(run["stdout"])
            with self.subTest(input=name):
                self.assertEqual(self.screens(run), [library, settings, library])
        empty = self.run_player("empty", runs["mouse"])
        self.assertEqual(self.screens(empty), [library, settings, library],
                         "the SETTINGS tab works with an empty library too")
        from_about = self.run_player(
            "library", ("WAIT_MS=100", "PAD_RIGHT_SHOULDER", "PAD_RIGHT_SHOULDER", "PAD_EAST")
        )
        self.assertEqual(
            self.screens(from_about),
            [library, ("library", "3"), ("settings", "3"), ("library", "3")],
            "R steps from About to Settings, and Back returns to About",
        )

    def assert_next_ui_active(self, stdout: object) -> None:
        """Fails a run that printed no UI_NEXT_ACTIVE marker; it never skips.

        A launcher that cannot start (no SDL3_ttf, no UI fonts) makes the player exit 4
        with LAUNCHER_UNAVAILABLE, and run_player fails every nonzero exit, so a run that
        got here drew the next UI. A missing marker is then a lost or renamed marker, or a
        launcher that failed without saying so: a failure, never "this host lacks SDL3_ttf"."""
        self.assertIn(NEXT_UI_MARKER, str(stdout),
                      "the player exited 0 but printed no UI_NEXT_ACTIVE marker")

    def next_ui_run(self, view: str, events: tuple[str, ...], **kwargs: object) -> dict[str, object]:
        run = self.run_player(view, events, **kwargs)  # type: ignore[arg-type]
        self.assert_next_ui_active(run["stdout"])
        return run

    @staticmethod
    def disc_card(run: dict[str, object]) -> tuple[dict[str, str], list[dict[str, str]]]:
        """The game-found card the next UI drew first: its kind and its check rows."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        card: dict[str, str] = {}
        rows: list[dict[str, str]] = []
        for line in stdout.splitlines():
            if line.startswith("[PLAYER_UI_TEST] next_ui_disc ") and not card:
                card = dict(part.split("=", 1) for part in line.split()[2:])
            elif line.startswith("[PLAYER_UI_TEST] next_ui_disc_row ") and card and \
                    len(rows) < int(card["rows"]):
                fields = line[len("[PLAYER_UI_TEST] next_ui_disc_row "):]
                status, rest = fields.split(" tone=", 1)
                tone, rest = rest.split(" label=", 1)
                label, message = rest.split(" message=", 1)
                rows.append({"status": status[len("status="):], "tone": tone,
                             "label": label, "message": message})
        return card, rows

    @staticmethod
    def title_scroll_states(run: dict[str, object]) -> list[tuple[int, bool, str]]:
        """The game's page each time it changed: how far it is scrolled, whether the game's
        title is drawn whole, and the focused control."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        return [(int(offset), title == "1", focus) for offset, title, focus in re.findall(
            r"^\[PLAYER_UI_TEST\] next_ui_title_scroll offset=(\d+) max=\d+ title=([01]) "
            r"focus=(\d+)\r?$", stdout, re.M)]

    OPEN_GAME_AND_GO_DOWN = (("WAIT_MS=600", "PAD_SOUTH", "WAIT_MS=300") +
                             ("PAD_DPAD_DOWN",) * 7 + ("WAIT_MS=200",))

    def test_next_ui_up_to_the_first_control_shows_the_games_title(self) -> None:
        """#5337: with a controller alone, a game's page scrolled down to its last controls comes
        back to its title when Up reaches the first control. Failing before: the page scrolled
        only far enough to show that control, and nothing above it takes focus."""
        run = self.next_ui_run("library", self.OPEN_GAME_AND_GO_DOWN +
                               ("PAD_DPAD_UP", "WAIT_MS=100") * 6, library_titles=3)
        states = self.title_scroll_states(run)
        first = states[0][2]
        down = next((i for i, (offset, title, _) in enumerate(states) if offset and not title), None)
        self.assertIsNotNone(down, f"the page never scrolled its title away: {states}")
        back = [state for state in states[down:] if state[2] == first]
        self.assertTrue(back, f"Up never came back to the first control: {states}")
        self.assertEqual(back[-1], (0, True, first))

    def test_next_ui_right_stick_scrolls_a_games_page_to_its_title(self) -> None:
        """#5337: the right stick alone scrolls a game's page to its top over several frames and
        leaves the focus where it was; the next move brings the focus back into view."""
        run = self.next_ui_run(
            "library", self.OPEN_GAME_AND_GO_DOWN +
            ("PAD_RIGHT_Y=-100", "WAIT_MS=1500", "PAD_RIGHT_Y=0", "WAIT_MS=200", "PAD_DPAD_UP",
             "WAIT_MS=200"), library_titles=3)
        states = self.title_scroll_states(run)
        top = max(i for i, (offset, title, _) in enumerate(states) if title and offset == 0)
        focus = states[top][2]
        self.assertNotEqual(focus, states[0][2], "the page's first control still has the focus")
        start = next(i for i, state in enumerate(states) if state[2] == focus)
        offsets = [offset for offset, _, _ in states[start:top + 1]]
        self.assertEqual({state[2] for state in states[start:top + 1]}, {focus})
        self.assertGreater(max(offsets), 0, states)
        self.assertGreater(len(set(offsets)), 3, f"the page jumped instead of scrolling: {states}")
        self.assertGreater(states[-1][0], 0, f"the move left the focus out of view: {states}")
        self.assertNotEqual(states[-1][2], focus)

    def test_next_ui_move_with_nowhere_to_go_brings_the_focus_back(self) -> None:
        """#5337: after the right stick scrolled a game's page to its top, Down on the page's
        last control has nowhere to go: the page scrolls back to that control."""
        run = self.next_ui_run(
            "library", self.OPEN_GAME_AND_GO_DOWN + ("PAD_DPAD_DOWN",) * 5 +
            ("WAIT_MS=200", "PAD_RIGHT_Y=-100", "WAIT_MS=1500", "PAD_RIGHT_Y=0", "WAIT_MS=200",
             "PAD_DPAD_DOWN", "WAIT_MS=200"), library_titles=3)
        states = self.title_scroll_states(run)
        top = max(i for i, (offset, title, _) in enumerate(states) if title and offset == 0)
        self.assertNotEqual(states[top][2], states[0][2], states)
        self.assertEqual(states[-1][2], states[top][2], "Down had somewhere to go")
        self.assertGreater(states[-1][0], 0, f"the focus stayed out of view: {states}")

    def test_next_ui_right_stick_let_go_while_controls_waits_stops_scrolling(self) -> None:
        """#5337: the right stick let go while Settings > Controls waits for a binding stops
        scrolling, so no page opened later scrolls on its own."""
        run = self.next_ui_run(
            "controller", ("WAIT_MS=100", "PAD_RIGHT_Y=100", "KEY_RETURN", "WAIT_MS=50",
                           "PAD_RIGHT_Y=0", "KEY_ESCAPE", "KEY_ESCAPE", "WAIT_MS=100", "KEY_ESCAPE",
                           "WAIT_MS=600", "PAD_SOUTH", "WAIT_MS=500"), library_titles=3)
        states = self.title_scroll_states(run)
        self.assertTrue(states, "the script never opened the game's page")
        self.assertEqual({offset for offset, _, _ in states}, {0}, states)

    def assert_plain_rows(self, rows: list[dict[str, str]], stdout: object) -> None:
        self.assertTrue(rows, stdout)
        for row in rows:
            with self.subTest(row=row["label"]):
                self.assertTrue(row["label"] and row["message"] and row["status"], row)
                self.assertNotIn("Not supported", row["status"])
                # Developer codes and messages stay in the log (#1280, #1302).
                self.assertNotRegex(row["message"], r"\b[A-Z][A-Z_]{3,}\b:")
                self.assertNotIn(" .", row["message"])
                self.assertNotIn("PARAM.SFO", row["message"])
                self.assertNotIn("jpn0", row["message"])
                self.assertTrue(row["message"].endswith("."), row)

    def test_next_ui_game_found_cards_use_plain_words_and_offer_add_honestly(self) -> None:
        """#1302: the three discs' cards in the next UI, with their real checks."""
        supported = self.next_ui_run("supported", ("WAIT_MS=100", "KEY_ESCAPE"))
        card, rows = self.disc_card(supported)
        self.assertEqual((card.get("kind"), card.get("add")), ("1", "1"), supported["stdout"])
        self.assert_plain_rows(rows, supported["stdout"])
        self.assertNotIn("error", [row["tone"] for row in rows],
                         "nothing beside Add to library reads as an error")
        checks = {row["label"]: row for row in rows}
        self.assertEqual(checks["Fonts"]["message"], self.FONT_SUMMARY, "short Fonts summary")
        for label, status in (("Game build", "Not built yet"), ("Game data", "Checked later"),
                              ("Fonts", "Some missing")):
            self.assertEqual((checks[label]["status"], checks[label]["tone"]), (status, "neutral"),
                             f"{label} is expected during setup")
        self.assertEqual(checks["Sound"]["tone"], "ready")
        self.assertEqual(self.screens(supported)[-1][0], "library")

        untested = self.next_ui_run("experimental", ("WAIT_MS=100", "KEY_RETURN"))
        card, rows = self.disc_card(untested)
        frames = untested["frames"]
        assert isinstance(frames, list)
        games_before = int(frames[0]["games"])
        self.assertEqual((card.get("kind"), card.get("add")), ("2", "1"), untested["stdout"])
        self.assert_plain_rows(rows, untested["stdout"])
        self.assertNotIn("error", [row["tone"] for row in rows])
        self.assertEqual(frames[-1]["view"], "library", "Add to library adds and returns")
        self.assertEqual(int(frames[-1]["games"]), games_before + 1)

        # #308: an encrypted program the user can supply a decrypted copy of
        # gets the file it needs and Check again, which reads the same disc
        # again: no picker, nothing added, the same program input.
        blocked = self.next_ui_run("experimental-blocked", ("WAIT_MS=100", "KEY_RETURN"))
        card, rows = self.disc_card(blocked)
        self.assertEqual((card.get("kind"), card.get("add"), card.get("files")), ("3", "0", "1"),
                         blocked["stdout"])
        self.assertIn("[PLAYER_UI_TEST] next_ui_disc_file name=EBOOT.elf replace=0 "
                      "source=PSP_GAME/SYSDIR/EBOOT.BIN", blocked["stdout"])
        self.assert_plain_rows(rows, blocked["stdout"])
        self.assertNotIn("Game program", [row["label"] for row in rows],
                         "the check that keeps the disc out is the card's reason, not a row")
        frames = blocked["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["picker"], "0", "Check again opens no picker")
        self.assertEqual(frames[-1]["view"], "experimental", "the card stays for its files")
        self.assertEqual(frames[-1]["input_class"], "encrypted-retail")
        self.assertEqual(frames[-1]["input_files"], "1")
        self.assertEqual(frames[-1]["games"], frames[0]["games"], "nothing is added")

        unsupported = self.next_ui_run("unsupported", ("WAIT_MS=100", "KEY_RETURN"))
        card, _ = self.disc_card(unsupported)
        self.assertEqual((card.get("kind"), card.get("add")), ("4", "0"), unsupported["stdout"])
        self.assertEqual(self.screens(unsupported)[-1][0], "library")

    FONT_SUMMARY = "Text uses stand-in fonts. For the original look, get the fonts from your PSP."

    def test_next_ui_unreadable_fonts_still_warn(self) -> None:
        run = self.next_ui_run("supported", ("WAIT_MS=100",), invalid_font_cache=True)
        _, rows = self.disc_card(run)
        fonts = next(row for row in rows if row["label"] == "Fonts")
        self.assertEqual((fonts["status"], fonts["tone"]), ("Can't read", "warning"))
        self.assertIn("import them again", fonts["message"])

    def test_next_ui_project_fonts_are_neutral(self) -> None:
        from test_font_provisioning import japanese_pgf, korean_pgf, latin_pgf

        with tempfile.TemporaryDirectory(prefix=".project-fonts-", dir=ROOT) as tmp:
            fonts = Path(tmp) / "font"
            fonts.mkdir()
            (fonts / "nkjpn.pgf").write_bytes(japanese_pgf())
            (fonts / "nkltn.pgf").write_bytes(latin_pgf())
            (fonts / "nkkr.pgf").write_bytes(korean_pgf())
            run = self.next_ui_run("supported", ("WAIT_MS=100",), runtime_root_arg=tmp)
        _, rows = self.disc_card(run)
        row = next(row for row in rows if row["label"] == "Fonts")
        self.assertEqual((row["status"], row["tone"]), ("Synthetic", "neutral"))
        self.assertEqual(row["message"], self.FONT_SUMMARY)

    def test_next_ui_verify_and_direct_add_show_whole_rows(self) -> None:
        """#4267: read the text runs after wrapping and clipping at the design size."""
        with tempfile.TemporaryDirectory(prefix=".verify-", dir=ROOT) as tmp:
            disc = Path(tmp) / "test.iso"
            create_test_iso_with_executables(disc, build_plain_mips_elf(), disc_id="TEST00001",
                                             title="Synthetic Verify Disc")
            image = disc.read_bytes()
        for view, route in (("wizard2", "verify"), ("library", "disc")):
            with self.subTest(view=view):
                run = self.next_ui_run(view, ("WAIT_MS=300",), width=1280, height=720,
                                       drop_bytes=("test.iso", image),
                                       env_extra={"NK_UI_TEST_CHECK_ROWS": "1"})
                lines = re.findall(rf"next_ui_check_text {route} (.*)", str(run["stdout"]))
                drawn = " ".join(" ".join(lines).split())
                self.assertIn(self.FONT_SUMMARY, drawn)
                self.assertIn("Sound plays through your default audio device. With no device, "
                              "the game runs silently.", drawn)

    def test_next_ui_checks_an_added_disc_once_on_a_worker(self) -> None:
        """#1731: a disc added from the game-found card is hashed once after the add, on the
        disc check worker (never the UI thread), and compared with the disc list the user
        imported, which takes precedence over the list bundled beside the player; its library
        record keeps the hashes and the tier. With no import it is compared with the bundled
        list (assets/redump), where a synthetic disc is not listed: UNKNOWN, never a pass. A
        test build without the bundled list staged beside it leaves the disc unchecked. The
        worker is held for a moment: the library draws frames meanwhile, with the check
        running."""
        with tempfile.TemporaryDirectory(prefix=".disc-check-", dir=ROOT) as tmp:
            iso_path = Path(tmp) / "synthetic.iso"
            create_test_iso_with_executables(
                iso_path, build_plain_mips_elf(), disc_id="TEST00043",
                title="Synthetic Checked Disc",
            )
            iso = iso_path.read_bytes()
        sha1 = hashlib.sha1(iso).hexdigest()
        crc = f"{zlib.crc32(iso):08x}"
        disc_list = ("<?xml version=\"1.0\"?>\n<datafile>\n<header><name>Synthetic</name>"
                     "<version>1</version></header>\n<game name=\"Synthetic Checked Disc\">"
                     f"<rom name=\"synthetic.iso\" size=\"{len(iso)}\" crc=\"{crc}\" "
                     f"sha1=\"{sha1}\"/></game>\n</datafile>\n")
        events = ("WAIT_VIEW=experimental|unsupported|supported|error,15000", "WAIT_MS=100",
                  "KEY_RETURN", "WAIT_MS=2000")
        bundled = (PLAYER_EXE.parent / "assets" / "redump" / "redump-psp.zip").is_file()
        unlisted = ("UNKNOWN", "bundled") if bundled else ("NOT_CHECKED", "none")
        for listed, (tier, source) in ((True, ("VERIFIED_RETAIL", "imported")), (False, unlisted)):
            with self.subTest(listed=listed):
                run = self.next_ui_run("library", events, drop_bytes=("source-owned.iso", iso),
                                       disc_list=disc_list if listed else None,
                                       env_extra={"NK_UI_TEST_DISC_CHECK_HOLD_MS": "700"})
                frames = run["frames"]
                stdout = run["stdout"]
                assert isinstance(frames, list) and isinstance(stdout, str)
                self.assertEqual(frames[-1]["view"], "library", stdout)
                checking = [frame for frame in frames
                            if frame["view"] == "library" and frame["disc_check"] == "1"]
                self.assertGreaterEqual(len(checking), 2, stdout)
                self.assertEqual(frames[-1]["disc_check"], "0", stdout)
                checks = re.findall(
                    r"^\[PLAYER\] DISC_CHECK disc=(\S+) result=(\S+) tier=(\S+) list=(\S+)$",
                    stdout, re.M)
                self.assertEqual(checks, [("TEST00043", "HASHED", tier, source)], stdout)
                library = run["library"]
                assert isinstance(library, dict)
                records = [game for game in library["games"] if game["disc_id"] == "TEST00043"]
                self.assertEqual(len(records), 1, library)
                self.assertEqual(records[0].get("content_sha1"), sha1)
                self.assertEqual(records[0].get("disc_verification", "NOT_CHECKED"), tier)

    # The next UI's Settings controls (player_ui_nk.h), as the frame line prints them.
    SETTINGS_FOCUS = {
        "resolution": str(0x4501), "vsync": str(0x4503), "done": str(0x450C),
        "online": str(0x450D), "notices": str(0x450E), "remove_tools": str(0x450F),
        "online_play": str(0x456C), "online_play_toggle": str(0x456D),
        "online_play_preset": str(0x456E), "online_play_server": str(0x456F),
        "online_play_port": str(0x4567), "local_play_toggle": str(0x4710),
        "discord": str(0x4556),
        "cover_art": str(0x4563), "refresh_cover_art": str(0x4564),
        "build_cache": str(0x451A), "share_libraries": str(0x451B),
        "build_speed": str(0x4555),
        "developer": str(0x4515), "back": str(0x4517), "confirm_remove": str(0x4519),
        "controller": str(0x450B), "scaling": str(0x4505),
        "launcher_fullscreen": str(0x450A), "accessibility": str(0x452C),
        "interface_size": str(0x452D), "high_contrast": str(0x452E),
        "reduce_motion": str(0x4509), "text_size": str(0x452F),
        "ace": str(0x4540), "ace_open": str(0x4541),
        "ui_sounds": str(0x4508),
        "preset": str(0x4510),
        "ace_mode": str(0x4542),
        "enhanced_picture": str((0x63 << 24) + 0x500),
        "enhanced_motion": str((0x63 << 24) + 0x504),
        "enhanced_sound": str((0x63 << 24) + 0x508),
        "enhanced_controls": str((0x63 << 24) + 0x50C),
        "enhanced_on_screen": str((0x63 << 24) + 0x510),
        "enhanced_advanced": str((0x63 << 24) + 0x514),
        "pacing": str(0x4502), "texpack_choose": str(0x455A),
        "texpack_remove": str(0x455B),
        "launcher_music": str(0x4557), "music_volume_down": str(0x4558),
        "music_volume_up": str(0x4559),
        "save_backups_down": str(0x45BA), "save_backups_up": str(0x45BB),
    }
    # From Resolution, Down passes VSync, fullscreen, scaling, Play mode and Auto save backups
    # before entering the button row at Third-party notices.
    TO_SETTINGS_BUTTONS = ("KEY_DOWN",) * 6

    def focus_trail(self, run: dict[str, object]) -> list[str]:
        """The controls the next UI focused, with repeats collapsed."""
        frames = run["frames"]
        assert isinstance(frames, list)
        trail: list[str] = []
        for frame in frames:
            if not trail or trail[-1] != frame["next_focus"]:
                trail.append(frame["next_focus"])
        return trail

    # The nickname editor's Save and Skip (or Cancel), and Settings > Nickname (#2197).
    NICKNAME_SAVE = str(0x4560)
    NICKNAME_SKIP = str(0x4561)
    SETTINGS_NICKNAME = str(0x4562)
    # A Windows build (#4896) has a Discord status row between Developer mode and Nickname on
    # Settings > Online and developer: one more Down to pass it, and one more control in a
    # focus trail. Hosts without local pipes have no such row.
    SETTINGS_DISCORD = str(0x4556)
    DISCORD_ROW_DOWNS = ("KEY_DOWN", "WAIT_MS=50") if sys.platform == "win32" else ()
    DISCORD_ROW_FOCUS = (str(0x4556),) if sys.platform == "win32" else ()

    def test_next_ui_first_launch_nickname_prompt(self) -> None:
        """#2197: the first launch asks for a nickname once. Skip (Esc) keeps the neutral
        "Player" and is remembered, so the next start does not ask; a typed nickname is
        saved. --view=nickname-prompt is the one view that shows it. Failing-before: there was
        no prompt and settings.json had no nickname."""
        skip = self.next_ui_run("nickname-prompt", ("WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=200"))
        self.assertIn(self.NICKNAME_KEY_Q, self.focus_trail(skip),
                      "the prompt opens on its keyboard's first letter")
        self.assertNotIn("QUIT_DIALOG", str(skip["stdout"]), "Esc is Skip, not quit")
        settings = skip["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "Player")
        self.assertIs(settings.get("nickname_asked"), True)
        again = self.next_ui_run("nickname-prompt", ("WAIT_MS=300",), settings=settings)
        self.assertNotIn(self.NICKNAME_KEY_Q, self.focus_trail(again), "it is asked only once")
        typed = self.next_ui_run(
            "nickname-prompt", ("WAIT_MS=300", "TEXT=Ren 7", "KEY_RETURN", "WAIT_MS=200"))
        self.assertNotIn(self.NICKNAME_KEY_Q, self.focus_trail(self.next_ui_run(
            "library", ("WAIT_MS=300",))), "any other view keeps the prompt down")
        saved = typed["settings"]
        assert isinstance(saved, dict)
        self.assertEqual(saved.get("nickname"), "Ren 7")
        self.assertIs(saved.get("nickname_asked"), True)

    def test_next_ui_settings_edits_the_nickname(self) -> None:
        """#2197, #4873: Settings > Online and developer > Nickname opens the editor on its
        keyboard. Typing on a physical keyboard moves focus to Done, so Enter saves what was
        typed; an empty Done (Backspace on nothing, then Enter) closes the editor and keeps the
        nickname as it was with no refusal; Cancel returns to the row. Failing-before: the page
        had no Nickname row."""
        run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "TEXT=Kai", "KEY_RETURN",
             "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "KEY_BACKSPACE", "KEY_RETURN",
             "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"),
            settings={"nickname": "Old name", "nickname_asked": True})
        trail = self.focus_trail(run)
        self.assertEqual(trail[:4 + len(self.DISCORD_ROW_FOCUS)],
                         [self.SETTINGS_FOCUS["developer"], *self.DISCORD_ROW_FOCUS,
                          self.SETTINGS_NICKNAME, self.NICKNAME_KEY_Q, self.NICKNAME_SAVE], trail)
        self.assertEqual(trail[-1], self.SETTINGS_NICKNAME, "Cancel returns to the row")
        self.assertNotIn("refused=1", str(run["stdout"]),
                         "empty Done does not show a refusal")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "online_settings", "the editor keeps the page")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "Kai", "Save kept it; the empty Save did too")
        # Typing stops at the 32-byte cap: 33 letters save as 32.
        capped = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "TEXT=" + "x" * 33,
             "KEY_RETURN", "WAIT_MS=100"),
            settings={"nickname": "Old name", "nickname_asked": True})
        saved = capped["settings"]
        assert isinstance(saved, dict)
        self.assertEqual(saved.get("nickname"), "x" * 32, "the editor keeps the first 32 bytes")

    # What the owner's report (#4758) is about: nothing that goes online, deletes or records is on
    # unless the player turned it on.
    NOTHING_ON = ("developer_mode", "online_play", "online_play_consented", "cover_art", "cheats",
                  "achievements", "news")

    def assert_nothing_on(self, run: dict[str, object], message: str = "") -> None:
        frames = run["frames"]
        assert isinstance(frames, list)
        for frame in frames:
            for field in self.NOTHING_ON:
                self.assertEqual(frame[field], "0", f"{field} is on in frame {frame['frame']} {message}")

    def test_next_ui_a_new_data_folder_turns_nothing_on(self) -> None:
        """#4758: with no settings file, Online play, Download cover art, Show news, Cheats,
        Achievements and the developer log are off, and so is consent for Online play. A settings file
        that says Online play is on without the consent TURN ON writes (the server it names) is
        read as off, and a different server in the consent is read as off too."""
        fresh = self.next_ui_run("library", ("WAIT_MS=100",))
        self.assert_nothing_on(fresh, "on a fresh data folder")
        for name, settings in (
            ("no consent", {"online_play": True, "online_play_server": "socom.cc"}),
            ("another server's consent", {"online_play": True, "online_play_server": "socom.cc",
                                          "online_play_consent": "elsewhere.example",
                                          "online_play_consent_card": 2}),
            ("an answer to an older card", {"online_play": True, "online_play_server": "socom.cc",
                                            "online_play_consent": "socom.cc"}),
        ):
            with self.subTest(name):
                run = self.next_ui_run("online-settings", ("WAIT_MS=100",), settings=settings)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual({frame["online_play"] for frame in frames}, {"0"})
                self.assertEqual({frame["online_play_consented"] for frame in frames}, {"0"})
        # #5842: the card says more now, so the page opens it again after an answer to an older one.
        # A question that earlier sessions saved unasked (online_play_ask_again) opens it too.
        off = {"online_play": False, "online_play_consent": ""}
        for card, extra, view in ((None, {}, "online_play_card"), (2, {}, "online_play_settings"),
                                  (2, {**off, "online_play_ask_again": True}, "online_play_card"),
                                  (2, {**off, "online_play_ask_again": False}, "online_play_settings")):
            with self.subTest(card=card, extra=extra):
                older = {"nickname": "Player", "nickname_asked": True, "online_play": True,
                         "online_play_server": "socom.cc", "online_play_consent": "socom.cc",
                         **({} if card is None else {"online_play_consent_card": card}), **extra}
                run = self.next_ui_run("online-play-settings", ("WAIT_MS=100",), settings=older)
                self.assertEqual(self.screens(run)[-1][0], view, run["stdout"])

    def test_next_ui_back_held_a_normal_click_goes_back_once(self) -> None:
        """#4758: BACK on Settings > Online and developer options sits where ONLINE AND DEVELOPER
        sits on Settings. A click held for 300 ms (a hand's click is 80 to 250) did nothing: the
        press focused BACK and its focus ring scrolled the card by a few px, which counted as a
        drag that cancels the click, so the owner clicked again and again. Each click now does one
        thing: BACK goes back and stays back, the next click on the same spot opens the page, and
        the one after goes back again; nothing the page can switch on is touched. Failing-before:
        the held click stayed on the page."""
        back, online = self.SETTINGS_FOCUS["back"], self.SETTINGS_FOCUS["online"]
        held = self.next_ui_run(
            "online-settings",
            ("WAIT_LAID_OUT=5000", f"MOUSE_ON={back}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=300",
             "MOUSE_UP", "WAIT_MS=500"),
        )
        self.assertEqual([view for view, _ in self.screens(held)], ["online_settings", "settings"])
        self.assert_nothing_on(held)
        # The pointer stays where BACK was; the next click lands on whatever is there. BACK is
        # pinned in the card's foot (its centre is 8 px above ONLINE AND DEVELOPER's top edge on
        # Settings), so the pointer is put where the two overlap: (322, 619) at 1280x720.
        again = self.next_ui_run(
            "online-settings",
            ("WAIT_LAID_OUT=5000", "MOUSE_MOVE=322,619", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60",
             "MOUSE_UP", "WAIT_MS=600",
             "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP", "WAIT_MS=600",
             "MOUSE_DOWN", "WAIT_MS=300", "MOUSE_UP", "WAIT_MS=600"),
        )
        self.assertEqual(
            [view for view, _ in self.screens(again)],
            ["online_settings", "settings", "online_settings", "settings"],
            "one click, one page change: back, open, back",
        )
        self.assert_nothing_on(again)
        self.assertEqual(self.focus_trail(again)[-1], online, "back on Settings, ONLINE has focus")

    def test_next_ui_one_click_on_online_and_developer_presses_nothing_on_its_page(self) -> None:
        """#4758, the mirror of BACK: ONLINE AND DEVELOPER on Settings sits where BACK sits on the
        page it opens. One click, quick or held, opens the page once and leaves every switch on
        it as it was; the same click does not also press BACK, a switch or a row there."""
        online = self.SETTINGS_FOCUS["online"]
        for hold_ms in (60, 300):
            with self.subTest(hold_ms=hold_ms):
                run = self.next_ui_run(
                    "settings",
                    # The row of buttons is at the page's foot: focus brings it into view.
                    ("WAIT_LAID_OUT=5000",) + self.TO_SETTINGS_BUTTONS +
                    ("WAIT_MS=400", f"MOUSE_ON={online}", "WAIT_MS=60", "MOUSE_DOWN",
                     f"WAIT_MS={hold_ms}", "MOUSE_UP", "WAIT_MS=600"),
                    settings={"nickname": "Player", "nickname_asked": True},
                )
                self.assertEqual([view for view, _ in self.screens(run)],
                                 ["settings", "online_settings"])
                self.assert_nothing_on(run)

    def press_then_change_page(self, start_view: str, press: int, change: tuple[str, ...],
                               release: int, *, env: dict[str, str] | None = None,
                               **kwargs: object) -> dict[str, object]:
        """The mouse goes down on control `press`; `change` (keys) opens the next page while it
        is still down; it then moves to control `release` of that page and lets go."""
        return self.next_ui_run(
            start_view,
            ("WAIT_LAID_OUT=5000", f"MOUSE_ON={press}", "WAIT_MS=60", "MOUSE_DOWN") + change +
            ("WAIT_MS=300", "WAIT_LAID_OUT=5000", f"MOUSE_ON={release}", "WAIT_MS=60", "MOUSE_UP",
             "WAIT_MS=500"),
            env_extra=env, **kwargs,  # type: ignore[arg-type]
        )

    def test_next_ui_a_click_that_began_on_another_page_acts_on_nothing(self) -> None:
        """#4758: the page that received the press owns the click. When the page changes under a
        held button, the release on the new page activates nothing there, whichever control it
        lands on, including the Show news row and the consent cards' buttons."""
        focus = self.SETTINGS_FOCUS
        back, cover, cheats = focus["back"], focus["cover_art"], self.SETTINGS_CHEATS
        card_on, card_not_now = self.ONLINE_PLAY_TURN_ON, self.ONLINE_PLAY_NOT_NOW
        # Online play page: the switch opens the consent card; the release lands on TURN ON. The
        # window is tall enough to show the card's buttons: a point outside the window is no
        # target (MOUSE_ON refuses it), and test_next_ui_each_switch_these_tests_aim_at_works
        # shows a fresh click on each target does what it says.
        for name, release in (("TURN ON", card_on), ("NOT NOW", card_not_now)):
            with self.subTest(f"online play switch, release on {name}"):
                run = self.press_then_change_page(
                    "online-play-settings", int(focus["online_play_toggle"]), ("KEY_RETURN",),
                    int(release), **self.TALL)
                self.assertEqual([view for view, _ in self.screens(run)],
                                 ["online_play_settings", "online_play_card"])
                self.assert_nothing_on(run)
        # The page's BACK opens Settings > Online and developer; the release lands on each switch
        # that page has where BACK was.
        for name, release in (("Download cover art", cover), ("Show news", self.SETTINGS_NEWS),
                              ("Cheats", cheats),
                              ("Online play", focus["online_play"]),
                              ("Developer mode", focus["developer"])):
            with self.subTest(f"back to the options page, release on {name}"):
                run = self.press_then_change_page(
                    "online-play-settings", int(back), ("KEY_RETURN",), int(release), **self.TALL)
                self.assertEqual([view for view, _ in self.screens(run)],
                                 ["online_play_settings", "online_settings"])
                self.assert_nothing_on(run)
        # The options page's Online play row opens the Online play page; the release lands on the
        # switch that opens the card.
        run = self.press_then_change_page("online-settings", int(focus["online_play"]),
                                          ("KEY_RETURN",), int(focus["online_play_toggle"]),
                                          **self.TALL)
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["online_settings", "online_play_settings"])
        self.assert_nothing_on(run)
        if os.name == "nt":
            run = self.press_then_change_page("online-settings", int(self.SETTINGS_ACHIEVEMENTS),
                                              ("KEY_RETURN",), int(self.ACHIEVEMENTS_AGREE),
                                              **self.TALL)
            self.assertEqual([view for view, _ in self.screens(run)],
                             ["online_settings", "achievements_card"])
            self.assert_nothing_on(run)
            self.assertNotIn("RetroAchievements is not available in a UI regression run.",
                             self.achievements_said(run),
                             "the release on AGREE AND TURN ON is not taken as a click (#4832)")

    # A window tall enough that the Online play card's buttons are on screen.
    TALL = {"width": 1920, "height": 1080}

    def test_next_ui_each_switch_these_tests_aim_at_works(self) -> None:
        """#4758: the tests that release a held click on a consent control would pass just as
        well if the control could not be clicked at all. A fresh click on each does its job."""
        focus = self.SETTINGS_FOCUS
        def click(control: object) -> tuple[str, ...]:
            return (f"MOUSE_ON={control}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP",
                    "WAIT_MS=400", "WAIT_LAID_OUT=5000")
        card = self.next_ui_run(
            "online-play-settings",
            ("WAIT_LAID_OUT=5000",) + click(focus["online_play_toggle"]) + (
                "WAIT_VIEW=online_play_card,5000", "WAIT_LAID_OUT=5000") +
            click(self.ONLINE_PLAY_NOT_NOW) + ("WAIT_MS=300",), **self.TALL)
        self.assertEqual(self.screens(card)[-1][0], "online_play_settings", "NOT NOW closes it")
        self.assert_nothing_on(card)
        turned_on = self.next_ui_run(
            "online-play-settings",
            ("WAIT_LAID_OUT=5000",) + click(focus["online_play_toggle"]) + (
                "WAIT_VIEW=online_play_card,5000", "WAIT_LAID_OUT=5000") +
            click(self.ONLINE_PLAY_TURN_ON) + ("WAIT_MS=300",), **self.TALL)
        last = turned_on["frames"][-1]  # type: ignore[index]
        self.assertEqual((last["online_play"], last["online_play_consented"]), ("1", "1"))
        # At the size the held-release tests use (#4832). Cheats can sit under the fold below
        # the Local play and Show news rows: the wheel brings it into view first.
        to_foot = ("MOUSE_MOVE=640,300", "MOUSE_WHEEL=-8", "WAIT_MS=200", "WAIT_LAID_OUT=5000")
        for name, control, scroll in (("cover_art", focus["cover_art"], ()),
                                      ("news", self.SETTINGS_NEWS, ()),
                                      ("cheats", self.SETTINGS_CHEATS, to_foot)):
            with self.subTest(name):
                run = self.next_ui_run("online-settings",
                                       ("WAIT_LAID_OUT=5000",) + scroll + click(control),
                                       **self.TALL)
                self.assertEqual(run["frames"][-1][name], "1")  # type: ignore[index]

    def test_mouse_on_refuses_a_control_outside_the_window(self) -> None:
        """#4832: MOUSE_ON refuses a laid-out control below the window until it is scrolled in."""
        settings = {"text_size": 150, "reduce_motion": True}
        compact = {"width": 800, "height": 480}
        laid_out = ("WAIT_LAID_OUT=5000",)
        cheat_db = 0x45B6  # The last row in Settings > Online and developer.
        aim = (f"MOUSE_ON={cheat_db}", "WAIT_MS=60")
        run = self.next_ui_run("online-settings", laid_out + aim,
                               settings=settings, expect_failure=True, timeout=60, **compact)
        self.assertIn("view=online_settings", str(run["stdout"]), run["stderr"])
        self.assertIn(f"MOUSE_ON control={cheat_db} outside window", str(run["stderr"]))
        self.assertIn("Invalid synthetic event script", str(run["stderr"]), run["stdout"])

        rows_below = (8 if os.name == "nt" else 7) + len(self.DISCORD_ROW_FOCUS)
        scroll = ("KEY_DOWN", "WAIT_MS=40") * rows_below + laid_out
        visible = self.next_ui_run("online-settings", laid_out + scroll + aim,
                                    settings=settings, **compact)
        self.assertEqual(self.screens(visible)[-1][0], "online_settings")

    def test_mouse_on_reaches_both_online_play_consent_buttons(self) -> None:
        """The consent card keeps both buttons in view, including at 1280 x 720."""
        focus = self.SETTINGS_FOCUS
        to_card = ("WAIT_LAID_OUT=5000", f"MOUSE_ON={focus['online_play_toggle']}", "WAIT_MS=60",
                   "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP", "WAIT_MS=400",
                   "WAIT_VIEW=online_play_card,5000", "WAIT_LAID_OUT=5000")
        for width, height in ((1280, 720), (1920, 1080)):
            for name, control in (("TURN ON", self.ONLINE_PLAY_TURN_ON),
                                  ("NOT NOW", self.ONLINE_PLAY_NOT_NOW)):
                with self.subTest(name=name, width=width, height=height):
                    run = self.next_ui_run("online-play-settings",
                                           to_card + (f"MOUSE_ON={control}", "WAIT_MS=60"),
                                           width=width, height=height)
                    self.assertEqual(self.screens(run)[-1][0], "online_play_card")

    def test_script_rejects_a_pad_button_repeat(self) -> None:
        run = self.next_ui_run("library", ("PAD_SOUTH_REPEAT",), expect_failure=True, timeout=60)
        self.assertIn("Invalid synthetic event script", str(run["stderr"]), str(run["stdout"]))

    def test_next_ui_a_click_that_began_on_the_cheat_database_page_confirms_nothing(self) -> None:
        """#4758: the cheat database's confirmation is the second step before a download. A press
        on the page's DOWNLOAD that is still held when the confirmation opens, released on its
        confirm button, starts no database download and writes no file."""
        host = "raw.githubusercontent.com"
        digest = "1" * 40
        database_url = f"https://{host}/test/fixture/{digest}/cheat.db"
        contents = b"_S TEST-00001\n_G Synthetic\n_C0 Off\n_L 0x20001000 0x00000001\n"
        entry = {
            "id": "fixture", "name": "Fixture database", "maintainer": "Fixture maintainer",
            "licence": "No licence stated", "homepage": "https://example.invalid/fixture",
            "commit": digest, "url": database_url, "size": len(contents),
            "sha256": hashlib.sha256(contents).hexdigest(),
        }
        listing = {"format": "nakagawa-cheat-db-sources", "schema_version": 1, "sources": [entry]}
        with tempfile.TemporaryDirectory(prefix=".cheat-db-", dir=ROOT) as tmp:
            folder = Path(tmp)
            (folder / "sources.json").write_text(json.dumps(listing), encoding="utf-8")
            (folder / "database.db").write_bytes(contents)
            env = {
                "NK_UI_TEST_CHEAT_DB_LIST": str(folder / "sources.json"),
                "NK_UI_TEST_CHEAT_DB_FILE": str(folder / "database.db"),
                "NK_UI_TEST_CHEAT_DB_URL": database_url,
            }
            run = self.next_ui_run(
                "online-settings",
                # Cheat database is the page's last row, under the fold at 1280x720 with the
                # Local play and Show news rows: the wheel brings it into view first.
                ("WAIT_LAID_OUT=5000", "MOUSE_MOVE=640,300", "MOUSE_WHEEL=-8", "WAIT_MS=200",
                 "WAIT_LAID_OUT=5000", f"MOUSE_ON={0x45B6}", "WAIT_MS=60", "MOUSE_DOWN",
                 "WAIT_MS=60", "MOUSE_UP", "WAIT_VIEW=cheat_db,5000", "WAIT_LAID_OUT=5000",
                 f"MOUSE_ON={0x45B7}", "WAIT_MS=60", "MOUSE_DOWN", "KEY_RETURN",
                 "WAIT_VIEW=cheat_db_confirm,5000", "WAIT_LAID_OUT=5000",
                 f"MOUSE_ON={0x45B9}", "WAIT_MS=60", "MOUSE_UP", "WAIT_MS=600"),
                env_extra=env,
            )
            self.assertIn("cheat_db_confirm", [view for view, _ in self.screens(run)])
            self.assertEqual(self.screens(run)[-1][0], "cheat_db_confirm",
                             "the release did not confirm: the page is still asking")
            self.assertNotIn(database_url, str(run["stdout"]))
            self.assertIsNone(run["cheat_db_bytes"])
            self.assert_nothing_on(run)

    def test_next_ui_a_click_that_began_on_the_removal_pages_deletes_nothing(self) -> None:
        """#4758: Remove build tools and Clear shared library cache delete files. The removal
        card's BACK sits over Build tools and cache's CLEAR button and the page's own REMOVE
        button's edge over the card's confirm button. A click that began on one page and ended
        on the other leaves the downloaded tool and the cached library where they are; the
        player's own click on CLEAR does clear it (the control exists and works)."""
        focus = self.SETTINGS_FOCUS
        clear, remove, confirm, back = (0x451C, int(focus["remove_tools"]),
                                        int(focus["confirm_remove"]), int(focus["back"]))
        def cache_kept(run: dict[str, object]) -> bool:
            return run["shared_library_cache_exists"] is True
        control = self.next_ui_run(
            "build-cache",
            ("WAIT_LAID_OUT=5000", f"MOUSE_ON={clear}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60",
             "MOUSE_UP", "WAIT_MS=400"),
            downloaded_tool_payload=True, shared_library_cache=True,
        )
        self.assertFalse(cache_kept(control), "a click on CLEAR clears the cache")
        # A held press on REMOVE; the page changes under it (the key opens the card); the
        # release lands on the card's confirm button.
        run = self.press_then_change_page(
            "build-cache", remove, ("KEY_RETURN", "WAIT_VIEW=confirm_remove_tools,5000"), confirm,
            downloaded_tool_payload=True, shared_library_cache=True)
        self.assertEqual(self.screens(run)[-1][0], "confirm_remove_tools", self.screens(run))
        self.assertTrue(run["downloaded_tool_marker_exists"])
        self.assertTrue(cache_kept(run))
        # One click on the card's BACK returns to the page and does not also press CLEAR.
        run = self.next_ui_run(
            "build-cache",
            ("WAIT_LAID_OUT=5000", f"MOUSE_ON={remove}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60",
             "MOUSE_UP", "WAIT_VIEW=confirm_remove_tools,5000", "WAIT_LAID_OUT=5000",
             f"MOUSE_ON={back}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=300", "MOUSE_UP",
             "WAIT_MS=600"),
            downloaded_tool_payload=True, shared_library_cache=True,
        )
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["build_cache", "confirm_remove_tools", "build_cache"])
        self.assertTrue(run["downloaded_tool_marker_exists"])
        self.assertTrue(cache_kept(run), "the click on BACK did not also press CLEAR")
        # The same, with the page changing under a press that is still held.
        run = self.next_ui_run(
            "build-cache",
            ("WAIT_LAID_OUT=5000", f"MOUSE_ON={remove}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60",
             "MOUSE_UP", "WAIT_VIEW=confirm_remove_tools,5000", "WAIT_LAID_OUT=5000",
             f"MOUSE_ON={back}", "WAIT_MS=60", "MOUSE_DOWN", "KEY_ESCAPE",
             "WAIT_VIEW=build_cache,5000", "WAIT_LAID_OUT=5000", f"MOUSE_ON={clear}", "WAIT_MS=60",
             "MOUSE_UP", "WAIT_MS=600"),
            downloaded_tool_payload=True, shared_library_cache=True,
        )
        self.assertEqual(self.screens(run)[-1][0], "build_cache")
        self.assertTrue(run["downloaded_tool_marker_exists"])
        self.assertTrue(cache_kept(run), "a click that began on the removal card did not press CLEAR")

    # Control ids of the consent pages (player_ui_nk.h).
    SETTINGS_ACHIEVEMENTS = str(0x455C)
    SETTINGS_CHEATS = str(0x4565)
    ONLINE_PLAY_TURN_ON = str(0x4568)
    ONLINE_PLAY_NOT_NOW = str(0x4569)
    ACHIEVEMENTS_AGREE = str(0x45B5)

    def test_next_ui_a_held_key_or_button_across_a_page_change_acts_once(self) -> None:
        """#4758: Enter held on a control that opens a page presses it once; the key's repeat and
        the pad button's own repeat (after 400 ms) do not press the control the new page has
        focused (here the Online play switch, which opens the consent card), and letting go does
        not either. The player's own second press does."""
        row = ("WAIT_LAID_OUT=5000",) + self.DISCORD_ROW_DOWNS + ("KEY_DOWN", "KEY_DOWN")
        pad_row = (("WAIT_LAID_OUT=5000",) + self.DISCORD_ROW_DOWNS +
                   ("PAD_DPAD_DOWN", "PAD_DPAD_DOWN"))
        key = self.next_ui_run(
            "online-settings",
            row + ("KEY_RETURN_HOLD", "WAIT_MS=100", "KEY_RETURN_REPEAT", "WAIT_MS=50",
                   "KEY_RETURN_REPEAT", "WAIT_MS=600", "KEY_RETURN_REPEAT", "WAIT_MS=50",
                   "KEY_RETURN_UP", "WAIT_MS=400"),
        )
        self.assertEqual([view for view, _ in self.screens(key)],
                         ["online_settings", "online_play_settings"])
        self.assert_nothing_on(key)
        pad = self.next_ui_run(
            "online-settings",
            pad_row + ("PAD_SOUTH_HOLD", "WAIT_MS=1100", "PAD_SOUTH_UP", "WAIT_MS=400"),
        )
        self.assertEqual([view for view, _ in self.screens(pad)],
                         ["online_settings", "online_play_settings"])
        self.assert_nothing_on(pad)
        second = self.next_ui_run(
            "online-settings",
            row + ("KEY_RETURN_HOLD", "WAIT_MS=100", "KEY_RETURN_UP", "WAIT_MS=300", "KEY_RETURN",
                   "WAIT_MS=300"),
        )
        self.assertEqual([view for view, _ in self.screens(second)],
                         ["online_settings", "online_play_settings", "online_play_card"],
                         "a second press of the player's own opens the card")
        self.assert_nothing_on(second)

    def test_next_ui_online_play_settings(self) -> None:
        """#1139: Settings > Online and developer > Online play stays off by default and opens
        its page. The consent card is the only way to turn it on: the switch opens the card,
        NOT NOW changes nothing, TURN ON turns it on for the server the card names, and a server
        picked from the picker opens the card for that server. The port offset's editor saves a
        value from 0 to 65535 and refuses one above. network_mode stays offline. Failing-before:
        the switch turned Online play on by itself and a preset button changed the server."""
        focus = self.SETTINGS_FOCUS
        nav = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100",
             "KEY_ESCAPE", "WAIT_MS=100"),
            settings={"nickname": "Player", "nickname_asked": True},
        )
        self.assertEqual(
            [view for view, _ in self.screens(nav)],
            ["online_settings", "online_play_settings", "online_settings"],
        )
        frames = nav["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["online_play"], "0", "online_play defaults to off")
        self.assertEqual(frames[0]["online_play_server"], "socom.cc")
        self.assertIn(focus["online_play_toggle"], self.focus_trail(nav))

        run = self.next_ui_run(
            "online-play-settings",
            ("WAIT_MS=100",
             "KEY_RETURN", "WAIT_MS=100",                 # the switch: the card for socom.cc
             "KEY_RETURN", "WAIT_MS=100",                 # NOT NOW: nothing changes
             "KEY_RETURN", "WAIT_MS=100",                 # the switch again
             "KEY_LEFT", "KEY_RETURN", "WAIT_MS=100",     # TURN ON
             "KEY_DOWN", "KEY_RETURN", "WAIT_MS=300",     # Server: the picker
             "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100",     # its second row: that server's card
             "KEY_LEFT", "KEY_RETURN", "WAIT_MS=100",     # TURN ON for it
             "KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100",   # Port offset's editor
             "TEXT=99999", "KEY_RETURN", "WAIT_MS=100",   # five digits, above 65535: refused
             "KEY_ESCAPE", "WAIT_MS=100",
             "KEY_RETURN", "WAIT_MS=100",
             "TEXT=12345", "KEY_RETURN", "WAIT_MS=100"),
            settings={"nickname": "Player", "nickname_asked": True},
        )
        run_frames = run["frames"]
        assert isinstance(run_frames, list)
        views = [view for view, _ in self.screens(run)]
        self.assertEqual(
            views,
            ["online_play_settings", "online_play_card", "online_play_settings",
             "online_play_card", "online_play_settings", "online_play_servers",
             "online_play_card", "online_play_settings"],
            run["stdout"])
        # NOT NOW left it off; only TURN ON turned it on.
        not_now = next(i for i, f in enumerate(run_frames)
                       if f["view"] == "online_play_card")
        after_not_now = next(f for f in run_frames[not_now:]
                             if f["view"] == "online_play_settings")
        self.assertEqual(after_not_now["online_play"], "0", "NOT NOW keeps Online play off")
        self.assertEqual(run_frames[-1]["view"], "online_play_settings")
        self.assertEqual(run_frames[-1]["online_play"], "1")
        self.assertEqual(run_frames[-1]["online_play_server"], "relay.arenaanywhere.site")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertIs(settings.get("online_play"), True)
        self.assertEqual(settings.get("online_play_server"), "relay.arenaanywhere.site")
        self.assertEqual(settings.get("online_play_consent"), "relay.arenaanywhere.site")
        self.assertEqual(settings.get("online_play_port_offset"), 12345)
        self.assertEqual(settings.get("network_mode"), "offline")
        trail = self.focus_trail(run)
        self.assertEqual(trail[-1], focus["online_play_port"],
                         "closing the port offset editor returns focus to its row")
        # With Online play on, opening the picker asks for PPSSPP's list: here the UI-test
        # transport, which answers nothing without NK_UI_TEST_ADHOC_LIST. Nothing goes online.
        self.assertIn("adhoc_list_request=https://metadata.ppsspp.org/adhoc-servers.json",
                      str(run["stdout"]))
        # Once: the pages and the card before TURN ON asked for nothing.
        self.assertEqual(str(run["stdout"]).count("adhoc_list_request="), 1, run["stdout"])

        # With the card's answer on file, opening the picker asks for the list.
        consented = self.next_ui_run(
            "online-play-servers", ("WAIT_MS=300",),
            settings={"nickname": "Player", "nickname_asked": True, "online_play": True,
                      "online_play_server": "socom.cc", "online_play_consent": "socom.cc",
                      "online_play_consent_card": 2})
        self.assertIn("adhoc_list_request=https://metadata.ppsspp.org/adhoc-servers.json",
                      str(consented["stdout"]))
        # A settings file that says on without the card's answer is off: the picker asks for
        # nothing.
        unconsented = self.next_ui_run(
            "online-play-servers", ("WAIT_MS=300",),
            settings={"nickname": "Player", "nickname_asked": True, "online_play": True,
                      "online_play_server": "socom.cc"})
        self.assertNotIn("adhoc_list_request", str(unconsented["stdout"]))

        # With Online play off the picker shows no list and asks for nothing.
        off = self.next_ui_run(
            "online-play-servers", ("WAIT_MS=300",),
            settings={"nickname": "Player", "nickname_asked": True})
        off_frames = off["frames"]
        assert isinstance(off_frames, list)
        self.assertEqual(off_frames[-1]["view"], "online_play_servers")
        self.assertEqual(off_frames[-1]["online_play"], "0")
        self.assertNotIn("adhoc_list_request", str(off["stdout"]))
        # A settings file that says on without the card's answer starts off.
        stale = self.next_ui_run(
            "online-play-settings", ("WAIT_MS=100",),
            settings={"nickname": "Player", "nickname_asked": True, "online_play": True,
                      "online_play_server": "socom.cc"})
        stale_frames = stale["frames"]
        assert isinstance(stale_frames, list)
        self.assertEqual(stale_frames[0]["online_play"], "0")

        # Focus moves Developer -> (Discord status, on Windows) -> Nickname -> Online play ->
        # Local play -> Download cover art -> News -> Cheats.
        order = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("KEY_DOWN", "WAIT_MS=50", "KEY_DOWN", "WAIT_MS=50", "KEY_DOWN", "WAIT_MS=50",
             "KEY_DOWN", "WAIT_MS=50", "KEY_DOWN", "WAIT_MS=50", "KEY_DOWN", "WAIT_MS=100"),
            settings={"nickname": "Player", "nickname_asked": True},
        )
        self.assertEqual(
            self.focus_trail(order),
            [focus["developer"], *self.DISCORD_ROW_FOCUS, self.SETTINGS_NICKNAME,
             focus["online_play"], focus["local_play_toggle"], focus["cover_art"],
             self.SETTINGS_NEWS, self.SETTINGS_CHEATS],
        )

    # The nickname editor's on-screen keyboard (#2197): its first letter, q, is where it opens.
    NICKNAME_KEY_BASE = 0x4570
    NICKNAME_KEY_Q = str(0x4570 + 10)

    @staticmethod
    def nickname_states(run: dict[str, object]) -> list[tuple[str, str]]:
        """What the nickname editor held while it was open, frame by frame, and the count it
        showed, with repeats collapsed."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        states: list[tuple[str, str]] = []
        for text_hex, count in re.findall(
                r"^\[PLAYER_UI_TEST\] nickname_editor frame=\d+ text_hex=([0-9a-f]*) count=(.*?)\r?$",
                stdout, re.M):
            state = (bytes.fromhex(text_hex).decode("utf-8"), count)
            if not states or states[-1] != state:
                states.append(state)
        return states

    def test_next_ui_online_play_without_a_transport_uses_the_shipped_list(self) -> None:
        """#4954: a build with no HTTPS transport names no list host on the Online play card,
        and its picker shows the shipped list and why without asking for the live one. The same
        steps with a transport name the host and ask."""
        host = "metadata.ppsspp.org"
        shipped = ("This version can't download the current server list, so it uses the list that "
                   "came with Nakagawa.")
        reason = "Live list unavailable: this version has no secure web connection."
        settings = {"nickname": "Player", "nickname_asked": True}
        consented = {**settings, "online_play": True, "online_play_server": "socom.cc",
                     "online_play_consent": "socom.cc", "online_play_consent_card": 2}
        prefix = "[PLAYER_UI_TEST] page_text "

        def drawn(run: dict[str, object]) -> str:
            return "\n".join(line[len(prefix):] for line in str(run["stdout"]).splitlines()
                             if line.startswith(prefix))

        for transport in (False, True):
            with self.subTest(transport=transport):
                env = {"NK_UI_TEST_PAGE_TEXT": "1"}
                if not transport:
                    env["NK_UI_TEST_ADHOC_LIST_NO_TRANSPORT"] = "1"
                card = self.next_ui_run("online-play-settings",
                                        ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200"),
                                        settings=settings, env_extra=env)
                self.assertEqual(self.screens(card)[-1][0], "online_play_card", card["stdout"])
                self.assertEqual(shipped in drawn(card), not transport, drawn(card))
                self.assertEqual(host in drawn(card), transport, drawn(card))
                picker = self.next_ui_run("online-play-servers", ("WAIT_MS=300",),
                                          settings=consented, env_extra=env)
                self.assertEqual("adhoc_list_request=" in str(picker["stdout"]), transport,
                                 picker["stdout"])
                self.assertEqual(reason in drawn(picker), not transport, drawn(picker))

    def test_next_ui_online_play_list_entry_needs_its_card(self) -> None:
        """#1139, maintainer decision of 2026-11-20: PPSSPP's downloaded server list may name
        any host, and no entry connects by itself. Here the list (the UI-test transport serving
        a local file; nothing goes online) names a host no shipped list has. Picking it opens the
        Online play card for it; NOT NOW leaves the server and its consent as they were, and
        only TURN ON on that card makes it the server."""
        on = {"nickname": "Player", "nickname_asked": True, "online_play": True,
              "online_play_server": "socom.cc", "online_play_consent": "socom.cc",
              "online_play_consent_card": 2}
        listed = {"servers": [{"name": "Any relay", "host": "relay-any.example.org",
                               "location": "Testland", "data_mode": "AemuPostoffice"}]}
        # Five shipped rows, the own server's, its Port offset (#5052), then the list's only row.
        to_row = ("WAIT_MS=900",) + ("KEY_DOWN", "WAIT_MS=60") * 7 + ("KEY_RETURN", "WAIT_MS=200")
        with tempfile.TemporaryDirectory(prefix=".adhoc-list-", dir=ROOT) as tmp:
            fixture = Path(tmp) / "adhoc-servers.json"
            fixture.write_text(json.dumps(listed), encoding="utf-8")
            env = {"NK_UI_TEST_ADHOC_LIST": str(fixture)}
            not_now = self.next_ui_run(
                "online-play-servers", to_row + ("KEY_RETURN", "WAIT_MS=200"),
                settings=on, env_extra=env)
            turn_on = self.next_ui_run(
                "online-play-servers", to_row + ("KEY_LEFT", "KEY_RETURN", "WAIT_MS=200"),
                settings=on, env_extra=env)
        for run in (not_now, turn_on):
            self.assertIn("online_play_card", [view for view, _ in self.screens(run)],
                          run["stdout"])
        # NOT NOW saves nothing (None: the player wrote no settings file), or keeps both.
        settings = not_now["settings"] or {}
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("online_play_server", "socom.cc"), "socom.cc",
                         "NOT NOW on the list entry's card keeps the server")
        self.assertEqual(settings.get("online_play_consent", "socom.cc"), "socom.cc",
                         "NOT NOW on the list entry's card gives it no consent")
        frames = not_now["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["online_play_server"], "socom.cc", not_now["stdout"])
        settings = turn_on["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("online_play_server"), "relay-any.example.org",
                         turn_on["stdout"])
        self.assertEqual(settings.get("online_play_consent"), "relay-any.example.org")
        self.assertEqual(settings.get("network_mode", "offline"), "offline")

    def test_next_ui_nickname_keyboard_types_with_a_controller(self) -> None:
        """#2197: the first-launch prompt's on-screen keyboard types a nickname with a
        controller alone: the d-pad moves, A types the focused key, L is Shift, Start is Done,
        and the setting holds what was typed. The count follows the text. Failing-before: the
        editor had no keys, so a controller could only skip or save the nickname in use."""
        right7 = ("PAD_DPAD_RIGHT",) * 7
        left7 = ("PAD_DPAD_LEFT",) * 7
        run = self.next_ui_run(
            "nickname-prompt",
            ("WAIT_MS=300", "PAD_LEFT_SHOULDER", "PAD_DPAD_DOWN") + right7 +
            ("PAD_SOUTH", "PAD_LEFT_SHOULDER") + left7 + ("PAD_SOUTH", "PAD_DPAD_UP") + right7 +
            ("PAD_SOUTH", "WAIT_MS=100", "PAD_START", "WAIT_MS=200"))
        trail = self.focus_trail(run)
        shown = [focus for focus in trail if focus != "0"]
        self.assertEqual(shown[0] if shown else None, self.NICKNAME_KEY_Q,
                         "the keyboard opens on its first letter")
        states = self.nickname_states(run)
        self.assertEqual([text for text, _ in states], ["", "K", "Ka", "Kai"], states)
        self.assertEqual(states[-1][1], "3 / 32 bytes", "the count follows the text")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "Kai", "Done saved what the keys typed")
        self.assertIs(settings.get("nickname_asked"), True)

    def test_next_ui_nickname_keyboard_cancel_keeps_the_nickname(self) -> None:
        """#2197: Settings > Nickname: keys typed with a controller, then Cancel (B, or the
        keyboard's own Cancel key) leaves the nickname as it was before the editor opened, and
        focus returns to the row. Failing-before: the editor had no keys to type with."""
        old = {"nickname": "Old name", "nickname_asked": True}
        open_editor = (("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
                       ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100"))
        typed = ("PAD_SOUTH", "PAD_DPAD_RIGHT", "PAD_SOUTH")
        back = self.next_ui_run("online-settings",
                                open_editor + typed + ("PAD_EAST", "WAIT_MS=100"),
                                settings=dict(old))
        key = self.next_ui_run(
            "online-settings",
            open_editor + typed + ("PAD_DPAD_LEFT",) + ("PAD_DPAD_DOWN",) * 4 +
            ("PAD_DPAD_RIGHT",) * 4 + ("PAD_SOUTH", "WAIT_MS=100"),
            settings=dict(old))
        for name, run in (("B", back), ("the Cancel key", key)):
            states = self.nickname_states(run)
            self.assertIn(("qw", "2 / 32 bytes"), states, f"{name}: the keys typed qw")
            # Cancel saves nothing; a settings.json the run did write keeps the nickname too.
            saved = run["settings"]
            nickname = saved.get("nickname") if isinstance(saved, dict) else old["nickname"]
            self.assertEqual(nickname, "Old name",
                             f"{name}: Cancel keeps the nickname from before the editor opened")
            self.assertEqual(self.focus_trail(run)[-1], self.SETTINGS_NICKNAME,
                             f"{name}: focus returns to the row")
        self.assertIn(self.NICKNAME_SKIP, self.focus_trail(key), "the Cancel key was pressed")

    # The on-screen keyboard's PASTE key (ui_keyboard.h UI_KEYBOARD_KEY_PASTE).
    NICKNAME_KEY_PASTE = str(0x4570 + 53)

    def test_next_ui_nickname_pastes_with_a_controller_and_ctrl_v(self) -> None:
        """#4542: the nickname editor pastes the clipboard's text, from the on-screen keyboard's
        PASTE key (a controller: down to the last row, right to PASTE, A) and from Ctrl+V, through
        the editor's own filter and 32-byte cap. The second paste does not fit: it is cut before
        the 2-byte e-acute that would end at byte 33, never in the middle of it, the editor says
        so, and Done saves what was taken. The harness's clipboard stands in for the system's.
        Failing before: there was no PASTE key and Ctrl+V did nothing, so the nickname stayed."""
        old = {"nickname": "Old name", "nickname_asked": True}
        run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100",
             "CLIPBOARD_HEX=" + "Kai".encode().hex()) + ("PAD_DPAD_DOWN",) * 4 +
            ("PAD_DPAD_RIGHT",) * 3 +
            ("PAD_SOUTH", "WAIT_MS=100",
             "CLIPBOARD_HEX=" + ("x" * 28 + "éz").encode().hex(), "KEY_CTRL_V",
             "WAIT_MS=100", "PAD_START", "WAIT_MS=200"),
            settings=dict(old))
        self.assertIn(self.NICKNAME_KEY_PASTE, self.focus_trail(run), "the PASTE key was pressed")
        states = self.nickname_states(run)
        self.assertIn(("Kai", "3 / 32 bytes"), states, "PASTE typed the clipboard")
        self.assertEqual(states[-1], ("Kai" + "x" * 28, "31 / 32 bytes"),
                         "Ctrl+V added what fits, whole characters only")
        self.assertEqual(self.paste_notes(run), ["none", "part"],
                         "the paste that did not fit says so")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "Kai" + "x" * 28, "Done saved the paste")

    def test_next_ui_nickname_keyboard_stops_at_32_bytes(self) -> None:
        """#2197: pressing a key past the 32-byte cap types nothing: 33 presses of q leave 32
        bytes, the count reads 32 / 32 bytes, and Done saves those 32. Failing-before: the
        editor had no keys."""
        run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100") + ("PAD_SOUTH",) * 33 +
            ("WAIT_MS=100", "PAD_START", "WAIT_MS=100"),
            settings={"nickname": "Old name", "nickname_asked": True})
        states = self.nickname_states(run)
        self.assertEqual(states[-1], ("q" * 32, "32 / 32 bytes"), states[-3:])
        self.assertTrue(all(len(text.encode("utf-8")) <= 32 for text, _ in states), states[-3:])
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "q" * 32)

    def test_next_ui_nickname_keyboard_refuses_what_the_rule_refuses(self) -> None:
        """#2197: what is typed goes through the keyboard's filter, nk_nickname_valid's rule:
        a control character (C0, DEL) leaves the text and its count as they were, and what the
        rule takes is still typed. Failing-before: the editor showed no count and kept no
        filtered text the test could read."""
        run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100", "TEXT=Ab",
             "WAIT_MS=50", "TEXT=\x01", "WAIT_MS=50", "TEXT=\x7f", "WAIT_MS=50", "TEXT=\x1b",
             "WAIT_MS=50", "TEXT=c", "WAIT_MS=50", "KEY_RETURN", "WAIT_MS=100"),
            settings={"nickname": "Old name", "nickname_asked": True})
        states = self.nickname_states(run)
        self.assertEqual(states, [("", "0 / 32 bytes"), ("Ab", "2 / 32 bytes"),
                                  ("Abc", "3 / 32 bytes")], states)
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("nickname"), "Abc")

    def test_next_ui_nickname_done_trims_spaces_and_refuses_only_spaces(self) -> None:
        """#2197 review: Done saves the typed text without the spaces around it, and a nickname
        of spaces alone is refused (nk_nickname_valid, the runtime's rule too), so the editor
        stays open and the nickname is kept. Typed both on a physical keyboard and with the
        on-screen Space key (Y). Failing-before: "   " passed the rule and was saved, and
        "  Kai  " was saved with its spaces."""
        old = {"nickname": "Old name", "nickname_asked": True}
        open_editor = (("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
                       ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100"))
        trimmed = self.next_ui_run(
            "online-settings", open_editor + ("TEXT=  Kai  ", "KEY_RETURN", "WAIT_MS=100"),
            settings=dict(old))
        self.assertIn(("  Kai  ", "7 / 32 bytes"), self.nickname_states(trimmed))
        saved = trimmed["settings"]
        assert isinstance(saved, dict)
        self.assertEqual(saved.get("nickname"), "Kai", "Done trims the spaces around the name")
        self.assertEqual(self.focus_trail(trimmed)[-1], self.SETTINGS_NICKNAME,
                         "the trimmed name was saved and the editor closed")
        for name, typed in (("a physical keyboard", ("TEXT=   ", "KEY_RETURN")),
                            ("the Space key", ("PAD_NORTH",) * 3 + ("PAD_START",))):
            with self.subTest(typed=name):
                run = self.next_ui_run("online-settings",
                                       open_editor + typed + ("WAIT_MS=200",),
                                       settings=dict(old))
                states = self.nickname_states(run)
                self.assertIn(("   ", "3 / 32 bytes"), states, f"{name}: three spaces were typed")
                saved = run["settings"]
                nickname = saved.get("nickname") if isinstance(saved, dict) else old["nickname"]
                self.assertEqual(nickname, "Old name", f"{name}: spaces alone are not saved")
                self.assertEqual(states[-1], ("   ", "3 / 32 bytes"),
                                 f"{name}: the refused Done keeps the editor open as it was")
                self.assertNotEqual(self.focus_trail(run)[-1], self.SETTINGS_NICKNAME,
                                    f"{name}: the editor did not close")
                self.assertIn("refused=1", str(run["stdout"]),
                              f"{name}: spaces alone shows the refusal")

    def test_next_ui_nickname_done_with_nothing_typed_keeps_shown_name(self) -> None:
        """#4873: Done with nothing typed keeps what the field shows, both on the first-launch
        prompt (keeps Player and marks nickname_asked, no refusal) and in Settings (keeps the
        current non-default nickname and closes the editor, no refusal). Only spaces typed on the
        first-launch prompt is still refused. Failing-before: Done with nothing typed refused and
        kept the prompt/editor open."""
        first = self.next_ui_run("nickname-prompt", ("WAIT_MS=300", "PAD_START", "WAIT_MS=200"))
        self.assertIn(self.NICKNAME_KEY_Q, self.focus_trail(first),
                      "the first-launch prompt opened")
        self.assertNotIn("refused=1", str(first["stdout"]),
                         "first-launch Done with nothing typed shows no refusal")
        saved_first = first["settings"]
        self.assertIsInstance(saved_first, dict, "first-launch Done with nothing typed saves")
        assert isinstance(saved_first, dict)
        self.assertEqual(saved_first.get("nickname"), "Player")
        self.assertIs(saved_first.get("nickname_asked"), True)
        again = self.next_ui_run("nickname-prompt", ("WAIT_MS=300",), settings=saved_first)
        self.assertNotIn(self.NICKNAME_KEY_Q, self.focus_trail(again),
                         "the prompt does not come back after Done with nothing typed")

        # fps_cap marks the file as the settings the run reads back, so the saved nickname is
        # read even when nothing is written (#4911).
        old = {"nickname": "Old name", "nickname_asked": True, "fps_cap": 0}
        settings_run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS + ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100",
             "PAD_START", "WAIT_MS=200"),
            settings=dict(old))
        self.assertNotIn("refused=1", str(settings_run["stdout"]),
                         "Settings Done with nothing typed shows no refusal")
        self.assertEqual(self.focus_trail(settings_run)[-1], self.SETTINGS_NICKNAME,
                         "Settings Done with nothing typed closes the editor")
        saved_settings = settings_run["settings"]
        self.assertIsInstance(saved_settings, dict, "the settings file is read back")
        assert isinstance(saved_settings, dict)
        self.assertEqual(saved_settings.get("nickname"), "Old name",
                         "Settings Done with nothing typed keeps the nickname")

        spaces_first = self.next_ui_run(
            "nickname-prompt", ("WAIT_MS=300", "TEXT=   ", "KEY_RETURN", "WAIT_MS=200"))
        self.assertIn("refused=1", str(spaces_first["stdout"]),
                      "first-launch spaces alone is still refused")
        self.assertEqual(self.nickname_states(spaces_first)[-1], ("   ", "3 / 32 bytes"),
                         "first-launch spaces alone keeps the prompt open")
        self.assertFalse(isinstance(spaces_first["settings"], dict) and
                         spaces_first["settings"].get("nickname_asked") is True,
                         "first-launch spaces alone does not mark the prompt answered")

    def test_next_ui_port_and_server_editors_still_refuse_empty_done(self) -> None:
        """#4873: the port offset and custom server editors share the nickname editor widget,
        and an empty Done there must still be refused and keep the editor open."""
        focus = self.SETTINGS_FOCUS
        port_run = self.next_ui_run(
            "online-play-settings",
            ("WAIT_MS=100", "KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100",
             "PAD_START", "WAIT_MS=200"),
            settings={"nickname": "Player", "nickname_asked": True})
        self.assertIn("refused=1", str(port_run["stdout"]),
                      "port editor refuses an empty Done")
        self.assertNotEqual(self.focus_trail(port_run)[-1], focus["online_play_port"],
                            "port editor stays open after an empty Done")
        self.assertEqual(self.nickname_states(port_run)[-1], ("", "0 / 5 bytes"),
                         "port editor still shows empty text while open")

        server_run = self.next_ui_run(
            "online-play-servers",
            ("WAIT_MS=200",) + ("KEY_DOWN", "WAIT_MS=60") * 5 +
            ("KEY_RETURN", "WAIT_MS=100", "PAD_START", "WAIT_MS=200"),
            settings={"nickname": "Player", "nickname_asked": True})
        self.assertIn("refused=1", str(server_run["stdout"]),
                      "server editor refuses an empty Done")
        self.assertNotEqual(self.focus_trail(server_run)[-1], focus["online_play_server"],
                            "server editor stays open after an empty Done")
        self.assertNotIn("online_play_card", [view for view, _ in self.screens(server_run)],
                         "server editor does not open the consent card on empty Done")

    def test_next_ui_nickname_physical_tab_moves_focus_and_is_not_shift(self) -> None:
        """#2197 review N3: a physical Tab is the toolkit's focus cycle (NK_UI_EV_CYCLE) in the
        nickname editor as everywhere, not Shift: L and R (NK_UI_EV_TAB) are Shift, and the Q
        and E keys that also mean TAB elsewhere type their letters here. Tab moves focus off q,
        and A then types a lowercase letter."""
        run = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
            ("PAD_DPAD_DOWN", "PAD_SOUTH", "WAIT_MS=100", "KEY_TAB", "WAIT_MS=50",
             "PAD_SOUTH", "WAIT_MS=50", "TEXT=qe", "WAIT_MS=100"),
            settings={"nickname": "Old name", "nickname_asked": True})
        trail = self.focus_trail(run)
        at_q = trail.index(self.NICKNAME_KEY_Q)
        self.assertEqual(trail[at_q + 1:at_q + 2], [str(0x4570 + 11)],
                         f"Tab moves focus from q to the next key, w: {trail}")
        states = self.nickname_states(run)
        self.assertEqual([text for text, _ in states], ["", "w", "wqe"],
                         f"Tab did not turn Shift on, and q and e typed letters: {states}")

    def bare_screenshot(self, view: str,
                        settings: dict[str, object] | None) -> tuple[bytes, object]:
        """A bare ``--screenshot=<bmp> --view=<view>`` run, as tools/capture_native_screenshots.py
        starts the player: no --ui-test-* option, on a throwaway data root that has a
        settings.json only when one is given. Its pixels, and the settings it left behind."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-test-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            localappdata = scratch / "localappdata"
            runtime_root = scratch / "runtime"
            localappdata.mkdir()
            runtime_root.mkdir()
            config = (localappdata / "Nakagawa" / "config" if os.name == "nt"
                      else scratch / "data" / "Nakagawa" / "config")
            if settings is not None:
                config.mkdir(parents=True)
                (config / "settings.json").write_text(
                    json.dumps({"schema_version": 2, **settings}), encoding="utf-8")
            env = os.environ.copy()
            env.update({
                "SDL_VIDEODRIVER": "dummy", "SDL_RENDER_DRIVER": "software",
                "APPDATA": str(scratch), "LOCALAPPDATA": str(localappdata),
                "USERPROFILE": str(scratch), "HOME": str(scratch),
                "XDG_CONFIG_HOME": str(scratch / "config"), "XDG_DATA_HOME": str(scratch / "data"),
                "XDG_CACHE_HOME": str(scratch / "cache"),
            })
            bmp = scratch / "shot.bmp"
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--screenshot={bmp}", f"--view={view}",
                 f"--runtime-root={runtime_root}", "--width=1280", "--height=720"],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=120, check=False)
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertTrue(bmp.is_file(), completed.stdout)
            saved_path = config / "settings.json"
            saved = (json.loads(saved_path.read_text(encoding="utf-8"))
                     if saved_path.is_file() else None)
            return read_bmp(bmp)[3], saved

    def test_bare_screenshot_view_never_shows_the_nickname_prompt(self) -> None:
        """#2197 review B1: a bare --screenshot --view run on a fresh data root captures the page
        it names, never the first-launch nickname prompt over it, and records no answer;
        --view=nickname-prompt is the one view that shows it. Failing-before: the prompt
        opened over every such run, so a fresh root's frame differed from an answered one's.

        Review N1: whether the next UI runs here is the font-independent UI_NEXT_ACTIVE marker,
        as the other next-UI tests read it, never the frames themselves. A missing marker fails,
        on every host (assert_next_ui_active), and with the next UI running, a prompt view that
        draws the same frame as the answered one is a failure.

        Review S1: both roots turn Reduce motion on (``reduce_motion_choice``), which holds every
        animation and transition still, so the frame a run captures does not depend on how far
        a busy host let its clock run before the capture. The fresh root is still one that has
        not answered the prompt: a settings.json without ``nickname_asked`` reads as not asked,
        as a missing file does."""
        self.assert_next_ui_active(self.run_player("empty")["stdout"])
        fresh_root = {"reduce_motion_choice": "on"}
        answered = {**fresh_root, "nickname_asked": True}
        prompt_fresh, _ = self.bare_screenshot("nickname-prompt", fresh_root)
        prompt_answered, _ = self.bare_screenshot("nickname-prompt", answered)
        self.assertTrue(prompt_fresh != prompt_answered, "the prompt view drew no prompt")
        for view in ("settings", "library"):
            with self.subTest(view=view):
                fresh, saved = self.bare_screenshot(view, fresh_root)
                reference, _ = self.bare_screenshot(view, answered)
                self.assertEqual(fresh, reference, "the fresh root's frame shows the prompt")
                self.assertFalse(isinstance(saved, dict) and saved.get("nickname_asked") is True,
                                 "holding the prompt down is not saved as an answer")

    @staticmethod
    def preset_lines(run: dict[str, object]) -> list[dict[str, str]]:
        """The global Graphics preset row and its note on Settings > Enhanced (#2150)."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        prefix = "[PLAYER_UI_TEST] next_ui_settings_preset "
        lines = []
        for line in stdout.splitlines():
            if line.startswith(prefix):
                value, note = line[len(prefix):].split("|", 1)
                lines.append({"value": value[len("value="):], "note": note[len("note="):]})
        return lines

    def test_next_ui_graphics_preset_writes_its_settings(self) -> None:
        """#2150: Graphics preset is the first row on Settings > Enhanced. It cycles the same
        global preset from Custom to Low and Medium, while keeping the library part values."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 +
            ("KEY_RETURN", "WAIT_MS=100") + ("KEY_RETURN", "WAIT_MS=100") * 2 +
            ("KEY_ESCAPE", "WAIT_MS=100"),
        )
        self.assertIn(focus["preset"], self.focus_trail(run),
                      "Settings > Enhanced opens on Graphics preset")
        lines = self.preset_lines(run)
        self.assertEqual([line["value"] for line in lines], ["Custom", "Low", "Medium"],
                         run["stdout"])
        self.assertEqual((lines[0]["note"],), ("",),
                         "a new library starts on Custom, with the page's own line")
        medium = lines[-1]
        self.assertEqual(medium["note"],
                         "Medium is used in Enhanced and Ace, with crisp text and FSR 1 on. "
                         "Authentic uses your settings.")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("graphics_preset"), "medium", "two steps: Low, then Medium")
        # The rows are the new library's own, not Medium's 2x: only sessions take a preset.
        self.assertEqual(settings.get("resolution_scale"), 1, "the Resolution row is unchanged")
        self.assertEqual(settings.get("present_scaling"), "sharp")
        self.assertIs(settings.get("vsync"), True)
        self.assertIs(settings.get("fullscreen"), False)

    def test_next_ui_graphics_preset_ultra_note_and_custom_on_edit(self) -> None:
        """#2150: Ultra's row reads Ultra and its note names the Enhanced parts it turns on,
        High's the one it turns off; editing a row the preset sets (Resolution, on the main
        Settings page) makes it Custom and the note goes. The preset's row is on Settings >
        Enhanced now, so the run leaves that page for Resolution and opens it again to read the
        row."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 +
            ("KEY_RETURN", "WAIT_MS=100") + ("KEY_RETURN", "WAIT_MS=100") * 4 +
            ("KEY_ESCAPE", "WAIT_MS=100") + ("KEY_UP",) * 4 +
            ("KEY_RETURN", "WAIT_MS=100") + ("KEY_DOWN",) * 4 +
            ("KEY_RETURN", "WAIT_MS=150", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        trail = self.focus_trail(run)
        self.assertIn(focus["preset"], trail)
        self.assertIn(focus["resolution"], trail[trail.index(focus["preset"]):],
                      "Up returns to Resolution")
        lines = self.preset_lines(run)
        self.assertEqual([line["value"] for line in lines],
                         ["Custom", "Low", "Medium", "High", "Ultra", "Custom"],
                         run["stdout"])
        ultra = lines[4]
        self.assertIn("Ultra is used in Enhanced and Ace", ultra["note"])
        self.assertIn("with crisp text, FSR 1 and full 32-bit color on", ultra["note"])
        self.assertIn("Authentic uses your settings", ultra["note"])
        self.assertIn("with crisp text on and FSR 1 off", lines[3]["note"])
        self.assertEqual((lines[-1]["note"],), ("",),
                         "an edited row makes the preset Custom and its note goes")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("graphics_preset"), "custom")
        self.assertEqual(settings.get("resolution_scale"), 2, "Resolution stepped from 1x to 2x")

    def test_next_ui_settings_save_backup_buttons_are_saved(self) -> None:
        """Both Auto save backups buttons update the saved count."""
        for tabs, control, initial, expected in (
            (5, "save_backups_down", 1, 0),
            (6, "save_backups_up", 19, 20),
        ):
            with self.subTest(control=control):
                run = self.next_ui_run(
                    "settings",
                    ("WAIT_MS=100",) + ("KEY_TAB", "WAIT_MS=40") * tabs +
                    ("KEY_RETURN", "WAIT_MS=100"),
                    settings={"save_backup_keep": initial},
                )
                self.assertEqual(self.focus_trail(run)[-1], self.SETTINGS_FOCUS[control])
                settings = run["settings"]
                assert isinstance(settings, dict)
                self.assertEqual(settings.get("save_backup_keep"), expected)

    def test_next_ui_settings_changes_are_saved_and_done_returns(self) -> None:
        """#1302: Settings in the next UI runs the same handlers and saves each change."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100", "KEY_RETURN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE"),
        )
        self.assertEqual(self.focus_trail(run)[:2], [focus["resolution"], focus["vsync"]],
                         "Settings opens on Resolution, then VSync")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("schema_version"), 2)
        self.assertEqual(settings.get("resolution_scale"), 2, "Resolution steps 1x to 2x")
        self.assertEqual(settings.get("fps_cap"), -1, "Frame pacing stays unchanged here")
        self.assertIs(settings.get("vsync"), False, "VSync changes on its own Settings row")
        self.assertIs(settings.get("ui_sounds"), False, "launcher sounds are off by default")
        self.assertEqual(self.screens(run)[-1][0], "library")
        # Frame pacing names PSP timing or no extra cap, never a fixed frame-rate cap.
        launcher = (ROOT / "src" / "player" / "ui" / "player_ui_nk.c").read_text(
            encoding="utf-8")
        self.assertRegex(launcher, r"fps_cap < 0\s*\? NK_UI_STR\(SETTINGS_PACING_PSP_TIMING\)"
                                   r"\s*: NK_UI_STR\(SETTINGS_PACING_NO_EXTRA_CAP\)")
        catalog = (ROOT / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        self.assertIn('#define NK_UI_EN_SETTINGS_PACING_PSP_TIMING "PSP timing"', catalog)
        self.assertIn('#define NK_UI_EN_SETTINGS_PACING_NO_EXTRA_CAP "No extra cap"', catalog)
        for source in sorted((ROOT / "src" / "player").rglob("*.c")):
            text = source.read_text(encoding="utf-8").upper()
            self.assertNotIn("30 FPS CAP", text, source.name)
            self.assertNotIn("60 FPS CAP", text, source.name)

        done = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS + ("KEY_LEFT", "KEY_LEFT", "KEY_RETURN"),
        )
        self.assertIn(focus["done"], self.focus_trail(done))
        self.assertEqual(self.screens(done), [("settings", "1"), ("library", "1")],
                         "Done saves and returns to the library")

        tabs = self.next_ui_run(
            "settings", ("WAIT_MS=100", "MOUSE_MOVE=400,30", "MOUSE_DOWN", "MOUSE_UP")
        )
        self.assertEqual(self.screens(tabs), [("settings", "1"), ("library", "3")],
                         "the ABOUT tab on Settings closes it and opens About")

    # Settings > Online and developer: Download cover art, Show news, Cheats, then the
    # RetroAchievements switch (#1316) where the platform has a credential store.
    SETTINGS_COVER_ART = str(0x4563)
    SETTINGS_NEWS = str(0x4513)
    SETTINGS_CHEATS = str(0x4565)
    SETTINGS_ACHIEVEMENTS = str(0x455C)

    ACHIEVEMENTS_AGREE = str(0x45B5)
    ACHIEVEMENTS_NOT_NOW = str(0x455F)
    ACHIEVEMENTS_USERNAME = str(0x45B0)
    ACHIEVEMENTS_PASSWORD = str(0x45B1)
    ACHIEVEMENTS_SIGN_IN = str(0x45B2)
    ACHIEVEMENTS_SIGN_IN_CANCEL = str(0x45B3)

    def achievements_said(self, run: dict[str, object]) -> list[str]:
        """The RetroAchievements status lines a run showed. Nothing turns it on in the run, nor
        is it saved as on: the achievements-sign-in view is a preview with the switch off
        (#1316 review; before, that view turned the switch on itself)."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        self.assertNotRegex(stdout, r"achievements frame=\d+ enabled=1")
        settings = run.get("settings") or {}
        assert isinstance(settings, dict)
        self.assertIsNot(settings.get("achievements_enabled"), True)
        return [bytes.fromhex(status).decode("utf-8") for status in re.findall(
            r"\[PLAYER_UI_TEST\] achievements frame=\d+ enabled=\d status_hex=([0-9a-f]+)",
            stdout)]

    def test_next_ui_achievements_switch_opens_the_consent_card(self) -> None:
        """#1316: the Achievements switch opens the launcher's consent card, not a Windows
        message box. Its focus starts on NOT NOW, which changes nothing; Esc does the same.
        AGREE AND TURN ON is refused in a UI regression run, which stays offline, so nothing
        is ever enabled or saved. Where the feature cannot run (no credential store), the row
        is its reason, not a switch.

        Failing before: the switch, refused in a regression run, opened no page; outside one
        it opened SDL's message box (player_achievements_consent)."""
        focus = self.SETTINGS_FOCUS
        to_switch = (("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS +
                     ("KEY_LEFT", "KEY_RETURN", "WAIT_MS=100", "WAIT_LAID_OUT=5000") +
                     ("KEY_DOWN",) * (7 + len(self.DISCORD_ROW_FOCUS)) +
                     ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200"))
        not_now = self.next_ui_run("settings", to_switch + ("KEY_RETURN", "WAIT_MS=200"))
        said = self.achievements_said(not_now)
        trail = self.focus_trail(not_now)
        if os.name != "nt":
            self.assertNotIn(self.SETTINGS_ACHIEVEMENTS, trail)
            self.assertEqual(
                said, [catalog_text("SHARED_ACHIEVEMENTS_CREDENTIALS_UNAVAILABLE")],
                "no credential store here: the row is its reason, and nothing is asked")
            return
        at = trail.index(self.SETTINGS_ACHIEVEMENTS)
        self.assertEqual(
            trail[at - 7 - len(self.DISCORD_ROW_FOCUS):at + 2],
            [focus["developer"], *self.DISCORD_ROW_FOCUS, self.SETTINGS_NICKNAME,
             focus["online_play"], focus["local_play_toggle"], self.SETTINGS_COVER_ART,
             self.SETTINGS_NEWS, self.SETTINGS_CHEATS, self.SETTINGS_ACHIEVEMENTS,
             self.ACHIEVEMENTS_NOT_NOW],
            "the keyboard reaches the Achievements switch, and the card opens on NOT NOW")
        views = [view for view, _ in self.screens(not_now)]
        self.assertIn("achievements_card", views, "the switch opens the consent card")
        self.assertEqual(views[-1], "online_settings", "NOT NOW returns to the page")
        self.assertIn(self.ACHIEVEMENTS_NOT_NOW, trail, "the card's focus starts on NOT NOW")
        self.assertEqual(said, ["Sign in to connect.", "RetroAchievements was not turned on."])

        agree = self.next_ui_run(
            "settings", to_switch + ("KEY_LEFT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200",
                                     "KEY_ESCAPE", "WAIT_MS=200"))
        self.assertIn(self.ACHIEVEMENTS_AGREE, self.focus_trail(agree))
        self.assertEqual(
            self.achievements_said(agree),
            ["Sign in to connect.", "RetroAchievements is not available in a UI regression run.",
             "RetroAchievements was not turned on."],
            "AGREE is refused before anything starts; Esc then leaves the card as NOT NOW does")
        self.assertEqual([view for view, _ in self.screens(agree)][-1], "online_settings")

    @unittest.skipUnless(os.name == "nt", "the sign-in page needs Windows Credential Manager")
    def test_next_ui_achievements_sign_in_page_types_with_the_on_screen_keyboard(self) -> None:
        """#1316: the sign-in page is the launcher's own, not Windows' credential dialog.
        Username and Password each open the on-screen keyboard editor; a keyboard types there
        too, the password shows as stars, and SIGN IN (refused in a UI regression run, which
        stays offline) is reached by the keyboard once both are filled. Esc leaves the page.

        Failing before: there was no such page; Sign in called CredUIPromptForCredentialsW."""
        run = self.next_ui_run(
            "achievements-sign-in",
            ("WAIT_MS=100", "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_MS=100",
             "TEXT=player_one", "KEY_RETURN", "WAIT_MS=100",
             "KEY_DOWN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
             "TEXT=hunter2", "KEY_RETURN", "WAIT_MS=200",
             "KEY_RETURN", "WAIT_MS=200", "KEY_ESCAPE", "WAIT_MS=200"))
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        self.assertNotIn("hunter2", stdout, "the password is never printed")
        self.assertNotIn("hunter2".encode().hex(), stdout,
                         "nor its bytes: the editor reports a password as its stars")
        self.assertIn("text_hex=" + "2a" * 7 + " ", stdout,
                      "the open password editor reports one star per character")
        trail = self.focus_trail(run)
        for control in (self.ACHIEVEMENTS_USERNAME, self.ACHIEVEMENTS_PASSWORD,
                        self.ACHIEVEMENTS_SIGN_IN):
            self.assertIn(control, trail)
        self.assertLess(trail.index(self.ACHIEVEMENTS_PASSWORD),
                        trail.index(self.ACHIEVEMENTS_SIGN_IN),
                        "Done on the password moves the focus to SIGN IN")
        self.assertEqual(
            self.achievements_said(run)[-1],
            "RetroAchievements is not available in a UI regression run.",
            "SIGN IN is refused in a regression run, before anything is sent")
        views = [view for view, _ in self.screens(run)]
        self.assertEqual(views[0], "achievements_sign_in")
        self.assertEqual(views[-1], "online_settings", "Esc leaves the sign-in page")

    @unittest.skipUnless(os.name == "nt", "the sign-in page needs Windows Credential Manager")
    def test_next_ui_achievements_password_pastes_up_to_its_cap(self) -> None:
        """#4542 (WCAG 2.2 3.3.8): a password manager's password can be pasted into the sign-in
        form's password with Ctrl+V. It goes through the field's filter and 255-byte cap: 254
        bytes, then a 2-byte e-acute that would end at byte 256, so the paste stops before it
        and the editor says something was left out. The password shows as stars only; neither
        it nor its bytes are ever printed. The harness's clipboard stands in for the system's.
        Failing before: Ctrl+V did nothing and the field stayed empty."""
        secret = ("Tr0ub4dor&3 " * 22)[:254]
        clipboard = secret + "étail"
        run = self.next_ui_run(
            "achievements-sign-in",
            ("WAIT_MS=100", "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_MS=100",
             "TEXT=player_one", "KEY_RETURN", "WAIT_MS=100",
             "KEY_DOWN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
             "CLIPBOARD_HEX=" + clipboard.encode().hex(), "KEY_CTRL_V", "WAIT_MS=200",
             "KEY_RETURN", "WAIT_MS=200", "KEY_ESCAPE", "WAIT_MS=200"))
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        self.assertNotIn(secret[:12], stdout, "the pasted password is never printed")
        self.assertNotIn(secret[:12].encode().hex(), stdout, "nor its bytes")
        self.assertIn("text_hex=" + "2a" * 254 + " count=254 / 255 bytes", stdout,
                      "254 bytes pasted, shown as one star each; the e-acute did not fit")
        self.assertEqual(self.paste_notes(run), ["none", "none", "part"],
                         "the username editor, then the password editor, which says part of "
                         "the paste was left out")
        trail = self.focus_trail(run)
        self.assertLess(trail.index(self.ACHIEVEMENTS_PASSWORD),
                        trail.index(self.ACHIEVEMENTS_SIGN_IN),
                        "Done after the paste moves the focus to SIGN IN")

    @unittest.skipUnless(os.name == "nt", "the sign-in page needs Windows Credential Manager")
    def test_next_ui_achievements_sign_in_cancelled_or_empty_sends_nothing(self) -> None:
        """#1316: leaving sign-in with nothing typed returns to the settings page, still signed
        out, with nothing sent. The username editor opens and is cancelled empty; the window
        loses and regains the focus (clicking away, which left Windows' credential dialog behind
        a launcher that had stopped answering); with both fields empty SIGN IN is disabled, so
        the keyboard passes it from Password to CANCEL, which leaves the page. The player goes
        on running and quits only when the run ends.

        Failing before: there was no such page; Sign in blocked the launcher's event loop in
        CredUIPromptForCredentialsW, a dialog with no owner window."""
        run = self.next_ui_run(
            "achievements-sign-in",
            ("WAIT_MS=100", "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_MS=100",
             "KEY_ESCAPE", "WAIT_MS=100", "FOCUS_LOST", "WAIT_MS=100", "FOCUS_GAINED",
             "WAIT_MS=100", *(("KEY_DOWN", "WAIT_MS=100") * 2), "KEY_RETURN", "WAIT_MS=200"))
        said = self.achievements_said(run)
        self.assertEqual(said, ["Sign in to connect."],
                         "nothing is sent, and no sign-in is even attempted")
        trail = self.focus_trail(run)
        at = trail.index(self.ACHIEVEMENTS_USERNAME)
        self.assertEqual(trail[at + 2:at + 5],
                         [self.ACHIEVEMENTS_USERNAME, self.ACHIEVEMENTS_PASSWORD,
                          self.ACHIEVEMENTS_SIGN_IN_CANCEL],
                         "the editor's Cancel returns to Username; the empty form's SIGN IN is "
                         "passed over for CANCEL")
        self.assertNotIn(self.ACHIEVEMENTS_SIGN_IN, trail, "an empty SIGN IN takes no focus")
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["achievements_sign_in", "online_settings"],
                         "the editor's Cancel stays on the page; CANCEL returns to settings")

    # #4760: a run that names NK_UI_TEST_ACH_DIR answers RetroAchievements' requests from that
    # folder's files. The account and its token are made up for the test.
    ACH_TOKEN = "Fixture0Token000"
    ACH_LOGIN_OK = json.dumps({"Success": True, "User": "player_one", "Token": ACH_TOKEN,
                               "Score": 0, "SoftcoreScore": 0, "Messages": 0}).encode()
    ACH_SIGN_IN_REQUEST = re.compile(
        r"method=POST url=https://retroachievements\.org/dorequest\.php "
        r"allow=retroachievements\.org content_type=application/x-www-form-urlencoded "
        r"user_agent=NakagawaRecomp/\S+ \([^()]+\) rcheevos/\S+ fields=r,u,p")

    @staticmethod
    def achievements_statuses(run: dict[str, object]) -> list[str]:
        """Each RetroAchievements status line a run showed, decoded, in order."""
        return [bytes.fromhex(status).decode("utf-8") for status in re.findall(
            r"\[PLAYER_UI_TEST\] achievements frame=\d+ enabled=\d status_hex=([0-9a-f]+)",
            str(run["stdout"]))]

    def achievements_switch_steps(self) -> tuple[str, ...]:
        """Settings, then Online and developer, then a press on the Achievements switch."""
        return (("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS +
                ("KEY_LEFT", "KEY_RETURN", "WAIT_MS=100", "WAIT_LAID_OUT=5000") +
                ("KEY_DOWN",) * (7 + len(self.DISCORD_ROW_FOCUS)) +
                ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200"))

    def achievements_sign_in_from_files(self, answer: bytes | None,
                                        final_url: str | None = None) -> dict[str, object]:
        """One run (#4760): the Achievements switch, AGREE, then the sign-in form filled in and
        sent. The sign-in's answer is the file login2.json holding answer (no file when None);
        final_url, when given, is where the transport says the answer came from. The run sends
        one request, prints neither the password nor the token, and finds no token stored."""
        steps = self.achievements_switch_steps() + ("KEY_LEFT", "WAIT_MS=100", "KEY_RETURN",
                             "WAIT_VIEW=achievements_sign_in,5000", "WAIT_LAID_OUT=5000",
                             "KEY_RETURN", "WAIT_MS=100", "TEXT=player_one", "KEY_RETURN",
                             "WAIT_MS=100", "KEY_DOWN", "WAIT_MS=100", "KEY_RETURN",
                             "WAIT_MS=100", "TEXT=hunter2", "KEY_RETURN", "WAIT_MS=200",
                             "KEY_RETURN", "WAIT_MS=2000")
        with tempfile.TemporaryDirectory(prefix=".achievements-", dir=ROOT) as tmp:
            folder = Path(tmp)
            if answer is not None:
                (folder / "login2.json").write_bytes(answer)
            env = {"NK_UI_TEST_ACH_DIR": str(folder)}
            if final_url is not None:
                env["NK_UI_TEST_ACH_FINAL_URL"] = final_url
            run = self.next_ui_run("settings", steps, env_extra=env)
        stdout = str(run["stdout"])
        requests = re.findall(r"\[PLAYER_UI_TEST\] ach_request (.*)", stdout)
        self.assertEqual(len(requests), 1, f"one sign-in sends one request: {requests}")
        self.assertRegex(requests[0], r"\A" + self.ACH_SIGN_IN_REQUEST.pattern + r"\Z",
                         "the sign-in's POST to the API host, only that host allowed, with the "
                         "form's content type and the client's user agent")
        for secret in ("hunter2", self.ACH_TOKEN):
            self.assertNotIn(secret, stdout, "no password or token is printed")
            self.assertNotIn(secret.encode().hex(), stdout, "nor its bytes")
        self.assertIn("[PLAYER_UI_TEST] ach_credential read=0", stdout,
                      "AGREE asks the run's own store for a token, and it holds none")
        return run

    def test_next_ui_achievements_sign_in_runs_the_players_request_leg(self) -> None:
        """#4760: a run that names NK_UI_TEST_ACH_DIR turns RetroAchievements on and signs in
        through the player's own request leg (player_ach_http_thread_main). Its one request is
        answered from that folder's files, so nothing is sent, and the token is kept in the run's
        memory, not the PC's credential store. An answer the transport says came from another
        host, one over the 4 MiB limit, a refusal, a web page and no answer at all each fail the
        sign-in and store nothing. The first two hold a good answer, so only the leg's own checks
        refuse them; the same answer from another address on the API host is taken. Without
        NK_UI_TEST_ACH_DIR a run that offers the switch still refuses it and sends nothing.

        Failing before: a UI regression run refused AGREE ("RetroAchievements is not available in
        a UI regression run."); the leg had no seam and could only send through WinHTTP; and on
        a PC without a credential store the switch was not offered at all."""
        signed_in = self.achievements_sign_in_from_files(self.ACH_LOGIN_OK)
        self.assertEqual(self.achievements_statuses(signed_in),
                         ["Sign in to connect.", "Signing in.", "Signed in."])
        self.assertIn("[PLAYER_UI_TEST] ach_credential write=1 token_bytes=16",
                      str(signed_in["stdout"]), "the server's token is kept, in the run's memory")
        self.assertEqual([view for view, _ in self.screens(signed_in)][-2:],
                         ["achievements_sign_in", "online_settings"],
                         "the sign-in form closes once it has done its work")
        settings = signed_in.get("settings") or {}
        assert isinstance(settings, dict)
        self.assertIs(settings.get("achievements_enabled"), True,
                      "AGREE turned the switch on, and it was saved")

        same_host = self.achievements_sign_in_from_files(
            self.ACH_LOGIN_OK, final_url="https://retroachievements.org/API/dorequest.php")
        self.assertEqual(self.achievements_statuses(same_host)[-1], "Signed in.",
                         "an answer from the API host itself is taken")

        failed = ["Sign in to connect.", "Signing in.",
                  "Sign-in failed. Check the account or connection."]
        refused = json.dumps({"Success": False, "Code": "invalid_credentials", "Status": 401,
                              "Error": "Invalid User/Password combination. Please try again."})
        cases: dict[str, tuple[bytes | None, str | None]] = {
            "from another host": (self.ACH_LOGIN_OK,
                                  "https://retroachievements.org.example/dorequest.php"),
            "over the limit": (self.ACH_LOGIN_OK + b" " * (4 * 1024 * 1024), None),
            "refused": (refused.encode(), None),
            "a web page": (b"<!DOCTYPE html><html><body>Not here</body></html>", None),
            "none": (None, None),
        }
        for label, (answer, final_url) in cases.items():
            with self.subTest(answer=label):
                run = self.achievements_sign_in_from_files(answer, final_url)
                self.assertEqual(self.achievements_statuses(run), failed)
                self.assertNotIn("ach_credential write", str(run["stdout"]),
                                 "nothing is stored")
                self.assertEqual([view for view, _ in self.screens(run)][-1],
                                 "achievements_sign_in", "the form stays open to try again")

        # The edge: the switch offered by NK_UI_TEST_ACHIEVEMENTS and saved on, so the press is
        # Off, with no NK_UI_TEST_ACH_DIR.
        refused_run = self.next_ui_run(
            "settings", self.achievements_switch_steps() + ("WAIT_MS=300",),
            settings={"achievements_enabled": True},
            env_extra={"NK_UI_TEST_ACHIEVEMENTS": "signed-in"})
        self.assertEqual(
            self.achievements_statuses(refused_run),
            ["Signed in.", "RetroAchievements is not available in a UI regression run."],
            "without NK_UI_TEST_ACH_DIR the regression run still refuses the switch")
        self.assertNotIn("[PLAYER_UI_TEST] ach_", str(refused_run["stdout"]),
                         "and nothing is sent or stored")

    # #1316: why a title earns nothing (player_state.c achievements_block_reason).
    # The page's notice heading says "No achievements this session"; the reason does not repeat it.
    ACHIEVEMENTS_CHEATS_REASON = "Cheats are on, and a changed game earns nothing."
    ACHIEVEMENTS_TIMING_REASON = "60 FPS game logic changes the game's speed, so it earns nothing."
    ACHIEVEMENTS_MOVED_REASON = "Achievements don't work in this game yet."
    # Settings > Online and developer. Tab goes by the order the hub declares its controls in,
    # whatever the window and text size (the arrows go by position, which Larger text moves):
    # nineteen stops from Resolution to Online and developer.
    TO_ONLINE_PAGE = ("WAIT_MS=100", *(("KEY_TAB", "WAIT_MS=40") * 19), "KEY_RETURN",
                      "WAIT_MS=100", "WAIT_LAID_OUT=5000")
    OPEN_TITLE = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300")
    # Tab follows declaration order at every text size. Before an Ace package is found,
    # SAVES, CHEATS and BACK precede Play mode. With Ace, those three come between Play
    # mode and Enhanced options on a ready title.
    TITLE_TO_PLAY_MODE = ("KEY_TAB", "WAIT_MS=80") * 4
    ACE_TO_OPTIONS = ("KEY_TAB", "WAIT_MS=80") * 4
    # The packaged TEST00006's page with Ace chosen on it, so its 60 FPS game-logic package is
    # what it would launch: Play mode steps Authentic, Enhanced, Ace (as the Enhanced walks do).
    # Authentic shows Get fonts and Hide between the actions and Play mode.
    OPEN_TITLE_ACE = (*OPEN_TITLE, *TITLE_TO_PLAY_MODE, *(("KEY_TAB", "WAIT_MS=80") * 2),
                      *(("KEY_RETURN", "WAIT_MS=120") * 3), "WAIT_MS=200")

    @staticmethod
    def achievements_lines(run: dict[str, object], kind: str) -> list[str]:
        """Each status line the title card (kind "title", "<disc> <status>") or the Settings
        RetroAchievements account row (kind "settings") showed, decoded, in order."""
        stdout = str(run["stdout"])
        if kind == "title":
            return [f"{disc} {bytes.fromhex(status).decode('utf-8')}" for disc, status in
                    re.findall(r"next_ui_title_achievements disc=(\S+) status_hex=([0-9a-f]*)",
                               stdout)]
        return [bytes.fromhex(status).decode("utf-8") for status in
                re.findall(r"next_ui_settings_achievements enabled=1 status_hex=([0-9a-f]*)",
                           stdout)]

    def test_next_ui_achievements_say_why_cheats_or_60_fps_turn_them_off(self) -> None:
        """#1316: with RetroAchievements on, a game's page says that nothing is earned while
        cheats are on, or with its 60 FPS game logic, before it starts; Settings says so while
        cheats are on. Without either the page says how its set is loaded."""
        if os.name != "nt":
            self.skipTest("the Achievements switch needs Windows Credential Manager")
        plain = self.next_ui_run("library", self.OPEN_TITLE, wait_background=True,
                                 settings={"achievements_enabled": True})
        title = self.achievements_lines(plain, "title")
        self.assertTrue(title, plain["stdout"])
        self.assertTrue(title[-1].endswith(
            "Sign in under Settings > Online and developer options > Achievements to load this game's set."), title)
        cheats = self.next_ui_run("library", self.OPEN_TITLE, wait_background=True,
                                  settings={"achievements_enabled": True, "cheats": True})
        title = self.achievements_lines(cheats, "title")
        self.assertTrue(title and title[-1].endswith(self.ACHIEVEMENTS_CHEATS_REASON), title)
        timing = self.next_ui_run(
            "ready", self.OPEN_TITLE_ACE, post_build_ready=True, wait_background=True,
            settings={"achievements_enabled": True},
            enhancement_packages={"TEST00006": "display-smoke-v1"})
        title = self.achievements_lines(timing, "title")
        self.assertTrue(title, timing["stdout"])
        self.assertEqual(title[-1], f"TEST00006 {self.ACHIEVEMENTS_TIMING_REASON}")
        online = self.next_ui_run("settings", self.TO_ONLINE_PAGE + ("WAIT_MS=200",),
                                  settings={"achievements_enabled": True, "cheats": True})
        said = self.achievements_lines(online, "settings")
        self.assertTrue(said and said[-1] == self.ACHIEVEMENTS_CHEATS_REASON, said)

    def test_next_ui_achievements_say_they_do_not_work_in_hot_shots_tennis_yet(self) -> None:
        """#5659: its title file loads the game at address 0, where a RetroAchievements condition
        does not find the game's memory. The page says so before the game starts, also with
        cheats on, since turning them off would change nothing. Failing before: the page asked for
        a sign-in and then showed the set as if it could be earned."""
        if os.name != "nt":
            self.skipTest("the Achievements switch needs Windows Credential Manager")
        for cheats in (False, True):
            with self.subTest(cheats=cheats):
                run = self.next_ui_run(
                    "library", self.OPEN_TITLE, wait_background=True, library_titles=1,
                    library_first_disc_id="UCUS98701",
                    settings={"achievements_enabled": True, "cheats": cheats})
                title = self.achievements_lines(run, "title")
                self.assertTrue(title, run["stdout"])
                self.assertEqual(title[-1], f"UCUS98701 {self.ACHIEVEMENTS_MOVED_REASON}")
                # No line below it: signing in or playing would load no set for this game.
                lines = re.findall(r"next_ui_title_achievements disc=UCUS98701 .* line=(\d)",
                                   str(run["stdout"]))
                self.assertEqual(set(lines), {"0"}, run["stdout"])

    # The smallest window at the largest text size, and the common window at design size.
    ACHIEVEMENTS_WHOLE_WINDOWS = ((960, 540, 150), (1280, 720, 100))
    # The UI-test player's sample set (player_ui_test.c, NK_UI_TEST_ACHIEVEMENTS=list:<disc>):
    # twelve, the three unlocked first, five with a decodable badge picture and one whose
    # picture is damaged, so its row draws the page's own icon.
    ACHIEVEMENTS_LONGEST_TITLE = "Champion of the Hot Shots Cup, Undefeated on Every Surface"
    ACHIEVEMENTS_SAMPLE_ROWS = 12
    ACHIEVEMENTS_SAMPLE_UNLOCKED = 3

    @staticmethod
    def achievement_row_reports(run: dict[str, object]) -> list[dict[str, str]]:
        """Every row the title card drew whole in any frame (scr_title.c
        player_ui_title_report_achievement_rows), as fields by name, the index included."""
        reports: list[dict[str, str]] = []
        for line in re.findall(r"next_ui_title_achievement_rows (\S*)", str(run["stdout"])):
            for row in filter(None, line.split(";")):
                index, state, *fields = row.split(":")
                report = {"index": index, "state": state}
                report.update(field.split("=", 1) for field in fields)  # type: ignore[misc]
                reports.append(report)
        return reports

    @staticmethod
    def achievement_model_rows(run: dict[str, object]) -> dict[int, tuple[str, str, str]]:
        """The rows the player handed the title card, last report each: (state, icon, title)."""
        rows: dict[int, tuple[str, str, str]] = {}
        for index, state, icon, title in re.findall(
                r"next_ui_title_achievement disc=\S+ index=(\d+) state=(\w+) icon=(\w+) "
                r"points=\d+ title_hex=([0-9a-f]*)", str(run["stdout"])):
            rows[int(index)] = (state, icon, bytes.fromhex(title).decode("utf-8"))
        return rows

    @staticmethod
    def wheel_down_the_page(width: int, height: int, notches: int = 40) -> tuple[str, ...]:
        """The pointer over the page, then the wheel down one notch at a time, so every part
        of a long page passes through the window."""
        return (f"MOUSE_MOVE={width // 3},{height // 2}",
                *(("MOUSE_WHEEL=-1", "WAIT_MS=60") * notches), "WAIT_MS=200")

    @staticmethod
    def wizard_rows(run: dict[str, object]) -> dict[str, tuple[int, int]]:
        """Each Settings row's last (label_cut, sentence_cut), by the row's name."""
        rows: dict[str, tuple[int, int]] = {}
        for label_cut, sentence_cut, name in re.findall(
                r"next_ui_wizard_row id=[0-9a-f]+ label_cut=(\d) sentence_cut=(\d) name=(.*?)\r?$",
                str(run["stdout"]), re.M):
            rows[name] = (int(label_cut), int(sentence_cut))
        return rows

    def test_next_ui_achievements_rows_and_list_show_whole(self) -> None:
        """#1316: at 960x540 with 150% text and at 1280x720 with 100%, the Achievements switch
        and the RetroAchievements row show their names and sentences whole, signed out
        and signed in, and a game's title card lists its whole set: every row whole with its icon
        slot, none cut short, the 60-character title included."""
        if os.name != "nt":
            self.skipTest("the Achievements switch needs Windows Credential Manager")
        for width, height, text_size in self.ACHIEVEMENTS_WHOLE_WINDOWS:
            for fixture in ("", "signed-in"):
                with self.subTest(window=f"{width}x{height}-{text_size}", fixture=fixture):
                    settings: dict[str, object] = {"achievements_enabled": True}
                    if text_size != 100:
                        settings["text_size"] = text_size
                    run = self.next_ui_run(
                        "settings", self.TO_ONLINE_PAGE + ("WAIT_MS=200",), width=width,
                        height=height, settings=settings,
                        env_extra={"NK_UI_TEST_ACHIEVEMENTS": fixture} if fixture else None)
                    rows = self.wizard_rows(run)
                    self.assertNotIn("RA account", rows, "no RA abbreviation")
                    for name in ("Achievements", "RetroAchievements"):
                        self.assertEqual(rows.get(name), (0, 0), (name, rows))
                    self.assertEqual([name for name, cut in rows.items() if cut != (0, 0)], [],
                                     "no row on the page is cut short")
            with self.subTest(window=f"{width}x{height}-{text_size}", page="title"):
                settings = {"achievements_enabled": True}
                if text_size != 100:
                    settings["text_size"] = text_size
                run = self.next_ui_run("library",
                                       self.OPEN_TITLE + self.wheel_down_the_page(width, height),
                                       width=width, height=height, wait_background=True,
                                       settings=settings,
                                       env_extra={"NK_UI_TEST_ACHIEVEMENTS": "list:TEST00005"})
                stdout = str(run["stdout"])
                more = [bytes.fromhex(line).decode("utf-8") for line in re.findall(
                    r"next_ui_title_achievements disc=TEST00005 status_hex=[0-9a-f]* "
                    r"more_hex=([0-9a-f]*)", stdout)]
                self.assertTrue(more, stdout)
                self.assertEqual(more[-1], "", "the page scrolls, so it lists the whole set")
                self.assert_achievement_rows_whole(run)

    def assert_achievement_rows_whole(self, run: dict[str, object]) -> None:
        """The sample set's rows as the title card drew them: each one whole in some frame, with
        its icon slot, nothing clipped or shortened; the unlocked first; a locked row in the
        locked state (its own dimmer title colour); the badge picture where the row has one and
        the page's own icon where it has none or its picture was refused."""
        stdout = str(run["stdout"])
        self.assertRegex(stdout, r"achievements_badge_fixture decoded=5 refused=1")
        model = self.achievement_model_rows(run)
        self.assertEqual(sorted(model), list(range(self.ACHIEVEMENTS_SAMPLE_ROWS)), model)
        states = [model[index][0] for index in sorted(model)]
        unlocked = self.ACHIEVEMENTS_SAMPLE_UNLOCKED
        self.assertEqual(states, ["unlocked"] * unlocked +
                         ["locked"] * (self.ACHIEVEMENTS_SAMPLE_ROWS - unlocked),
                         "the unlocked are listed first")
        self.assertIn(self.ACHIEVEMENTS_LONGEST_TITLE, [row[2] for row in model.values()])
        reports = self.achievement_row_reports(run)
        self.assertEqual(sorted({int(report["index"]) for report in reports}),
                         list(range(self.ACHIEVEMENTS_SAMPLE_ROWS)),
                         "every row passed through the window whole")
        inks: dict[str, set[str]] = {"unlocked": set(), "locked": set()}
        for report in reports:
            index = int(report["index"])
            self.assertEqual((report["slot"], report["clipped"], report["cut"]), ("1", "0", "0"),
                             report)
            self.assertEqual(report["state"], model[index][0], report)
            self.assertEqual(report["icon"], model[index][1], report)
            inks[report["state"]].add(report["ink"])
        self.assertEqual(len(inks["unlocked"]), 1, inks)
        self.assertEqual(len(inks["locked"]), 1, inks)
        self.assertNotEqual(inks["unlocked"], inks["locked"], "a locked row is dimmed")
        icons = {(state, icon) for state, icon, _ in model.values()}
        self.assertTrue({("unlocked", "badge"), ("unlocked", "drawn"), ("locked", "badge"),
                         ("locked", "drawn")} <= icons, icons)

    # The pictures of RetroAchievements' screens a review looks at (#1316): (name, view, events,
    # run arguments, NK_UI_TEST_ACHIEVEMENTS). Each is taken at both window sizes and text sizes.
    # On Settings the focus ends on Back, past the Achievements rows: at Larger text the page
    # scrolls to show the focused control, and Back brings the last row's sentence into view.
    # Down stops at Back, so TO_ONLINE_BACK presses it more often than the page has rows: how many
    # there are depends on the platform and the settings (#4861).
    TO_ONLINE_BACK = TO_ONLINE_PAGE + ("KEY_DOWN",) * 20
    RA_SCREENSHOTS: tuple[tuple[str, str, tuple[str, ...], dict[str, object], str], ...] = (
        ("ra-settings-off", "settings", TO_ONLINE_BACK, {}, ""),
        ("ra-settings-on-sign-in", "settings", TO_ONLINE_BACK,
         {"settings": {"achievements_enabled": True}}, ""),
        ("ra-settings-signed-in", "settings", TO_ONLINE_BACK,
         {"settings": {"achievements_enabled": True}}, "signed-in"),
        ("ra-settings-cheats-off", "settings", TO_ONLINE_BACK,
         {"settings": {"achievements_enabled": True, "cheats": True}}, "signed-in"),
        # A game's page is scrolled by the wheel to its RetroAchievements card (RA_TITLE_WHEEL).
        ("ra-title-list", "library", OPEN_TITLE,
         {"wait_background": True, "settings": {"achievements_enabled": True}},
         "list:TEST00005"),
        ("ra-title-cheats-off", "library", OPEN_TITLE,
         {"wait_background": True, "settings": {"achievements_enabled": True, "cheats": True}},
         "signed-in"),
        ("ra-title-60fps-off", "ready", OPEN_TITLE_ACE,
         {"post_build_ready": True, "wait_background": True,
          "settings": {"achievements_enabled": True},
          "enhancement_packages": {"TEST00006": "display-smoke-v1"}}, "signed-in"),
    )
    RA_WINDOWS = ((1280, 720, 100), (1280, 720, 150), (960, 540, 100), (960, 540, 150))
    # Wheel notches, by text size, that bring a game page's RetroAchievements card into the
    # picture: the list's head with unlocked and locked rows under it, or a notice card whole.
    RA_TITLE_WHEEL: dict[str, dict[int, int]] = {
        "ra-title-list": {100: 12, 150: 15},
        "ra-title-cheats-off": {100: 6, 150: 9},
        "ra-title-60fps-off": {100: 6, 150: 6},
    }

    def test_next_ui_achievements_screenshots_when_requested(self) -> None:
        """With NAKAGAWA_PLAYER_UI_RA_SCREENSHOTS naming a folder, writes the UI-test player's
        own last frame of each RA_SCREENSHOTS entry there (<name>-<w>x<h>-<text size>.bmp) at
        each RA_WINDOWS size. Skipped, and reported as skipped, without the variable or off
        Windows, where the switch is unavailable."""
        screenshot_dir = os.environ.get("NAKAGAWA_PLAYER_UI_RA_SCREENSHOTS")
        if not screenshot_dir:
            self.skipTest("NAKAGAWA_PLAYER_UI_RA_SCREENSHOTS names no folder")
        if os.name != "nt":
            self.skipTest("the Achievements switch needs Windows Credential Manager")
        output = Path(screenshot_dir)
        for name, view, events, kwargs, fixture in self.RA_SCREENSHOTS:
            for width, height, text_size in self.RA_WINDOWS:
                picture = f"{name}-{width}x{height}-{text_size}"
                with self.subTest(picture=picture):
                    run_kwargs = dict(kwargs)
                    settings = dict(run_kwargs.pop("settings", {}))  # type: ignore[call-overload]
                    if text_size != 100:
                        settings["text_size"] = text_size
                    env = {"NK_UI_TEST_ACHIEVEMENTS": fixture} if fixture else None
                    wheel = self.RA_TITLE_WHEEL.get(name, {}).get(text_size, 0)
                    scroll = (("MOUSE_MOVE=320,300",) +
                              ("MOUSE_WHEEL=-1", "WAIT_MS=60") * wheel) if wheel else ()
                    run = self.next_ui_run(view, events + scroll + ("WAIT_MS=250",), width=width,
                                           height=height, settings=settings, env_extra=env,
                                           screenshot_path=output / (picture + ".bmp"),
                                           **run_kwargs)
                    self.assertTrue((output / (picture + ".bmp")).is_file(), picture)
                    # The picture is of the page it names: the Achievements rows passed on the
                    # way to Back, or the title card of the game it opened.
                    if view == "settings":
                        trail = self.focus_trail(run)
                        self.assertEqual(trail[-1], self.SETTINGS_FOCUS["back"], (picture, trail))
                        self.assertIn(self.SETTINGS_ACHIEVEMENTS, trail, (picture, trail))
                    else:
                        disc = "TEST00006" if view == "ready" else "TEST00005"
                        shown = self.achievements_lines(run, "title")
                        self.assertTrue(shown and shown[-1].startswith(disc), (picture, shown))
                        self.assertFalse(self.enhanced_pages(run), (picture, "left the page"))

    def test_next_ui_achievements_screenshot_routes_reach_back(self) -> None:
        """#4861: each Settings route in RA_SCREENSHOTS passes the Achievements rows and ends on
        Back. The screenshot run checks that only when it is asked for, so this walks the same
        routes without screenshots, at both text sizes, without and with the Discord status row,
        which shows only where the build has it or while it is stored On. Off Windows the
        Achievements switch shows only while it is stored On, so the route with it off is left out.

        Failing before: with the Discord status row the counted routes ended one row short, on
        the cheat database."""
        for name, view, events, kwargs, fixture in self.RA_SCREENSHOTS:
            settings: dict[str, object] = dict(kwargs.get("settings", {}))  # type: ignore[call-overload]
            if view != "settings" or (os.name != "nt" and "achievements_enabled" not in settings):
                continue
            env = {"NK_UI_TEST_ACHIEVEMENTS": fixture} if fixture else None
            for text_size in sorted({size for _, _, size in self.RA_WINDOWS}):
                for discord in (False, True):
                    with self.subTest(route=name, text_size=text_size, discord=discord):
                        run = self.next_ui_run(
                            view, events + ("WAIT_MS=250",), env_extra=env,
                            settings={**settings, "text_size": text_size, "discord_presence": discord})
                        trail = self.focus_trail(run)
                        self.assertEqual(trail[-1], self.SETTINGS_FOCUS["back"], trail)
                        self.assertIn(self.SETTINGS_ACHIEVEMENTS, trail)
                        if discord:
                            self.assertIn(self.SETTINGS_FOCUS["discord"], trail)

    def test_next_ui_motion_tab_changes_frame_pacing(self) -> None:
        """Frame pacing keeps its fps_cap values under Enhanced > Motion: E moves from Picture
        to the Motion tab, Down from the tab is Smooth motion and then Frame pacing, and the
        select button, Right or Left switches it between PSP timing and no extra cap."""
        focus = self.SETTINGS_FOCUS
        to_pacing = (("WAIT_MS=100",) + ("KEY_DOWN",) * 4 +
                     ("KEY_RETURN", "WAIT_MS=120", "KEY_E", "WAIT_MS=100") +
                     ("KEY_DOWN", "WAIT_MS=50") * 2)
        for name, keys, saved_cap in (("select", ("KEY_RETURN",), 0), ("right", ("KEY_RIGHT",), 0),
                                      ("left twice", ("KEY_LEFT", "WAIT_MS=80", "KEY_LEFT"), -1)):
            with self.subTest(keys=name):
                run = self.next_ui_run(
                    "settings", to_pacing + keys + ("WAIT_MS=120", "KEY_ESCAPE", "WAIT_MS=120"),
                    settings={"fps_cap": -1, "enhanced": {"default": "enhanced"}},
                )
                self.assertEqual(self.focus_trail(run)[-5:],
                                 [focus["preset"], focus["enhanced_motion"],
                                  self.enhanced_row_focus(5), focus["pacing"], focus["ace_open"]],
                                 "the shoulder key focuses Motion; its rows are under it")
                settings = run["settings"]
                assert isinstance(settings, dict)
                self.assertEqual(settings.get("fps_cap"), saved_cap,
                                 "Frame pacing keeps its saved values: -1 and 0")

    def test_next_ui_scaling_and_menu_sounds_are_saved(self) -> None:
        """Scaling (#1129) cycles Sharp to Integer and is saved by its name; Menu
        sounds, off by default, is switched on and saved."""
        focus = self.SETTINGS_FOCUS
        # Down from Resolution: VSync, Game fullscreen, then Scaling.
        scaling = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 3 + ("KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE"),
        )
        self.assertEqual(self.focus_trail(scaling)[3], focus["scaling"])
        settings = scaling["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("present_scaling"), "integer")
        self.assertIs(settings.get("ui_sounds"), False)

        # Menu sounds is on the Launcher and sound card, beside the Game card.
        sounds = self.next_ui_run(
            "settings",
            ("WAIT_MS=100", "KEY_RIGHT", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "KEY_RETURN",
             "WAIT_MS=100", "KEY_ESCAPE"),
        )
        self.assertIn(focus["ui_sounds"], self.focus_trail(sounds))
        settings = sounds["settings"]
        assert isinstance(settings, dict)
        self.assertIs(settings.get("ui_sounds"), True)

    # The launcher music runs on SDL's dummy audio device in these tests: never a speaker.
    MUSIC_AUDIO = {"SDL_AUDIO_DRIVER": "dummy"}

    def test_next_ui_launcher_music_is_off_by_default_and_saved(self) -> None:
        """#2207: Launcher music is off by default and saved, with its own Music volume, at
        the end of the Launcher and sound card. Turning it on starts the shipped track
        through the production path: the frames show it load and play."""
        focus = self.SETTINGS_FOCUS
        plain = self.next_ui_run("settings", ("WAIT_MS=100", "KEY_ESCAPE"),
                                 env_extra=self.MUSIC_AUDIO)
        # Nothing changed, so nothing is saved; a saved file keeps the default.
        settings = plain["settings"]
        if settings is not None:
            assert isinstance(settings, dict)
            self.assertIs(settings.get("launcher_music"), False,
                          "launcher music is off by default")
            self.assertEqual(settings.get("launcher_music_volume"), 80)
        frames = plain["frames"]
        assert isinstance(frames, list)
        self.assertEqual({frame["music"] for frame in frames}, {"off"},
                         "while it is off the music never loads or plays")

        # Right from Resolution is the card's first row; Down runs through Launcher
        # fullscreen, Accessibility, Menu sounds, Controls and Updates to Launcher music,
        # then to Music volume.
        run = self.next_ui_run(
            "settings",
            ("FOCUS_GAINED", "WAIT_MS=100", "KEY_RIGHT") + ("KEY_DOWN",) * 6 +
            ("KEY_RETURN", "WAIT_MUSIC=playing,30000", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100",
             "KEY_ESCAPE"),
            env_extra=self.MUSIC_AUDIO,
        )
        trail = self.focus_trail(run)
        self.assertIn(focus["launcher_music"], trail)
        self.assertIn("wait_music actual=playing result=PASS", str(run["stdout"]))
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertIs(settings.get("launcher_music"), True)
        stepped = trail[trail.index(focus["launcher_music"]) + 1]
        self.assertIn(stepped, (focus["music_volume_down"], focus["music_volume_up"]),
                      "Down from Launcher music is Music volume")
        self.assertEqual(settings.get("launcher_music_volume"),
                         75 if stepped == focus["music_volume_down"] else 85)
        self.assertEqual(settings.get("master_volume"), 80, "Game volume is a separate level")
        frames = run["frames"]
        assert isinstance(frames, list)
        states = [frame["music"] for frame in frames]
        self.assertIn("loading", states, "the track is decoded on its worker")
        self.assertEqual(states[-1], "playing")

    def test_launcher_music_stops_before_the_game_starts(self) -> None:
        """#2207: PLAY fades the launcher music out and the launch worker, which starts
        the game's process, starts only once the launcher holds no audio stream; the
        music comes back when the launcher does (here the launch's own card, since the
        synthetic package has no real program). The wait is timed from the PLAY frame to
        the worker's frame (assert_launch_waits_for_the_music), not across the frames
        drawn during the fade, which a slow runner draws few of.

        Failing-before: there was no launcher music, so no frame names its state and no
        launch waits for it."""
        # "playing" means the device is open, not that it has asked for sound yet: until
        # its first callback the music's gain is still 0, and a fade from 0 ends at once,
        # so a PLAY then would start the worker a frame later from a correct player. The
        # harness reports no callback or gain, so the script waits WAIT_MS=300 after
        # "playing" (as test_launcher_music_release_timeout_is_named does), many device
        # buffers, for the music to be heard. A wait in the test script for the device to
        # start, not a sleep in the player: the launch's own wait is what is timed.
        run = self.run_player(
            "ready",
            ("FOCUS_GAINED", *self.PLAY_READY_TITLE, "WAIT_MUSIC=playing,30000", "WAIT_MS=300",
             "KEY_RETURN", "WAIT_VIEW=error,30000", "WAIT_MUSIC=playing,30000"),
            post_build_ready=True, wait_background=True,
            settings={"launcher_music": True},
            env_extra={**self.MUSIC_AUDIO, "NK_UI_TEST_SLOW_START_MS": "300"},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        assert_launch_waits_for_the_music(self, stdout)
        workers = [line for line in stdout.splitlines()
                   if line.startswith(LAUNCH_WORKER_START)]
        self.assertEqual(workers, ["[PLAYER_UI_TEST] launch_worker_start launcher_audio=closed "
                                   "music=stopped decoder=idle sounds=closed"], stdout)
        # The frames between PLAY and the worker's start: after the press frame the music
        # fades and stops, and it never plays again before the game's process starts.
        lines = stdout.splitlines()
        worker_at = lines.index(workers[0])
        before = parse_frames("\n".join(lines[:worker_at]))
        after = parse_frames("\n".join(lines[worker_at:]))
        pending = [i for i, frame in enumerate(before) if frame["launch_pending"] == "1"]
        self.assertTrue(pending, stdout)
        self.assertEqual(before[pending[0] - 1]["music"], "playing",
                         "the music played on the title page")
        fading = [frame for frame in before[pending[0] + 1:]]
        self.assertTrue(fading, stdout)
        self.assertEqual(fading[0]["music"], "fading_out", "PLAY fades the music out")
        self.assertNotIn("playing", [frame["music"] for frame in fading])
        self.assertEqual(fading[-1]["music"], "fading_out",
                         "the worker starts on the frame the music lets go")
        # While the launch runs, the music stays stopped; on the launch's card it plays.
        starting = [frame for frame in after if frame["launch_pending"] == "1"]
        self.assertTrue(starting, stdout)
        self.assertEqual({frame["music"] for frame in starting}, {"stopped"})
        self.assertEqual(after[-1]["view"], "error", stdout)
        self.assertEqual(after[-1]["music"], "playing", "back in the launcher it plays again")

    def test_launcher_music_resumes_after_a_game_and_pauses_without_focus(self) -> None:
        """#2207: while a game runs the launcher music is stopped; it plays when the game
        ends, pauses when the window loses focus and plays again when it is back."""
        run = self.run_player(
            "ready",
            ("FOCUS_GAINED", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=700", "GAME_EXIT=0",
             "WAIT_MUSIC=playing,30000", "FOCUS_LOST", "WAIT_MUSIC=paused,30000",
             "FOCUS_GAINED", "WAIT_MUSIC=playing,30000"),
            post_build_ready=True, wait_background=True,
            settings={"launcher_music": True},
            env_extra={**self.MUSIC_AUDIO, "NK_UI_TEST_GAME_RUNNING": "TEST00006"},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        self.assertIn("game_exit code=0 result=PASS", stdout)
        frames = run["frames"]
        assert isinstance(frames, list)
        running = [frame["music"] for frame in frames if frame["game_running"] == "1"]
        self.assertTrue(running, stdout)
        self.assertEqual(set(running), {"stopped"}, "no launcher audio while a game runs")
        ended = [frame["music"] for frame in frames if frame["game_running"] == "0"]
        self.assertIn("playing", ended)
        self.assertIn("paused", ended)
        self.assertEqual(ended[-1], "playing")

    def test_render_device_reset_reaches_the_launcher_backend(self) -> None:
        """Audit 2026-11-17 (F-0e49c8f4): SDL_EVENT_RENDER_DEVICE_RESET, after which every
        texture must be made again, reaches the next UI's SDL_Renderer backend, which drops
        its glyph, image and waves textures (nk_ui_sdlr_reset) and draws on from new ones.
        Before, no handler took the event and the launcher drew from lost textures."""
        run = self.run_player(
            "ready",
            ("WAIT_LAID_OUT=5000", "ASSERT_DEVICE_RESETS=0", "RENDER_DEVICE_RESET",
             "WAIT_MS=300", "ASSERT_DEVICE_RESETS=1", "WAIT_MS=300"),
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        self.assertIn("assert_device_resets result=PASS actual=0", stdout)
        self.assertIn("assert_device_resets result=PASS actual=1", stdout)
        self.assertNotIn("assert_device_resets result=FAIL", stdout)

    @staticmethod
    def frames_after(stdout: str, marker: str) -> list[dict[str, str]]:
        """The frame records printed after the first line that starts with `marker`."""
        lines = stdout.splitlines()
        start = next(i for i, line in enumerate(lines) if line.startswith(marker))
        return parse_frames("\n".join(lines[start + 1:]))

    def test_idle_launcher_presents_only_its_heartbeat(self) -> None:
        """#4027: a launcher left alone lays its frame out at every wake but presents one
        only when it differs from what the window shows, and once a heartbeat
        (PLAYER_LAUNCHER_HEARTBEAT_MS, player_launcher_present_due), so the window never
        holds a frame older than that. Failing-before: every wake presented, about 20 a
        second at the 50 ms idle wake."""
        heartbeat_ms = source_number("src/player/player_state.h",
                                     r"#define PLAYER_LAUNCHER_HEARTBEAT_MS (\d+)u",
                                     "the launcher's heartbeat")
        run = self.run_player("ready", ("WAIT_LAID_OUT=5000", "WAIT_MS=1500", "WAIT_MS=4000"))
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        idle = self.frames_after(stdout, "[PLAYER_UI_TEST] wait_ms=4000 started")
        presented = [frame for frame in idle if frame["presented"] == "1"]
        # The library's package check runs again now and then on a worker; its result is an
        # event, which presents (test_every_event_presents_its_frame).
        lines = stdout.splitlines()
        start = lines.index("[PLAYER_UI_TEST] wait_ms=4000 started")
        checks = sum(line.startswith("[PLAYER_UI_TEST] package_check ") for line in lines[start:])
        # Most wakes were laid out and not presented. The floor follows the presents, not the
        # wake rate, so a loaded host that wakes less often still passes; failing-before, every
        # wake presented and the two counts were equal.
        self.assertGreaterEqual(len(idle), 2 * len(presented), stdout)
        self.assertLessEqual(len(presented), 4000 // heartbeat_ms + 1 + checks, stdout)
        self.assertGreaterEqual(len(presented), 4000 // heartbeat_ms - 1, stdout)
        # Nothing changed, so every frame shows the same picture, drawn or not.
        self.assertEqual(len({frame["pixels"] for frame in idle}), 1, stdout)

    def test_every_event_presents_its_frame(self) -> None:
        """#4027: input, focus, a window shown again or moved to another display's scale,
        and a render device reset each present the frame of the pass they arrive in, even
        when the frame's draw list is unchanged (the window may have lost what it showed).
        Each is the script step that frame reports (script_step counts from 1)."""
        steps = ("WAIT_LAID_OUT=5000", "WAIT_MS=1500",
                 "FOCUS_LOST", "WAIT_MS=1300", "FOCUS_GAINED", "WAIT_MS=1300",
                 "WINDOW_EXPOSED", "WAIT_MS=1300", "DISPLAY_SCALE_CHANGED", "WAIT_MS=1300",
                 "RENDER_DEVICE_RESET", "WAIT_MS=1300", "MOUSE_MOVE=4,4", "WAIT_MS=1300",
                 "MOUSE_WHEEL=-1", "WAIT_MS=1300", "KEY_RIGHT", "WAIT_MS=1300")
        run = self.run_player("ready", steps)
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        frames = run["frames"]
        assert isinstance(frames, list)
        for index, step in enumerate(steps, start=1):
            if step.startswith("WAIT_"):
                continue
            first = next(frame for frame in frames if int(frame["script_step"]) == index)
            self.assertEqual(first["presented"], "1", f"{step}: {first}")
        # Between the events the launcher was idle: most of its wakes presented nothing.
        idle = [frame for frame in frames if int(frame["script_step"]) >= 1 and
                steps[int(frame["script_step"]) - 1] == "WAIT_MS=1300"]
        self.assertGreater(sum(frame["presented"] == "0" for frame in idle),
                           len(idle) // 2, stdout)

    def test_an_expose_from_a_move_loop_presents_before_the_pump_runs(self) -> None:
        """#4308: Windows runs its own loop while the window is dragged, so the frame loop does
        not run; SDL still sends the expose, and an event watch redraws from it. A pushed
        expose must present a frame at once. Failing-before: no watch, so nothing presented."""
        run = self.run_player("ready", ("WAIT_LAID_OUT=5000", "MODAL_EXPOSE", "WAIT_MS=500"))
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        addressed = re.search(r"modal_expose window_id=(\d+) launcher_id=([1-9]\d*)", stdout)
        self.assertIsNotNone(addressed, stdout)
        assert addressed is not None
        self.assertEqual(addressed[1], addressed[2], "the expose addresses the launcher window")
        match = re.search(r"modal_expose presents_before=(\d+) presents_after=(\d+)", stdout)
        self.assertIsNotNone(match, stdout)
        assert match is not None
        before, after = (int(value) for value in match.groups())
        self.assertGreater(after, before, stdout)

    def test_a_screen_that_changes_without_an_event_presents(self) -> None:
        """#4027: a change no SDL event reports (a synthetic build the frame loop polls to
        its end) still presents the frame that shows it: its draw list differs from the
        window's. Every frame whose view differs from the frame before was presented."""
        run = self.run_player("library", ("START_SYNTHETIC_BUILD=2", "WAIT_MS=2200"),
                              wait_background=True)
        stdout = str(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        # A view an action changed after the frame was drawn shows from the next frame.
        changes = [index for index in range(1, len(frames))
                   if frames[index]["view"] != frames[index - 1]["view"]]
        self.assertTrue(changes, stdout)
        for index in changes:
            shown = frames[index:index + 2]
            self.assertIn("1", [frame["presented"] for frame in shown],
                          f"{frames[index]['view']}: {stdout}")

    def music_workers(self, stdout: str) -> list[str]:
        return [line for line in stdout.splitlines()
                if line.startswith("[PLAYER_UI_TEST] launch_worker_start ")]

    def test_default_launch_starts_its_worker_on_the_play_frame(self) -> None:
        """#2207: with the launcher music off (the default) nothing waits for it: the launch
        worker starts on the PLAY frame, before any frame shows the launch pending."""
        run = self.run_player(
            "ready", (*self.PLAY_READY_TITLE, "KEY_RETURN", "WAIT_VIEW=error,30000"),
            post_build_ready=True, wait_background=True, env_extra=self.MUSIC_AUDIO,
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        workers = self.music_workers(stdout)
        self.assertEqual(workers, ["[PLAYER_UI_TEST] launch_worker_start launcher_audio=closed "
                                   "music=off decoder=idle sounds=closed"], stdout)
        lines = stdout.splitlines()
        before = parse_frames("\n".join(lines[:lines.index(workers[0])]))
        self.assertTrue(before, stdout)
        self.assertNotIn("1", {frame["launch_pending"] for frame in before},
                         "no frame waited for the music")

    def test_launch_waits_for_the_ui_sounds_to_close(self) -> None:
        """Audit F-a027d10e, F-fa0d42d8: with the UI sounds on, the sounds' audio stream
        (opened by the chime that opened the title page) closes once the launch is pending,
        and the launch worker, which starts the game's process, starts only once it has:
        the launcher holds no audio stream then. Failing-before: the sounds closed only once
        the game ran, the launch's gate looked at the music alone, and the worker started
        with the sounds' stream open (sounds=open)."""
        run = self.run_player(
            "ready", (*self.PLAY_READY_TITLE, "KEY_RETURN", "WAIT_VIEW=error,30000"),
            post_build_ready=True, wait_background=True, settings={"ui_sounds": True},
            env_extra=self.MUSIC_AUDIO,
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        self.assertEqual(self.music_workers(stdout),
                         ["[PLAYER_UI_TEST] launch_worker_start launcher_audio=closed "
                          "music=off decoder=idle sounds=closed"], stdout)

    def test_launcher_music_waits_for_focus_at_start(self) -> None:
        """#2207: a launcher window that never had input focus (here the hidden test window,
        as one that opens behind another would be) does not play until it gets focus."""
        run = self.next_ui_run(
            "settings", ("WAIT_MUSIC=paused,30000", "WAIT_MS=200", "FOCUS_GAINED",
                         "WAIT_MUSIC=playing,30000"),
            settings={"launcher_music": True}, env_extra=self.MUSIC_AUDIO,
        )
        stdout = str(run["stdout"])
        self.assertIn("wait_music actual=paused result=PASS", stdout)
        self.assertIn("wait_music actual=playing result=PASS", stdout)
        states = [frame["music"] for frame in run["frames"]]  # type: ignore[union-attr]
        self.assertLess(states.index("paused"), states.index("playing"), states)

    def test_launcher_music_play_during_the_decode_joins_it_first(self) -> None:
        """#2207: PLAY while the track is still decoding cancels the decode and joins its
        worker before the launch worker starts the game's process. The decode here waits
        for its cancel, so it is still running at PLAY; the player then quits while the
        launcher's own decode is held again, and quitting cancels and joins that one."""
        run = self.run_player(
            "ready",
            ("FOCUS_GAINED", *self.PLAY_READY_TITLE, "WAIT_MUSIC=loading,30000", "KEY_RETURN",
             "WAIT_VIEW=error,30000", "WAIT_MUSIC=loading,30000"),
            post_build_ready=True, wait_background=True,
            settings={"launcher_music": True},
            env_extra={**self.MUSIC_AUDIO, "NK_UI_TEST_MUSIC_HOLD_DECODE": "1"},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        workers = self.music_workers(stdout)
        self.assertEqual(workers, ["[PLAYER_UI_TEST] launch_worker_start launcher_audio=closed "
                                   "music=stopped decoder=idle sounds=closed"], stdout)
        lines = stdout.splitlines()
        worker_at = lines.index(workers[0])
        before = parse_frames("\n".join(lines[:worker_at]))
        after = parse_frames("\n".join(lines[worker_at:]))
        pending = [i for i, frame in enumerate(before) if frame["launch_pending"] == "1"]
        self.assertTrue(pending, stdout)
        self.assertEqual(before[pending[0] - 1]["music"], "loading", "PLAY came during the decode")
        starting = [frame for frame in after if frame["launch_pending"] == "1"]
        self.assertEqual({frame["music"] for frame in starting}, {"stopped"})
        self.assertIn("wait_view actual=error result=PASS", stdout)
        self.assertEqual(after[-1]["music"], "loading", "back in the launcher it loads again")

    def test_launcher_music_release_timeout_is_named(self) -> None:
        """#2207: when the audio device stops taking data during the fade before a game,
        the music closes it at the time limit (0.5 s fade and 0.25 s grace) and says so in
        one named line; the launch then goes on."""
        run = self.run_player(
            "ready",
            ("FOCUS_GAINED", *self.PLAY_READY_TITLE, "WAIT_MUSIC=playing,30000", "WAIT_MS=300",
             "KEY_RETURN", "WAIT_VIEW=error,30000"),
            post_build_ready=True, wait_background=True,
            settings={"launcher_music": True},
            env_extra={**self.MUSIC_AUDIO, "NK_UI_TEST_MUSIC_STALL": "1"},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        stderr = str(run["stderr"])
        lines = [line for line in stderr.splitlines()
                 if line.startswith("[PLAYER] LAUNCHER_MUSIC_RELEASE_TIMEOUT: ")]
        self.assertEqual(len(lines), 1, stderr)
        match = re.search(r"released after (\d+) ms$", lines[0])
        self.assertIsNotNone(match, lines[0])
        assert match is not None
        self.assertGreaterEqual(int(match.group(1)), 750)
        self.assertEqual(self.music_workers(stdout),
                         ["[PLAYER_UI_TEST] launch_worker_start launcher_audio=closed "
                          "music=stopped decoder=idle sounds=closed"], stdout)

    def test_launcher_music_names_no_sound_device(self) -> None:
        """#2207: with no audio device the music is a named state and one named line."""
        run = self.next_ui_run(
            "settings", ("FOCUS_GAINED", "WAIT_MUSIC=no_device,30000", "WAIT_MS=100"),
            settings={"launcher_music": True},
            env_extra={"SDL_AUDIO_DRIVER": "nk-no-such-audio-driver"},
        )
        self.assertIn("wait_music actual=no_device result=PASS", str(run["stdout"]))
        stderr = str(run["stderr"])
        lines = [line for line in stderr.splitlines()
                 if line.startswith("[PLAYER] LAUNCHER_MUSIC_NO_DEVICE: ")]
        self.assertEqual(len(lines), 1, stderr)
        self.assertIn("assets/music/launcher/ChillLofi.ogg", lines[0])
        self.assertNotIn("playing", {frame["music"] for frame in run["frames"]})  # type: ignore[union-attr]

    def test_launcher_music_names_a_missing_or_damaged_track(self) -> None:
        """#2207: a missing or damaged track is a named state and a named log line, never
        a pretend play."""
        with tempfile.TemporaryDirectory(prefix=".player-ui-music-", dir=ROOT) as tmp:
            damaged = Path(tmp) / "damaged.ogg"
            damaged.write_bytes(b"OggS" + bytes(range(256)) * 8)
            for name, path, state, code in (
                ("missing", Path(tmp) / "absent.ogg", "missing", "LAUNCHER_MUSIC_MISSING"),
                ("damaged", damaged, "damaged", "LAUNCHER_MUSIC_DAMAGED"),
            ):
                with self.subTest(name):
                    run = self.next_ui_run(
                        "settings", ("FOCUS_GAINED", f"WAIT_MUSIC={state},30000",
                                     "WAIT_MS=100"),
                        settings={"launcher_music": True},
                        env_extra={**self.MUSIC_AUDIO, "NK_UI_TEST_MUSIC_FILE": str(path)},
                    )
                    self.assertIn(f"wait_music actual={state} result=PASS", str(run["stdout"]))
                    stderr = str(run["stderr"])
                    lines = [line for line in stderr.splitlines()
                             if line.startswith(f"[PLAYER] {code}: ")]
                    self.assertEqual(len(lines), 1, stderr)
                    self.assertIn("assets/music/launcher/ChillLofi.ogg", lines[0])
                    self.assertNotIn(tmp, lines[0], "the log names the track, not a folder")
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    self.assertNotIn("playing", {frame["music"] for frame in frames})

    def test_next_ui_play_mode_is_saved_and_its_page_opens(self) -> None:
        """The play modes (#2055): Authentic by default. Settings has one Play mode row
        (#2007); it opens Settings > Enhanced, whose play mode row makes Enhanced the library's
        default and saves it."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 +
            ("KEY_RETURN", "WAIT_MS=100", "KEY_DOWN", "WAIT_MS=80",
             "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE"),
        )
        self.assertIn(focus["ace_open"], self.focus_trail(run), "Down reaches the Play mode row")
        self.assertNotIn(focus["ace"], self.focus_trail(run), "there is no second Play mode row")
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["settings", "ace_settings", "settings"])
        settings = run["settings"]
        assert isinstance(settings, dict)
        enhanced = settings.get("enhanced")
        assert isinstance(enhanced, dict), settings
        self.assertEqual(enhanced.get("default"), "enhanced",
                         "Enhanced chosen on its page and saved")
        self.assertEqual(enhanced.get("af"), "16", "the parts keep their defaults")
        self.assertNotIn("ace", settings, "the development builds' key is not written")
        pad = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("PAD_DPAD_DOWN",) * 4 +
            ("PAD_SOUTH", "WAIT_MS=100", "PAD_DPAD_DOWN", "WAIT_MS=80",
             "PAD_SOUTH", "WAIT_MS=100", "PAD_EAST"),
        )
        pad_settings = pad["settings"]
        assert isinstance(pad_settings, dict)
        pad_enhanced = pad_settings.get("enhanced")
        assert isinstance(pad_enhanced, dict), pad_settings
        self.assertEqual(pad_enhanced.get("default"), "enhanced",
                         "a controller's d-pad and south do the same")
        page = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 + ("KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE",
                                                     "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(page)],
                         ["settings", "ace_settings", "settings"])
        trail = self.focus_trail(page)
        self.assertEqual(trail[-2:], [focus["preset"], focus["ace_open"]],
                         "the page opens on its preset and Back focuses the row that opened it")

    def test_next_ui_enhanced_page_shows_the_graphics_presets_parts(self) -> None:
        """#2150, #2280: with Ultra chosen, Settings > Enhanced shows the parts the preset sets
        with its values and name, over the library's own (all off here); the other parts keep
        the library's value."""
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 + ("KEY_RETURN", "WAIT_MS=150", "KEY_ESCAPE",
                                                     "WAIT_MS=100"),
            settings={"graphics_preset": "ultra",
                      "enhanced": {"default": "enhanced", "af": "4", "text": "off",
                                   "readout": "off", "notice": "on", "smooth": "off",
                                   "upscale": "off", "twin": "off"}},
        )
        pages = [page for page in self.enhanced_pages(run) if page.get("title") == "library"]
        self.assertTrue(pages, run["stdout"])
        page = pages[-1]
        self.assertEqual(page["text"], "On (Ultra)", page)
        self.assertEqual(page["upscale"], "FSR 1 (Ultra)", page)
        self.assertEqual(page["twin"], "On (Ultra)", page)
        self.assertNotIn("(Ultra)", page["af"], "texture filtering is the library's own")
        self.assertNotIn("(Ultra)", page["smooth"])

    # Settings > Enhanced as the page shows it: each tab's name on the strip and the parts on
    # it from the top (PlayerEnhancedPart numbers), with each part's settings key.
    ENHANCED_GROUPS = (
        ("Picture", (0, 4, 9, 15, 12, 13, 14, 19, 20, 21, 1)),
        ("Motion", (5,)),
        ("Sound", (6, 18)),
        ("Controls", (10,)),
        ("On-screen", (2, 3)),
        ("Advanced", (7, 8, 11, 16, 17)),
    )
    ENHANCED_TABS = ("enhanced_picture", "enhanced_motion", "enhanced_sound",
                     "enhanced_controls", "enhanced_on_screen", "enhanced_advanced")
    ENHANCED_PART_KEYS = ("af", "text", "readout", "notice", "wide", "smooth", "sas", "tess",
                          "cull", "upscale", "stick", "load", "twin", "ssaa", "mips", "texpack",
                          "pad", "shadow", "peak", "texscale", "smart2d", "depth")
    OPEN_ENHANCED = ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 + ("KEY_RETURN", "WAIT_MS=150")

    def test_next_ui_enhanced_preset_edit_uses_the_displayed_value(self) -> None:
        """Review #2644 D1: under the Medium preset the library's page shows Sharper enlarging
        as FSR 1, the preset's value over the library's own Off. Stepping the row to Off is a
        change: it saves Off and makes the preset Custom, by the d-pad or by a click on Off.
        Picking the value the row already shows is none: the settings file keeps its bytes and
        the preset stays Medium."""
        settings = {"fps_cap": -1, "graphics_preset": "medium",
                    "enhanced": {"default": "enhanced"}}
        row = self.enhanced_row_focus(9)
        leave = ("WAIT_MS=150", "KEY_ESCAPE", "WAIT_MS=120")
        # Down from Graphics preset: Play mode, the Picture tab, then its third row.
        to_row = ("PAD_DPAD_DOWN", "WAIT_MS=50") * 5
        # Sharper enlarging's two values at 1280 x 720: FSR 1, then Off at the row's right end.
        click_shown = ("MOUSE_MOVE=674,487", "MOUSE_DOWN", "MOUSE_UP")
        click_off = ("MOUSE_MOVE=735,487", "MOUSE_DOWN", "MOUSE_UP")
        untouched = self.next_ui_run("settings", self.OPEN_ENHANCED + leave, settings=settings)
        for name, change in (("d-pad right", to_row + ("PAD_DPAD_RIGHT",)),
                             ("select", to_row + ("PAD_SOUTH",)),
                             ("click on Off", click_off)):
            with self.subTest(change=name):
                run = self.next_ui_run("settings", self.OPEN_ENHANCED + change + leave,
                                       settings=settings)
                self.assertIn(row, self.focus_trail(run), "the change is on Sharper enlarging")
                pages = self.enhanced_pages(run)
                self.assertEqual([page["upscale"] for page in pages], ["FSR 1 (Medium)", "Off"],
                                 "the row showed the preset's value, then the one chosen")
                self.assertEqual([line["value"] for line in self.preset_lines(run)],
                                 ["Medium", "Custom"])
                saved = run["settings"]
                assert isinstance(saved, dict)
                enhanced = saved.get("enhanced")
                assert isinstance(enhanced, dict), saved
                self.assertEqual(saved.get("graphics_preset"), "custom",
                                 "changing the value the preset shows makes the preset Custom")
                self.assertEqual(enhanced.get("upscale"), "off",
                                 "the value the preset shows can be changed to Off")
        same = self.next_ui_run("settings", self.OPEN_ENHANCED + click_shown + leave,
                                settings=settings)
        self.assertIn(row, self.focus_trail(same), "the click is on Sharper enlarging's row")
        self.assertEqual([page["upscale"] for page in self.enhanced_pages(same)],
                         ["FSR 1 (Medium)"])
        self.assertEqual([line["value"] for line in self.preset_lines(same)], ["Medium"],
                         "picking the value the row shows leaves the preset alone")
        self.assertIsInstance(untouched["settings_json"], bytes)
        self.assertEqual(same["settings_json"], untouched["settings_json"],
                         "and writes nothing")

    def test_next_ui_enhanced_options_group_every_part_in_visual_order(self) -> None:
        """Every part is on one of the six tabs, once. ENHANCED_GROUPS is the order as a person
        sees it, written out here by hand: the page reports the name each tab draws on the strip
        with the keys of the rows under it, and the walk through every tab
        (test_next_ui_enhanced_focus_reaches_every_option_and_changes_left_right, and the d-pad
        one) finds the rows on screen in the same order."""
        run = self.next_ui_run(
            "settings", self.OPEN_ENHANCED,
            settings={"enhanced": {"default": "enhanced", "af": "16"}}
        )
        layouts = self.enhanced_layouts(run)
        self.assertTrue(layouts, run["stdout"])
        self.assertEqual(layouts[-1]["tab"], "0", layouts[-1])
        self.assertEqual(
            layouts[-1]["groups"].split(";"),
            [
                "Picture:af,wide,upscale,texpack,twin,ssaa,mips,texscale,smart2d,depth,text",
                "Motion:smooth",
                "Sound:sas,peak",
                "Controls:stick",
                "On-screen:readout,notice",
                "Advanced:tess,cull,load,pad,shadow",
            ],
            "every part is under the tab that names it on the strip, in the order shown",
        )
        self.assertEqual(
            layouts[-1]["groups"].split(";"),
            [name + ":" + ",".join(self.ENHANCED_PART_KEYS[part] for part in parts)
             for name, parts in self.ENHANCED_GROUPS],
            "the table the walks use is that order")
        flattened = [part for _, parts in self.ENHANCED_GROUPS for part in parts]
        self.assertEqual(len(flattened), len(set(flattened)), "a part is assigned once")
        self.assertEqual(set(flattened), set(range(len(self.ENHANCED_PART_KEYS))),
                         "the table covers every part")
        pages = self.enhanced_pages(run)
        self.assertTrue(pages, run["stdout"])
        self.assertEqual([key for key in pages[-1] if key in self.ENHANCED_PART_KEYS],
                         [self.ENHANCED_PART_KEYS[part] for part in flattened],
                         "the page reports a value for every part, in the same order")

    def test_next_ui_enhanced_wide_picture_shape_row_only_when_wide_on(self) -> None:
        """#4966: Picture shape appears right under Widescreen only when Widescreen is on."""
        off_run = self.next_ui_run(
            "settings", self.OPEN_ENHANCED,
            settings={"enhanced": {"default": "enhanced", "wide": "off"}},
        )
        self.assertNotIn("wideshape", self.enhanced_layouts(off_run)[-1]["groups"])
        self.assertNotIn("wideshape", self.enhanced_pages(off_run)[-1])
        on_run = self.next_ui_run(
            "settings",
            self.OPEN_ENHANCED + ("KEY_DOWN", "WAIT_MS=50") * 5 +
            ("KEY_RIGHT", "WAIT_MS=80", "KEY_RIGHT", "WAIT_MS=80", "KEY_ESCAPE", "WAIT_MS=120"),
            settings={"enhanced": {"default": "enhanced", "wide": "fill"}},
        )
        self.assertIn("Picture:af,wide,wideshape,", self.enhanced_layouts(on_run)[-1]["groups"])
        pages = self.enhanced_pages(on_run)
        self.assertEqual([page["wideshape"] for page in pages], ["Adaptive", "16:9", "21:9"])
        saved = on_run["settings"]
        assert isinstance(saved, dict)
        enhanced = saved.get("enhanced")
        assert isinstance(enhanced, dict)
        self.assertEqual(enhanced.get("wideshape"), "21:9")

    def test_next_ui_enhanced_focus_reaches_every_option_and_changes_left_right(self) -> None:
        """Each row of a tab is one stop. With the keyboard, Down from Graphics preset is Play
        mode, then the active tab, then that tab's rows from the top, each once and in the order
        shown; E moves to the next tab from any row. On a row, Right and Left step its value,
        Enter takes the next one, and focus stays on the row."""
        focus = self.SETTINGS_FOCUS
        settings = {"graphics_preset": "custom",
                    "enhanced": {"default": "enhanced", "af": "16"}}
        events = self.OPEN_ENHANCED + ("KEY_DOWN", "WAIT_MS=50") * 2
        expected = [focus["preset"], focus["ace_mode"]]
        for tab in range(len(self.ENHANCED_GROUPS)):
            rows = self.enhanced_tab_rows(tab, own_page=False)
            if tab:
                events += ("KEY_E", "WAIT_MS=80")
            events += ("KEY_DOWN", "WAIT_MS=50") * len(rows)
            expected += [focus[self.ENHANCED_TABS[tab]], *rows]
        run = self.next_ui_run("settings", events, settings=settings)
        trail = self.focus_trail(run)
        self.assertEqual(trail[-len(expected):], expected,
                         "every row of every tab, in the order shown, and nothing else")
        self.assertEqual([layout["tab"] for layout in self.enhanced_layouts(run)],
                         ["0", "1", "2", "3", "4", "5"])

        changed = self.next_ui_run(
            "settings",
            self.OPEN_ENHANCED + ("KEY_DOWN", "WAIT_MS=50") * 3 +
            ("KEY_RIGHT", "WAIT_MS=80", "KEY_RIGHT", "WAIT_MS=80", "KEY_LEFT", "WAIT_MS=100",
             "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=120"),
            settings=settings,
        )
        self.assertEqual(self.focus_trail(changed)[-3:],
                         [focus["enhanced_picture"], self.enhanced_row_focus(0),
                          focus["ace_open"]],
                         "focus stays on Texture filtering while its value changes")
        self.assertEqual([page["af"] for page in self.enhanced_pages(changed)],
                         ["16x", "8x", "4x", "8x", "4x"],
                         "Right, Right, Left, then Enter for the next value")
        saved = changed["settings"]
        assert isinstance(saved, dict)
        enhanced = saved.get("enhanced")
        assert isinstance(enhanced, dict)
        self.assertEqual(enhanced.get("af"), "4")

    def test_next_ui_enhanced_dpad_walk_reaches_every_row_without_changing_values(self) -> None:
        """Review #2644 D2: a controller's d-pad alone walks Settings > Enhanced, on the
        library's page, a game's page and a game's page in Ace. On every tab, Down from Play
        mode lands on the active tab (never on another one), then on each of its rows from the
        top, dimmed rows included, then on Back; Up from Back is the last row, and so on back up
        to Graphics preset. The right shoulder moves to the next tab. Moving focus changes no
        setting.

        Review #2644 N1: the same walk at Large and Larger text (125 % and 150 %), and at 150 %
        in a 960x540 window too. With two rows in the list, Back sits nearer under a tab than
        the middle of a full-width row does, and Down from the tab went to Back past every
        row; the rows scrolled out of the list are walked there too, down and back up."""
        focus = self.SETTINGS_FOCUS
        library_settings = {
            "fps_cap": -1,
            "graphics_preset": "custom",
            "enhanced": {
                "default": "enhanced", "af": "16", "wide": "off", "wideshape": "adaptive", "upscale": "off",
                "texpack": "off", "twin": "off", "ssaa": "off", "mips": "off",
                "texscale": "off", "smart2d": "off", "depth": "off", "text": "off",
                "smooth": "off",
                "sas": "off", "peak": "off", "stick": "off", "tess": "off",
                "cull": "off", "load": "off", "pad": "off", "shadow": "off",
                "readout": "off", "notice": "off",
            },
        }
        title_settings = {
            **library_settings,
            "title_play": {"TEST00005": {"mode": "enhanced"}},
        }
        # The way to a game's Enhanced page is by Tab (TITLE_TO_PLAY_MODE), which goes by the
        # order the page declares its controls in whatever the text size, then one stop more to
        # Enhanced options. The arrows go by position there, and at Larger text the card stacks
        # its buttons: Down from PLAY lands on Enhanced options, past Play mode, and Right from
        # Enhanced options on Back.
        to_play_mode = self.TITLE_TO_PLAY_MODE
        to_play_options = ("KEY_TAB", "WAIT_MS=80")
        title_open = (*self.OPEN_FIRST, *to_play_mode, *to_play_options,
                      "KEY_RETURN", "WAIT_MS=250")
        ace_open = (
            # With Ace available, Play mode is next to PLAY, before Saves, Cheats and Back.
            *self.OPEN_TITLE, "KEY_TAB", "WAIT_MS=80",
            *(('KEY_RETURN', 'WAIT_MS=120') * 3), *self.ACE_TO_OPTIONS,
            "KEY_RETURN", "WAIT_MS=250",
        )
        walks: tuple[tuple[str, str, tuple[str, ...], dict[str, object], dict[str, object],
                           dict[str, str]], ...] = (
            ("library", "settings", self.OPEN_ENHANCED, library_settings, {}, {}),
            ("title", "library", title_open, title_settings,
             {"wait_background": True}, {"TEST00005": "enhanced"}),
            ("Ace", "ready", ace_open, library_settings,
             {"post_build_ready": True, "ace_ready": True, "wait_background": True,
              "enhancement_packages": {"TEST00006": "display-smoke-v1"}},
             {"TEST00006": "ace"}),
        )
        down = ("PAD_DPAD_DOWN", "WAIT_MS=50")
        up = ("PAD_DPAD_UP", "WAIT_MS=50")
        windows = ((1280, 720, 100), (1280, 720, 125), (1280, 720, 150), (960, 540, 150))
        for (label, view, opening, page_settings, kwargs, expected_modes), \
                (width, height, text_size) in itertools.product(walks, windows):
            settings = dict(page_settings)
            if text_size != 100:
                settings["text_size"] = text_size
            with self.subTest(page=label, window=f"{width}x{height}", text=text_size):
                label = f"{label} at {width}x{height}, {text_size} % text"
                events = opening
                expected = [focus["preset"]]
                for tab in range(len(self.ENHANCED_GROUPS)):
                    rows = self.enhanced_tab_rows(tab, own_page=view != "settings")
                    tab_id = focus[self.ENHANCED_TABS[tab]]
                    if tab:
                        # The shoulder focuses the new tab; Up from it is Play mode.
                        events += ("PAD_RIGHT_SHOULDER", "WAIT_MS=80") + up
                        expected += [tab_id, focus["ace_mode"]]
                    else:
                        events += down
                        expected += [focus["ace_mode"]]
                    # One Down more than there are stops: Back is the last of them.
                    events += down * (len(rows) + 3) + up * (len(rows) + 3)
                    expected += [tab_id, *rows, focus["back"], *reversed(rows), tab_id,
                                 focus["ace_mode"], focus["preset"]]
                run = self.next_ui_run(view, events, settings=settings, width=width,
                                       height=height, **kwargs)
                trail = self.focus_trail(run)
                self.assertEqual(trail[-len(expected):], expected,
                                 f"{label}: the d-pad walk, tab by tab")
                saved = run["settings"]
                assert isinstance(saved, dict), run["stdout"]
                self.assertEqual(saved.get("fps_cap"), -1, f"{label}: frame pacing is unchanged")
                self.assertEqual(saved.get("graphics_preset"), "custom",
                                 f"{label}: graphics preset is unchanged")
                self.assertEqual(saved.get("enhanced"), settings["enhanced"],
                                 f"{label}: no Enhanced value changes during focus movement")
                if expected_modes:
                    self.assertEqual({disc: value["mode"]
                                      for disc, value in self.title_play(run).items()},
                                     expected_modes, f"{label}: title mode is unchanged")

    def test_next_ui_enhanced_dimmed_rows_ignore_left_right_and_select(self) -> None:
        """Audit 2026-11-17 F-1a749510: a dimmed row takes focus but no value. On the library's
        page under Authentic (Texture filtering), on Widescreen chosen on while Smooth motion
        is on (it shows Off; Widescreen chosen off is no dimmed row, and Right chooses it), and
        on a game's page in Enhanced on an Ace-only row (Wider culling), Right, Left and Select
        change neither the row the page draws nor a byte of settings.json."""
        library = {"fps_cap": -1, "graphics_preset": "custom",
                   "enhanced": {"default": "authentic", "af": "16"}}
        smooth = {"fps_cap": -1, "graphics_preset": "custom",
                  "enhanced": {"default": "enhanced", "af": "16", "wide": "fill",
                               "smooth": "x2"}}
        title = {"fps_cap": -1, "graphics_preset": "custom",
                 "enhanced": {"default": "enhanced", "cull": "off"},
                 "title_play": {"TEST00005": {"mode": "enhanced"}}}
        down = ("PAD_DPAD_DOWN", "WAIT_MS=50")
        to_play_mode = self.TITLE_TO_PLAY_MODE
        title_open = (*self.OPEN_FIRST, *to_play_mode, "KEY_TAB", "WAIT_MS=80",
                      "KEY_RETURN", "WAIT_MS=250")
        # From Graphics preset: Play mode, the tab, then the tab's rows from the top.
        cases = (
            ("Authentic", "settings", self.OPEN_ENHANCED + down * 3, library, {}, 0, "af"),
            ("Smooth motion", "settings", self.OPEN_ENHANCED + down * 4, smooth, {}, 4, "wide"),
            ("Ace only", "library",
             title_open + ("PAD_RIGHT_SHOULDER", "WAIT_MS=80") * 5 + down * 2, title,
             {"wait_background": True}, 8, "cull"),
        )
        presses = ("PAD_DPAD_RIGHT", "WAIT_MS=80", "PAD_DPAD_LEFT", "WAIT_MS=80",
                   "PAD_DPAD_LEFT", "WAIT_MS=80", "PAD_SOUTH", "WAIT_MS=100")
        leave = ("KEY_ESCAPE", "WAIT_MS=120")
        for label, view, opening, settings, kwargs, part, key in cases:
            with self.subTest(row=label):
                untouched = self.next_ui_run(view, opening + leave, settings=settings,
                                             **kwargs)
                run = self.next_ui_run(view, opening + presses + leave, settings=settings,
                                       **kwargs)
                row = self.enhanced_row_focus(part)
                self.assertIn(row, self.focus_trail(untouched), f"{label}: the row takes focus")
                self.assertEqual(self.focus_trail(run)[-2], row,
                                 f"{label}: the presses are on the dimmed row")
                values = {page[key] for page in self.enhanced_pages(run)}
                self.assertEqual(len(values), 1, f"{label}: the row keeps its value: {values}")
                self.assertIsInstance(untouched["settings_json"], bytes, untouched["stdout"])
                self.assertEqual(run["settings_json"], untouched["settings_json"],
                                 f"{label}: settings.json keeps its bytes")

    def test_next_ui_enhanced_opens_focused_on_graphics_preset(self) -> None:
        """Audit 2026-11-17 F-0c428884: Settings > Enhanced opens with Graphics preset focused
        from its first frame, so Enter pressed on that frame takes the preset's next value.
        Failing-before: the page asked to focus an id no control registers, no control had the
        focus on its first frame, and that Enter did nothing."""
        focus = self.SETTINGS_FOCUS
        settings = {"graphics_preset": "custom",
                    "enhanced": {"default": "enhanced", "af": "16"}}
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 +
            ("KEY_RETURN", "KEY_RETURN", "WAIT_MS=150", "KEY_ESCAPE", "WAIT_MS=120"),
            settings=settings,
        )
        trail = self.focus_trail(run)
        self.assertEqual(trail[-3:], [focus["ace_open"], focus["preset"], focus["ace_open"]],
                         "the page opens on Graphics preset")
        saved = run["settings"]
        assert isinstance(saved, dict), run["stdout"]
        self.assertEqual(saved.get("graphics_preset"), "low",
                         "Enter on the page's first frame steps the focused preset")

    def test_next_ui_enhanced_tabs_leave_settings_bytes_unchanged(self) -> None:
        """Switching categories changes only session UI state, not settings.json bytes."""
        settings = {
            "fps_cap": 0,
            "graphics_preset": "high",
            "enhanced": {"default": "enhanced", "af": "16", "tess": "3", "load": "fast"},
        }
        before = self.next_ui_run("settings", ("WAIT_MS=100",), settings=settings)
        open_page = ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 + ("KEY_RETURN", "WAIT_MS=150")
        run = self.next_ui_run(
            "settings", open_page + ("KEY_E", "WAIT_MS=100", "KEY_E", "WAIT_MS=100",
                                      "KEY_Q", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=120"),
            settings=settings,
        )
        layouts = self.enhanced_layouts(run)
        self.assertTrue(layouts, run["stdout"])
        tabs = [layout["tab"] for layout in layouts]
        self.assertTrue(all(tab in tabs for tab in ("0", "1", "2")), tabs)
        self.assertEqual(tabs[-1], "1", "Q returns from Sound to Motion")
        before_json = before["settings_json"]
        after_json = run["settings_json"]
        self.assertIsInstance(before_json, bytes, "the baseline settings file was written")
        self.assertEqual(after_json, before_json,
                         "switching tabs and leaving the page preserve identical settings bytes")

    # The pictures of Settings > Enhanced a review looks at: (name, page, tab, width, height,
    # text size). The window sizes are the design size, the smallest supported one and 1080p.
    ENHANCED_SCREENSHOTS = (
        ("enhanced-library-picture", "library", 0, 1280, 720, 100),
        ("enhanced-library-motion", "library", 1, 1280, 720, 100),
        ("enhanced-title-sound", "title", 2, 1280, 720, 100),
        ("enhanced-title-controls", "title", 3, 1280, 720, 100),
        ("enhanced-ace-on-screen", "ace", 4, 1280, 720, 100),
        ("enhanced-ace-advanced", "ace", 5, 1280, 720, 100),
        ("enhanced-library-picture-960x540", "library", 0, 960, 540, 100),
        ("enhanced-library-picture-150pct", "library", 0, 1280, 720, 150),
        ("enhanced-library-picture-1920x1080", "library", 0, 1920, 1080, 100),
    )

    def test_next_ui_enhanced_layout_screenshots_when_requested(self) -> None:
        """With NAKAGAWA_PLAYER_UI_ENHANCED_SCREENSHOTS naming a folder, writes the UI-test
        player's own last frame of Settings > Enhanced there for each ENHANCED_SCREENSHOTS entry
        (a .bmp each): the library's page, a game's page and a game's page in Ace, at three
        window sizes and at the largest text size. Skipped, and reported as skipped, without
        the variable."""
        screenshot_dir = os.environ.get("NAKAGAWA_PLAYER_UI_ENHANCED_SCREENSHOTS")
        if not screenshot_dir:
            self.skipTest("NAKAGAWA_PLAYER_UI_ENHANCED_SCREENSHOTS names no folder")
        output = Path(screenshot_dir)
        title_open = (*self.OPEN_FIRST, *self.DOWN_TO_PLAY_MODE, *self.TO_PLAY_OPTIONS,
                      "KEY_RETURN", "WAIT_MS=250")
        ace_open = (
            *self.OPEN_TITLE, "KEY_TAB", "WAIT_MS=80",
            *(('KEY_RETURN', 'WAIT_MS=120') * 3), *self.ACE_TO_OPTIONS,
            "KEY_RETURN", "WAIT_MS=250",
        )
        pages: dict[str, tuple[str, tuple[str, ...], dict[str, object], str]] = {
            "library": ("settings", self.OPEN_ENHANCED, {}, "library"),
            "title": ("library", title_open, {"wait_background": True}, "TEST00005"),
            "ace": ("ready", ace_open,
                    {"post_build_ready": True, "ace_ready": True, "wait_background": True,
                     "enhancement_packages": {"TEST00006": "display-smoke-v1"}}, "TEST00006"),
        }
        for name, page, tab, width, height, text_size in self.ENHANCED_SCREENSHOTS:
            with self.subTest(picture=name):
                view, opening, kwargs, title = pages[page]
                settings: dict[str, object] = {"enhanced": {"default": "enhanced", "af": "16"}}
                if text_size != 100:
                    settings["text_size"] = text_size
                run = self.next_ui_run(
                    view, opening + ("KEY_E", "WAIT_MS=100") * tab + ("WAIT_MS=200",),
                    width=width, height=height, settings=settings,
                    screenshot_path=output / (name + ".bmp"), **kwargs)
                layouts = self.enhanced_layouts(run)
                self.assertTrue(layouts, (name, run["stdout"]))
                self.assertEqual(layouts[-1]["tab"], str(tab), (name, layouts[-1]))
                shown = self.enhanced_pages(run)
                self.assertTrue(shown, (name, run["stdout"]))
                self.assertEqual(shown[-1]["title"], title)
                if page == "ace":
                    self.assertEqual(shown[-1]["mode"], "Ace")
                self.assertTrue((output / (name + ".bmp")).is_file(), name)

    # Settings > Enhanced's Supersampling sentences at a render scale of 3x or 4x
    # (player_state.h PLAYER_SSAA_WARNING and PLAYER_SSAA_ANYWAY_SENTENCE).
    SSAA_WARNING = ("About 16 times the graphics work at this resolution; may stutter. "
                    "Runs at 2x; pick 4x anyway.")
    SSAA_ANYWAY = ("About 16 times the graphics work at this resolution; may stutter. "
                   "You chose 4x anyway.")

    def test_next_ui_enhanced_page_warns_for_supersampling_4x_at_4x(self) -> None:
        """Owner, 2026-11-15: a settings file from before the guard, with Supersampling 4x and
        the Resolution row at 4x, opens Settings > Enhanced with the row on 4x and its sentence
        saying what that costs and that games run at 2x. One step on the row picks 4x anyway,
        whose sentence names the cost, and the library saves it as "4-anyway"."""
        open_page = ("WAIT_MS=100",) + ("KEY_DOWN",) * 4 + ("KEY_RETURN", "WAIT_MS=150")
        run = self.next_ui_run(
            "settings",
            # Down from Graphics preset: Play mode, the Picture tab, then its rows to the sixth.
            open_page + ("KEY_DOWN", "WAIT_MS=50") * 8 +
            ("KEY_RETURN", "WAIT_MS=150", "KEY_ESCAPE", "WAIT_MS=100"),
            settings={"resolution_scale": 4,
                      "enhanced": {"default": "enhanced", "af": "16", "text": "on",
                                   "readout": "off", "notice": "on", "smooth": "off",
                                   "ssaa": "4"}},
        )
        pages = [page for page in self.enhanced_pages(run) if page.get("title") == "library"]
        self.assertTrue(pages, run["stdout"])
        self.assertEqual(pages[0]["ssaa"], "4x", pages[0])
        self.assertEqual(pages[0]["ssaa_sentence"], self.SSAA_WARNING, pages[0])
        self.assertEqual(pages[-1]["ssaa"], "4x anyway", pages[-1])
        self.assertEqual(pages[-1]["ssaa_sentence"], self.SSAA_ANYWAY, pages[-1])
        settings = run["settings"]
        assert isinstance(settings, dict)
        enhanced = settings.get("enhanced")
        assert isinstance(enhanced, dict), settings
        self.assertEqual(enhanced.get("ssaa"), "4-anyway", "the confirmation is saved for the library")

    @staticmethod
    def enhanced_panels(run: dict[str, object]) -> list[dict[str, str]]:
        """Each Settings > Enhanced detail panel the run drew, as player_ui_nk.c reports it:
        the focused control, the text runs shown on the panel, how many of them run past its
        box, and their text, each run ending in '^'."""
        panels = []
        for line in str(run["stdout"]).splitlines():
            if line.startswith("[PLAYER_UI_TEST] next_ui_enhanced_panel "):
                fields = line[len("[PLAYER_UI_TEST] next_ui_enhanced_panel "):].split("|", 3)
                panels.append(dict(field.split("=", 1) for field in fields))
        return panels

    def test_next_ui_enhanced_panel_shows_a_long_one_word_value_inside_it(self) -> None:
        """#2643, follow-up to #2644: a game's texture pack whose folder name is one long word
        (no space to wrap at) is shown whole in the detail panel when the d-pad reaches the
        Texture pack folder row, broken across lines inside the panel: no run of its text is
        drawn past the panel's edge. At 1280x720 and at Larger text in a 960x540 window.
        Failing before: the name was one run, drawn far past the panel's right edge."""
        name = ("ULUS10000_Remastered_HD_Texture_Pack_v2.1_final_with_widescreen_HUD_"
                "and_supersampled_fonts")
        title_open = (*self.OPEN_FIRST, *self.TITLE_TO_PLAY_MODE, "KEY_TAB", "WAIT_MS=80",
                      "KEY_RETURN", "WAIT_MS=250")
        rows = self.enhanced_tab_rows(0, own_page=True)
        # Down from Graphics preset: Play mode, the Picture tab, then its rows to the pack's.
        walk = ("PAD_DPAD_DOWN", "WAIT_MS=50") * (2 + len(rows)) + ("WAIT_MS=150",)
        with tempfile.TemporaryDirectory(prefix=".player-ui-pack-", dir=ROOT) as tmp:
            pack = Path(tmp) / name
            pack.mkdir()
            (pack / "textures.ini").write_text(
                "[options]\nversion = 1\nhash = quick\n[hashes]\n"
                "0880000004040000deadbeef = a.png\n0880100004040000cafef00d =\n",
                encoding="utf-8")
            for width, height, text_size in ((1280, 720, 100), (960, 540, 150)):
                with self.subTest(window=f"{width}x{height}", text=text_size):
                    settings: dict[str, object] = {
                        **self.LIBRARY_ENHANCED,
                        "title_play": {"TEST00005": {"mode": "enhanced"}},
                        "texture_packs": {"TEST00005": str(pack)},
                    }
                    if text_size != 100:
                        settings["text_size"] = text_size
                    run = self.next_ui_run("library", title_open + walk, settings=settings,
                                           width=width, height=height, wait_background=True)
                    trail = self.focus_trail(run)
                    self.assertEqual(trail[-1], self.SETTINGS_FOCUS["texpack_choose"],
                                     (trail, run["stdout"]))
                    shown = [panel for panel in self.enhanced_panels(run)
                             if panel["focus"] == self.SETTINGS_FOCUS["texpack_choose"]]
                    self.assertTrue(shown, run["stdout"])
                    self.assertGreater(int(shown[-1]["runs"]), 0, shown[-1])
                    self.assertEqual(shown[-1]["outside"], "0",
                                     f"no run of the panel's text is drawn past it: {shown[-1]}")
                    self.assertIn(name, shown[-1]["text"].replace("^", ""),
                                  f"the folder's name is shown whole: {shown[-1]}")

    def test_a_dedicated_data_root_keeps_everything_out_of_the_default_profile(self) -> None:
        """--user-data-root=<folder> opens the player on a second profile, for example a
        whole collection under test: a settings change lands in <folder>/config, and
        nothing is written under the default profile. Before, only the library moved;
        settings, logs, the cache and saves still went to the default profile."""
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100", "KEY_RETURN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE"),
            dedicated_data_root=True,
        )
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("resolution_scale"), 2, "the change was saved")
        self.assertIn("config/settings.json", run["dedicated_files"])
        self.assertEqual(run["default_profile_files"], [],
                         "nothing is written under the default profile")

    def test_next_ui_accessibility_settings_are_saved_and_back_returns(self) -> None:
        """#1739: Settings > Accessibility steps each setting with the keyboard, saves it,
        and Esc returns to Settings with its row focused. The test mode starts with
        Reduce motion On, so one step turns it Off."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "accessibility-settings",
            ("WAIT_MS=100", "KEY_RETURN", "KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "KEY_DOWN",
             "KEY_RETURN", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["accessibility_settings", "settings"])
        self.assertEqual(self.focus_trail(run),
                         [focus["interface_size"], focus["text_size"], focus["high_contrast"],
                          focus["reduce_motion"], focus["accessibility"]],
                         "the page opens on its first setting and Back focuses its row")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("interface_size"), 100, "Automatic steps to 100%")
        self.assertEqual(settings.get("text_size"), 100, "the text size was not stepped")
        self.assertEqual(settings.get("high_contrast_focus"), "on", "Automatic steps to On")
        self.assertEqual(settings.get("reduce_motion_choice"), "off", "On steps to Off")
        self.assertIs(settings.get("reduce_motion"), False,
                      "older players read Off as reduce_motion false")

    def test_next_ui_text_size_steps_and_is_saved(self) -> None:
        """Settings > Accessibility's Text size, under Interface size, steps Standard
        (100%), Large (125%) and Larger (150%) and saves each step as text_size in
        settings.json, without touching the interface size. The page keeps drawing
        and taking input at the larger sizes: Down still moves on to High contrast."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "accessibility-settings",
            ("WAIT_MS=100", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN",
             "WAIT_MS=100", "KEY_DOWN", "WAIT_MS=100"),
        )
        self.assertEqual(self.focus_trail(run),
                         [focus["interface_size"], focus["text_size"], focus["high_contrast"]],
                         "Text size is the second setting, and focus moves on past it")
        self.assertEqual([view for view, _ in self.screens(run)], ["accessibility_settings"])
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("text_size"), 150, "Standard steps to Large, then Larger")
        self.assertEqual(settings.get("interface_size"), 0,
                         "the interface size stays Automatic")

        wrapped = self.next_ui_run(
            "accessibility-settings",
            ("WAIT_MS=100", "KEY_DOWN", "KEY_RETURN", "KEY_RETURN", "KEY_RETURN",
             "WAIT_MS=100"),
        )
        settings = wrapped["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings.get("text_size"), 100, "Larger steps back to Standard")

    def test_next_ui_settings_pages_open_and_return(self) -> None:
        """#1302: the online, notices, build tools and cache (#1306) and removal pages are
        next-UI cards too."""
        focus = self.SETTINGS_FOCUS
        online = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS +
            ("KEY_LEFT", "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(online)],
                         ["settings", "online_settings", "settings"])
        trail = self.focus_trail(online)
        self.assertEqual(trail[-3:], [focus["online"], focus["developer"], focus["online"]],
                         "the page opens on its one switch and Back focuses its button")
        frames = online["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["developer_mode"], "1", "the page's switch is developer mode")

        # The notices page is opened through tools/nk_cli.py (CLI_INSTALL_ROOT).
        notices = self.next_ui_run(
            "settings", ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS + ("KEY_RETURN", "WAIT_MS=100"),
            env_extra=self.CLI_INSTALL_ROOT,
        )
        self.assertEqual([view for view, _ in self.screens(notices)],
                         ["settings", "prereq_about"])
        self.assertEqual(self.focus_trail(notices)[-1], focus["back"])

        # Build tools and cache opens on its switch; Tab passes Build speed and the
        # clear button and reaches Remove build tools. The Tabs wait for the page's
        # laid-out frame: on its first frame nk_ui holds a Tab one frame and runs it
        # with the next, so Build speed would be focused in no frame the trail reads
        # (a slow CI runner's WAIT_MS=100 ended before that second frame).
        # Right comes straight after the removal card opens, before its buttons are
        # laid out; nk_ui holds it a frame instead of losing it (a slow CI runner did).
        to_removal = ("KEY_RIGHT", "KEY_RETURN", "WAIT_VIEW=build_cache,5000",
                      "WAIT_LAID_OUT=5000", "KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_RETURN")
        removal = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS + to_removal +
            ("WAIT_MS=1", "KEY_RIGHT", "KEY_RETURN"),
            downloaded_tool_payload=True,
        )
        # #4456 review: the removal returns to build tools and cache, whose notice says so
        # (the main Settings page shows no notice).
        self.assertEqual([view for view, _ in self.screens(removal)],
                         ["settings", "build_cache", "confirm_remove_tools", "build_cache"],
                         "removing the tools returns to the page that says so (#4762)")
        trail = self.focus_trail(removal)
        self.assertIn(focus["build_cache"], trail)
        self.assertIn(focus["share_libraries"], trail, "the page opens on its switch")
        self.assertIn(focus["build_speed"], trail, "Build speed is the next stop")
        self.assertIn(focus["remove_tools"], trail)
        self.assertIn(focus["confirm_remove"], trail)
        self.assertFalse(removal["downloaded_tool_marker_exists"])
        self.assertRegex(str(removal["stdout"]),
                         r"\[PLAYER_UI_TEST\] next_ui_cover_cache size=[^|\n]*\|notice="
                         r"Build tools removed\. The next build asks before downloading them "
                         r"again\.\|shared=")

        kept = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS + to_removal +
            ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100"),
            downloaded_tool_payload=True,
        )
        self.assertTrue(kept["downloaded_tool_marker_exists"],
                        "the removal card opens on the choice that keeps the tools")
        self.assertEqual([view for view, _ in self.screens(kept)],
                         ["settings", "build_cache", "confirm_remove_tools", "build_cache"],
                         "keeping the tools returns to build tools and cache")
        self.assertEqual(self.focus_trail(kept)[-1], focus["remove_tools"],
                         "and focuses the button that opened the removal card")

        shared = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + self.TO_SETTINGS_BUTTONS +
            ("KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(shared)],
                         ["settings", "build_cache", "settings"])
        self.assertEqual(self.focus_trail(shared)[-1], focus["build_cache"],
                         "Back focuses the button that opened the page")
        settings = shared["settings"]
        assert isinstance(settings, dict)
        self.assertIs(settings.get("share_system_libraries"), False,
                      "the switch turns library sharing off and saves it")

    def test_build_cache_sizes_follow_their_folders_and_actions(self) -> None:
        """#4313: settings measures nested files at the same roots the actions use."""
        run = self.next_ui_run(
            "build-cache", ("WAIT_MS=400", "KEY_TAB", "KEY_TAB", "KEY_RETURN", "WAIT_MS=400",
                            "KEY_TAB", "KEY_RETURN", "WAIT_VIEW=confirm_remove_tools,5000",
                            "KEY_RIGHT", "KEY_RETURN", "WAIT_VIEW=build_cache,5000",
                            "WAIT_MS=400"),
            shared_cache={"one/a": bytes(1024), "two/b": bytes(1025)},
            downloaded_tool_payload=True, cover_cache={"cover.png": bytes(4096)})
        sizes = re.findall(r"next_ui_build_cache shared=([^|]+)\|tools=([^|]+)\|covers=([^\n]+)",
                           str(run["stdout"]))
        self.assertIn(("3 KB", "1 KB", "4 KB"), sizes)
        self.assertIn(("0 KB", "1 KB", "4 KB"), sizes)
        self.assertFalse(run["downloaded_tool_marker_exists"])
        self.assertEqual(sizes[-1], ("0 KB", "0 KB", "4 KB"))

    def test_build_cache_deep_tree_has_no_misleading_total(self) -> None:
        run = self.next_ui_run(
            "build-cache", ("WAIT_MS=400",), downloaded_tool_payload=True,
            shared_cache={"shallow": bytes(1024), "d/" * 40 + "end": bytes(1024)})
        self.assertIn("next_ui_build_cache shared=unknown|tools=1 KB|covers=0 KB",
                      str(run["stdout"]))

    def test_build_cache_counts_a_hard_linked_file_once(self) -> None:
        """#4313: two names of one file use its bytes on the disk once."""
        run = self.next_ui_run(
            "build-cache", ("WAIT_MS=400",), shared_cache={"one/a": bytes(2048)},
            shared_cache_hard_links={"two/b": "one/a"})
        self.assertIn("next_ui_build_cache shared=2 KB|tools=0 KB|covers=0 KB",
                      str(run["stdout"]))

    def test_build_cache_counts_a_link_as_itself(self) -> None:
        """#4313: a folder link is never followed, and one link does not make the size
        unknown. The 8 KB it leads to, outside the data folder, are not counted."""
        run = self.next_ui_run(
            "build-cache", ("WAIT_MS=400",), shared_cache={"one/a": bytes(2048)},
            shared_cache_outside_link="elsewhere")
        sizes = re.findall(r"next_ui_build_cache shared=([^|]+)\|", str(run["stdout"]))
        # A junction's own size is 0 on Windows; a symlink's is the length of its target.
        self.assertIn(sizes[-1], ("2 KB", "3 KB"), sizes)

    def test_build_cache_says_measuring_until_the_sizes_land(self) -> None:
        """#4313: a size on its way reads "Measuring…", never "unknown"."""
        run = self.next_ui_run("build-cache", ("WAIT_MS=400",), downloaded_tool_payload=True)
        stdout = str(run["stdout"])
        # The ellipsis is matched loosely: the pipe is decoded with the locale's code page.
        self.assertRegex(stdout, r"next_ui_build_cache shared=Measuring[^|]*\|"
                                 r"tools=Measuring[^|]*\|covers=Measuring[^\n]*\n")
        self.assertNotIn("=unknown", stdout)
        self.assertIn("next_ui_build_cache shared=0 KB|tools=1 KB|covers=0 KB", stdout)

    def test_next_ui_cover_art_opt_in_and_refresh(self) -> None:
        """#2632: cover art download is off by default, opt-in via Settings > Online and
        developer (naming thumbnails.libretro.com), matched by exact Redump name with
        &*/:<>?\\|\" -> _ filename mapping, cached under the data folder, and refreshed
        under Build tools and cache."""
        with tempfile.TemporaryDirectory(prefix=".cover-art-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso_path = scratch / "verified-art.iso"
            create_test_iso_with_executables(
                iso_path, build_plain_mips_elf(), disc_id="TEST00043",
                title="Synthetic Cover Disc",
            )
            icon = png_pixel(50, 190, 120)
            sector_size = 2048
            iso_bytes = bytearray(iso_path.read_bytes())

            def _both32(val: int) -> bytes:
                return struct.pack("<I", val) + struct.pack(">I", val)

            def _iso_rec(name: bytes, lba: int, size: int, is_dir: bool) -> bytes:
                rec = bytearray(33 + len(name) + ((33 + len(name)) & 1))
                rec[0] = len(rec)
                rec[2:10] = _both32(lba)
                rec[10:18] = _both32(size)
                rec[25] = 2 if is_dir else 0
                rec[28] = 1
                rec[31] = 1
                rec[32] = len(name)
                rec[33 : 33 + len(name)] = name
                return bytes(rec)

            # Append ICON0.PNG to PSP_GAME directory (LBA 34) using free sector 40.
            game_off = 34 * sector_size
            used = 0
            while used < sector_size and iso_bytes[game_off + used] != 0:
                used += iso_bytes[game_off + used]
            icon_rec = _iso_rec(b"ICON0.PNG;1", 40, len(icon), False)
            iso_bytes[game_off + used : game_off + used + len(icon_rec)] = icon_rec
            iso_bytes[40 * sector_size : 40 * sector_size + len(icon)] = icon
            iso = bytes(iso_bytes)

            sha1 = hashlib.sha1(iso).hexdigest()
            crc = f"{zlib.crc32(iso):08x}"
            cover_png = (
                b"\x89PNG\r\n\x1a\n"
                + png_chunk(b"IHDR", struct.pack(">IIBBBBB", 2, 2, 8, 6, 0, 0, 0))
                + png_chunk(b"IDAT", zlib.compress((b"\x00" + bytes((12, 34, 56, 255)) * 2) * 2))
                + png_chunk(b"IEND", b"")
            )
            cover_dir = scratch / "libretro-server"
            cover_dir.mkdir()
            (cover_dir / "Synthetic _ Cover_ _ Title_ (USA).png").write_bytes(cover_png)

            disc_list = (
                "<?xml version=\"1.0\"?>\n<datafile>\n"
                "<header><name>Synthetic</name><version>1</version></header>\n"
                "<game name=\"Synthetic &amp; Cover: / Title? (USA)\">\n"
                "<serial>TEST-00043</serial>\n"
                f"<rom name=\"verified.iso\" size=\"{len(iso)}\" crc=\"{crc}\" sha1=\"{sha1}\"/>\n"
                "</game>\n</datafile>\n"
            )

            # 1. Off by default: toggling nothing keeps download_cover_art == False and fetches nothing.
            add_events = ("WAIT_VIEW=experimental|unsupported|supported|error,15000",
                          "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=1500")
            off_run = self.next_ui_run(
                "library", add_events, drop_bytes=("source-owned.iso", iso),
                disc_list=disc_list, env_extra={"NK_UI_TEST_COVER_ART_DIR": str(cover_dir)},
            )
            off_settings = off_run["settings"]
            self.assertNotIn("cover_art_request=", str(off_run["stdout"]))
            self.assertNotIn("next_ui_cover_art", str(off_run["stdout"]))
            self.assertIn("[PLAYER_UI_TEST] next_ui_disc_icon index=2 width=1 height=1",
                          str(off_run["stdout"]))
            self.assertFalse(any(p.startswith("cache/cover-art/")
                                 for p in off_run["data_folder_files"]))
            if isinstance(off_settings, dict):
                self.assertIs(off_settings.get("download_cover_art"), False)

            # 2. Opt-in switch on Online and developer persists download_cover_art == True
            #    (Developer -> Discord status on Windows -> Nickname -> Online play ->
            #    Local play -> Download cover art).
            opt_in = self.next_ui_run(
                "online-settings",
                ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS +
                ("KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=200",
                 "KEY_ESCAPE", "WAIT_MS=100"),
            )
            self.assertIn(self.SETTINGS_FOCUS["cover_art"], self.focus_trail(opt_in))
            saved = opt_in["settings"]
            assert isinstance(saved, dict)
            self.assertIs(saved.get("download_cover_art"), True)
            self.assertIs(saved.get("online_play"), False)

            # 3. With opt-in ON, verified disc requests sanitized libretro PNG, caches & renders it.
            on_run = self.next_ui_run(
                "library", add_events + ("KEY_RETURN", "WAIT_MS=800"),
                drop_bytes=("source-owned.iso", iso), disc_list=disc_list,
                settings={"download_cover_art": True},
                env_extra={"NK_UI_TEST_COVER_ART_DIR": str(cover_dir)},
            )
            on_frames = on_run["frames"]
            assert isinstance(on_frames, list)
            self.assertEqual(on_frames[-1]["next_route"], "2")
            on_stdout = str(on_run["stdout"])
            expected_url = (
                "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/"
                "Named_Boxarts/Synthetic%20_%20Cover_%20_%20Title_%20%28USA%29.png"
            )
            self.assertIn(f"[PLAYER_UI_TEST] cover_art_request={expected_url}", on_stdout)
            self.assertIn("[PLAYER_UI_TEST] next_ui_cover_art index=2 width=2 height=2", on_stdout)
            self.assertIn(
                f"cache/cover-art/{sha1}.png",
                on_run["data_folder_files"],
                on_run["data_folder_files"],
            )

            # 4. Cached cover art loads from disk without a second download, and Build tools
            #    and cache shows non-zero size + Refresh cover art clears it.
            offline_hit = self.next_ui_run(
                "library", add_events, drop_bytes=("source-owned.iso", iso),
                disc_list=disc_list, settings={"download_cover_art": True},
                cover_cache={f"{sha1}.png": cover_png},
                env_extra={"NK_UI_TEST_COVER_ART_DIR": str(scratch / "empty-server")},
            )
            self.assertNotIn("cover_art_request=", str(offline_hit["stdout"]))
            self.assertIn("[PLAYER_UI_TEST] next_ui_cover_art index=2 width=2 height=2",
                          str(offline_hit["stdout"]))

            clear_run = self.next_ui_run(
                "build-cache",
                ("WAIT_MS=100", "KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_RETURN",
                 "WAIT_MS=200"),
                settings={"download_cover_art": True},
                cover_cache={f"{sha1}.png": cover_png},
            )
            clear_stdout = str(clear_run["stdout"])
            self.assertIn(
                "[PLAYER_UI_TEST] next_ui_cover_cache size=0 KB|notice=Cover art cache cleared. Covers for every verified disc download again now.",
                clear_stdout,
            )
            self.assertFalse(any(p.startswith("cache/cover-art/")
                                 for p in clear_run["data_folder_files"]))

            # Stay on Build tools and cache while the verified cover downloads again.
            refill = self.next_ui_run(
                "library", (*add_events, "KEY_S",
                            "WAIT_VIEW=settings,5000", "WAIT_LAID_OUT=5000",
                            *self.TO_SETTINGS_BUTTONS, "KEY_RIGHT", "KEY_RETURN",
                            "WAIT_VIEW=build_cache,5000", "WAIT_MS=400",
                            "KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_TAB", "KEY_RETURN",
                            "WAIT_MS=1000"),
                drop_bytes=("source-owned.iso", iso), disc_list=disc_list,
                settings={"download_cover_art": True}, cover_cache={f"{sha1}.png": cover_png},
                env_extra={"NK_UI_TEST_COVER_ART_DIR": str(cover_dir)})
            sizes = re.findall(r"next_ui_cover_cache size=([^|]+)", str(refill["stdout"]))
            self.assertIn("0 KB", sizes, self.screens(refill))
            self.assertIn("1 KB", sizes[sizes.index("0 KB") + 1:])
            self.assertEqual(self.screens(refill)[-1][0], "build_cache")

            # 5. Unmatched / unverified disc keeps ICON0 even with Download cover art on.
            other_iso = iso[:-1] + bytes([iso[-1] ^ 1])
            unmatched_run = self.next_ui_run(
                "library", add_events, drop_bytes=("source-owned-unverified.iso", other_iso),
                disc_list=disc_list, settings={"download_cover_art": True},
                env_extra={"NK_UI_TEST_COVER_ART_DIR": str(cover_dir)},
            )
            unmatched_out = str(unmatched_run["stdout"])
            self.assertNotIn("cover_art_request=", unmatched_out)
            self.assertNotIn("next_ui_cover_art ", unmatched_out)
            self.assertIn("next_ui_disc_icon index=2 width=1 height=1", unmatched_out)

    def test_next_ui_cheats_switch_is_off_until_turned_on(self) -> None:
        """The Cheats switch (#2639) on Settings > Online and developer options: a run that
        does not touch it leaves "cheats" false, and turning it on saves true."""
        untouched = self.next_ui_run(
            "online-settings", ("WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        if isinstance(untouched["settings"], dict):
            self.assertIsNot(untouched["settings"].get("cheats"), True)
        # Developer -> Discord status (Windows) -> Nickname -> Online play -> Local play
        # -> Download cover art -> News -> Cheats.
        turned_on = self.next_ui_run(
            "online-settings",
            ("WAIT_MS=100",) + self.DISCORD_ROW_DOWNS + ("KEY_DOWN",) * 6
            + ("KEY_RETURN", "WAIT_MS=200", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        saved = turned_on["settings"]
        assert isinstance(saved, dict)
        self.assertIs(saved.get("cheats"), True)
        self.assertIs(saved.get("download_cover_art"), False)

    def test_next_ui_online_page_back_is_pinned_below_its_scrolling_rows(self) -> None:
        """BACK on Settings > Online and developer options sits in the card's foot, under the
        rows, which scroll in their own box: with the Local play row the page is taller than
        the card at 1280x720, and BACK used to scroll out of the card, below the fold, where a
        click on its place missed. At 100% and 150% text, BACK is clickable when the page first
        opens, after focus has gone to the last row, and after the wheel has scrolled the rows;
        and the focus on the last row is in the picture, not behind BACK."""
        cheat_db = str(0x45B6)
        # BACK's place in the card's foot: its left edge is the card's text column and the card
        # ends at the window's foot bar, so (322, 600) is on it at 100% and at 150% text.
        click_back = ("MOUSE_MOVE=322,600", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP",
                      "WAIT_MS=500")
        # The rows under Developer mode; the switch for Achievements is disabled off Windows, and
        # a Windows build has the Discord status row (#4896).
        rows_below = (8 if os.name == "nt" else 7) + len(self.DISCORD_ROW_FOCUS)
        to_last_row = ("KEY_DOWN", "WAIT_MS=40") * rows_below
        for text_size in (100, 150):
            settings = {"text_size": text_size} if text_size != 100 else None
            for how, before in (
                ("first open", ()),
                ("focus on the last row", to_last_row + ("WAIT_LAID_OUT=5000",)),
                ("rows scrolled by the wheel",
                 ("MOUSE_MOVE=640,300",) + ("MOUSE_WHEEL=-3", "WAIT_MS=60") * 4
                 + ("WAIT_LAID_OUT=5000",)),
            ):
                with self.subTest(text_size=text_size, how=how):
                    run = self.next_ui_run(
                        "online-settings", ("WAIT_LAID_OUT=5000",) + before + click_back,
                        width=1280, height=720, settings=settings)
                    self.assertEqual([view for view, _ in self.screens(run)],
                                     ["online_settings", "settings"], "one click on BACK goes back")
                    if before == to_last_row + ("WAIT_LAID_OUT=5000",):
                        self.assertIn(cheat_db, self.focus_trail(run))
            with self.subTest(text_size=text_size, how="keyboard order"):
                # Down reaches every row in turn, then BACK; Up from BACK is the last row
                # again, though the box has that row below BACK's place on the screen.
                run = self.next_ui_run(
                    "online-settings",
                    ("WAIT_LAID_OUT=5000",) + ("KEY_DOWN", "WAIT_MS=40") * (rows_below + 1)
                    + ("KEY_UP", "WAIT_MS=200"),
                    width=1280, height=720, settings=settings)
                trail = self.focus_trail(run)
                self.assertEqual(len(trail), rows_below + 3, trail)
                self.assertEqual(trail[-3:], [cheat_db, self.SETTINGS_FOCUS["back"], cheat_db],
                                 trail)

    def test_next_ui_cheat_database_two_step_consent(self) -> None:
        """Settings lists the source on click one. Cancellation starts no DB request, even
        with a fresh destination. Only the confirmation writes the pinned file."""
        host = "raw.githubusercontent.com"
        source_url = f"https://{host}/Jstar269/nakagawa-recomp/main/assets/cheat_db_sources.json"
        digest = "1" * 40
        database_url = f"https://{host}/test/fixture/{digest}/cheat.db"
        contents = b"_S TEST-00001\n_G Synthetic\n_C0 Off\n_L 0x20001000 0x00000001\n"
        sentinel = b"previous database"
        entry = {
            "id": "fixture", "name": "Fixture database", "maintainer": "Fixture maintainer",
            "licence": "No licence stated", "homepage": "https://example.invalid/fixture",
            "commit": digest, "url": database_url, "size": len(contents),
            "sha256": hashlib.sha256(contents).hexdigest(),
        }
        listing = {"format": "nakagawa-cheat-db-sources", "schema_version": 1, "sources": [entry]}
        with tempfile.TemporaryDirectory(prefix=".cheat-db-", dir=ROOT) as tmp:
            folder = Path(tmp)
            (folder / "sources.json").write_text(json.dumps(listing), encoding="utf-8")
            (folder / "database.db").write_bytes(contents)
            env = {
                "NK_UI_TEST_CHEAT_DB_LIST": str(folder / "sources.json"),
                "NK_UI_TEST_CHEAT_DB_FILE": str(folder / "database.db"),
                "NK_UI_TEST_CHEAT_DB_URL": database_url,
            }
            # Developer, Discord status (Windows), Nickname, Online play, Local play, Cover art,
            # News, Cheats, the Windows Achievements switch (disabled on other hosts), then Cheat
            # database.
            open_page = (
                ("WAIT_LAID_OUT=5000",)
                + ("KEY_DOWN",) * ((8 if os.name == "nt" else 7) + len(self.DISCORD_ROW_FOCUS))
                + ("KEY_RETURN", "WAIT_VIEW=cheat_db,5000", "WAIT_LAID_OUT=5000")
            )
            first_click = ("KEY_RETURN", "WAIT_VIEW=cheat_db_confirm,5000", "WAIT_LAID_OUT=5000")
            return_to_page = ("WAIT_VIEW=cheat_db,5000", "WAIT_LAID_OUT=5000")

            def request_urls(run: dict[str, object]) -> list[str]:
                rows = re.findall(r"cheat_db_get url=(\S+) allow=(\S+) user_agent=(\S+)",
                                  str(run["stdout"]))
                for _, allowed, agent in rows:
                    self.assertEqual(allowed, host)
                    self.assertEqual(agent, "NakagawaRecomp/CheatDatabase")
                files = run["data_folder_files"]
                assert isinstance(files, list)
                self.assertFalse(any(str(name).startswith("cheats/cheat.db")
                                     and str(name).endswith(".part") for name in files), files)
                return [url for url, _, _ in rows]

            idle = self.next_ui_run("online-settings", open_page, env_extra=env)
            self.assertEqual(request_urls(idle), [])
            self.assertIsNone(idle["cheat_db_bytes"])
            cancelled = self.next_ui_run(
                "online-settings", open_page + first_click + ("KEY_RETURN",) + return_to_page,
                env_extra=env,
            )
            self.assertEqual(request_urls(cancelled), [source_url])
            self.assertIsNone(cancelled["cheat_db_bytes"])
            reopened = self.next_ui_run(
                "online-settings",
                open_page + first_click + ("KEY_ESCAPE",) + return_to_page
                + first_click + ("KEY_ESCAPE",) + return_to_page,
                env_extra=env,
            )
            self.assertEqual(request_urls(reopened), [source_url, source_url])
            self.assertIsNone(reopened["cheat_db_bytes"])
            waiting = self.next_ui_run("online-settings", open_page + first_click,
                                       env_extra=env, cheat_db_seed=sentinel)
            self.assertEqual(request_urls(waiting), [source_url])
            self.assertEqual(waiting["cheat_db_bytes"], sentinel)
            confirmed = self.next_ui_run(
                "online-settings", open_page + first_click + ("KEY_UP", "KEY_RETURN") + return_to_page,
                env_extra=env, cheat_db_seed=sentinel,
            )
            self.assertEqual(request_urls(confirmed), [source_url, database_url])
            self.assertEqual(confirmed["cheat_db_bytes"], contents)

            # After an explicit confirmation, Back dismisses progress while
            # the accepted download continues. Hold the fake response until Back.
            backed = self.next_ui_run(
                "online-settings", open_page + first_click + (
                    "KEY_UP", "KEY_RETURN", "WAIT_VIEW=cheat_db_busy,5000",
                    "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_VIEW=online_settings,5000",
                ),
                env_extra={**env, "NK_UI_TEST_CHEAT_DB_WAIT_FOR_BACK": "1"},
                cheat_db_seed=sentinel, wait_background=True,
            )
            self.assertEqual(request_urls(backed), [source_url, database_url])
            self.assertEqual(backed["cheat_db_bytes"], contents)

            from_disk = self.next_ui_run(
                "online-settings", open_page + (
                    "PAD_DPAD_RIGHT", "PAD_SOUTH", f"PICK_FILE={folder / 'database.db'}",
                    "WAIT_VIEW=cheat_db_confirm,5000", "WAIT_LAID_OUT=5000",
                    "PAD_DPAD_UP", "PAD_SOUTH",
                ) + return_to_page,
                env_extra=env,
            )
            self.assertEqual(request_urls(from_disk), [])
            self.assertEqual(from_disk["cheat_db_bytes"], contents)

    def test_next_ui_cheat_database_says_what_happened(self) -> None:
        """#4755: the page says whether a database is installed before anything is pressed, a
        download whose cheats start enabled is installed with every one of them off and says how
        many games it added, and a refusal says plainly that nothing was changed, keeps the
        installed database as it was and leaves the code as a detail."""
        host = "raw.githubusercontent.com"
        digest = "2" * 40
        database_url = f"https://{host}/test/fixture/{digest}/cheat.db"
        enabled = (b"_S TEST-00001\n_G Synthetic\n_C1 On in the source\n_L 0x20001000 0x00000001\n"
                   b"_C0 Off in the source\n_L 0x20001004 0x00000001\n"
                   b"_CO Letter O in the source\n_L 0x20001008 0x00000001\n")
        not_a_database = b"nothing here is a cheat\n"
        sentinel = b"previous database"

        def entry(contents: bytes) -> dict[str, object]:
            return {
                "id": "fixture", "name": "Fixture database", "maintainer": "Fixture maintainer",
                "licence": "No licence stated", "homepage": "https://example.invalid/fixture",
                "commit": digest, "url": database_url, "size": len(contents),
                "sha256": hashlib.sha256(contents).hexdigest(),
            }

        def page_lines(run: dict[str, object]) -> list[str]:
            return re.findall(r"next_ui_cheat_db (ok=.*)", str(run["stdout"]))

        open_page = (
            ("WAIT_LAID_OUT=5000",) + ("KEY_DOWN",) * (8 if os.name == "nt" else 7)
            + self.DISCORD_ROW_DOWNS
            + ("KEY_RETURN", "WAIT_VIEW=cheat_db,5000", "WAIT_LAID_OUT=5000")
        )
        confirm_download = (
            "KEY_RETURN", "WAIT_VIEW=cheat_db_confirm,5000", "WAIT_LAID_OUT=5000",
            "KEY_UP", "KEY_RETURN", "WAIT_VIEW=cheat_db,5000", "WAIT_LAID_OUT=5000",
        )
        with tempfile.TemporaryDirectory(prefix=".cheat-db-", dir=ROOT) as tmp:
            folder = Path(tmp)

            def run_with(contents: bytes, seed: bytes | None) -> dict[str, object]:
                listing = {"format": "nakagawa-cheat-db-sources", "schema_version": 1,
                           "sources": [entry(contents)]}
                (folder / "sources.json").write_text(json.dumps(listing), encoding="utf-8")
                (folder / "database.db").write_bytes(contents)
                return self.next_ui_run(
                    "online-settings", open_page + confirm_download,
                    env_extra={
                        "NK_UI_TEST_CHEAT_DB_LIST": str(folder / "sources.json"),
                        "NK_UI_TEST_CHEAT_DB_FILE": str(folder / "database.db"),
                        "NK_UI_TEST_CHEAT_DB_URL": database_url,
                    },
                    cheat_db_seed=seed,
                )

            # Before anything is pressed: not installed, then installed with a day.
            fresh = self.next_ui_run("online-settings", open_page)
            self.assertEqual(page_lines(fresh), ["ok=0 installed= status= detail="])
            seeded = self.next_ui_run("online-settings", open_page, cheat_db_seed=sentinel)
            self.assertRegex(page_lines(seeded)[-1],
                             r"^ok=0 installed=\d{4}-\d{2}-\d{2} status= detail=$")

            # A cheat that starts on in the source is installed off, and the page says so.
            added = run_with(enabled, sentinel)
            self.assertEqual(added["cheat_db_bytes"],
                             enabled.replace(b"_C1", b"_C0").replace(b"_CO", b"_C0"))
            self.assertRegex(
                page_lines(added)[-1],
                r"^ok=1 installed=\d{4}-\d{2}-\d{2} status=Cheats added for 1 game\. All start off\. detail=$")

            # A file that is not a cheat database: plain words, the code as a detail, nothing replaced.
            refused = run_with(not_a_database, sentinel)
            self.assertEqual(refused["cheat_db_bytes"], sentinel)
            last = page_lines(refused)[-1]
            self.assertRegex(last, r"^ok=0 installed=\d{4}-\d{2}-\d{2} "
                                   r"status=That file isn't a cheat database\. Nothing was changed\. "
                                   r"detail=CHEAT_DB_NOT_A_DATABASE: ")
            self.assertNotIn("(_C0)", last.split("status=")[1].split(" detail=")[0])
            # Without a database before, a refusal installs none.
            none = run_with(not_a_database, None)
            self.assertIsNone(none["cheat_db_bytes"])
            self.assertIn("ok=0 installed= status=That file isn't a cheat database.", page_lines(none)[-1])

    # The next UI's controller page (player_ui_nk.h), as the frame line prints it.
    CONTROLLER_FOCUS = {
        "select": str(0x4600), "start": str(0x4601), "rtrigger": str(0x4607),
        "stick_up": str(0x460F), "stick": str(0x4626), "calibrate": str(0x4625),
        "back": str(0x4628), "scope": str(0x4629), "calibration_cancel": str(0x462B),
    }
    # From the first binding, two steps right reach the stick choice, and three down
    # from it Calibrate stick.
    TO_STICK = ("KEY_RIGHT", "KEY_RIGHT")
    TO_CALIBRATE = TO_STICK + ("KEY_DOWN", "KEY_DOWN", "KEY_DOWN")

    @staticmethod
    def saved_profile(run: dict[str, object]) -> dict[str, object]:
        """The input profile the run left on disk: each Controls change saves it."""
        assert run["profile_exists"], "the change was saved without a Save step"
        profile = json.loads(str(run["profile_text"]))
        assert isinstance(profile, dict)
        return profile

    @staticmethod
    def keys_of(profile: dict[str, object]) -> dict[str, str]:
        entries = profile["keyboard_bindings"]
        assert isinstance(entries, list)
        return {entry["control"]: entry["primary"] for entry in entries}

    def test_next_ui_controller_rebind_calibrate_save_and_back(self) -> None:
        """Controller settings in the next UI run the input_settings handlers.

        #1299: a button another control uses moves to the chosen one, and that control
        takes the chosen one's button, so the mapping never conflicts; every change is
        written to the input profile at once."""
        focus = self.CONTROLLER_FOCUS
        bind = self.next_ui_run(
            "controller", ("WAIT_MS=100", "KEY_DOWN", "KEY_RETURN", "PAD_SOUTH", "WAIT_MS=100"),
        )
        frames = bind["frames"]
        assert isinstance(frames, list)
        self.assertEqual(self.focus_trail(bind)[:2], [focus["select"], focus["start"]],
                         "the page opens on the first binding")
        self.assertIn("1", [frame["controller_capturing"] for frame in frames],
                      "choosing a binding waits for a button")
        self.assertEqual(frames[-1]["controller_capturing"], "0",
                         "the controller's button is taken, not routed to the page")
        self.assertEqual(frames[-1]["controller_conflicts"], "0", "a taken button swaps")
        self.assertEqual(frames[-1]["key_note"], "1", "the page names the control that changed")
        self.assertNotEqual(frames[0]["start_binding"], frames[-1]["start_binding"])
        buttons = {entry["control"]: entry["primary"]
                   for entry in self.saved_profile(bind)["psp_bindings"]}  # type: ignore[union-attr]
        self.assertEqual((buttons["start"], buttons["cross"]), ("south", "start"))

        stick = self.next_ui_run(
            "controller", ("WAIT_MS=100",) + self.TO_STICK + ("KEY_RETURN", "WAIT_MS=100"),
        )
        self.assertEqual(self.focus_trail(stick)[-1], focus["stick"])
        calibration = self.saved_profile(stick)["calibration"]
        assert isinstance(calibration, dict)
        self.assertEqual((calibration["analog_x"]["host_axis"], calibration["analog_y"]["host_axis"]),
                         ("rightx", "righty"), "the PSP stick follows the right stick")

        cancel = self.next_ui_run(
            "controller", ("WAIT_MS=100", "KEY_RETURN", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        frames = cancel["frames"]
        assert isinstance(frames, list)
        self.assertIn("1", [frame["controller_capturing"] for frame in frames])
        self.assertEqual(frames[-1]["view"], "controller", "Esc while waiting only cancels")
        self.assertEqual(frames[-1]["controller_capturing"], "0")
        self.assertEqual(frames[-1]["select_binding"], frames[0]["select_binding"])

        calibrate = self.next_ui_run(
            "controller",
            ("WAIT_MS=100",) + self.TO_CALIBRATE +
            ("KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        frames = calibrate["frames"]
        assert isinstance(frames, list)
        self.assertIn("1", [frame["calibrating"] for frame in frames])
        self.assertEqual(frames[-1]["calibrating"], "0")
        self.assertEqual(frames[-1]["view"], "controller")
        self.assertEqual(self.focus_trail(calibrate)[-3:],
                         [focus["calibrate"], focus["calibration_cancel"], focus["calibrate"]],
                         "the rest step opens on Cancel and Esc returns to Calibrate stick")

        # Down from Calibrate stick reaches Back, at the right end of the button
        # row; the mapping choice is next to it and Reset to defaults is first.
        scope = self.next_ui_run(
            "controller",
            ("WAIT_MS=100",) + self.TO_CALIBRATE + ("KEY_DOWN", "KEY_LEFT", "KEY_RETURN",
                                                     "WAIT_MS=100"),
        )
        frames = scope["frames"]
        assert isinstance(frames, list)
        self.assertEqual(self.focus_trail(scope)[-3:],
                         [focus["calibrate"], focus["back"], focus["scope"]])
        self.assertEqual(frames[0]["input_scope"], "global")
        self.assertEqual(frames[-1]["input_scope"], "TEST00005")
        self.assertEqual(frames[-1]["input_titles"], "1")
        # The same choice again goes back to the global mapping.
        unscoped = self.next_ui_run(
            "controller",
            ("WAIT_MS=100",) + self.TO_CALIBRATE + ("KEY_DOWN", "KEY_LEFT", "KEY_RETURN",
                                                     "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100"),
        )
        frames = unscoped["frames"]
        assert isinstance(frames, list)
        self.assertIn("TEST00005", [frame["input_scope"] for frame in frames])
        self.assertEqual(frames[-1]["input_scope"], "global")
        self.assertEqual(frames[-1]["input_titles"], "0")

        # Opened from Settings, the page shows the selected game's own mapping (#5587). The first
        # run leaves one on disk, and the second starts on the global mapping, as every start does.
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            kept = {"NK_INPUT_PROFILE": str(Path(tmp) / "input_profile.json")}
            to_row = ("WAIT_MS=100",) + self.TO_CALIBRATE + ("KEY_DOWN",)
            self.next_ui_run("controller", to_row + ("KEY_LEFT", "KEY_RETURN", "WAIT_MS=100",
                                                     "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100"),
                             env_extra=kept)
            opened = self.next_ui_run("controller", to_row + ("KEY_RETURN", "WAIT_MS=100",
                                                              "KEY_RETURN", "WAIT_MS=100"),
                                      env_extra=kept)
        frames = opened["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[0]["input_scope"], frames[0]["input_titles"]), ("global", "1"))
        self.assertEqual([view for view, _ in self.screens(opened)],
                         ["controller", "settings", "controller"])
        self.assertEqual(frames[-1]["input_scope"], "TEST00005")

        fallback = self.next_ui_run("controller", ("WAIT_MS=100",), invalid_profile=True)
        frames = fallback["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["profile_fallback"], "1",
                         "an unreadable profile is reported, and the defaults are used")

        back = self.next_ui_run(
            "controller",
            ("WAIT_MS=100",) + self.TO_CALIBRATE + ("KEY_DOWN", "KEY_RETURN", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(back)], ["controller", "settings"])
        self.assertEqual(self.focus_trail(back)[-1], self.SETTINGS_FOCUS["controller"],
                         "Back returns to Settings on Controls")

        # A profile that cannot be written (its folder is a file): the binding's write
        # fails and says so, the first Back keeps the page to show it, and Back again
        # leaves without saving.
        unwritable = {"NK_INPUT_PROFILE": str(PLAYER_EXE / "input_profile.json")}
        rebind_and_back = (("WAIT_MS=100", "KEY_DOWN", "KEY_RETURN", "PAD_SOUTH", "WAIT_MS=100",
                            "KEY_UP") + self.TO_CALIBRATE + ("KEY_DOWN", "KEY_RETURN", "WAIT_MS=100"))
        stay = self.next_ui_run("controller", rebind_and_back, env_extra=unwritable)
        frames = stay["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["profile_save_notice"], "1", "the failed write is shown")
        self.assertEqual(frames[-1]["view"], "controller", "the first Back stays to show it")
        leave = self.next_ui_run("controller", rebind_and_back + ("KEY_RETURN", "WAIT_MS=100"),
                                 env_extra=unwritable)
        self.assertEqual([view for view, _ in self.screens(leave)], ["controller", "settings"],
                         "Back again leaves without saving")

    def test_next_ui_controls_page_stays_while_pad_buttons_are_tried(self) -> None:
        """No button of a controller leaves the Controls page while its buttons are tried.
        Failing before: LB went to About, Start and B closed the page, and Select + RB opened
        the developer log."""
        presses = ("PAD_LEFT_SHOULDER", "PAD_RIGHT_SHOULDER", "PAD_START", "PAD_BACK", "PAD_EAST",
                   "PAD_NORTH", "PAD_WEST", "PAD_LEFT_TRIGGER=100", "PAD_LEFT_TRIGGER=0",
                   "PAD_RIGHT_TRIGGER=100", "PAD_RIGHT_TRIGGER=0")
        for press in presses:
            if press.endswith("=0"):
                continue
            with self.subTest(press=press):
                steps = [press, press.replace("=100", "=0")] if "=" in press else [press]
                run = self.next_ui_run("controller", ("WAIT_MS=100", *steps, "WAIT_MS=150"))
                self.assertEqual([view for view, _ in self.screens(run)], ["controller"])
        chord = self.next_ui_run(
            "controller", ("WAIT_MS=100", "PAD_BACK_HOLD", "PAD_RIGHT_SHOULDER", "PAD_BACK_UP",
                           "WAIT_MS=150"), settings={"developer_mode": True})
        self.assertEqual([view for view, _ in self.screens(chord)], ["controller"])
        # The keyboard's Esc leaves at once, and the other pages keep the shoulders.
        for view, press, seen in (("controller", "KEY_ESCAPE", ["controller", "settings"]),
                                  ("settings", "PAD_EAST", ["settings", "library"])):
            with self.subTest(view=view, press=press):
                run = self.next_ui_run(view, ("WAIT_MS=100", press, "WAIT_MS=150"))
                self.assertEqual([shown for shown, _ in self.screens(run)], seen)
        shoulder = self.next_ui_run("settings", ("WAIT_MS=100", "PAD_LEFT_SHOULDER", "WAIT_MS=150"))
        self.assertNotEqual(shoulder["frames"][-1]["view"], "settings")  # type: ignore[index]

    def test_next_ui_controls_page_stays_from_its_first_frame(self) -> None:
        """A press that comes before the page was first drawn is tried on it as well. Failing
        before: LB went on to About, and B queued the library's quit question."""
        to_page = ("WAIT_MS=100",) + ("KEY_DOWN",) * 3 + ("KEY_RIGHT", "KEY_DOWN", "KEY_RETURN")
        for press in ("PAD_LEFT_SHOULDER", "PAD_START", "PAD_EAST"):
            with self.subTest(press=press):
                run = self.next_ui_run("settings", to_page + (press, "WAIT_MS=150"))
                self.assertEqual([view for view, _ in self.screens(run)], ["settings", "controller"])
        out = self.next_ui_run(
            "settings", to_page + ("PAD_EAST", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100",
                                   "KEY_ESCAPE", "WAIT_MS=150"))
        direct = self.next_ui_run(
            "settings", to_page + ("WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100", "KEY_ESCAPE",
                                   "WAIT_MS=150"))
        self.assertEqual(self.screens(out), self.screens(direct),
                         "the library behind Settings asks nothing")

    def test_next_ui_controls_page_goes_back_when_b_is_held(self) -> None:
        """B held for a second is the pad's way out of the Controls page. Held for less, or
        pressed to end a calibration or as the button a control waits for, it stays."""
        held = self.next_ui_run(
            "controller", ("WAIT_MS=100", "PAD_EAST_HOLD", "WAIT_MS=1400", "PAD_EAST_UP",
                           "WAIT_MS=100"))
        self.assertEqual([view for view, _ in self.screens(held)], ["controller", "settings"])
        self.assertEqual(self.focus_trail(held)[-1], self.SETTINGS_FOCUS["controller"],
                         "it returns to Settings on Controls, as Back does")
        short = self.next_ui_run(
            "controller", ("WAIT_MS=100", "PAD_EAST_HOLD", "WAIT_MS=300", "PAD_EAST_UP",
                           "WAIT_MS=1200"))
        self.assertEqual([view for view, _ in self.screens(short)], ["controller"])
        away = self.next_ui_run(
            "controller", ("WAIT_MS=100", "PAD_EAST_HOLD", "WAIT_MS=300", "FOCUS_LOST",
                           "WAIT_MS=1400", "FOCUS_GAINED", "WAIT_MS=100"))
        self.assertEqual([view for view, _ in self.screens(away)], ["controller"],
                         "the hold ends when the window loses the focus")
        bound = self.next_ui_run(
            "controller", ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=50", "PAD_EAST_HOLD",
                           "WAIT_MS=1400", "PAD_EAST_UP", "WAIT_MS=100"))
        frames = bound["frames"]
        assert isinstance(frames, list)
        self.assertEqual([view for view, _ in self.screens(bound)], ["controller"])
        self.assertIn("1", [frame["controller_capturing"] for frame in frames])
        self.assertEqual(frames[-1]["controller_capturing"], "0")
        self.assertNotEqual(frames[-1]["select_binding"], frames[0]["select_binding"],
                            "B is the button Select waited for")
        for press, calibrating in (("PAD_EAST", "0"), ("PAD_LEFT_SHOULDER", "1"),
                                   ("PAD_START", "1")):
            with self.subTest(calibrating=press):
                run = self.next_ui_run(
                    "controller", ("WAIT_MS=100",) + self.TO_CALIBRATE +
                    ("KEY_RETURN", "WAIT_MS=50", press + "_HOLD", "WAIT_MS=1400", press + "_UP",
                     "WAIT_MS=100"))
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual([view for view, _ in self.screens(run)][-1], "controller")
                self.assertNotIn("settings", [frame["view"] for frame in frames])
                self.assertEqual(frames[-1]["calibrating"], calibrating)

    def test_next_ui_calibration_rest_sampling_survives_a_visit_to_the_developer_log(
            self) -> None:
        """Audit 2026-11-17 F-4403fc76: the stick calibration runs on the frame's own clock.

        The rest step samples the resting stick for about a second (duration_ms). Failing
        before: calibration kept its own clock, which advanced only while its page was
        shown, so F12 to the developer log and back gave one step as long as the whole time
        away, and the rest step ended at once on its first frame back, after a few samples."""
        focus = self.CONTROLLER_FOCUS
        run = self.next_ui_run(
            "controller",
            ("WAIT_MS=100",) + self.TO_CALIBRATE +
            ("KEY_RETURN", "KEY_F12", "WAIT_MS=2000", "KEY_F12", "WAIT_MS=100"),
            settings={"developer_mode": True},
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(focus["calibrate"], self.focus_trail(run))
        views = [frame["view"] for frame in frames]
        self.assertIn("developer_log", views, run["stdout"])
        away = views.index("developer_log")
        back = [frame for frame in frames[away:] if frame["view"] == "controller"]
        self.assertTrue(back, run["stdout"])
        self.assertEqual(back[0]["calibrating"], "1")
        self.assertEqual(back[-1]["calib_stage"], "1",
                         "the rest step is still sampling after the 2 s away")
        self.assertLess(int(back[-1]["calib_elapsed"]), 1000, back[-1])
        self.assertGreater(int(back[-1]["calib_samples"]), int(back[0]["calib_samples"]),
                           "it keeps sampling on the frames after the return")

    def test_next_ui_keyboard_keys_rebind_refuse_reset_and_save(self) -> None:
        """#1299: KEYBOARD shows the keys; a chosen button takes the next key pressed,
        a key another control uses moves to it and that control takes its old key,
        the stick's four keys rebind the same way, Reset to defaults resets the keys,
        and every change is written to the profile the game is handed."""
        # Up from the first binding is KEYBOARD; Down twice from it is Start's key.
        to_start = ("WAIT_MS=100", "KEY_UP", "KEY_RETURN", "WAIT_MS=100", "KEY_DOWN", "KEY_DOWN")
        # Down from L trigger, the last row of the first column, then Left, is Reset to
        # defaults, the first of the buttons under the cards.
        to_reset = ("KEY_DOWN",) * 6 + ("KEY_LEFT",)
        save = self.next_ui_run(
            "controller", to_start + ("KEY_RETURN", "KEY_C", "WAIT_MS=100"),
        )
        frames = save["frames"]
        assert isinstance(frames, list)
        # Under load the two Downs can land in one drawn frame (input waits for the
        # new page's layout), so Select may not be drawn focused on the way.
        trail = self.focus_trail(save)
        self.assertEqual(trail[1], str(0x462D), "Up from the first binding is KEYBOARD")
        on_the_way = trail[2:] if trail[2:3] != [str(0x4600)] else trail[3:]
        self.assertEqual(on_the_way[:1], [str(0x4601)], "two Downs from KEYBOARD reach Start")
        self.assertEqual(frames[0]["input_device"], "controller")
        self.assertEqual(frames[-1]["input_device"], "keyboard")
        self.assertIn("1", [frame["controller_capturing"] for frame in frames],
                      "choosing Start's key waits for a key")
        self.assertEqual((frames[0]["start_key"], frames[-1]["start_key"]), ("40", "6"),
                         "the C key pressed is Start's key, not routed to the page")
        self.assertEqual(self.keys_of(self.saved_profile(save))["start"], "c")

        swap = self.next_ui_run(
            "controller",
            to_start + ("KEY_RETURN", "KEY_X", "WAIT_MS=100", "KEY_RETURN", "PAD_SOUTH",
                        "WAIT_MS=100"),
        )
        frames = swap["frames"]
        assert isinstance(frames, list)
        noted = [frame for frame in frames if frame["key_note"] == "1"]
        self.assertTrue(noted, "X, Cross's key, moves to Start with a note naming Cross")
        self.assertEqual({frame["start_key"] for frame in noted}, {"27"})
        self.assertEqual(frames[-1]["controller_capturing"], "0",
                         "a controller press stops the wait for a key")
        keys = self.keys_of(self.saved_profile(swap))
        self.assertEqual((keys["start"], keys["cross"]), ("x", "return"),
                         "Cross takes Start's old key: nothing is left without one")

        stick = self.next_ui_run(
            "controller",
            ("WAIT_MS=100", "KEY_UP", "KEY_RETURN", "WAIT_MS=100", "KEY_DOWN", "KEY_RIGHT",
             "KEY_RIGHT", "KEY_RETURN", "KEY_W", "WAIT_MS=100"),
        )
        focus = self.CONTROLLER_FOCUS
        trail = self.focus_trail(stick)
        self.assertEqual(trail[-1], focus["stick_up"],
                         "the stick's keys sit beside the buttons, on the stick card")
        self.assertLess(trail.index(focus["select"]), len(trail) - 1,
                        "reached from the buttons: Down, then Right twice")
        keys = self.keys_of(self.saved_profile(stick))
        self.assertEqual((keys["stick_up"], keys["rtrigger"]), ("w", "i"),
                         "the stick's up key is W now, and R takes I")

        reset = self.next_ui_run(
            "controller",
            to_start + ("KEY_RETURN", "KEY_C", "WAIT_MS=100") + to_reset +
            ("KEY_RETURN", "WAIT_MS=100"),
        )
        frames = reset["frames"]
        assert isinstance(frames, list)
        self.assertIn("6", [frame["start_key"] for frame in frames])
        self.assertEqual(frames[-1]["start_key"], "40", "Reset to defaults resets the keys")
        self.assertEqual(frames[-1]["start_binding"], frames[0]["start_binding"])
        self.assertEqual(frames[-1]["view"], "controller")
        self.assertEqual(self.keys_of(self.saved_profile(reset))["start"], "return",
                         "the reset is saved too")

    # Mouse aiming (#1791): the keyboard keys' button and the settings it opens.
    AIM_FOCUS = {
        "open": str(0x462E), "toggle": str(0x462F), "speed_down": str(0x4630),
        "speed_up": str(0x4631), "smoothing_down": str(0x4632), "smoothing_up": str(0x4633),
        "invert_x": str(0x4634), "invert_y": str(0x4635), "done": str(0x4636),
        "stick_right": str(0x4612),
    }

    @staticmethod
    def aim_trail(run: dict[str, object]) -> list[tuple[str, str, str]]:
        """(view, aim_open, aim_mouse) as the frames show them, with repeats collapsed."""
        frames = run["frames"]
        assert isinstance(frames, list)
        trail: list[tuple[str, str, str]] = []
        for frame in frames:
            state = (frame["view"], frame["aim_open"], frame["aim_mouse"])
            if not trail or trail[-1] != state:
                trail.append(state)
        return trail

    def test_next_ui_mouse_aim_settings_with_keyboard_and_controller(self) -> None:
        """#1791: mouse aiming is turned on from the player. With KEYBOARD shown, a MOUSE
        AIM button sits under the stick card, beside Back; it opens the mouse aiming settings, where
        the switch, the speed and smoothing steps and each direction's inversion change the
        mapping and are written to the input profile at once, the file a launched game is
        handed. The arrow keys and Enter, and a controller's d-pad, A and B, both work them;
        Done, Esc and B return to the keys, on the button that opened the settings."""
        aim = self.AIM_FOCUS
        # Up from the first binding is KEYBOARD; from Select, Right twice is the stick's Up
        # key and three Downs its Right key. One more Down reaches the pair under the card,
        # MOUSE AIM and Back: Right then Left ends on MOUSE AIM from either of them.
        to_button = ("WAIT_MS=100", "KEY_UP", "KEY_RETURN", "WAIT_MS=100", "KEY_DOWN",
                     "KEY_RIGHT", "KEY_RIGHT", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN",
                     "KEY_RIGHT", "KEY_LEFT", "WAIT_MS=100")
        fresh = self.next_ui_run("controller", to_button)
        frames = fresh["frames"]
        assert isinstance(frames, list)
        trail = self.focus_trail(fresh)
        self.assertIn(aim["stick_right"], trail, "the stick's Right key is on the way")
        self.assertEqual(trail[-1], aim["open"], "the button is under the stick card")
        self.assertEqual((frames[-1]["aim_open"], frames[-1]["aim_mouse"], frames[-1]["aim_speed"],
                          frames[-1]["aim_smoothing"], frames[-1]["aim_invert"]),
                         ("0", "0", "100", "0", "00"), "a new profile has mouse aiming off")

        # The keyboard: open, switch on, one speed step up, one smoothing step up, invert
        # left and right, then Done. Right puts the focus on a stepper's plus whichever of
        # its two steps Down reached.
        keys = self.next_ui_run(
            "controller",
            to_button + ("KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "KEY_DOWN", "KEY_RIGHT",
                         "KEY_RETURN", "KEY_DOWN", "KEY_RIGHT", "KEY_RETURN", "KEY_DOWN",
                         "KEY_RETURN", "KEY_DOWN", "KEY_DOWN", "WAIT_MS=100", "KEY_RETURN",
                         "WAIT_MS=100"),
        )
        frames = keys["frames"]
        assert isinstance(frames, list)
        self.assertEqual(self.aim_trail(keys),
                         [("controller", "0", "0"), ("controller", "1", "0"),
                          ("controller", "1", "1"), ("controller", "0", "1")],
                         "the settings open, the switch turns aiming on, and Done closes them")
        trail = self.focus_trail(keys)
        opened = trail.index(aim["toggle"])
        self.assertEqual(trail[opened - 1], aim["open"], "the settings open on their switch")
        self.assertEqual([step for step in trail[opened:] if step in
                          (aim["speed_up"], aim["smoothing_up"], aim["invert_x"], aim["invert_y"],
                           aim["done"])],
                         [aim["speed_up"], aim["smoothing_up"], aim["invert_x"], aim["invert_y"],
                          aim["done"]],
                         "Down goes through the rows to Done")
        self.assertEqual(trail[-1], aim["open"],
                         "Done returns to the keys, on the button that opened the settings")
        self.assertEqual((frames[-1]["aim_speed"], frames[-1]["aim_smoothing"],
                          frames[-1]["aim_invert"], frames[-1]["input_device"]),
                         ("110", "5", "10", "keyboard"))
        self.assertEqual(self.saved_profile(keys)["aim"],
                         {"mouse": True, "sensitivity": 110, "invert_x": True, "invert_y": False,
                          "smoothing": 5},
                         "every change is in the input profile, with no Save step")

        # Esc on the settings goes back to the keys, not out of Controls.
        escaped = self.next_ui_run(
            "controller",
            to_button + ("KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE",
                         "WAIT_MS=100"),
        )
        self.assertEqual(self.aim_trail(escaped)[-2:],
                         [("controller", "1", "1"), ("controller", "0", "1")],
                         "Esc closes the settings and keeps the Controls page")
        self.assertEqual(self.focus_trail(escaped)[-1], aim["open"])
        self.assertIs(self.saved_profile(escaped)["aim"]["mouse"], True)  # type: ignore[index]

        # A controller alone: the d-pad moves, A opens and switches, minus slows the aim, B
        # returns to the keys, and B held then leaves Controls, where a short B stays (#5551).
        pad_to_button = ("WAIT_MS=100", "PAD_DPAD_UP", "PAD_SOUTH", "WAIT_MS=100",
                         "PAD_DPAD_DOWN", "PAD_DPAD_RIGHT", "PAD_DPAD_RIGHT", "PAD_DPAD_DOWN",
                         "PAD_DPAD_DOWN", "PAD_DPAD_DOWN", "PAD_DPAD_DOWN", "PAD_DPAD_RIGHT",
                         "PAD_DPAD_LEFT", "WAIT_MS=100")
        pad = self.next_ui_run(
            "controller",
            pad_to_button + ("PAD_SOUTH", "WAIT_MS=100", "PAD_SOUTH", "PAD_DPAD_DOWN",
                             "PAD_DPAD_LEFT", "PAD_SOUTH", "WAIT_MS=100", "PAD_EAST",
                             "WAIT_MS=100", "PAD_EAST_HOLD", "WAIT_MS=1400", "PAD_EAST_UP",
                             "WAIT_MS=100"),
        )
        self.assertEqual(self.aim_trail(pad),
                         [("controller", "0", "0"), ("controller", "1", "0"),
                          ("controller", "1", "1"), ("controller", "0", "1"),
                          ("settings", "0", "1")],
                         "B closes the settings first, then leaves Controls when it is held")
        # The B that closes the settings does not count as held on the keys behind them.
        once = self.next_ui_run(
            "controller", pad_to_button + ("PAD_SOUTH", "WAIT_MS=100", "PAD_EAST_HOLD",
                                           "WAIT_MS=1400", "PAD_EAST_UP", "WAIT_MS=100"))
        self.assertEqual(self.aim_trail(once),
                         [("controller", "0", "0"), ("controller", "1", "0"),
                          ("controller", "0", "0")])
        trail = self.focus_trail(pad)
        self.assertIn(aim["speed_down"], trail, "Left reaches the speed's minus")
        self.assertEqual(self.saved_profile(pad)["aim"],
                         {"mouse": True, "sensitivity": 90, "invert_x": False, "invert_y": False,
                          "smoothing": 0})

        # At 150% text in the smallest window the settings still take every press: the rows
        # are on screen and in reach (they ran off this window on the stick card).
        large = self.next_ui_run(
            "controller",
            to_button + ("KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "KEY_DOWN", "KEY_DOWN",
                         "KEY_DOWN", "KEY_DOWN", "KEY_RETURN", "KEY_DOWN", "WAIT_MS=100",
                         "KEY_RETURN", "WAIT_MS=100"),
            settings={"text_size": 150}, width=960, height=540,
        )
        self.assertEqual(self.aim_trail(large)[-1], ("controller", "0", "1"))
        self.assertEqual(self.saved_profile(large)["aim"],
                         {"mouse": True, "sensitivity": 100, "invert_x": False, "invert_y": True,
                          "smoothing": 0},
                         "the switch and the last row's switch both answer at 150% text")

    def test_next_ui_settings_opens_controls_and_esc_returns(self) -> None:
        """Settings > Controls opens the next UI's controller page; Esc comes back.

        Right from Scaling is Menu sounds beside it, and Controls is the
        row under that: a settings row keeps Left and Right in its row (it reached the button
        row before). Esc on the controller page focuses Controls again."""
        focus = self.SETTINGS_FOCUS
        run = self.next_ui_run(
            "settings",
            ("WAIT_MS=100",) + ("KEY_DOWN",) * 3 +
            ("KEY_RIGHT", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(run)],
                         ["settings", "controller", "settings"])
        self.assertEqual(self.focus_trail(run)[-5:],
                         [focus["scaling"], focus["ui_sounds"], focus["controller"],
                          self.CONTROLLER_FOCUS["select"], focus["controller"]])
        beside = self.next_ui_run("settings", ("WAIT_MS=100", "KEY_DOWN", "KEY_RIGHT"))
        self.assertEqual(self.focus_trail(beside)[-2:], [focus["vsync"], focus["launcher_fullscreen"]],
                         "Right from VSync, the row that is now second, is Launcher fullscreen "
                         "(F11) beside it, not the top bar")
        mouse = self.next_ui_run(
            "settings", ("WAIT_MS=100", self.settings_controls_pointer(), "MOUSE_DOWN",
                         "MOUSE_UP", "WAIT_MS=100"),
        )
        self.assertEqual([view for view, _ in self.screens(mouse)], ["settings", "controller"])

    def settings_controls_pointer(self) -> str:
        """The mouse move to the middle of Settings > Controls where the page draws it, read
        from the drawn focus rectangle rather than a fixed point, so the click follows the
        page wherever the window and text size put the row (#4530)."""
        focus = self.SETTINGS_FOCUS
        walk = self.next_ui_run(
            "settings", ("WAIT_MS=100",) + ("KEY_DOWN",) * 3 + ("KEY_RIGHT", "KEY_DOWN",
                                                                  "WAIT_MS=100"),
        )
        frames = walk["frames"]
        assert isinstance(frames, list)
        drawn = [frame["next_focus_rect"] for frame in frames
                 if frame["next_focus"] == focus["controller"]]
        self.assertTrue(drawn, "the walk reaches Controls")
        x, y, w, h = (int(part) for part in drawn[-1].split(","))
        self.assertTrue(w > 0 and h > 0, f"Controls has a drawn place: {drawn[-1]}")
        return f"MOUSE_MOVE={x + w // 2},{y + h // 2}"

    def test_next_ui_settings_left_returns_beside_a_switch(self) -> None:
        """#4530: Right from Scaling is Menu sounds, and Left comes back to Scaling, not
        to Game fullscreen above it: the two cards' rows are paired by name, so a name that
        wraps at a larger text size cannot send the move a row up. Return then changes
        Scaling and leaves Game fullscreen as it was. At 150% text in the smallest window the
        same round trip holds."""
        focus = self.SETTINGS_FOCUS
        keys = ("WAIT_MS=100",) + ("KEY_DOWN",) * 3 + ("KEY_RIGHT", "KEY_LEFT", "KEY_RETURN",
                                                       "WAIT_MS=100")
        for size in ({}, {"settings": {"text_size": 150}, "width": 960, "height": 540},
                     {"settings": {"text_size": 150}, "width": 640, "height": 480}):
            with self.subTest(**{k: v for k, v in size.items() if k != "settings"}):
                run = self.next_ui_run("settings", keys, **size)
                self.assertEqual(self.focus_trail(run)[-3:],
                                 [focus["scaling"], focus["ui_sounds"], focus["scaling"]])
                settings = run["settings"]
                assert isinstance(settings, dict)
                self.assertEqual(settings.get("present_scaling"), "integer")
                self.assertIs(settings.get("fullscreen", False), False)

    def test_next_ui_settings_walk_back_keeps_the_first_row(self) -> None:
        """#4530 review: down to the page buttons (which scrolls a page longer than the
        window) and back up to Resolution, then Right and Left: Game volume - and back to
        Resolution, never the top bar's SETTINGS tab, so Return changes the resolution and
        Settings stays open."""
        focus = self.SETTINGS_FOCUS
        keys = (("WAIT_MS=100",) + ("KEY_DOWN",) * 6 + ("KEY_UP",) * 6 +
                ("KEY_RIGHT", "KEY_LEFT", "KEY_RETURN", "WAIT_MS=100"))
        for size in ({"settings": {"text_size": 150}, "width": 640, "height": 480},
                     {"settings": {"text_size": 150}, "width": 960, "height": 540},
                     {"settings": {"text_size": 150}, "width": 1280, "height": 720},
                     {"width": 960, "height": 540}):
            with self.subTest(**{k: v for k, v in size.items() if k != "settings"},
                              text=size.get("settings", {"text_size": 100})):
                run = self.next_ui_run("settings", keys, **size)
                self.assertEqual([view for view, _ in self.screens(run)], ["settings"])
                self.assertEqual(self.focus_trail(run)[-3:],
                                 [focus["resolution"], str(0x4506), focus["resolution"]])

    # The launcher's classic cheat code (src/player/ui/launcher_secret.h): Up, Up, Down, Down,
    # Left, Right, Left, Right, then the launcher's Back and Select, on the keyboard or a pad.
    SECRET_KEYS = ("KEY_UP", "KEY_UP", "KEY_DOWN", "KEY_DOWN", "KEY_LEFT", "KEY_RIGHT",
                   "KEY_LEFT", "KEY_RIGHT", "KEY_ESCAPE", "KEY_RETURN")
    SECRET_PAD = ("PAD_DPAD_UP", "PAD_DPAD_UP", "PAD_DPAD_DOWN", "PAD_DPAD_DOWN",
                  "PAD_DPAD_LEFT", "PAD_DPAD_RIGHT", "PAD_DPAD_LEFT", "PAD_DPAD_RIGHT",
                  "PAD_EAST", "PAD_SOUTH")
    LOVE_ALL_ROUTE = "11"  # PLAYER_UI_ROUTE_LOVE_ALL
    # Scripted runs cut motion unless NK_UI_TEST_MOTION keeps the settings' choice.
    SECRET_MOTION: dict[str, object] = {"reduce_motion_choice": "off"}

    @staticmethod
    def secret_lines(run: dict[str, object], kind: str) -> list[dict[str, str]]:
        """The run's `launcher_secret <kind>` lines, as fields; the toast, which has spaces,
        is the last field."""
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        prefix = f"[PLAYER_UI_TEST] launcher_secret {kind} "
        lines: list[dict[str, str]] = []
        for line in stdout.splitlines():
            if not line.startswith(prefix):
                continue
            head, toast = line[len(prefix):].split("toast=", 1)
            fields = dict(part.split("=", 1) for part in head.split())
            fields["toast"] = toast
            lines.append(fields)
        return lines

    def secret_run(self, events: tuple[str, ...], local_time: str = "09:30",
                   motion: bool = False, **kwargs: object) -> dict[str, object]:
        env = {"NK_UI_TEST_LOCAL_TIME": local_time}
        if motion:
            env["NK_UI_TEST_MOTION"] = "1"
            kwargs.setdefault("settings", dict(self.SECRET_MOTION))
        return self.next_ui_run("library", events, env_extra=env, **kwargs)

    def test_next_ui_secret_code_on_keyboard_and_pad_unlocks_the_theme(self) -> None:
        """The code entered on the keyboard (arrows, Esc, Enter) or a pad (the D-pad, B, A)
        greets by the time of day, opens Love All and records the theme's unlock in
        settings.json. Its Esc or B is not a Back and its Enter or A not a Select: the
        launcher stays open and nothing else opens."""
        for name, keys, local_time, greeting in (
                ("keyboard", self.SECRET_KEYS, "09:30", "Good morning."),
                ("pad", self.SECRET_PAD, "13:05", "Good afternoon."),
                ("keyboard-evening", self.SECRET_KEYS, "02:10", "Good evening.")):
            with self.subTest(entry=name):
                run = self.secret_run(("WAIT_MS=100",) + keys + ("WAIT_MS=300",),
                                      local_time=local_time)
                found = self.secret_lines(run, "found")
                self.assertEqual(len(found), 1, run["stdout"])
                self.assertEqual(found[0]["toast"], greeting)
                routes = [route for _, route in self.screens(run)]
                self.assertEqual(routes[-1], self.LOVE_ALL_ROUTE, routes)
                self.assertNotIn("2", routes, "the code's Select opened no game")
                self.assertNotIn("3", routes, "Love All opened on its own, not through About")
                settings = run["settings"]
                assert isinstance(settings, dict)
                self.assertEqual(settings.get("theme_unlocks"), ["wave"])
                self.assertEqual(settings.get("launcher_theme", ""), "",
                                 "finding the code chooses no theme for the user")

    def test_next_ui_secret_code_wrong_or_paused_does_not_fire(self) -> None:
        """A wrong press inside the code, or a pause of more than 1.5 s between two of its
        presses, starts it again: neither run greets, opens Love All or records an unlock."""
        keys = self.SECRET_KEYS
        wrong = keys[:7] + ("KEY_LEFT",) + keys[8:]
        paused = keys[:5] + ("WAIT_MS=1700",) + keys[5:]
        for name, events in (("wrong", wrong), ("paused", paused)):
            with self.subTest(sequence=name):
                run = self.secret_run(("WAIT_MS=100",) + events + ("WAIT_MS=200",))
                self.assertEqual(self.secret_lines(run, "found"), [], run["stdout"])
                routes = [route for _, route in self.screens(run)]
                self.assertNotIn(self.LOVE_ALL_ROUTE, routes)
                # Nothing changed a setting, so the run may have written no settings.json.
                settings = run["settings"] or {}
                assert isinstance(settings, dict)
                self.assertFalse(settings.get("theme_unlocks"), settings)

    def test_next_ui_secret_farewell_on_leaving_love_all(self) -> None:
        """Back from Love All returns to the library with "Please come again soon!"; once the
        unlock is recorded, About offers a Love All button that opens it again, with no
        greeting."""
        run = self.secret_run(("WAIT_MS=100",) + self.SECRET_KEYS +
                              ("WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=300"))
        farewell = self.secret_lines(run, "left_love_all")
        self.assertEqual([line["toast"] for line in farewell], ["Please come again soon!"],
                         run["stdout"])
        routes = [route for _, route in self.screens(run)]
        self.assertEqual(routes[-2:], [self.LOVE_ALL_ROUTE, "1"], routes)

    def test_next_ui_secret_respects_reduce_motion(self) -> None:
        """With Reduce motion on, the code still greets and records its unlock, without the
        ripple and confetti, and Love All opens at once and does not roll. With motion on,
        Love All opens once the ripple is done."""
        still = self.secret_run(("WAIT_MS=100",) + self.SECRET_KEYS + ("WAIT_MS=60",))
        found = self.secret_lines(still, "found")
        self.assertEqual([line["motion"] for line in found], ["0"], still["stdout"])
        self.assertEqual(self.screens(still)[-1][1], self.LOVE_ALL_ROUTE,
                         "Love All opens at once without the ripple")

        moving = self.secret_run(("WAIT_MS=100",) + self.SECRET_KEYS + ("WAIT_MS=400",),
                                 motion=True)
        found = self.secret_lines(moving, "found")
        self.assertEqual([line["motion"] for line in found], ["1"], moving["stdout"])
        self.assertNotIn(self.LOVE_ALL_ROUTE, [route for _, route in self.screens(moving)],
                         "the ripple plays before Love All opens")
        handed = self.secret_run(("WAIT_MS=100",) + self.SECRET_KEYS + ("WAIT_MS=2400",),
                                 motion=True)
        self.assertEqual(self.screens(handed)[-1][1], self.LOVE_ALL_ROUTE)

    # The pictures of the launcher's secret a review looks at: (name, events after the code,
    # settings, motion). The toast is taken mid-ripple; Love All with Reduce motion on, which
    # opens it at once and holds it at its top, after the greeting has gone.
    SECRET_SCREENSHOTS: tuple[tuple[str, str, tuple[str, ...], dict[str, object], bool], ...] = (
        ("secret-toast", "library", ("WAIT_MS=700",), {}, True),
        ("secret-love-all", "library", ("WAIT_MS=3800",), {}, False),
        ("secret-theme", "accessibility-settings",
         ("WAIT_MS=100", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "KEY_DOWN", "WAIT_MS=200"),
         {"launcher_theme": "wave", "theme_unlocks": ["wave"]}, False),
    )

    def test_next_ui_secret_screenshots_when_requested(self) -> None:
        """With NAKAGAWA_PLAYER_UI_SECRET_SCREENSHOTS naming a folder, writes the UI-test
        player's own last frame of each SECRET_SCREENSHOTS entry there
        (<name>-<w>x<h>-<text size>.bmp) at each RA_WINDOWS size. Skipped, and reported as
        skipped, without the variable."""
        screenshot_dir = os.environ.get("NAKAGAWA_PLAYER_UI_SECRET_SCREENSHOTS")
        if not screenshot_dir:
            self.skipTest("NAKAGAWA_PLAYER_UI_SECRET_SCREENSHOTS names no folder")
        output = Path(screenshot_dir)
        for name, view, after, extra, motion in self.SECRET_SCREENSHOTS:
            for width, height, text_size in self.RA_WINDOWS:
                picture = f"{name}-{width}x{height}-{text_size}"
                with self.subTest(picture=picture):
                    settings: dict[str, object] = dict(self.SECRET_MOTION) if motion else {}
                    settings.update(extra)
                    if text_size != 100:
                        settings["text_size"] = text_size
                    env = {"NK_UI_TEST_LOCAL_TIME": "09:30"}
                    if motion:
                        env["NK_UI_TEST_MOTION"] = "1"
                    events = after if view != "library" else \
                        ("WAIT_MS=100",) + self.SECRET_KEYS + after
                    self.next_ui_run(view, events, width=width, height=height,
                                     settings=settings, env_extra=env,
                                     screenshot_path=output / (picture + ".bmp"))
                    self.assertTrue((output / (picture + ".bmp")).is_file(), picture)

    def test_next_ui_developer_log_buttons(self) -> None:
        """The developer log opens on Close; Copy and the layout inspector keep it open."""
        closed = self.next_ui_run("developer-log", ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100"))
        self.assertEqual(self.focus_trail(closed)[0], str(0x4703))
        self.assertEqual([view for view, _ in self.screens(closed)], ["developer_log", "library"])
        inspected = self.next_ui_run(
            "developer-log", ("WAIT_MS=100", "KEY_LEFT", "KEY_RETURN", "WAIT_MS=100"),
        )
        self.assertEqual(self.focus_trail(inspected)[-1], str(0x4704))
        self.assertEqual([view for view, _ in self.screens(inspected)], ["developer_log"])
        copied = self.next_ui_run(
            "developer-log",
            ("WAIT_MS=100", "KEY_LEFT", "KEY_LEFT", "KEY_LEFT", "KEY_RETURN", "WAIT_MS=100"),
        )
        self.assertEqual(self.focus_trail(copied)[-1], str(0x4701))
        self.assertEqual([view for view, _ in self.screens(copied)], ["developer_log"])

    def test_next_ui_layout_inspector_closes_from_its_own_button(self) -> None:
        """Audit F-0ce70310: the layout inspector's own close button (the x at the top
        right of Clay's panel, which sits on the right 400 px of the 1280 px window) turns
        the inspector off, and the developer log's setting follows it, so the next frame
        does not turn the panel on again. Failing-before: the setting stayed on and every
        frame turned the panel back on (inspect_layout=1 to the end)."""
        run = self.next_ui_run(
            "developer-log",
            ("WAIT_MS=100", "KEY_LEFT", "KEY_RETURN", "WAIT_MS=200", "MOUSE_MOVE=1260,15",
             "WAIT_MS=100", "MOUSE_DOWN", "WAIT_MS=50", "MOUSE_UP", "WAIT_MS=200"),
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        states = [frame["inspect_layout"] for frame in frames]
        self.assertIn("1", states, "Inspect turns the inspector on")
        self.assertEqual(states[-1], "0", "its close button turns it off, and it stays off")
        self.assertEqual([view for view, _ in self.screens(run)], ["developer_log"])

    def test_next_ui_title_detail_and_mapping_follow_the_chosen_title(self) -> None:
        """The second card's Title detail, and the game's own mapping chosen from
        there, are the second title's (#1301: a frame without an action no
        longer reselects the first title)."""
        run = self.next_ui_run(
            "library",
            ("WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200",
             "MOUSE_MOVE=483,31", "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=200",
             self.settings_controls_pointer(), "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=200") +
            self.TO_CALIBRATE + ("KEY_DOWN", "KEY_LEFT", "KEY_RETURN", "WAIT_MS=200"),
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        title = [frame for frame in frames if frame["next_route"] == "2"]
        self.assertTrue(title, "the Title detail page opened")
        self.assertEqual({frame["selected_disc"] for frame in title}, {"TEST00006"})
        self.assertEqual([view for view, _ in self.screens(run)][-1], "controller")
        self.assertEqual(frames[-1]["input_scope"], "TEST00006")

    def test_build_package_waits_for_title_preflight(self) -> None:
        """#1286: the title page must catch build refusals before BUILD PACKAGE."""
        for fixture in ("encrypted", "missing-manifest"):
            with self.subTest(fixture=fixture):
                run = self.run_player(
                    f"build-preflight-{fixture}",
                    ("WAIT_MS=100", "KEY_RETURN", "WAIT_MS=200"),
                    build_preflight=fixture,
                )
                self.assert_next_ui_active(run["stdout"])
                frames = run["frames"]
                assert isinstance(frames, list)
                title_frames = [frame for frame in frames if frame["next_route"] == "2"]
                self.assertTrue(title_frames, run["stdout"])
                self.assertEqual(
                    title_frames[-1]["next_primary_label"],
                    "disabled:" + primary_label_token("ADAPTER_TITLE_ACTION_BUILD_PACKAGE"),
                    run["stdout"],
                )
                self.assertEqual(title_frames[-1]["package_building"], "0")
                self.assertEqual(
                    title_frames[-1]["next_preflight_action"], "OPEN_FOLDER"
                )
                if fixture == "encrypted":
                    self.assertIn("decrypted", title_frames[-1]["next_preflight"].lower())
                    self.assertEqual(title_frames[-1]["next_preflight_code"], "EXECUTABLE")
                    self.assertIn("ENCRYPTED_EXECUTABLE",
                                  title_frames[-1]["next_preflight_detail"])
                    # #308: the title page knows the program input and the
                    # one file the build waits for.
                    self.assertEqual(title_frames[-1]["next_input_class"], "encrypted-retail")
                    self.assertEqual(title_frames[-1]["next_input_files"], "1")
                else:
                    self.assertIn("title_settings", title_frames[-1]["next_preflight"].lower())
                    self.assertEqual(title_frames[-1]["next_preflight_code"], "TITLE_PROFILE")
                    self.assertIn("TITLE_PROFILE_", title_frames[-1]["next_preflight_detail"])
                    self.assertEqual(title_frames[-1]["next_input_class"], "plain-elf")
                    self.assertEqual(title_frames[-1]["next_input_files"], "0")

    # CHECK FOR UPDATES, wait for the newer release, then Enter on its focused action
    # (Download, or the release page when Download is not offered).
    UPDATE_TO_DOWNLOAD = ("WAIT_MS=200", "KEY_RETURN",
                          f"WAIT_UPDATE=available,{UPDATE_STEP_TIMEOUT_MS}", "KEY_RETURN")

    def update_run(self, view: str, events: tuple[str, ...], fixture: dict[str, bool] | None,
                   **kwargs: object) -> tuple[dict[str, object], list[dict[str, str]], list[str]]:
        """A next-UI run whose update answers come from a synthetic fixture (None:
        an empty folder, so every request is offline)."""
        with tempfile.TemporaryDirectory(prefix=".update-fixture-", dir=ROOT) as tmp:
            folder = Path(tmp)
            if fixture is not None:
                write_update_fixture(folder, **fixture)
            env = dict(kwargs.pop("env_extra", None) or {})  # type: ignore[arg-type]
            env["NK_UI_TEST_UPDATE_DIR"] = str(folder)
            run = self.next_ui_run(view, events, env_extra=env, **kwargs)
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        steps, requests = update_report(stdout)
        for url in requests:
            self.assertTrue(
                url == UPDATE_RELEASES_URL or url.startswith(UPDATE_DOWNLOAD_PREFIX),
                f"an update request left this repository's releases: {url}")
        return run, steps, requests

    def test_update_check_finds_downloads_and_installs_a_newer_release(self) -> None:
        """Owner request 2026-10-28: CHECK FOR UPDATES asks GitHub once; Download and
        Install each need their own click; the checksum file's signature is checked,
        then the ZIP against that signed SHA-256, before Install is offered, and
        Install unpacks into a new folder. Each step is waited for by its phase: a
        fixed wait once ended before the install did on a busy runner (CI run
        42312214991). The slow link (600 ms per download request, so the download
        outlasts the 1.5 s the old script gave it) keeps the script honest. On Linux the
        same steps unpack the Linux archive with the system's tar (#5102): its one folder
        becomes the new version's, the player still a program."""
        # The page draws the downloaded text before Install is pressed (WAIT_MS), as in
        # test_update_page_names_the_data_of_each_kind_of_copy, so the run reports it.
        events = self.UPDATE_TO_DOWNLOAD + (
            f"WAIT_UPDATE=downloaded,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=300", "KEY_RETURN",
            f"WAIT_UPDATE=installed,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=300")
        run, steps, requests = self.update_run(
            "updates", events, {}, env_extra={"NK_UI_TEST_UPDATE_REQUEST_DELAY_MS": "600"})
        names = [step["update"] for step in steps]
        self.assertEqual(steps[0]["newest"], f"v{UPDATE_NEWER_VERSION}")
        self.assertIn("available", names)
        self.assertEqual(requests[0], UPDATE_RELEASES_URL)
        self.assertEqual(names, ["available", "downloaded", "installed"], steps)
        release_file = f"v{UPDATE_NEWER_VERSION}/{UPDATE_PLATFORM_FILE}"
        self.assertEqual(
            requests[1:],
            [UPDATE_DOWNLOAD_PREFIX + release_file + ".sha256",
             UPDATE_DOWNLOAD_PREFIX + release_file + ".sha256.minisig",
             UPDATE_DOWNLOAD_PREFIX + release_file + ".sha256.minisig2",
             UPDATE_DOWNLOAD_PREFIX + release_file],
            "the checksum file and its two signatures first, then the release file, each once")
        installed = steps[-1]
        # The player writes its own separator, not the one of the Python running this test
        # (MSYS2's python has os.sep "/" on Windows), so compare the path's last components.
        self.assertEqual(
            re.split(r"[\\/]", installed["zip"])[-4:],
            ["Nakagawa", "data", "downloads", UPDATE_PLATFORM_FILE],
            installed)
        stem = UPDATE_PLATFORM_FILE.removesuffix(".zip").removesuffix(".tar.gz")
        self.assertTrue(installed["install"].endswith(stem), installed)
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "updates")
        if sys.platform != "win32":
            # The Linux words: Install is experimental there, and the new version starts
            # from bin/nakagawa_player; nothing names Windows or an .exe.
            texts = self.update_texts(run["stdout"])
            self.assertIn("experimental", texts["downloaded"])
            self.assertIn("bin/nakagawa_player", texts["installed"])
            for text in (texts["downloaded"], texts["installed"]):
                for word in ("Windows", ".exe", "ZIP"):
                    self.assertNotIn(word, text)

    @staticmethod
    def update_texts(stdout: str) -> dict[str, str]:
        """The last text the Updates page drew in each update phase (its update_text lines)."""
        texts: dict[str, str] = {}
        prefix = "[PLAYER_UI_TEST] update_text phase="
        for line in stdout.splitlines():
            if line.startswith(prefix):
                phase, _, text = line[len(prefix):].partition(" text=")
                texts[phase] = text
        return texts

    def test_update_page_names_the_data_of_each_kind_of_copy(self) -> None:
        """#4583: through the real adapter, after a download and after Install, the Updates
        page tells a portable copy and a copy started with --user-data-root where their
        library, saves and settings are and what to do, and never that they carry over; a
        per-user copy keeps its carry-over text. A portable copy's new version goes beside
        it, with or without START HERE.txt, never inside the data folder it is told to copy,
        and moving portable.txt while the player runs changes neither. Failing-before: a
        portable copy without START HERE.txt unpacked into bin/data/downloads, and with the
        marker moved the page said the data carried over.

        Round 3: a portable copy whose player is not in a bin folder is told to copy the data
        folder the page names, not "this copy's bin folder", and every portable copy is
        offered an empty portable.txt for a marker no longer there; a --user-data-root folder
        inside the old copy keeps the copy until that folder is moved out; a folder ending in
        a backslash is written without it before the option's closing quote, and the option
        as shown reads back, through the parser the player starts with (CommandLineToArgvW),
        as that folder. Failing-before: each of the three said otherwise."""
        if sys.platform != "win32":
            self.skipTest("the cases read the option back with Windows' own command-line "
                          "parser (CommandLineToArgvW); the Linux finished texts are checked "
                          "by test_update_check_finds_downloads_and_installs_a_newer_release "
                          "and test_player_screens.c")
        events = self.UPDATE_TO_DOWNLOAD + (
            f"WAIT_UPDATE=downloaded,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=300", "KEY_RETURN",
            f"WAIT_UPDATE=installed,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=300")
        stem = f"nakagawa-recomp-{UPDATE_NEWER_VERSION}-windows-x64"

        def shown(path: str, text: str) -> bool:
            # The page breaks a long path across lines (the report joins them with one space)
            # and may write either separator; a space in the path itself is still needed.
            parts = (r"[\\/]" if c in "\\/" else r"\s+" if c == " " else re.escape(c) for c in path)
            return re.search(r"\s*".join(parts), text) is not None

        def command_line_argument(command_line: str) -> str:
            # The player reads its own command line with CommandLineToArgvW
            # (nk_platform_init_utf8_main): its second argument, as the player gets it.
            import ctypes
            from ctypes import wintypes
            shell32 = ctypes.WinDLL("shell32", use_last_error=True)
            kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
            shell32.CommandLineToArgvW.argtypes = [wintypes.LPCWSTR, ctypes.POINTER(ctypes.c_int)]
            shell32.CommandLineToArgvW.restype = ctypes.POINTER(wintypes.LPWSTR)
            kernel32.LocalFree.argtypes = [wintypes.HLOCAL]
            count = ctypes.c_int(0)
            argv = shell32.CommandLineToArgvW(command_line, ctypes.byref(count))
            self.assertTrue(argv, "CommandLineToArgvW refused the command line")
            try:
                self.assertEqual(count.value, 2, command_line)
                return str(argv[1])
            finally:
                kernel32.LocalFree(ctypes.cast(argv, wintypes.HLOCAL))

        cases: dict[str, dict[str, object]] = {
            "per-user": {},
            "data root": {"dedicated_data_root": True},
            "data root inside this copy": {"portable_layout": "copy",
                                           "data_root_in_scratch": os.path.join("Nakagawa", "bin",
                                                                                "my-saves")},
            "data root ending in a backslash": {"data_root_in_scratch": "dedicated-data-root\\"},
            "portable, release layout": {"portable_layout": "release"},
            "portable, no START HERE.txt": {"portable_layout": "bare"},
            "portable, player not in a bin folder": {"portable_layout": "flat"},
            "portable, marker moved while running": {"portable_layout": "bare",
                                                     "move_portable_marker": True},
        }
        for name, options in cases.items():
            with self.subTest(case=name):
                run, steps, _ = self.update_run("updates", events, {}, **options)
                stdout = run["stdout"]
                assert isinstance(stdout, str)
                self.assertEqual([step["update"] for step in steps],
                                 ["available", "downloaded", "installed"], stdout)
                texts = self.update_texts(stdout)
                self.assertEqual(set(texts), {"downloaded", "installed"}, stdout)
                scratch = Path(str(run["scratch"]))
                install = Path(steps[-1]["install"])
                before, after = texts["downloaded"], texts["installed"]
                if name == "per-user":
                    for text in (before, after):
                        self.assertNotIn("portable.txt", text)
                        self.assertNotIn("--user-data-root", text)
                    self.assertIn("carry", after)
                    continue
                self.assertNotIn("carry", before + after)
                if "data root" in name:
                    root = scratch / "dedicated-data-root"
                    if "inside" in name:
                        root = scratch / "Nakagawa" / "bin" / "my-saves"
                    option = f'--user-data-root="{root}"'
                    self.assertTrue(shown(option, before), before)
                    self.assertTrue(shown(option, after), after)
                    self.assertNotIn("portable.txt", before + after)
                    # Kept while the data folder is inside it, with the way to move it out.
                    self.assertTrue(shown("nothing it uses is still inside it", after), after)
                    self.assertTrue(shown("copy it elsewhere", after), after)
                    if "backslash" in name:
                        self.assertNotIn('\\"', before + after, "a backslash before the quote")
                        self.assertEqual(command_line_argument(f"nakagawa_player.exe {option}"),
                                         f"--user-data-root={root}")
                    continue
                # The data folder beside the player, where portable mode keeps it.
                data = scratch / "Nakagawa" / "data"
                if options["portable_layout"] != "flat":
                    data = scratch / "Nakagawa" / "bin" / "data"
                self.assertTrue(shown(str(data), before), before)
                self.assertTrue(shown(str(data), after), after)
                for text in (before, after):
                    self.assertIn("portable.txt", text)
                    self.assertTrue(shown("an empty file", text), text)
                    self.assertFalse(shown("this copy's bin folder", text), text)
                self.assertEqual(install, scratch / stem, "a portable copy's new version goes beside it")
                self.assertNotIn(data, (install, *install.parents), "never inside the data to copy")
                if options.get("move_portable_marker"):
                    self.assertTrue(run["portable_marker_moved"],
                                    "portable.txt was moved while the player ran")

    @staticmethod
    def problem_report_steps(stdout: str) -> tuple[list[dict[str, str]], list[str]]:
        """The Problem report phases the player settled on, and the file names it listed."""
        steps = []
        names = []
        for line in stdout.splitlines():
            if line.startswith("[PLAYER_UI_TEST] problem_report="):
                steps.append(dict(re.findall(r"([a-z_]+)=(\S+)", line)))
            elif line.startswith("[PLAYER_UI_TEST] problem_report_file="):
                names.append(line.split("=", 1)[1])
        return steps, names

    def test_problem_report_page_previews_then_writes_one_local_bundle(self) -> None:
        """#1849: the Problem report page lists every file with a size, Create writes the
        ZIP on this PC, and the page then shows where it went. The installed CLI has
        no Git metadata, so the source commit must come from the running player (#4316)."""
        # The GPU probe in the report tool takes up to ~10 s on a hosted runner, so the waits are long.
        # The report tool refuses a data folder inside the repository, where the
        # sandbox lies, so the regression build writes under a folder outside it.
        with tempfile.TemporaryDirectory(prefix="nk-report-test-") as tmp:
            install = Path(tmp) / "install"
            shutil.copytree(ROOT / "tools", install / "tools", ignore=shutil.ignore_patterns("__pycache__"))
            version = self.run_player_args(Path(tmp), "--version")
            self.assertEqual(version.returncode, 0, version.stderr)
            commit = re.search(r"\(commit ([0-9a-f]+)\)", version.stdout)
            expected_commit = commit.group(1) if commit else "unknown"
            env = {"NK_INSTALL_ROOT": str(install), "NK_UI_TEST_REPORT_DATA_ROOT": tmp,
                   "GIT_CEILING_DIRECTORIES": tmp}
            # Wait for the previewed phase (2), press Create, then wait for done (4); 6 is
            # the no-Python page, which ends either wait and skips the test below.
            run = self.next_ui_run(
                "problem-report",
                ("WAIT_REPORT=2|6,60000", "KEY_RETURN", "WAIT_REPORT=4|6,150000"),
                env_extra=env)
            stdout = run["stdout"]
            assert isinstance(stdout, str)
            steps, names = self.problem_report_steps(stdout)
            phases = [int(step["problem_report"]) for step in steps]
            if 6 in phases:
                # The page's no-Python answer is a skip only when this host really has no
                # interpreter the player accepts; otherwise the player's search missed it.
                accepted = player_accepted_python()
                if accepted is not None:
                    self.fail(f"the page says no Python, but {accepted} is a CPython 3.14 or "
                              f"3.15 the player's search accepts:\n{stdout}")
                self.skipTest("no Python interpreter on this host, so the page shows the command")
            # 1 is listing, 2 previewed, 4 done (PlayerReportPhase).
            self.assertEqual(phases[:1], [1], stdout)
            self.assertIn(2, phases, stdout)
            self.assertEqual(phases[-1], 4, stdout)
            self.assertIn("about.txt", names)
            written = Path(steps[-1]["path"])
            self.assertEqual(written.parent, Path(tmp) / "reports", "nothing leaves this PC")
            with zipfile.ZipFile(written) as bundle:
                self.assertIn("about.txt", bundle.namelist())
                self.assertEqual(sorted(bundle.namelist()), sorted(names[-len(bundle.namelist()):]))
                about = bundle.read("about.txt").decode("utf-8").splitlines()
                self.assertIn(f"Source commit: {expected_commit}", about)
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "problem_report")

    def test_problem_report_previews_under_a_non_ascii_data_folder(self) -> None:
        """Audit 2026-11-17: the report tool's answer file sits in the data folder, which on
        Windows is under the user's profile. A profile with a non-ASCII name must still preview.

        Failing before: the player read and removed the answer file with the narrow C runtime
        (fopen, remove), which reads the UTF-8 path in the ANSI code page, so the file the tool
        wrote was never found and the page showed a failed report."""
        with tempfile.TemporaryDirectory(prefix="nk-report-test-José-") as tmp:
            env = {**self.CLI_INSTALL_ROOT, "NK_UI_TEST_REPORT_DATA_ROOT": tmp}
            run = self.next_ui_run(
                "problem-report", ("WAIT_REPORT=2|5|6,60000",), env_extra=env)
            stdout = run["stdout"]
            assert isinstance(stdout, str)
            steps, names = self.problem_report_steps(stdout)
            phases = [int(step["problem_report"]) for step in steps]
            if 6 in phases:
                self.skipTest("no Python interpreter on this host, so the page shows the command")
            self.assertNotIn(5, phases, stdout)
            self.assertEqual(phases[-1], 2, stdout)
            self.assertIn("about.txt", names)
            self.assertFalse((Path(tmp) / "report-output.json").exists(),
                             "the answer file is removed once it has been read")

    def test_problem_report_previews_a_title_whose_name_starts_with_a_dash(self) -> None:
        """Audit 2026-11-17: the report job passed the selected title's name as its own
        argument after --title-name. argparse reads a value that starts with '-' (a homebrew
        title such as '-=Demo=-') as an option, so the tool refused the command line.

        Failing before: the preview of such a title ended in the failed phase (5) with
        'Run this in a terminal'. The name now travels as one --title-name=<name> argument."""
        with tempfile.TemporaryDirectory(prefix="nk-report-test-") as tmp:
            env = {**self.CLI_INSTALL_ROOT, "NK_UI_TEST_REPORT_DATA_ROOT": tmp}
            run = self.next_ui_run(
                "problem-report", ("WAIT_REPORT=2|5|6,60000",), env_extra=env,
                library_titles=1, library_first_title_name="-=Demo=-")
            stdout = run["stdout"]
            assert isinstance(stdout, str)
            steps, names = self.problem_report_steps(stdout)
            phases = [int(step["problem_report"]) for step in steps]
            if 6 in phases:
                self.skipTest("no Python interpreter on this host, so the page shows the command")
            self.assertNotIn(5, phases, stdout)
            self.assertEqual(phases[-1], 2, stdout)
            self.assertIn("about.txt", names)

    JAPANESE_FONT = ROOT / "assets" / "fonts" / "ui" / "noto-sans-jp" / "NotoSansJP-Regular.ttf"

    def library_fonts(self, title_name: str, eager: bool) -> list[dict[str, str]]:
        """The frames of a one-title library, the Japanese face read on first need, or with
        NK_UI_TEST_EAGER_FONTS at start-up as before #4027."""
        run = self.next_ui_run(
            "library", ("WAIT_LAID_OUT=5000", "WAIT_MS=1500"),
            env_extra={"NK_UI_TEST_EAGER_FONTS": "1"} if eager else None,
            library_titles=1, library_first_title_name=title_name)
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        frames = [frame for frame in parse_frames(stdout) if frame["view"] == "library"]
        self.assertGreater(len(frames), 3, stdout)
        return frames

    def test_a_latin_library_never_reads_the_japanese_font(self) -> None:
        """#4027: the Japanese face (most of the font set's bytes) is read only when a text
        needs it. A library of Latin names draws the same picture without ever reading it.
        Failing-before: the launcher read every face at start-up and reported no font_bytes."""
        lazy = self.library_fonts("Synthetic title", eager=False)
        eager = self.library_fonts("Synthetic title", eager=True)
        japanese = self.JAPANESE_FONT.stat().st_size
        self.assertEqual({frame["font_bytes"] for frame in eager}, {eager[0]["font_bytes"]})
        self.assertEqual({int(frame["font_bytes"]) for frame in lazy},
                         {int(eager[0]["font_bytes"]) - japanese})
        self.assertEqual(lazy[-1]["pixels"], eager[-1]["pixels"])

    def test_a_japanese_title_draws_with_its_font_from_its_first_frame(self) -> None:
        """#4027: a Japanese title name reads the Japanese face while its first frame is laid
        out, so no frame shows it with missing glyphs, and the library looks as it did with
        every face read at start-up."""
        name = "テスト ゲーム"  # katakana: "test game"
        lazy = self.library_fonts(name, eager=False)
        eager = self.library_fonts(name, eager=True)
        self.assertEqual({frame["font_bytes"] for frame in lazy}, {eager[0]["font_bytes"]})
        self.assertEqual(lazy[-1]["pixels"], eager[-1]["pixels"])

    def test_problem_report_counts_every_file_beyond_the_list(self) -> None:
        """Audit 2026-11-17 F-8e71bba5: the page lists 16 of the report's files and says
        "and N more" for the rest, counted from every file the ZIP holds.

        The player keeps the names of the first 24 files only. Failing before: "and N more"
        was counted from those 24, so a report with 30 settings files and its other files
        said "and 8 more" while the ZIP held many more."""
        config_files = {f"synthetic-{index:02d}.json": "{}" for index in range(30)}
        with tempfile.TemporaryDirectory(prefix="nk-report-test-") as tmp:
            env = {**self.CLI_INSTALL_ROOT, "NK_UI_TEST_REPORT_DATA_ROOT": tmp}
            screenshots = os.environ.get("NAKAGAWA_PLAYER_UI_SP_SCREENSHOTS")
            run = self.next_ui_run(
                "problem-report", ("WAIT_REPORT=2|5|6,60000", "WAIT_MS=200"), env_extra=env,
                config_files=config_files,
                screenshot_path=(Path(screenshots) / "problem-report-more.bmp"
                                 if screenshots else None))
            stdout = run["stdout"]
            assert isinstance(stdout, str)
            steps, names = self.problem_report_steps(stdout)
            phases = [int(step["problem_report"]) for step in steps]
            if 6 in phases:
                self.skipTest("no Python interpreter on this host, so the page shows the command")
            self.assertEqual(phases[-1], 2, stdout)
            total = int(steps[-1]["total"])
            self.assertGreaterEqual(total, 30, "the 30 settings files and the report's own")
            self.assertEqual(int(steps[-1]["files"]), 24, "the player keeps 24 names")
            more = re.findall(r"next_ui_report_more lines=(\d+) total=(\d+) more=(\d+)", stdout)
            self.assertTrue(more, stdout)
            self.assertEqual(more[-1], ("24", str(total), str(total - 16)),
                             "and N more counts every file beyond the 16 listed")

    def test_problem_report_that_cannot_start_its_worker_says_so_on_the_page(self) -> None:
        """#1849: if the report thread cannot start, the page shows a failed phase with the
        command to run by hand, never an empty page where Create does nothing."""
        with tempfile.TemporaryDirectory(prefix="nk-report-test-") as tmp:
            env = {"NK_UI_TEST_REPORT_DATA_ROOT": tmp, "NK_UI_TEST_FAIL_REPORT_THREAD_CREATE": "1"}
            run = self.next_ui_run(
                "problem-report", ("WAIT_REPORT=5,10000",), env_extra=env)
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        steps, _ = self.problem_report_steps(stdout)
        self.assertEqual([int(step["problem_report"]) for step in steps][-1:], [5], stdout)
        self.assertIn("[PLAYER_UI_TEST] problem_report_message=The report could not be started.",
                      stdout)
        self.assertIn("nk_cli.py report", stdout)

    def test_update_check_offline_shows_one_plain_card_and_no_retries(self) -> None:
        run, steps, requests = self.update_run(
            "updates",
            ("WAIT_MS=200", "KEY_RETURN", f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}"), None)
        self.assertEqual([step["update"] for step in steps], ["failed"], steps)
        self.assertEqual(steps[0]["error"], "UPDATE_OFFLINE")
        self.assertEqual(requests, [UPDATE_RELEASES_URL], "one request, no retry")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "updates")

    # After a refused download: a frame with its focus, then the control beside the focused one.
    UPDATE_NO_PAGE = ("WAIT_MS=200", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=200")

    def assert_no_release_page(self, run: dict[str, object]) -> None:
        """An update that may not be the project's: focus is on Check again, the control beside it
        is Back, which leaves the page, and nothing opens the release page."""
        frames = run["frames"]
        assert isinstance(frames, list)
        focus = [frame["next_focus"] for frame in frames if frame["view"] == "updates"]
        self.assertIn(str(0x4521), focus, "Check again (PLAYER_UI_ID_UPDATE_CHECK)")
        self.assertNotIn(str(0x4527), focus, "Open release page (PLAYER_UI_ID_UPDATE_PAGE)")
        self.assertNotEqual(frames[-1]["view"], "updates", "Back leaves the page")
        self.assertNotIn("open_url=", str(run["stdout"]))

    def test_update_download_that_does_not_match_its_checksum_is_refused(self) -> None:
        run, steps, _ = self.update_run(
            "updates", self.UPDATE_TO_DOWNLOAD + (f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}",)
            + self.UPDATE_NO_PAGE, {"wrong_checksum": True})
        self.assert_no_release_page(run)
        self.assertEqual(steps[-1]["update"], "failed", steps)
        self.assertEqual(steps[-1]["error"], "UPDATE_HASH_MISMATCH")
        self.assertEqual(steps[-1]["zip"], "none", "nothing is kept or offered to install")

    def test_update_download_with_a_bad_signature_is_refused(self) -> None:
        """Owner request (v0.0.2): the checksum is trusted only under valid signatures
        from the player's keys; a bad one, classic or post-quantum (#3949), stops before
        the ZIP is asked for."""
        for fixture in ({"bad_signature": True}, {"bad_signature_pq": True}):
            with self.subTest(fixture=fixture):
                run, steps, requests = self.update_run(
                    "updates", self.UPDATE_TO_DOWNLOAD + (f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}",)
                    + self.UPDATE_NO_PAGE, fixture)
                self.assert_no_release_page(run)
                self.assertEqual(steps[-1]["update"], "failed", steps)
                self.assertEqual(steps[-1]["error"], "UPDATE_SIGNATURE_INVALID")
                self.assertEqual(steps[-1]["zip"], "none", "nothing is kept or offered to install")
                self.assertEqual(
                    requests[1:],
                    [UPDATE_DOWNLOAD_PREFIX + f"v{UPDATE_NEWER_VERSION}/{UPDATE_PLATFORM_FILE}.sha256",
                     UPDATE_DOWNLOAD_PREFIX + f"v{UPDATE_NEWER_VERSION}/{UPDATE_PLATFORM_FILE}.sha256.minisig",
                     UPDATE_DOWNLOAD_PREFIX + f"v{UPDATE_NEWER_VERSION}/{UPDATE_PLATFORM_FILE}.sha256.minisig2"],
                    "the release file is never requested")

    # The four refusals after which the player offers no release page for that release.
    UPDATE_REFUSALS = (
        ({"bad_signature": True}, "UPDATE_SIGNATURE_INVALID"),
        ({"unknown_key": True}, "UPDATE_SIGNATURE_UNKNOWN_KEY"),
        ({"wrong_checksum": True}, "UPDATE_HASH_MISMATCH"),
        ({"digest_conflict": True}, "UPDATE_CHECKSUM_CONFLICT"),
    )
    # A refused download, then Check again, which has the focus.
    UPDATE_REFUSED_THEN_CHECKED = UPDATE_TO_DOWNLOAD + (
        f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=200", "KEY_RETURN",
        f"WAIT_UPDATE=available,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=200")

    def test_a_refused_release_found_again_offers_no_release_page(self) -> None:
        """Check again finds the same release after each of the four refusals: Download has the
        focus, the control beside it is Back, and nothing opens the release page."""
        for fixture, code in self.UPDATE_REFUSALS:
            with self.subTest(code=code):
                run, steps, _ = self.update_run(
                    "updates", self.UPDATE_REFUSED_THEN_CHECKED + ("KEY_RIGHT", "KEY_RETURN", "WAIT_MS=200"),
                    fixture)
                self.assertEqual([step["update"] for step in steps], ["available", "failed", "available"])
                self.assertEqual(steps[1]["error"], code)
                frames = run["frames"]
                assert isinstance(frames, list)
                focus = [frame["next_focus"] for frame in frames if frame["view"] == "updates"]
                moves = [control for control, _ in itertools.groupby(focus)]
                # PLAYER_UI_ID_UPDATE_DOWNLOAD, then PLAYER_UI_ID_SETTINGS_BACK beside it.
                self.assertEqual(moves[-2:], [str(0x4523), str(0x4517)])
                self.assertNotEqual(frames[-1]["view"], "updates", "Back leaves the page")
                self.assertNotIn("open_url=", str(run["stdout"]))

    def test_a_repaired_release_and_a_newer_one_offer_the_release_page_again(self) -> None:
        """The same release, repaired, downloads and passes the check, and the release page is
        offered for it again. A newer version found by Check again offers its own at once."""
        page = "open_url=https://github.com/Jstar269/nakagawa-recomp/releases/tag/v"
        with tempfile.TemporaryDirectory(prefix=".update-next-", dir=ROOT) as tmp:
            write_update_fixture(Path(tmp))
            run, steps, _ = self.update_run(
                "updates", self.UPDATE_REFUSED_THEN_CHECKED + (
                    "KEY_RETURN", f"WAIT_UPDATE=downloaded,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=200",
                    "KEY_ESCAPE", "WAIT_MS=200", "KEY_RETURN",
                    f"WAIT_UPDATE=available,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=200",
                    "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=200"),
                {"bad_signature": True}, env_extra={"NK_UI_TEST_UPDATE_NEXT_DIR": tmp})
        self.assertEqual([step["update"] for step in steps],
                         ["available", "failed", "available", "downloaded", "available"], run["stdout"])
        self.assertIn(page + UPDATE_NEWER_VERSION, str(run["stdout"]))
        major, minor, patch = (int(part) for part in UPDATE_NEWER_VERSION.split("-")[0].split("."))
        newer = f"{major}.{minor}.{patch + 1}"
        with tempfile.TemporaryDirectory(prefix=".update-next-", dir=ROOT) as tmp:
            write_update_fixture(Path(tmp), newer)
            run, steps, _ = self.update_run(
                "updates", self.UPDATE_REFUSED_THEN_CHECKED + ("KEY_RIGHT", "KEY_RETURN", "WAIT_MS=200"),
                {"bad_signature": True}, env_extra={"NK_UI_TEST_UPDATE_NEXT_DIR": tmp})
        self.assertEqual(steps[-1]["newest"], f"v{newer}")
        self.assertIn(page + newer, str(run["stdout"]))

    def test_update_install_checks_the_download_again(self) -> None:
        """A download that changed after it was checked is refused as one that never matched: no
        release page, and no folder to unpack it from by hand. One that is gone says so. Neither
        is unpacked."""
        if sys.platform != "win32" and not (sys.platform == "linux" and platform.machine() == "x86_64"):
            self.skipTest("the update install runs on Windows and Linux x86-64 only")
        for change, code in (("append", "UPDATE_HASH_MISMATCH"), ("remove", "UPDATE_DOWNLOAD_REMOVED")):
            with self.subTest(change=change):
                run, steps, _ = self.update_run(
                    "updates",
                    self.UPDATE_TO_DOWNLOAD + (f"WAIT_UPDATE=downloaded,{UPDATE_STEP_TIMEOUT_MS}",
                                               "KEY_RETURN", f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}")
                    + self.UPDATE_NO_PAGE, {}, env_extra={"NK_UI_TEST_UPDATE_CHANGE_ZIP": change})
                self.assertEqual([step["update"] for step in steps], ["available", "downloaded", "failed"])
                self.assertEqual(steps[-1]["error"], code)
                self.assertEqual((steps[-1]["zip"], steps[-1]["install"]), ("none", "none"))
                self.assert_no_release_page(run)

    def test_update_without_a_signing_key_or_signature_offers_only_the_release_page(self) -> None:
        """A build without both update-signing keys, or a release without both
        signatures (a classic-only .minisig included, #3949), still shows the newer
        version, but Download is not offered: Enter opens the release page, and nothing
        past the release list is requested."""
        for fixture in ({"player_key": False}, {"player_key_pq": False}, {"signed": False},
                        {"signed_pq": False}):
            with self.subTest(fixture=fixture):
                run, steps, requests = self.update_run(
                    "updates", self.UPDATE_TO_DOWNLOAD + ("WAIT_MS=500",), fixture)
                self.assertEqual([step["update"] for step in steps], ["available"], steps)
                self.assertEqual(requests, [UPDATE_RELEASES_URL])
                self.assertIn(
                    f"open_url=https://github.com/Jstar269/nakagawa-recomp/releases/tag/v{UPDATE_NEWER_VERSION}",
                    run["stdout"])

    def test_update_install_that_loses_a_listed_file_is_refused(self) -> None:
        _, steps, _ = self.update_run(
            "updates",
            self.UPDATE_TO_DOWNLOAD + (f"WAIT_UPDATE=downloaded,{UPDATE_STEP_TIMEOUT_MS}",
                                       "KEY_RETURN", f"WAIT_UPDATE=failed,{UPDATE_STEP_TIMEOUT_MS}"),
            {"missing_file": True})
        self.assertEqual(steps[-1]["update"], "failed", steps)
        self.assertEqual(steps[-1]["error"], "UPDATE_INSTALL_INCOMPLETE")
        self.assertEqual(steps[-1]["install"], "none")

    def test_wait_update_fails_on_timeout_and_refuses_bad_steps(self) -> None:
        """WAIT_UPDATE is a ceiling, never a pass: a phase that never comes fails the run
        and names the phase it last saw, and a malformed step stops the script before
        any wait starts."""
        run = self.next_ui_run("library", ("WAIT_UPDATE=installed,300",),
                               expect_failure=True, timeout=60)
        self.assertIn("[PLAYER_UI_TEST] wait_update result=FAIL target=installed actual=idle",
                      run["stderr"], run["stdout"])
        self.assertNotIn("result=PASS", run["stdout"])
        for step in ("WAIT_UPDATE=nonsense,1000", "WAIT_UPDATE=installed",
                     "WAIT_UPDATE=,1000", "WAIT_UPDATE=installed,0",
                     "WAIT_UPDATE=installed,-5", "WAIT_UPDATE=installed,4294967296",
                     # Digits only: a sign or a leading space is not a number.
                     "WAIT_UPDATE=installed,+300", "WAIT_UPDATE=installed, 300"):
            with self.subTest(step=step):
                run = self.next_ui_run("library", (step,), expect_failure=True, timeout=60)
                self.assertIn("Invalid synthetic event script", run["stderr"], run["stdout"])
                self.assertNotIn("wait_update target=", run["stdout"])

    def test_wait_package_failure_fails_on_timeout_and_refuses_bad_steps(self) -> None:
        """WAIT_PACKAGE_FAILURE is a ceiling like every other wait: a count that never comes
        fails the run by name instead of blocking it until the outer timeout, and a step
        with no timeout, or for a title the failure list does not name, is refused."""
        fail_for = {"NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_FOR": "TEST00005"}
        run = self.run_player("library", ("WAIT_PACKAGE_FAILURE=TEST00005,1000,300",),
                              env_extra=fail_for, expect_failure=True, timeout=60)
        self.assertIn("[PLAYER_UI_TEST] wait_package_failure result=FAIL disc=TEST00005 "
                      "target=1000", run["stderr"], run["stdout"])
        self.assertNotIn("wait_package_failure disc=TEST00005 target=1000 result=PASS",
                         run["stdout"])
        for step in ("WAIT_PACKAGE_FAILURE=TEST00005,1",
                     "WAIT_PACKAGE_FAILURE=TEST00006,1,1000",
                     "WAIT_PACKAGE_FAILURE=TEST00005,0,1000",
                     "WAIT_PACKAGE_FAILURE=TEST00005,1,0",
                     "WAIT_PACKAGE_FAILURE=,1,1000"):
            with self.subTest(step=step):
                run = self.run_player("library", (step,), env_extra=fail_for,
                                      expect_failure=True, timeout=60)
                self.assertIn("Invalid synthetic event script", run["stderr"], run["stdout"])
                self.assertNotIn("wait_package_failure disc=", run["stdout"])

    def test_view_steps_take_every_view_name_the_frame_record_prints(self) -> None:
        """WAIT_VIEW and ASSERT_VIEW read the names the frame record prints, so a view the
        record can report (wizard, controller, developer_log, ...) can be waited for."""
        names = ("inspecting", "wizard", "controller", "online_settings", "developer_log",
                 "library")
        run = self.run_player("library", ("WAIT_VIEW=" + "|".join(names) + ",2000",))
        self.assertIn("[PLAYER_UI_TEST] wait_view actual=library result=PASS", run["stdout"],
                      run["stderr"])
        panel = self.run_player("developer-log", ("ASSERT_VIEW=developer_log", "KEY_F12"))
        self.assertIn("[PLAYER_UI_TEST] assert_view result=PASS actual=developer_log",
                      panel["stdout"], panel["stderr"])

    def test_update_check_at_start_is_off_by_default_and_quiet_when_offline(self) -> None:
        """No setting, no request: the player is offline by default (AGENTS.md section 5)."""
        run, steps, requests = self.update_run("library", ("WAIT_MS=800",), {})
        self.assertEqual((steps, requests), ([], []))
        settings = run["settings"]
        if isinstance(settings, dict):
            self.assertIs(settings.get("check_updates_at_start"), False)
        # Turned on: one request at start, and a newer version is one quiet button.
        run, steps, requests = self.update_run(
            "library", (f"WAIT_UPDATE=available,{UPDATE_STEP_TIMEOUT_MS}",), {},
            env_extra={"NK_UI_TEST_CHECK_AT_START": "1"})
        self.assertEqual(requests, [UPDATE_RELEASES_URL])
        self.assertEqual([(step["update"], step["notice"]) for step in steps],
                         [("available", "1")], steps)
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "library", "the check never takes the screen")
        # Offline at start: one request, and nothing on screen. The check starts before
        # the first frame, so the phase is checking until the failed check returns it to idle.
        run, steps, requests = self.update_run(
            "library", (f"WAIT_UPDATE=idle,{UPDATE_STEP_TIMEOUT_MS}",), None,
            env_extra={"NK_UI_TEST_CHECK_AT_START": "1"})
        self.assertEqual(requests, [UPDATE_RELEASES_URL])
        self.assertEqual(steps, [], "a failed check at start stays in the developer log")

    UPDATE_QUESTION_VIEW = ("library", "16")  # PLAYER_UI_ROUTE_UPDATE_QUESTION
    UPDATE_QUESTION_YES = str(0x4418)  # PLAYER_UI_ID_UPDATE_QUESTION_YES
    UPDATE_QUESTION_NO = str(0x4419)  # PLAYER_UI_ID_UPDATE_QUESTION_NO
    NICKNAME_ANSWERED = {"nickname": "Old name", "nickname_asked": True}

    def update_question_run(self, *events: str, settings: dict[str, object] | None = None,
                            view: str = "first-start", **kwargs: object
                            ) -> tuple[dict[str, object], list[str], list[str], tuple[object, object]]:
        """A first start with the nickname answered: the run, the focuses the question about
        newer versions had, the requests, and the settings saved (asked, Check at start)."""
        run, _, requests = self.update_run(
            view, ("WAIT_MS=300", *events), {},
            settings=self.NICKNAME_ANSWERED if settings is None else settings, **kwargs)
        frames = run["frames"]
        assert isinstance(frames, list)
        focus = [frame["next_focus"] for frame in frames
                 if frame["next_route"] == self.UPDATE_QUESTION_VIEW[1]]
        saved = run["settings"] if isinstance(run["settings"], dict) else {}
        return (run, [f for i, f in enumerate(focus) if i == 0 or focus[i - 1] != f], requests,
                (saved.get("update_question_asked"), saved.get("check_updates_at_start")))

    def update_question_open_at_the_end(self, run: dict[str, object]) -> bool:
        """Whether the question was still open at the script's last step. The run then closes the
        window, which answers it."""
        frames = run["frames"]
        assert isinstance(frames, list)
        last = max(int(frame["script_step"]) for frame in frames)
        return any(frame["next_route"] == self.UPDATE_QUESTION_VIEW[1] and
                   int(frame["script_step"]) == last for frame in frames)

    def test_update_question_yes_turns_the_check_on_and_checks_now(self) -> None:
        """#5840: nothing connects while the question waits; Yes, by mouse, touch, keyboard alone
        or controller alone, asks GitHub once, now."""
        _, focus, requests, saved = self.update_question_run("WAIT_MS=1000")
        self.assertEqual((focus, requests), ([self.UPDATE_QUESTION_YES], []))
        self.assertIsNot(saved[1], True, "no answer means off")
        on_yes = f"MOUSE_ON={self.UPDATE_QUESTION_YES}"
        for press in (("KEY_RETURN",), ("PAD_SOUTH",), (on_yes, "MOUSE_DOWN", "MOUSE_UP"),
                      (on_yes, "TOUCH_DOWN", "TOUCH_UP")):
            with self.subTest(press=press[-1]):
                run, _, requests, saved = self.update_question_run(
                    *press, f"WAIT_UPDATE=available,{UPDATE_STEP_TIMEOUT_MS}", "WAIT_MS=100")
                self.assertEqual(requests, [UPDATE_RELEASES_URL])
                self.assertEqual(saved, (True, True))
                self.assertEqual(self.screens(run), [self.UPDATE_QUESTION_VIEW, self.LIBRARY_VIEW])
                self.assertIn(" notice=1 ", str(run["stdout"]), "as the check at start says it")

    def test_update_question_no_back_and_close_leave_the_check_off(self) -> None:
        """#5840: No, every Back and closing the window are saved as asked, and off."""
        for press in (("KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN"),
                      ("PAD_DPAD_RIGHT", "WAIT_MS=100", "PAD_SOUTH"),
                      (f"MOUSE_ON={self.UPDATE_QUESTION_NO}", "MOUSE_DOWN", "MOUSE_UP"),
                      ("KEY_ESCAPE",), ("KEY_BACKSPACE",), ("PAD_EAST",), ("CLOSE",)):
            with self.subTest(press=press):
                run, focus, requests, saved = self.update_question_run(*press, "WAIT_MS=300")
                self.assertEqual(focus[0], self.UPDATE_QUESTION_YES)
                self.assertEqual((requests, saved), ([], (True, False)))
                if press != ("CLOSE",):
                    self.assertEqual(self.screens(run),
                                     [self.UPDATE_QUESTION_VIEW, self.LIBRARY_VIEW])
                    self.assertNotEqual(self.focus_trail(run)[-1], "0", "the library has a focus")
        settings = run["settings"]
        assert isinstance(settings, dict)
        _, focus, requests, _ = self.update_question_run(settings=settings)
        self.assertEqual((focus, requests), ([], []), "a restart does not ask again")

    def test_update_question_follows_the_nickname_on_a_first_start(self) -> None:
        """#5840: a new player is asked for the nickname, then this. The Enter or Esc that ends the
        first, held or not, does not answer the second."""
        for press in ("KEY_ESCAPE", "KEY_RETURN"):
            with self.subTest(press=press):
                run, focus, requests, _ = self.update_question_run(
                    *(("TEXT=Ren",) if press == "KEY_RETURN" else ()), f"{press}_HOLD",
                    "WAIT_MS=200", f"{press}_REPEAT", f"{press}_REPEAT", "WAIT_MS=200", settings={})
                trail = self.focus_trail(run)
                self.assertLess(trail.index(self.NICKNAME_KEY_Q),
                                trail.index(self.UPDATE_QUESTION_YES), trail)
                self.assertEqual((focus, requests), ([self.UPDATE_QUESTION_YES], []))
                self.assertTrue(self.update_question_open_at_the_end(run))

    def test_update_question_stays_down_where_it_does_not_belong(self) -> None:
        """#5840: not with Check at start on, a game running, no way to check (Android), nor in
        the runs that name a page."""
        for name, kwargs in {
            "on already": {"settings": {**self.NICKNAME_ANSWERED, "check_updates_at_start": True}},
            "no way to check": {"env_extra": {"NK_UI_TEST_NO_UPDATE_CHECK": "1"}},
            "a library run": {"view": "library"},
            "a nickname run": {"view": "nickname-prompt"},
        }.items():
            with self.subTest(name):
                _, focus, _, saved = self.update_question_run(**kwargs)  # type: ignore[arg-type]
                self.assertEqual(focus, [])
                self.assertNotEqual(saved[0], True, "not asking is not an answer")
        run, focus, _, _ = self.update_question_run(
            "WAIT_MS=1200", "GAME_EXIT=0", "WAIT_MS=300",
            env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00005"})
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertNotIn(self.UPDATE_QUESTION_VIEW[1], [
            frame["next_route"] for frame in frames if frame["game_running"] == "1"])
        self.assertEqual(focus, [self.UPDATE_QUESTION_YES], "it is asked once the game has ended")

    def test_update_question_waits_under_settings(self) -> None:
        """#5840: another view over the question takes it down unanswered, and it is back with
        the library."""
        run, _, _, _ = self.update_question_run(
            "KEY_S", "WAIT_MS=300", "KEY_DOWN", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=300")
        self.assertEqual([view for view, _ in self.screens(run)][0], "library")
        self.assertIn("settings", [view for view, _ in self.screens(run)])
        self.assertTrue(self.update_question_open_at_the_end(run))

    def test_update_page_switch_saves_and_escape_returns_to_settings(self) -> None:
        run, steps, requests = self.update_run(
            "updates", ("WAIT_MS=200", "KEY_UP", "KEY_RETURN", "WAIT_MS=200", "KEY_ESCAPE",
                        "WAIT_MS=200"), {})
        self.assertEqual((steps, requests), ([], []), "the switch asks GitHub nothing")
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertIs(settings.get("check_updates_at_start"), True)
        self.assertEqual([view for view, _ in self.screens(run)], ["updates", "settings"])

    def test_script_can_wait_for_a_view_and_a_minimum_duration(self) -> None:
        started = time.monotonic()
        run = self.run_player(
            "settings",
            (
                "KEY_ESCAPE",
                "WAIT_VIEW=library|settings,1000",
                "WAIT_MS=100",
                "ASSERT_VIEW=library",
                "KEY_S",
            ),
        )
        elapsed = time.monotonic() - started
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertGreaterEqual(elapsed, 0.08)
        self.assertIn("[PLAYER_UI_TEST] wait_view actual=library result=PASS", run["stdout"])
        self.assertIn("[PLAYER_UI_TEST] wait_ms result=PASS", run["stdout"])
        self.assertIn("[PLAYER_UI_TEST] assert_view result=PASS actual=library", run["stdout"])
        self.assertEqual(frames[-1]["view"], "settings")

    def test_library_card_states_include_experimental_and_ready(self) -> None:
        # The ordinary library auto-discovers built showcase packages beside
        # the test executable. Use the in-memory staged-but-unbuilt card so the
        # missing-runtime state is stable whether or not `make showcase` ran.
        missing = self.run_player("ready-library", (), runtime_ready=False)
        missing_frame = missing["frames"][0]  # type: ignore[index]
        self.assertEqual(missing_frame["selected_prepared"], "0")
        self.assertEqual(missing_frame["selected_package_status"], "1")

        experimental = self.run_player("experimental-library", ())
        experimental_frame = experimental["frames"][0]  # type: ignore[index]
        self.assertEqual(experimental_frame["selected_experimental"], "1")

        ready = self.run_player(
            "ready", ("KEY_LEFT",) * 4, runtime_ready=True, wait_background=True
        )
        ready_frames = ready["frames"]
        assert isinstance(ready_frames, list)
        ready_frame = ready_frames[-1]
        self.assertEqual(ready_frame["selected_runtime"], "1")
        self.assertEqual(ready_frame["selected_prepared"], "0")
        self.assertNotEqual(missing_frame["pixels"], ready_frame["pixels"])

    def test_valid_package_with_missing_data_root_is_not_marked_ready(self) -> None:
        run = self.run_player(
            "ready", (), post_build_ready=True, data_root_present=False,
            wait_background=True,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        ready_package_frames = [
            frame for frame in frames if frame["selected_package_status"] == "0"
        ]
        self.assertTrue(ready_package_frames, run["stdout"])
        self.assertTrue(
            all(frame["selected_runtime"] == "0" for frame in ready_package_frames),
            run["stdout"],
        )
        self.assertTrue(
            all(frame["selected_prepared"] == "0" for frame in ready_package_frames),
            run["stdout"],
        )

    def test_refused_local_title_profile_is_shown_on_the_game_card(self) -> None:
        normal = self.run_player("supported")
        refused = self.run_player("supported", profile_refusal=True)
        normal_frames = normal["frames"]
        refused_frames = refused["frames"]
        assert isinstance(normal_frames, list) and isinstance(refused_frames, list)
        self.assertEqual(refused_frames[0]["view"], "supported")
        self.assertIn("vblank_frame_counter_addr", refused["stderr"])
        self.assertNotEqual(normal_frames[0]["pixels"], refused_frames[0]["pixels"])

    def test_one_title_offline_art_and_stale_package_stay_off_frame_path(self) -> None:
        # The counters are the load-bearing gate: package validation and ISO
        # reads must never run on the UI thread, on any frame.
        # `package_validations` counts the UI-thread wrapper, so it is a proxy
        # for the whole validation path: a regression that inlined the core
        # call on the frame path would still leave it at zero, and only a
        # sanitizer or an interactive profile would see that. The wall-clock
        # bounds below are deliberately generous because the headless
        # software renderer, not the product's GPU path, sets the absolute
        # per-frame floor here; they only reject the maintainer-reported shape
        # (a first frame of seconds, steady frames of hundreds of ms).
        events = ("KEY_LEFT",) * 24
        offline = self.next_ui_run(
            "ready",
            events,
            art_iso="unavailable",
            stale_package=True,
            wait_background=True,
        )
        frames = offline["frames"]
        assert isinstance(frames, list)
        self.assertGreaterEqual(len(frames), 20)
        validation_calls = [int(frame["package_validations"]) for frame in frames]
        self.assertEqual(validation_calls, [0] * len(frames))
        elapsed = [int(frame["render_ns"]) for frame in frames]
        self.assertLess(elapsed[0], 1_000_000_000)
        self.assertLess(max(elapsed[1:]), 250_000_000)
        self.assertLess(sorted(elapsed[1:])[len(elapsed[1:]) // 2], 60_000_000)
        # Coarse end-to-end guard over process start through the last frame:
        # the maintainer-reported 3 fps interactive loop would need ~9s here.
        self.assertLess(offline["wall_seconds"], 6.0)
        self.assertEqual(frames[-1]["selected_package_status"], "3")
        self.assertEqual(frames[-1]["selected_runtime"], "0")
        # An absent disc image must show the placeholder, never a blank or a
        # blocked frame waiting for the drive.
        self.assertNotIn("next_ui_disc_icon", offline["stdout"])

        available = self.next_ui_run(
            "ready",
            # The launcher reads a card's art in the background once it is shown.
            ("KEY_LEFT",) * 8 + ("WAIT_MS=1500",),
            art_iso="available",
            stale_package=True,
            wait_background=True,
        )
        art_frames = available["frames"]
        assert isinstance(art_frames, list)
        self.assertEqual(
            [int(frame["package_validations"]) for frame in art_frames],
            [0] * len(art_frames),
        )
        self.assertEqual(art_frames[-1]["selected_package_status"], "3")
        # Synthetic icon art arrives without blocking the UI frame.
        self.assertIn("[PLAYER_UI_TEST] next_ui_disc_icon index=0 width=1 height=1",
                      available["stdout"])

    # An upgrade can leave a built package the validator no longer accepts. The
    # card then offers REBUILD PACKAGE (#1147) with the same consent, progress
    # and restore as a first build, and says in one line why.
    INCOMPATIBLE_REASON = "Built_for_another_player_version,_or_its_package_file_is_unreadable."

    def assert_rebuild_started(self, frames: list, stdout: object) -> None:
        # The dead pill left the view on the library. REBUILD PACKAGE takes the
        # first-build path, which this host answers with the build screen, the
        # build tools consent, or (no build tools on Linux) the error card.
        self.assertIn(
            frames[-1]["view"],
            ("building_package", "prereq_consent", "prereq_progress", "error"),
            stdout,
        )

    # A stand-in for tools/nk_cli.py that builds nothing: it records that it
    # started, then writes a heartbeat until it is stopped or 8 s pass.
    SLOW_BUILD_CLI = (
        "import os, pathlib, time\n"
        "witness = pathlib.Path(os.environ['NK_UI_TEST_BUILD_WITNESS'])\n"
        "(witness / 'started').write_text(str(os.getpid()), encoding='utf-8')\n"
        "deadline = time.monotonic() + 8.0\n"
        "with open(witness / 'heartbeat', 'a', encoding='utf-8') as beat:\n"
        "    while time.monotonic() < deadline:\n"
        "        beat.write('.')\n"
        "        beat.flush()\n"
        "        time.sleep(0.05)\n"
        "(witness / 'finished').write_text('outlived the player', encoding='utf-8')\n"
    )

    def test_closing_the_player_stops_a_running_package_build(self) -> None:
        # The player used to exit with a package build still running. On Linux
        # the build ran on as an orphan and kept writing into the data folder,
        # which is how the old renderer's rebuild test failed hosted CI with
        # "Directory not empty" when its scratch folder was removed. A slow
        # stand-in build makes that certain.
        with tempfile.TemporaryDirectory(
            prefix=".slow-build-", dir=ROOT, ignore_cleanup_errors=True
        ) as tmp:
            install_root = Path(tmp) / "install"
            (install_root / "tools").mkdir(parents=True)
            (install_root / "tools" / "nk_cli.py").write_text(self.SLOW_BUILD_CLI,
                                                              encoding="utf-8")
            witness = Path(tmp) / "witness"
            witness.mkdir()
            run = self.next_ui_run(
                "ready",
                # Open the title, then its primary action, REBUILD PACKAGE (launcher review B6).
                ("WAIT_PACKAGE_STATUS=INCOMPATIBLE,10000", "KEY_RETURN", "WAIT_MS=300",
                 "KEY_RETURN", "WAIT_MS=1500"),
                incompatible_package=True,
                wait_background=True,
                env_extra={
                    "NK_INSTALL_ROOT": str(install_root),
                    "NK_UI_TEST_BUILD_WITNESS": str(witness),
                },
            )
            frames = run["frames"]
            assert isinstance(frames, list)
            # The test supplies tools/nk_cli.py itself, so the one reason for no build is the
            # player's own finding that this host has no Python, gcc or make for it: the build
            # tools consent (Windows) or BUILD_TOOLCHAIN_MISSING (elsewhere). Any other view
            # is a failure.
            last = frames[-1]
            if last["view"] == "prereq_consent" or (
                    last["view"] == "error" and last.get("error") == "BUILD_TOOLCHAIN_MISSING"):
                self.skipTest(f"no build started: this host lacks the build tools ({last['view']})")
            self.assertEqual(last["view"], "building_package", run["stdout"])
            self.assertTrue((witness / "started").exists(), run["stdout"])
            heartbeat = witness / "heartbeat"
            size_at_exit = heartbeat.stat().st_size
            time.sleep(1.0)
            self.assertEqual(heartbeat.stat().st_size, size_at_exit,
                             "the package build kept running after the player closed")
            self.assertFalse((witness / "finished").exists())
            # Windows ended the build with the player's job object even before
            # the fix; the player now stops it itself, and says so.
            self.assertIn("[PLAYER] Closing: the package build was stopped.", run["stderr"])

    def test_incompatible_title_offers_rebuild_package_in_the_next_ui(self) -> None:
        shown = self.run_player(
            "ready", ("WAIT_MS=100",), incompatible_package=True, wait_background=True,
        )
        self.assert_next_ui_active(shown["stdout"])
        frames = shown["frames"]
        assert isinstance(frames, list)
        last = frames[-1]
        self.assertEqual(last["selected_package_status"], "2", shown["stdout"])
        self.assertEqual(last["next_primary_label"],
                         primary_label_token("ADAPTER_TITLE_ACTION_REBUILD_PACKAGE"))
        self.assertEqual(last["next_detail"], self.INCOMPATIBLE_REASON)
        run = self.run_player(
            "ready",
            # Open the title: its primary action has focus (launcher review B6).
            ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300"),
            incompatible_package=True, wait_background=True,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assert_rebuild_started(frames, run["stdout"])

    def test_package_status_worker_and_catalog_reload_do_not_deadlock_or_corrupt_status(
        self,
    ) -> None:
        """Two threads share the title catalog: the worker validates a package
        while the UI thread reloads the overlay 128 times. The load-bearing
        claims are that both sides finish and that the status the worker read
        is the one it stored; a data race between them is only visible to a
        sanitizer, which hosted CI does not run."""
        run = self.run_player(
            "ready",
            wait_background=True,
            catalog_reload_count=128,
        )
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] catalog_reload result=PASS "
            r"reloads=128 status_checks=128 status=1",
        )

    def test_every_queued_title_claims_a_check_before_its_first_result(self) -> None:
        """A title whose package status is not known yet must be claimed as
        checking. Leaving it unclaimed shows "BUILD PACKAGE" for a title that
        may already be prepared."""
        run = self.run_player("library")
        frame = run["frames"][0]  # type: ignore[index]
        titles = int(frame["games"])
        self.assertGreater(titles, 1, run["stdout"])
        self.assertEqual(frame["titles_unclaimed"], "0", run["stdout"])
        self.assertEqual(frame["titles_pending"], str(titles), run["stdout"])

    def test_lost_worker_events_are_reclaimed_instead_of_stalling_the_card(self) -> None:
        """A package-status worker whose completion event never reaches the
        queue must not leave its card pending for the session. With every push
        refused the launcher still applies the worker's result, so the harness
        reaches its quit instead of waiting on a check that can never finish."""
        run = self.run_player(
            "ready",
            ("WAIT_MS=1200",),
            stale_package=True,
            wait_background=True,
            env_extra={"NK_UI_TEST_DROP_WORKER_EVENT": "1"},
        )
        self.assertIn("Package status for", run["stderr"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["running"], "0")
        # The package job was applied from the worker result, so no title is
        # left claiming a check that will never finish.
        self.assertEqual(frames[-1]["titles_pending"], "0", run["stdout"])
        self.assertEqual(frames[-1]["titles_unclaimed"], "0", run["stdout"])
        self.assertEqual(frames[-1]["selected_package_status"], "3", run["stdout"])

    def test_package_status_thread_creation_failure_is_unresolved_and_retryable(
        self,
    ) -> None:
        """A failed worker start stays unresolved until the user retries.

        The 2-second library rescan must not turn one create failure into a
        repeating thread-creation loop. RETRY PACKAGE CHECK, the title page's
        primary action, then enters the same production queue and lets the real
        validator establish MISSING.
        """
        run = self.next_ui_run(
            "ready",
            # Open the title; its primary action has focus (launcher review B6).
            events=("WAIT_MS=2200", "KEY_RETURN", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300"),
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "1"
            },
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        failed_frames = [frame for frame in frames
                         if frame["selected_package_check_failed"] == "1"]
        self.assertTrue(failed_frames, run["stdout"])
        self.assertTrue(all(frame["selected_package_status"] == "4"
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(all(frame["next_package"] == self.NEXT_PACKAGE_CHECK_FAILED
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(any(frame["next_primary_label"] ==
                            primary_label_token("ADAPTER_TITLE_ACTION_RETRY_PACKAGE_CHECK")
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(all(frame["titles_failed"] == "1" and
                            frame["titles_pending"] == "0" and
                            frame["titles_unclaimed"] == "0"
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(any(int(frame["ticks_ms"]) >= 2000 and
                            frame["package_status_thread_attempts"] == "1"
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(any(frame["package_status_thread_attempts"] == "2"
                            for frame in frames), run["stdout"])
        self.assertEqual(frames[-1]["package_status_thread_attempts"], "2")
        self.assertEqual(frames[-1]["selected_package_check_failed"], "0")
        self.assertEqual(frames[-1]["titles_failed"], "0")
        self.assertEqual(frames[-1]["titles_pending"], "0")
        self.assertEqual(frames[-1]["titles_unclaimed"], "0")
        self.assertEqual(frames[-1]["selected_package_status"], "1")
        self.assertEqual(frames[-1]["package_building"], "0")

    # PLAYER_UI_PACKAGE_CHECK_FAILED (player_ui_nk.h): the title's package check failed.
    NEXT_PACKAGE_CHECK_FAILED = "4"

    def test_failed_post_build_worker_start_survives_cache_invalidation_and_retries(self) -> None:
        run = self.next_ui_run(
            "ready",
            events=(
                "WAIT_VIEW=library,5000",
                "INVALIDATE_PACKAGE_CACHE",
                # Open the title, then RETRY PACKAGE CHECK, its primary action.
                "WAIT_MS=100",
                "KEY_RETURN",
                "WAIT_MS=300",
                "KEY_RETURN",
                "WAIT_MS=100",
                "WAIT_VIEW=ready_library,10000",
                "ASSERT_VIEW=ready_library",
            ),
            wait_background=True,
            build_ready_test=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "2"
            },
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(
            "[PLAYER_UI_TEST] post_build_validation status=0", run["stdout"]
        )
        self.assertIn(
            "[PLAYER_UI_TEST] assert_view result=PASS actual=ready_library",
            run["stdout"],
        )
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] invalidate_package_cache generation=\d+",
        )
        failed_frames = [frame for frame in frames
                         if frame["selected_package_check_failed"] == "1"]
        self.assertTrue(failed_frames, run["stdout"])
        self.assertTrue(all(frame["next_package"] == self.NEXT_PACKAGE_CHECK_FAILED
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(any(frame["next_primary_label"] ==
                            primary_label_token("ADAPTER_TITLE_ACTION_RETRY_PACKAGE_CHECK")
                            for frame in failed_frames), run["stdout"])
        self.assertTrue(any(frame["package_status_thread_attempts"] == "2"
                            and frame["view"] == "library"
                            for frame in failed_frames), run["stdout"])
        self.assertEqual(frames[-1]["view"], "ready_library")
        self.assertGreaterEqual(
            int(frames[-1]["package_status_thread_attempts"]), 3
        )

    def test_worker_start_failure_automatically_retries_after_bounded_backoff(self) -> None:
        """The first worker start fails; once the 5 s backoff expires the title is retried on
        its own, and the retry's result replaces the failure.

        Why the old fixed 6.2 s wait could miss: the backoff runs 5 s from the failure
        (player_state.c), and only the periodic rescan (every 2 s with no check running,
        main.c) starts a due retry. The retry therefore starts between 5 s and 7 s after the
        failure, and its check then takes time of its own. A run that ended at 6.2 s saw
        either no retry yet (hosted CI: attempts 1 at the last frame, 6.4 s) or a retry in
        flight with its result not in (status 4, unknown, where 1 was expected). Both are
        correct product behaviour inside the documented bound. The run now waits for the
        event the contract is about, the retry's result (WAIT_PACKAGE_STATUS), with a
        deadline well past the 7 s bound, and asserts on the frames: the failure was shown,
        no retry started before the backoff, and the retry came."""
        run = self.run_player(
            "ready",
            events=("WAIT_PACKAGE_STATUS=MISSING,20000",),
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "1"
            },
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn("[PLAYER_UI_TEST] wait_package_status result=PASS", run["stdout"])
        first_attempt = [frame for frame in frames
                         if frame["package_status_thread_attempts"] == "1"]
        self.assertTrue(first_attempt, run["stdout"])
        self.assertTrue(
            any(frame["selected_package_check_failed"] == "1" for frame in first_attempt),
            run["stdout"],
        )
        retried = [frame for frame in frames
                   if int(frame["package_status_thread_attempts"]) >= 2]
        self.assertTrue(retried, run["stdout"])
        # The backoff is 5 s from the failure, which is no earlier than start.
        self.assertGreaterEqual(int(retried[0]["ticks_ms"]), 5000, run["stdout"])
        self.assertGreaterEqual(
            int(frames[-1]["package_status_thread_attempts"]), 2,
            run["stdout"],
        )
        self.assertEqual(frames[-1]["selected_package_check_failed"], "0")
        self.assertEqual(frames[-1]["selected_package_status"], "1")

    def test_completed_retry_clears_failure_when_cache_generation_changes(self) -> None:
        run = self.next_ui_run(
            "ready",
            events=(
                # Open the title, then RETRY PACKAGE CHECK; the 600 ms worker delay
                # keeps the invalidation inside the retry's check.
                "WAIT_MS=100",
                "KEY_RETURN",
                "WAIT_MS=200",
                "KEY_RETURN",
                "WAIT_MS=100",
                "INVALIDATE_PACKAGE_CACHE",
                "WAIT_MS=1700",
            ),
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "1",
                "NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS": "600",
            },
        )
        self.assertIn("[PLAYER_UI_TEST] invalidate_package_cache", run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(any(frame["next_primary_label"] ==
                            primary_label_token("ADAPTER_TITLE_ACTION_RETRY_PACKAGE_CHECK")
                            for frame in frames), run["stdout"])
        self.assertGreaterEqual(
            int(frames[-1]["package_status_thread_attempts"]), 3,
            run["stdout"],
        )
        self.assertEqual(frames[-1]["selected_package_check_failed"], "0",
                         run["stdout"])
        self.assertEqual(frames[-1]["selected_package_status"], "1",
                         run["stdout"])

    def test_closing_during_the_startup_package_check_exits_promptly(self) -> None:
        """Launcher review B5: closing does not wait for the package check.

        NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS stands in for a check that
        hashes a large package (about 4 s for each showcase demo). The run quits
        300 ms in, while that check runs. Failing-before: shutdown joined the
        check's thread, so the window stayed up until the check ended (up to
        about 25 s with three titles); now the check stops at its next read."""
        run = self.run_player(
            "ready", ("WAIT_MS=300",),
            env_extra={"NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS": "5000"},
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertGreaterEqual(int(frames[-1]["package_status_thread_attempts"]), 1,
                                run["stdout"])
        wall = run["wall_seconds"]
        assert isinstance(wall, float)
        shutdown = wall - int(frames[-1]["ticks_ms"]) / 1000.0
        self.assertLess(shutdown, 2.5,
                        f"closing waited {shutdown:.1f} s for the package check")

    def test_library_card_says_checking_until_the_package_check_ends(self) -> None:
        """Launcher review B4: a card reads CHECKING, not NEEDS SETUP, while its check runs.

        Failing-before: the showcase demos read NEEDS SETUP for the first 4-9 s of
        every start, until their checks finished, and then flipped to READY."""
        # 4.5 s spans the first check (1.5 s) and the periodic re-check that starts after
        # 2 s with no check running.
        run = self.run_player(
            "ready", ("WAIT_MS=4500",), wait_background=True,
            env_extra={"NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS": "1500"},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        statuses = [
            line.split("status=", 1)[1]
            for line in str(run["stdout"]).splitlines()
            if line.startswith("[PLAYER_UI_TEST] next_ui_library_status index=0 ")
        ]
        self.assertTrue(statuses, run["stdout"])
        self.assertEqual(statuses[0], "Checking", statuses)
        # The check then decides: this synthetic title has no package to run.
        self.assertGreaterEqual(len(statuses), 2, statuses)
        self.assertNotEqual(statuses[-1], "Checking", statuses)
        # A periodic re-check keeps the decided status: the card never blinks back to
        # CHECKING (it did on every 2 s rescan, and made this test flaky on slow hosts).
        decided = statuses.index(next(s for s in statuses if s != "Checking"))
        self.assertNotIn("Checking", statuses[decided:], statuses)

    def test_background_wait_ends_when_a_check_outlasts_the_rescan_period(self) -> None:
        """A package check slower than the 2 s rescan period no longer repeats without pause.

        The periodic rescan counted 2 s from the previous rescan, even while a check
        ran. A check of 2 s or more (a large package, or 1.5 s of test delay on a
        loaded CI runner) found the next one queued when it ended, so the launcher
        re-checked back to back and never went idle, and a run that waits for
        background work hit its timeout (the library-card test above, at 49.5 s on
        hosted Windows). Failing-before: with a 2.5 s check this run never went idle
        and timed out. Now the rescan waits for 2 s with no check running, so the run
        ends when the check under way finishes."""
        try:
            run = self.run_player(
                "ready", ("WAIT_MS=500",), wait_background=True,
                env_extra={"NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS": "2500"},
                timeout=30.0,
            )
        except subprocess.TimeoutExpired:
            self.fail("the launcher never went idle: each 2.5 s package check queued the next")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(int(frames[-1]["package_status_thread_attempts"]), 1, run["stdout"])

    def test_failed_post_build_check_does_not_suppress_later_title_build(self) -> None:
        run = self.run_player(
            "library",
            events=(
                "START_SYNTHETIC_BUILD=2",
                "WAIT_MS=2200",
                "START_SYNTHETIC_BUILD=1",
                "WAIT_VIEW=error,10000",
                "ASSERT_VIEW=error",
            ),
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "2"
            },
        )
        self.assertIn(
            "[PLAYER_UI_TEST] synthetic_build result=PASS index=1 disc=TEST00006",
            run["stdout"],
        )
        self.assertIn(
            "[PLAYER_UI_TEST] synthetic_build result=PASS index=0 disc=TEST00005",
            run["stdout"],
        )
        self.assertIn(
            "Package status for TEST00006 is unresolved", run["stderr"]
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(
            any(int(frame["package_status_thread_attempts"]) >= 3
                for frame in frames),
            run["stdout"],
        )
        self.assertIn(
            "[PLAYER_UI_TEST] post_build_validation status=1", run["stdout"]
        )
        self.assertIn(
            "[PLAYER_UI_TEST] assert_view result=PASS actual=error",
            run["stdout"],
        )

    def test_failed_post_build_check_same_disc_cache_epoch_is_not_stale(self) -> None:
        run = self.run_player(
            "library",
            events=(
                "START_SYNTHETIC_BUILD=2",
                "WAIT_MS=2200",
                "INVALIDATE_AND_START_SYNTHETIC_BUILD=2",
                "WAIT_VIEW=error,10000",
                "ASSERT_VIEW=error",
            ),
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT": "2"
            },
        )
        action_line = next(
            line for line in run["stdout"].splitlines()
            if line.startswith(
                "[PLAYER_UI_TEST] invalidate_cache_and_synthetic_build"
            )
        )
        action_match = re.search(
            r"result=PASS index=1 disc=TEST00006 generation=(\d+) "
            r"build_session_generation=(\d+)$",
            action_line,
        )
        self.assertIsNotNone(action_match, run["stdout"])
        assert action_match is not None
        self.assertGreater(int(action_match.group(1)), 0)
        self.assertGreater(int(action_match.group(2)), 0)
        post_match = re.search(
            r"\[PLAYER_UI_TEST\] post_build_validation status=1 .*?"
            r"build_session_generation=(\d+) "
            r"current_build_session_generation=(\d+)",
            run["stdout"],
        )
        self.assertIsNotNone(post_match, run["stdout"])
        assert post_match is not None
        self.assertEqual(post_match.group(1), post_match.group(2), run["stdout"])
        self.assertEqual(post_match.group(1), action_match.group(2), run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(
            any(int(frame["package_status_thread_attempts"]) >= 3
                for frame in frames),
            run["stdout"],
        )
        self.assertIn(
            "[PLAYER_UI_TEST] assert_view result=PASS actual=error",
            run["stdout"],
        )

    def test_cache_sync_rerequests_offscreen_post_build_check(self) -> None:
        """#4806: sync a filtered library while a completed build waits behind a real worker."""
        run = self.next_ui_run(
            "library",
            ("WAIT_LAID_OUT=5000", "KEY_SLASH", "WAIT_LAID_OUT=5000", "TEXT=title 2",
             "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_LAID_OUT=5000",
             "QUEUE_BEHIND_BUILD_CHECK", "SYNC_DURING_BUILD_CHECK"),
            library_titles=7,
            # Releasing the queue exercises its ordinary missing-disc path
            # without needing to launch any package-building tools.
            library_missing_sources=(2, 3, 4, 5, 6),
            wait_background=True,
            env_extra={"NK_UI_TEST_PACKAGE_GATE_DISC": "SCAL00000"},
        )
        stdout = str(run["stdout"])
        sync = re.search(r"build_check_sync before=(\d+) after=(\d+) session=(\d+)", stdout)
        self.assertIsNotNone(sync, stdout)
        assert sync is not None
        self.assertGreater(int(sync[2]), int(sync[1]), stdout)
        worker = (f"build_check_worker disc=SCAL00001 index=0 cache={sync[2]} session={sync[3]} "
                  "forced=1 shown_only=1 shown=0 selected=0 pending=5")
        self.assertIn(worker, stdout[sync.end():],
                      f"No current-epoch worker for the off-screen build with five queued titles\n{stdout}")
        completion = (rf"post_build_validation status=\d+ .*build_session_generation={sync[3]} "
                      rf"current_build_session_generation={sync[3]}\b")
        self.assertRegex(stdout[stdout.index(worker) + len(worker):], completion)
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["rebuild_queue"], "5", stdout)
        self.assertEqual(frames[-1]["rebuild_queue_active"], "0", stdout)
        self.assertEqual(frames[-1]["rebuild_queue_paused"], "0", stdout)

    def test_worker_start_failure_does_not_block_other_title_builds(self) -> None:
        """A's worker-start failure cannot strand the post-build latch for B.

        A fails before either B build starts, and B completes both builds. The
        failure selector is title-keyed so this does not depend on worker
        scheduling or a global create-attempt ordinal.
        """
        run = self.run_player(
            "library",
            events=(
                "START_SYNTHETIC_BUILD=1",
                "WAIT_PACKAGE_FAILURE=TEST00005,1,10000",
                "START_SYNTHETIC_BUILD=2",
                "WAIT_VIEW=ready_library,10000",
                "START_SYNTHETIC_BUILD=2",
                "WAIT_VIEW=ready_library,10000",
                "ASSERT_VIEW=ready_library",
                # The script started the builds, not the launcher's focus, which
                # is still on A's card: select B to read its state.
                "WAIT_MS=100",
                "KEY_RIGHT",
                "WAIT_MS=100",
                "QUIT",
            ),
            runtime_ready=True,
            post_build_ready=True,
            wait_background=True,
            env_extra={
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_FOR": "TEST00005"
            },
        )
        post_build_lines = [
            line for line in run["stdout"].splitlines()
            if "post_build_transition" in line and "disc=TEST00006" in line
        ]
        self.assertEqual(len(post_build_lines), 2, run["stdout"])
        unresolved = [
            line for line in run["stderr"].splitlines()
            if "is unresolved because its worker could not start" in line
        ]
        self.assertGreaterEqual(len(unresolved), 1, run["stderr"])
        self.assertTrue(all("TEST00005" in line for line in unresolved), run["stderr"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(
            any(frame["selected_disc"] == "TEST00005" and
                frame["selected_package_check_failed"] == "1" and
                frame["selected_package_status"] == "4"
                for frame in frames),
            run["stdout"],
        )
        self.assertEqual(frames[-1]["selected_disc"], "TEST00006", run["stdout"])
        self.assertEqual(frames[-1]["selected_package_check_failed"], "0", run["stdout"])
        self.assertEqual(frames[-1]["selected_package_status"], "0", run["stdout"])

    def test_repeated_post_build_failures_keep_prior_title_retryable(self) -> None:
        run = self.next_ui_run(
            "library",
            events=(
                "START_SYNTHETIC_BUILD=2",
                "WAIT_PACKAGE_FAILURE=TEST00006,1,10000",
                "START_SYNTHETIC_BUILD=1",
                "WAIT_PACKAGE_FAILURE=TEST00005,1,10000",
                # Select B, open its title, then RETRY PACKAGE CHECK.
                "WAIT_MS=100",
                "KEY_RIGHT",
                "WAIT_MS=100",
                "KEY_RETURN",
                "WAIT_MS=300",
                "KEY_RETURN",
                "WAIT_PACKAGE_FAILURE=TEST00006,2,10000",
                "QUIT",
            ),
            runtime_ready=True,
            post_build_ready=True,
            wait_background=True,
            env_extra={
                # B fails on its post-build check, A fails on the next build,
                # and B fails again on the explicit retry. The following
                # repeated failures must stay attributed to their titles.
                "NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_FOR":
                    "TEST00005,TEST00006"
            },
        )
        self.assertIn(
            "Package status for TEST00006 is unresolved", run["stderr"]
        )
        self.assertIn(
            "Package status for TEST00005 is unresolved", run["stderr"]
        )
        unresolved = [
            line for line in run["stderr"].splitlines()
            if "is unresolved because its worker could not start" in line
        ]
        self.assertGreaterEqual(
            sum("TEST00005" in line for line in unresolved), 2, run["stderr"]
        )
        self.assertGreaterEqual(
            sum("TEST00006" in line for line in unresolved), 2, run["stderr"]
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(
            any(frame["selected_disc"] == "TEST00006" and
                frame["selected_package_check_failed"] == "1" and
                frame["selected_package_status"] == "4"
                for frame in frames),
            run["stdout"],
        )
        self.assertEqual(frames[-1]["selected_disc"], "TEST00006")
        self.assertEqual(frames[-1]["selected_package_check_failed"], "1")
        self.assertEqual(frames[-1]["selected_package_status"], "4")
        self.assertEqual(frames[-1]["titles_pending"], "0")

    def test_async_build_validation_enters_ready_library(self) -> None:
        run = self.run_player(
            "ready",
            ("WAIT_VIEW=ready_library,10000", "ASSERT_VIEW=ready_library"),
            build_ready_test=True,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "building_package")
        ready_frames = [frame for frame in frames if frame["view"] == "ready_library"]
        self.assertTrue(ready_frames)
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] post_build_validation status=0 reason=Runtime package is valid",
        )
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] post_build_transition view=ready_library "
            r"disc=TEST00006 found=1 prepared=1 status=\d+",
        )

    def test_experimental_build_without_selected_executable_ends_ready(self) -> None:
        """#1276: a passing build of a disc saved with no selected executable.

        The build bound EBOOT.BIN in the experimental profile; the check after
        it used the empty library value, refused the new package and showed
        "Package Build Failed". It must end on READY with a playable package
        (runtime=1 is what makes its card offer PLAY)."""
        run = self.run_player(
            "ready",
            ("WAIT_VIEW=ready_library,10000", "ASSERT_VIEW=ready_library"),
            experimental_build_ready=True,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "building_package")
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] post_build_validation status=0 "
            r"reason=Runtime package is valid for TEST00009",
        )
        self.assertRegex(
            run["stdout"],
            r"\[PLAYER_UI_TEST\] post_build_transition view=ready_library "
            r"disc=TEST00009 found=1 prepared=1 status=\d+ runtime=1",
        )
        self.assertEqual(frames[-1]["view"], "ready_library")
        self.assertFalse(any(frame["view"] == "error" for frame in frames), run["stdout"])

    def test_build_failure_card_dismisses_and_cancel_stays_away(self) -> None:
        """#1277: a finished build's outcome is shown once per session.

        The failure card was re-opened on every frame, so Back to library
        could not dismiss it, and a cancelled build pulled every later view
        back to the Library."""
        failed = self.run_player(
            "build-failed",
            ("WAIT_VIEW=error,5000", "KEY_RETURN", "WAIT_MS=300", "ASSERT_VIEW=library"),
        )
        self.assertIn("[PLAYER_UI_TEST] assert_view result=PASS actual=library", failed["stdout"])
        failed_frames = failed["frames"]
        assert isinstance(failed_frames, list)
        self.assertEqual(failed_frames[-1]["view"], "library")

        cancelled = self.run_player(
            "building",
            ("KEY_ESCAPE", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=200", "KEY_S",
             "WAIT_MS=300", "ASSERT_VIEW=settings"),
        )
        self.assert_next_ui_active(cancelled["stdout"])
        self.assertIn(
            "[PLAYER_UI_TEST] assert_view result=PASS actual=settings", cancelled["stdout"]
        )
        cancelled_frames = cancelled["frames"]
        assert isinstance(cancelled_frames, list)
        self.assertEqual(cancelled_frames[-1]["view"], "settings")

    def test_inspection_and_support_screens_render_and_return(self) -> None:
        for view in ("inspecting", "supported", "experimental", "unsupported"):
            with self.subTest(view=view):
                run = self.run_player(view, ("KEY_ESCAPE",))
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["view"], view)
                self.assertEqual(frames[-1]["view"], "library")
                self.assertNotEqual(frames[0]["pixels"], frames[-1]["pixels"])

    def test_staged_card_exposes_runtime_required_status(self) -> None:
        run = self.next_ui_run("ready", ("WAIT_MS=300",), wait_background=True)
        frame = run["frames"][0]  # type: ignore[index]
        self.assertEqual(frame["selected_staged"], "1")
        self.assertEqual(frame["selected_runtime"], "0")
        statuses = [
            line.split("status=", 1)[1]
            for line in str(run["stdout"]).splitlines()
            if line.startswith("[PLAYER_UI_TEST] next_ui_library_status index=0 ")
        ]
        self.assertTrue(statuses, run["stdout"])
        self.assertEqual(statuses[-1], "Needs setup", statuses)

    def test_several_dropped_files_open_one_disc_and_say_what_happened(self) -> None:
        # The real SDL drop events through the player's event loop: two disc images and a text
        # file. The first image opens, the other waits in the queue, and the library will say
        # what was skipped (#2007).
        run = self.run_player(
            "library",
            (
                "DROP_BEGIN",
                "DROP_FILE=Z:/dropped/first.iso",
                "DROP_FILE=Z:/dropped/notes.txt",
                "DROP_FILE=Z:/dropped/second.iso",
                "DROP_COMPLETE",
                "WAIT_MS=100",
            ),
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["drop_pending"], "0")
        self.assertEqual(frames[-1]["drop_pending"], "1")
        self.assertEqual(frames[-1]["drop_notice"], "summary")
        self.assertEqual(frames[-1]["error"], "SOURCE_NOT_FOUND")  # the first image was looked at

    def test_bracketed_drop_waits_for_complete_before_opening_a_disc(self) -> None:
        # When SDL delivers a bracketed drop across multiple frames, the frame loop must not open
        # a queued disc image before DROP_COMPLETE finishes the batch (#4808).
        events = (
            "DROP_BEGIN",
            "DROP_FILE=Z:/dropped/first.iso",
            "WAIT_MS=100",
            "DROP_FILE=Z:/dropped/notes.txt",
            "DROP_COMPLETE",
            "WAIT_MS=100",
        )
        run = self.run_player("library", events)
        frames = run["frames"]
        assert isinstance(frames, list)
        complete_step = events.index("DROP_COMPLETE") + 1
        before_complete = [frame for frame in frames if int(frame["script_step"]) < complete_step]
        # The script takes one step a frame, so the frame loop runs at least once per step while
        # the drop is still arriving, however long a frame takes on a busy machine.
        self.assertGreaterEqual(len(before_complete), 3, frames)
        for frame in before_complete:
            self.assertEqual(frame["view"], "library", frame)
            self.assertEqual(frame["error"], "NONE", frame)
            self.assertEqual(frame["drop_notice"], "none", frame)
        self.assertEqual(frames[-1]["view"], "error")
        self.assertEqual(frames[-1]["error"], "SOURCE_NOT_FOUND")
        self.assertEqual(frames[-1]["drop_pending"], "0")
        self.assertEqual(frames[-1]["drop_notice"], "summary")

    def test_a_lone_dropped_file_opens_and_gets_no_summary(self) -> None:
        run = self.run_player("library", ("DROP_FILE=Z:/dropped/only.iso", "WAIT_MS=100"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["error"], "SOURCE_NOT_FOUND")
        self.assertEqual(frames[-1]["drop_pending"], "0")
        self.assertEqual(frames[-1]["drop_notice"], "none")

    def test_files_dropped_while_a_game_is_being_set_up_are_ignored(self) -> None:
        # wizard-staging has a worker extracting. A lone file (no DROP_BEGIN, as SDL sends one
        # file) and a bracketed batch are both ignored, as a dropped file always was then:
        # nothing is queued to open later, and no error card opens over the setup.
        for events in (
            ("DROP_FILE=Z:/dropped/lone.iso", "WAIT_MS=100"),
            (
                "DROP_BEGIN",
                "DROP_FILE=Z:/dropped/a.iso",
                "DROP_FILE=Z:/dropped/b.iso",
                "DROP_COMPLETE",
                "WAIT_MS=100",
            ),
        ):
            with self.subTest(events=events):
                run = self.run_player("wizard-staging", events)
                frames = run["frames"]
                assert isinstance(frames, list)
                for frame in frames:
                    self.assertEqual(frame["view"], "wizard")
                    self.assertEqual(frame["extracting"], "1")
                    self.assertEqual(frame["error"], "NONE")
                # The queue fills as a batch's files arrive and is emptied when it completes.
                self.assertEqual(frames[-1]["drop_pending"], "0")
                self.assertEqual(frames[-1]["drop_notice"], "none")

    def test_staging_and_package_build_cancellation_render_progress(self) -> None:
        staging = self.run_player("wizard-staging", ("KEY_ESCAPE",))
        stage_frames = staging["frames"]
        assert isinstance(stage_frames, list)
        self.assertEqual(stage_frames[0]["extracting"], "1")
        self.assertEqual(stage_frames[0]["extraction_percent"], "67")
        self.assertEqual(stage_frames[1]["extraction_cancel"], "1")
        self.assertTrue(all(int(frame["pixels"], 16) != 0 for frame in stage_frames[:2]))

        building = self.run_player("building", ("KEY_ESCAPE",))
        build_frames = building["frames"]
        assert isinstance(build_frames, list)
        self.assertEqual(build_frames[0]["view"], "building_package")
        self.assertEqual(build_frames[0]["package_building"], "1")
        self.assertEqual(build_frames[1]["package_cancelled"], "0")
        self.assertEqual(build_frames[1]["next_focus"], self.JOB_KEEP)

    def test_corrupt_disc_and_error_card_recovery(self) -> None:
        corrupt = self.run_player("library", ("KEY_RETURN",), drop_invalid_iso=True)
        error_frames = corrupt["frames"]
        assert isinstance(error_frames, list)
        self.assertEqual(error_frames[1]["view"], "error")
        self.assertEqual(error_frames[1]["error"], "ISO_CORRUPT")
        self.assertEqual(error_frames[2]["picker"], "1")

        # The card below is the --ui-test-view error fixture's (main.c sets SOURCE_NOT_FOUND
        # and its pick-again itself). This checks only that a pick-again card's recovery opens
        # the picker; test_a_missing_file_says_so_and_offers_the_picker adds a missing file.
        fixture_card = self.run_player("error", ("KEY_RETURN",))
        fixture_card_frames = fixture_card["frames"]
        assert isinstance(fixture_card_frames, list)
        self.assertEqual(fixture_card_frames[0]["error"], "SOURCE_NOT_FOUND")
        self.assertEqual(fixture_card_frames[1]["picker"], "1")

    def test_a_missing_file_says_so_and_offers_the_picker(self) -> None:
        """#5363: a file that was moved or deleted got the "Not a PSP disc image" card. Picked
        or dropped, of any kind, it now has its own card, whose button opens the
        picker; the setup wizard says it on its own step. A file that is there keeps its card
        (test_corrupt_disc_and_error_card_recovery)."""
        with tempfile.TemporaryDirectory(prefix=".missing-file-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for name in ("moved.iso", "moved.cso", "EBOOT.PBP"):
                missing = scratch / "gone" / name
                for how in (("KEY_O", f"PICK_FILE={missing}"), (f"DROP_FILE={missing}",)):
                    with self.subTest(name=name, how=how[0]):
                        run = self.run_player("library", (
                            *how, "WAIT_VIEW=error,5000", "WAIT_LAID_OUT=5000", "KEY_RETURN"))
                        frames = run["frames"]
                        assert isinstance(frames, list)
                        card = next(frame for frame in frames if frame["view"] == "error")
                        self.assertEqual(card["error"], "SOURCE_NOT_FOUND", run["stdout"])
                        self.assertEqual(card["bad_disc_notice"], "0")
                        self.assertEqual(frames[-1]["view"], "library")
                        self.assertEqual(frames[-1]["picker"], "1")
            wizard = self.run_player(
                "wizard2", (f"DROP_FILE={scratch / 'gone' / 'moved.iso'}", "WAIT_MS=100"))
            frames = wizard["frames"]
            assert isinstance(frames, list)
            self.assertEqual(frames[-1]["view"], "wizard")
            self.assertEqual(frames[-1]["wizard_step"], "select_game")
            self.assertEqual(frames[-1]["bad_disc_notice"], "0")

    def test_invalid_disc_in_wizard_is_visible_without_a_selected_iso(self) -> None:
        rejected = self.run_player("wizard2", drop_invalid_iso=True)
        rejected_frames = rejected["frames"]
        assert isinstance(rejected_frames, list)
        rejected_frame = rejected_frames[-1]
        self.assertEqual(rejected_frame["view"], "wizard")
        self.assertEqual(rejected_frame["wizard_step"], "select_game")
        self.assertEqual(rejected_frame["bad_disc_notice"], "1")

        recovery_codes = (
            "EXPERIMENTAL_PROFILE_FAILED",
            "SOURCE_NOT_FOUND",
            "PBP_PACKAGE_UNSUPPORTED",
            "MALFORMED_INPUT",
            "PROCESS_SPAWN_FAILED",
            "STAGED_EXECUTABLE_INVALID",
            "MANIFEST_MISMATCH",
            "RUNTIME_NOT_FOUND",
            "LIBRARY_WRITE_FAILED",
            "RUNTIME_PACKAGE_NOT_READY",
            "PYTHON_NOT_FOUND",
            "CLI_NOT_FOUND",
            "DATA_DIR_UNAVAILABLE",
            "SPAWN_FAILED",
            "PACKAGE_BUILD_FAILED",
            "RUNTIME_PREMATURE_EXIT",
            "RUNTIME_ERROR_EXIT",
        )
        # The launcher applies a control's action after the frame that drew it,
        # so the frame of the press still shows the card and the library is
        # drawn from the next frame; compare a frame after the wait.
        for code in recovery_codes:
            with self.subTest(code=code):
                recovered = self.run_player(
                    "library", ("KEY_RETURN", "WAIT_MS=100"), error_code=code,
                )
                frames = recovered["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["view"], "error")
                self.assertEqual(frames[0]["error"], code)
                self.assertEqual(frames[1]["view"], "library")
                self.assertEqual(frames[-1]["view"], "library")
                self.assertNotEqual(frames[0]["pixels"], frames[-1]["pixels"],
                                    "the library replaces the error card on screen")
                # These cards offer Back to library, even for a code shared with a pick.
                self.assertEqual(frames[1]["picker"], "0")

    def test_pbp_package_error_card_names_the_package_boundary(self) -> None:
        """A store package dropped as an ISO is named as a package, not a broken disc.

        Reading it as ISO9660 only ever said the volume descriptor was missing,
        which points a person at repairing a file that was never a disc. The
        card must carry the package boundary, and its recovery action must still
        reopen the file picker so another file can be chosen.
        """
        package = self.run_player("library", ("KEY_RETURN",), drop_pbp_iso=True)
        frames = package["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[1]["view"], "error")
        self.assertEqual(frames[1]["error"], "PBP_PACKAGE_UNSUPPORTED")
        self.assertEqual(frames[2]["picker"], "1")

    def test_refused_package_reopens_picker(self) -> None:
        from test_iso_parity import build_module_start_elf

        # A kernel module has the high bit set on the module information offset.
        kernel = bytearray(build_module_start_elf())
        kernel[52 + 12 + 3] |= 0x80
        cases = (
            ("PSONE_CLASSIC_UNSUPPORTED", b"", b"PSISOIMG"),
            ("FIRMWARE_OUT_OF_SCOPE", b"", b"PSAR"),
            ("HOMEBREW_KERNEL_MODE_UNSUPPORTED", bytes(kernel), b""),
            # Enough to identify a PSN image, too short to convert on the worker.
            ("MALFORMED_INPUT", b"", b"NPUMDIMG"),
        )
        with tempfile.TemporaryDirectory(prefix=".refused-package-", dir=ROOT) as tmp:
            picked = Path(tmp) / "EBOOT.PBP"
            for code, program, magic in cases:
                with self.subTest(code=code):
                    synthetic_pbp_package(picked, program=program, archive=magic.ljust(16, b"\0"))
                    run = self.run_player("library", (
                        "KEY_O", f"PICK_FILE={picked}", "WAIT_VIEW=error,15000",
                        "WAIT_LAID_OUT=5000", "KEY_RETURN",
                    ))
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    card = next(frame for frame in frames if frame["view"] == "error")
                    self.assertEqual(card["error"], code, run["stdout"])
                    self.assertEqual(card["picker"], "0")
                    self.assertEqual(frames[-1]["view"], "library")
                    self.assertEqual(frames[-1]["picker"], "1", code)

    def test_homebrew_from_another_folder_reopens_picker(self) -> None:
        from test_iso_parity import build_module_start_elf

        with tempfile.TemporaryDirectory(prefix=".second-folder-", dir=ROOT) as tmp:
            first, second = (Path(tmp) / name / "EBOOT.PBP" for name in ("FIRST", "SECOND"))
            for path in (first, second):
                path.parent.mkdir()
                synthetic_pbp_package(path, program=build_module_start_elf())
            run = self.run_player("library", (
                f"DROP_FILE={first}", "WAIT_VIEW=experimental,15000",
                f"DROP_FILE={second}", "WAIT_VIEW=error,5000", "WAIT_LAID_OUT=5000", "KEY_RETURN",
            ))
            frames = run["frames"]
            assert isinstance(frames, list)
            card = next(frame for frame in frames if frame["view"] == "error")
            self.assertEqual(card["error"], "HOMEBREW_ALREADY_ADDED", run["stdout"])
            self.assertEqual(card["error_retry"], "Delete_kept_copy")
            self.assertEqual(frames[-1]["view"], "library")
            self.assertEqual(frames[-1]["picker"], "1", "HOMEBREW_ALREADY_ADDED")

    def test_homebrew_eboot_drop_shows_experimental_card_and_adds_to_library(self) -> None:
        """#2143: a real PSPSDK EBOOT.PBP picked in the launcher is imported, not refused.

        Failing before: PSPSDK writes the category MG for every homebrew and the package
        classifier read it as a firmware updater (FIRMWARE_OUT_OF_SCOPE). The package must
        convert to its private disc image, show the Experimental card under its own title, and
        ADD TO LIBRARY must store an experimental record under a non-retail library key.
        """
        with tempfile.TemporaryDirectory(prefix=".homebrew-eboot-", dir=ROOT) as tmp:
            eboot = build_homebrew_eboot(Path(tmp))
            package = eboot.read_bytes()
        events = ("WAIT_VIEW=experimental|unsupported|supported|error,20000", "WAIT_MS=100",
                  "KEY_RETURN", "WAIT_MS=2000")
        # The program's folder comes with it, so the package sits in a folder of its own, as
        # on a Memory Stick: the run's scratch folder holds the home and data folders, which
        # an import refuses to copy (HOMEBREW_FOLDER_UNSUPPORTED).
        run = self.next_ui_run("library", events, drop_bytes=("MYHB/EBOOT.PBP", package),
                               wait_background=True)
        frames = run["frames"]
        stdout = run["stdout"]
        assert isinstance(frames, list) and isinstance(stdout, str)
        self.assertNotIn("FIRMWARE_OUT_OF_SCOPE", stdout)
        self.assertFalse(any(frame["view"] == "error" for frame in frames), stdout)
        self.assertTrue(any(frame["view"] == "experimental" for frame in frames), stdout)
        self.assertEqual(frames[-1]["view"], "library", stdout)
        library = run["library"]
        assert isinstance(library, dict)
        self.assertEqual(len(library["games"]), 1, library)
        record = library["games"][0]
        self.assertTrue(record["is_experimental"], record)
        self.assertRegex(record["disc_id"], r"^X[A-Z]{3}[0-9]{5}$")
        self.assertEqual(record["title_name"], "Nakagawa PSP Recompilation Oracle")
        self.assertIn(f"next_ui_disc_badge disc={record['disc_id']} badge=Beta / unofficial",
                      stdout, "the Experimental card labels the program Beta / unofficial")

    def test_damaged_compressed_and_non_psp_disc_images_get_their_own_cards(self) -> None:
        """A .cso whose block index points outside the file is a damaged compressed disc
        image, and an ISO9660 image without a PSP_GAME folder is a disc image of something
        else: each gets its own plain card, not the generic "isn't a PSP disc image" card or
        an "unknown PSP title" page."""
        # A CISO header (magic, header size, uncompressed size, block size, version)
        # whose block index is all zeros: every block points into the header.
        cso = b"CISO" + struct.pack("<IQIBB2x", 0x18, 2048 * 32, 2048, 1, 0) + bytes(4096)
        # A valid ISO9660 image whose root holds only a text file.
        sector = 2048
        image = bytearray(sector * 20)

        def both32(value: int) -> bytes:
            return struct.pack("<I", value) + struct.pack(">I", value)

        def record(name: bytes, lba: int, size: int, directory: bool) -> bytes:
            length = 33 + len(name) + (1 - len(name) % 2)
            body = bytearray(length)
            body[0] = length
            body[2:10] = both32(lba)
            body[10:18] = both32(size)
            body[25] = 2 if directory else 0
            body[28:32] = struct.pack("<H", 1) + struct.pack(">H", 1)
            body[32] = len(name)
            body[33:33 + len(name)] = name
            return bytes(body)

        pvd = image[16 * sector:17 * sector]
        pvd[0] = 1
        pvd[1:6] = b"CD001"
        pvd[6] = 1
        pvd[40:72] = b"SYNTHETIC_DATA_DISC".ljust(32)
        pvd[156:156 + 34] = record(b"\x00", 18, sector, True)
        image[16 * sector:17 * sector] = pvd
        image[17 * sector] = 255
        image[17 * sector + 1:17 * sector + 6] = b"CD001"
        root = (
            record(b"\x00", 18, sector, True)
            + record(b"\x01", 18, sector, True)
            + record(b"README.TXT;1", 19, 16, False)
        )
        image[18 * sector:18 * sector + len(root)] = root
        image[19 * sector:19 * sector + 16] = b"synthetic text\n\n"
        cases = (
            ("source-owned-compressed.cso", cso, "DISC_IMAGE_INDEX_INVALID", "Damaged_disc_image"),
            ("source-owned-data-disc.iso", bytes(image), "DISC_NOT_PSP", "Not_a_PSP_disc_image"),
        )
        for name, payload, code, title in cases:
            with self.subTest(code=code):
                run = self.run_player("library", ("KEY_RETURN",), drop_bytes=(name, payload))
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[1]["view"], "error", run["stdout"])
                self.assertEqual(frames[1]["error"], code)
                self.assertEqual(frames[1]["error_title"], title)
                self.assertEqual(frames[2]["picker"], "1")

    def test_compressed_disc_images_open_the_card_their_iso_opens(self) -> None:
        """A .cso, .zso or .chd is expanded once, with the wizard's progress panel, and
        then opens exactly the card its .iso opens: no refusal, the same view."""
        from test_disc_expand import BUILDERS

        with tempfile.TemporaryDirectory(prefix=".compressed-disc-", dir=ROOT) as tmp:
            iso_path = Path(tmp) / "synthetic.iso"
            create_test_iso_with_executables(
                iso_path, b"synthetic input executable\n", disc_id="TEST00042",
                title="Synthetic Compressed Disc",
            )
            iso = iso_path.read_bytes()
        wait = ("WAIT_VIEW=experimental|unsupported|supported|error,15000", "WAIT_MS=100")
        plain = self.run_player("library", wait, drop_bytes=("source-owned.iso", iso))
        plain_views = [frame["view"] for frame in plain["frames"]]
        self.assertNotIn("error", plain_views, plain["stdout"])
        for name, build in BUILDERS.items():
            with self.subTest(format=name):
                run = self.run_player("library", wait,
                                      drop_bytes=(f"source-owned.{name}", build(iso)))
                frames = run["frames"]
                assert isinstance(frames, list)
                views = [frame["view"] for frame in frames]
                self.assertNotIn("error", views, run["stdout"])
                self.assertIn("1", [frame["extracting"] for frame in frames if frame["view"] == "wizard"],
                              "the expansion shows the wizard's progress panel")
                self.assertEqual(views[-1], plain_views[-1], run["stdout"])
                self.assertEqual(frames[-1]["error"], "NONE")
                self.assertIn(f"[PLAYER] Disc image {name} expanded into TEST00042", run["stdout"])

    def test_beta_disc_is_added_and_labelled_beta_unofficial(self) -> None:
        """A disc whose own ID is a placeholder, not a retail ID, is added under the key the
        Python tools derive from its contents, and its card says Beta / unofficial."""
        from nk_core.iso_inspect import inspect_iso

        with tempfile.TemporaryDirectory(prefix=".beta-disc-", dir=ROOT) as tmp:
            iso_path = Path(tmp) / "synthetic-beta.iso"
            create_test_iso_with_executables(
                iso_path, build_plain_mips_elf(), disc_id="PROTO1234567",
                title="Synthetic Beta Disc",
            )
            iso = iso_path.read_bytes()
            key = inspect_iso(iso_path).disc_id
        self.assertRegex(key, r"^X[A-Z]{3}[0-9]{5}$")
        events = ("WAIT_VIEW=experimental|unsupported|supported|error,15000", "WAIT_MS=100",
                  "KEY_RETURN", "WAIT_MS=300")
        run = self.next_ui_run("library", events, drop_bytes=("source-owned-beta.iso", iso))
        frames = run["frames"]
        assert isinstance(frames, list)
        views = [frame["view"] for frame in frames]
        self.assertIn("experimental", views, run["stdout"])
        self.assertNotIn("error", views, run["stdout"])
        self.assertEqual(views[-1], "library", run["stdout"])
        stdout = run["stdout"]
        assert isinstance(stdout, str)
        self.assertIn(f"next_ui_disc_badge disc={key} badge=Beta / unofficial", stdout,
                      "the game-found card names the disc Beta / unofficial too")
        badges = re.findall(r"next_ui_library_badge index=\d+ disc=(\S+) badge=(.+)", stdout)
        self.assertIn((key, "Beta / unofficial"), badges, stdout)
        self.assertNotIn((key, "Your disc"), badges)

    QUIT_FROM_LIBRARY = ("KEY_ESCAPE", "WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN")

    def test_quit_from_library_runs_through_sdl_event_loop(self) -> None:
        run, trail, quit = self.leave_run(*self.QUIT_FROM_LIBRARY)
        self.assertEqual(trail, [self.LEAVE_CANCEL, self.LEAVE_QUIT])
        self.assertTrue(quit, "choosing Quit closes the player before the script ends")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "library")

    # The launcher reaches every flow from the library: the setup wizard from an
    # empty library, Settings, the file picker and quit.

    def test_empty_library_starts_the_setup_wizard(self) -> None:
        run = self.run_player("empty", ("KEY_RETURN", "KEY_RETURN", "KEY_RETURN"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "library")
        self.assertEqual(frames[1]["view"], "wizard")
        self.assertEqual(frames[1]["wizard_step"], "welcome")
        self.assertEqual(frames[2]["wizard_step"], "online_options")
        self.assertEqual(frames[3]["wizard_step"], "select_game")

    def test_library_shortcuts_reach_settings_picker_and_quit(self) -> None:
        settings = self.run_player("library", ("KEY_S",))
        self.assert_next_ui_active(settings["stdout"])
        frames = settings["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "settings")
        picker = self.run_player("library", ("KEY_O",))
        frames = picker["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["picker"], "1")
        _, trail, quit = self.leave_run(*self.QUIT_FROM_LIBRARY)
        self.assertEqual((trail, quit), ([self.LEAVE_CANCEL, self.LEAVE_QUIT], True))

    @unittest.skipUnless(os.name == "nt", "Windows build tools download")
    def test_build_tools_question_keeps_focus(self) -> None:
        # Rebuild all starts the queue over the library, where Find is available.
        # A title-page rebuild alone would miss Find opening behind the question.
        rebuild = (f"WAIT_OUTDATED_SCAN={self.OUTDATED_SCAN_LIMIT_MS}", "WAIT_LAID_OUT=5000",
                   "KEY_RETURN", "WAIT_VIEW=prereq_consent,5000", "WAIT_LAID_OUT=5000")
        drop = "DROP_FILE=Z:/dropped/missing.iso"
        long_drop = "DROP_FILE=Z:/" + "folder/" * 80 + "missing.iso"

        def question(*events: str) -> dict[str, object]:
            # Hide the host tools so the real queue asks before downloading any.
            return self.next_ui_run(
                "ready", rebuild + events, rebuildable_package=True, package_built_by="v0.0.1",
                wait_background=True,
                env_extra={**self.CLI_INSTALL_ROOT, "PATH": "",
                           "NAKAGAWA_PLAYER_UI_TEST_NO_HOST_PYTHON": "1"},
            )

        for event in ("KEY_O", drop, long_drop, "KEY_SLASH", "KEY_CTRL_F"):
            with self.subTest(event=event):
                run = question(event, "WAIT_MS=100")
                frames = run["frames"]
                assert isinstance(frames, list)
                last = frames[-1]
                self.assertEqual(last["view"], "prereq_consent")
                self.assertEqual(last["next_focus"], str(0x4101))  # Download
                self.assertEqual(last["picker"], "0")
                self.assertEqual(last["drop_pending"], "1" if event == drop else "0")
                self.assertEqual(self.find_states(run), [])

        # Back answers the question. Only then may the library open the held file
        # or show why it could not take it.
        for event, error in ((drop, "SOURCE_NOT_FOUND"), (long_drop, "DISC_PATH_TOO_LONG")):
            with self.subTest(after_back=error):
                run = question(event, "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=200")
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[-1]["error"], error)
                self.assertEqual(frames[-1]["drop_pending"], "0")

    # The next UI draws the setup wizard too, with the existing wizard's handlers.
    def test_next_ui_wizard_options_step_switches_and_skip(self) -> None:
        # The one switch sits above the buttons: Up from Continue reaches Developer
        # mode.
        run = self.run_player(
            "wizard-options",
            ("WAIT_MS=100", "KEY_UP", "KEY_RETURN", "WAIT_MS=100"),
        )
        self.assert_next_ui_active(run["stdout"])
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["developer_mode"], "1")
        self.assertEqual(frames[-1]["wizard_step"], "online_options")
        skipped = self.run_player(
            "wizard-options",
            # Down lands on the button row; Left twice reaches Continue
            # whichever button it lands on, and Right is Skip.
            ("WAIT_MS=100", "KEY_UP", "KEY_RETURN", "KEY_DOWN",
             "KEY_LEFT", "KEY_LEFT", "KEY_RIGHT", "KEY_RETURN"),
        )
        frames = skipped["frames"]
        assert isinstance(frames, list)
        self.assertIn("1", [frame["developer_mode"] for frame in frames])
        self.assertEqual(frames[-1]["wizard_step"], "select_game")
        self.assertEqual(frames[-1]["developer_mode"], "0", "Skip turns developer mode back off")

    def test_next_ui_wizard_runs_the_first_run_path(self) -> None:
        run = self.run_player("empty", ("KEY_RETURN", "KEY_RETURN", "KEY_RETURN", "KEY_RETURN"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[1]["view"], "wizard")
        self.assertEqual(frames[1]["wizard_step"], "welcome")
        self.assertEqual(frames[2]["wizard_step"], "online_options")
        self.assertEqual(frames[3]["wizard_step"], "select_game")
        self.assertEqual(frames[4]["picker"], "1",
                         "Choose a disc image is the focused action on Select game")

        fonts = self.run_player("wizard4", ("KEY_RETURN",))
        font_frames = fonts["frames"]
        assert isinstance(font_frames, list)
        self.assertEqual(font_frames[1]["wizard_step"], "ready_launch")
        self.assertEqual(font_frames[1]["font_confirmed"], "1")

        # Return or South again does not stop the copy it started (#5594): Escape does, and
        # Cancel copy once a move has reached it.
        for events, cancel in ((("KEY_ESCAPE",), "1"), (("KEY_RETURN",), "0"), (("PAD_SOUTH",), "0"),
                               (("KEY_DOWN", "KEY_RETURN"), "1")):
            staging = self.run_player("wizard-staging", events)
            stage_frames = staging["frames"]
            assert isinstance(stage_frames, list)
            self.assertEqual(stage_frames[0]["extracting"], "1")
            self.assertEqual(stage_frames[-1]["extraction_cancel"], cancel, events)

    BUILD_ACTION = str(0x4001)
    BUILD_DETAILS = str(0x4004)

    JOB_KEEP = str(0x4002)
    JOB_CANCEL = str(0x4003)

    def test_cancel_job_asks_first(self) -> None:
        for download in (False, True):
            view = "ready" if download else "building"
            page = "prereq_progress" if download else "building_package"
            env = {"NK_UI_TEST_TOOLS": "progress"} if download else {}
            flag = "download_cancel" if download else "package_cancelled"
            button = str(0x4102) if download else self.BUILD_ACTION
            move = () if download else ("KEY_DOWN",)
            for back in (("KEY_ESCAPE",), ("KEY_BACKSPACE",), ("KEY_AC_BACK",),
                         ("MOUSE_X1_DOWN", "MOUSE_X1_UP"), ("PAD_EAST",)):
                with self.subTest(page=page, back=back):
                    run = self.run_player(view, (*back, "KEY_ESCAPE"), env_extra=env)
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    self.assertEqual(frames[1]["next_focus"], self.JOB_KEEP)
                    self.assertEqual(frames[-1]["next_focus"], frames[0]["next_focus"])
                    self.assertTrue(all(f["view"] == page and f[flag] == "0" for f in frames))
            with self.subTest(button=page):
                run = self.run_player(
                    view, (*move, "KEY_RETURN", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=100",
                           "KEY_RETURN", "WAIT_MS=100", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100"),
                    env_extra=env,
                )
                frames = run["frames"]
                assert isinstance(frames, list)
                trail = self.focus_trail(run)
                start = trail.index(button)
                self.assertEqual(trail[start:start + 5],
                                 [button, self.JOB_KEEP, button, self.JOB_KEEP, self.JOB_CANCEL])
                cancelled = next(i for i, frame in enumerate(frames) if frame[flag] == "1")
                self.assertEqual(frames[cancelled]["next_focus"], self.JOB_CANCEL)
                self.assertTrue(all(f["view"] == page for f in frames[:cancelled]))
                if not download:
                    self.assertTrue(all(f["package_building"] == "1" for f in frames[:cancelled]))
                self.assertEqual(frames[-1]["view"], "library")

    def test_cancel_job_ends_during_question(self) -> None:
        for view in ("building", "ready"):
            for result in ("FAIL_JOB_WITH_RETURN", "FINISH_JOB_WITH_RETURN"):
                with self.subTest(view=view, result=result):
                    run = self.run_player(
                        view, ("KEY_ESCAPE", "WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100",
                               result, "WAIT_MS=100"),
                        env_extra={"NK_UI_TEST_TOOLS": "progress"} if view == "ready" else {},
                    )
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    self.assertIn(self.JOB_CANCEL, self.focus_trail(run))
                    last = frames[-1]
                    self.assertNotIn(last["next_focus"], (self.JOB_KEEP, self.JOB_CANCEL))
                    self.assertTrue(all(f["package_cancelled"] == f["download_cancel"] == "0"
                                        for f in frames))
                    if result == "FAIL_JOB_WITH_RETURN":
                        self.assertEqual(last["view"], "error")
                        self.assertEqual(last["error"], "PACKAGE_BUILD_FAILED" if view == "building"
                                         else "PREREQUISITE_INSTALL_FAILED")
                    elif view == "building":
                        self.assertEqual(last["next_build_built"], "1")
                        self.assertEqual(last["next_focus"], self.BUILD_ACTION)
                    else:
                        # Install succeeded and resumed the original request, whose title left.
                        self.assertEqual(last["error"], "PREREQUISITE_TITLE_GONE")
                        self.assertEqual(last["view"], "error")

    def test_written_build_keeps_its_lines_one_press_away(self) -> None:
        # #5357: the build ends while its card is up and its check has not: the card's lines
        # are behind Show details, which a press opens and another closes. Back to library
        # keeps the default focus. The token presses Return too, so the build ends behind the
        # cancel question, whose own button takes that press.
        run = self.run_player("building", (
            "KEY_ESCAPE", "WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100",
            "FINISH_JOB_WITH_RETURN", "WAIT_MS=100", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100",
            "KEY_RETURN", "WAIT_MS=100", "KEY_LEFT", "KEY_RETURN"))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[0]["next_build_built"], frames[0]["next_build_details"]), ("0", "0"))
        trail = self.focus_trail(run)
        start = trail.index(self.BUILD_ACTION)
        self.assertEqual(trail[start:start + 3],
                         [self.BUILD_ACTION, self.BUILD_DETAILS, self.BUILD_ACTION])
        shown = [frame["next_build_details"] for frame in frames if frame["next_build_built"] == "1"]
        self.assertEqual([state for i, state in enumerate(shown) if i == 0 or shown[i - 1] != state],
                         ["0", "1", "0"], "shown by one press, hidden by the next")
        self.assertEqual({frame["next_build_checking"] for frame in frames
                          if frame["next_build_built"] == "1"}, {"1"})
        self.assertEqual(frames[-1]["view"], "library")
        self.assertEqual(frames[-1]["package_cancelled"], "0")

    def test_next_written_build_starts_with_its_lines_hidden(self) -> None:
        # #5357: lines shown for one build stay its own. A build for Android has no package
        # check, so its card, which Back to build opens, never says that one runs.
        finish = ("KEY_ESCAPE", "WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100",
                  "FINISH_JOB_WITH_RETURN", "WAIT_MS=100")
        for kind, checking in (("pc", "1"), ("android", "0")):
            with self.subTest(kind=kind):
                run = self.run_player("building", (
                    *finish, "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100",
                    f"CARD_BUILD={kind}", "WAIT_MS=100", *finish))
                frames = run["frames"]
                assert isinstance(frames, list)
                seen: list[tuple[str, str, str]] = []
                for frame in frames:
                    state = (frame["next_build_built"], frame["next_build_checking"],
                             frame["next_build_details"])
                    if not seen or seen[-1] != state:
                        seen.append(state)
                self.assertEqual(seen, [("0", "0", "0"), ("1", "1", "0"), ("1", "1", "1"),
                                        ("0", "0", "0"), ("1", checking, "0")])

    def test_cancel_job_back_before_download_or_after_build(self) -> None:
        for view in ("ready", "build-ready"):
            run = self.run_player(view, ("KEY_ESCAPE",),
                                  env_extra={"NK_UI_TEST_TOOLS": "consent"} if view == "ready" else {})
            frames = run["frames"]
            assert isinstance(frames, list)
            self.assertEqual(frames[0]["view"], "prereq_consent" if view == "ready" else "building_package")
            self.assertEqual(frames[1]["view"], "library")
            self.assertEqual(frames[1]["package_cancelled"], "0")

    def test_next_ui_build_screen_cancels_and_returns(self) -> None:
        # Launcher review B6: CANCEL BUILD is never the default focus, so a stray
        # Enter leaves the build running; a move reaches it.
        stray = self.run_player("building", ("KEY_RETURN",))
        frames = stray["frames"]
        assert isinstance(frames, list)
        self.assertNotEqual(frames[0]["next_focus"], self.BUILD_ACTION,
                            "CANCEL BUILD is not focused while the build runs")
        self.assertEqual(frames[1]["package_cancelled"], "0",
                         "a stray Enter does not cancel the build")
        # The build screen was drawn on that frame (-1 when it was not), and it
        # shows the build running.
        self.assertEqual(frames[0]["view"], "building_package")
        self.assertNotEqual(frames[0]["next_build_built"], "-1",
                            "the build screen was drawn")
        self.assertEqual(frames[0]["next_build_built"], "0",
                         "a running build is not shown as built")
        self.assertEqual(frames[1]["view"], "building_package")
        cancel = self.run_player("building", ("KEY_DOWN", "KEY_RETURN"))
        frames = cancel["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.BUILD_ACTION, self.focus_trail(cancel),
                      "a move from no focus reaches CANCEL BUILD")
        self.assertEqual(frames[-1]["package_cancelled"], "0")
        built = self.run_player("build-ready", ("KEY_RETURN",))
        frames = built["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "building_package")
        self.assertEqual(frames[0]["next_build_built"], "1",
                         "a written package reads as built")
        self.assertEqual(frames[1]["view"], "library", "BACK TO LIBRARY once the package is built")
        self.assertEqual(frames[1]["next_build_built"], "-1")
        self.assertEqual(frames[1]["package_cancelled"], "0")

    def test_next_ui_error_card_recovers_like_the_existing_card(self) -> None:
        # SOURCE_NOT_FOUND here is the --ui-test-view error fixture's pick-again card: its
        # recovery opens the picker; the codes below don't.
        fixture_card = self.run_player("error", ("KEY_RETURN",))
        frames = fixture_card["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["error"], "SOURCE_NOT_FOUND")
        self.assertEqual(frames[1]["picker"], "1")
        for code in ("PACKAGE_BUILD_FAILED", "RUNTIME_PACKAGE_NOT_READY", "PYTHON_NOT_FOUND"):
            with self.subTest(code=code):
                recovered = self.run_player("library", ("KEY_RETURN",), error_code=code)
                frames = recovered["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["view"], "error")
                self.assertEqual(frames[0]["error"], code)
                self.assertEqual(frames[1]["view"], "library")
                self.assertEqual(frames[1]["picker"], "0")

    def test_error_card_from_a_disc_card_focuses_its_own_recovery_button(self) -> None:
        """Audit F-bd40d562: Add to library on a full library turns the disc card into
        the LIBRARY_WRITE_FAILED error card. Its first frame focuses the error card's
        recovery button (0x4201), so the Enter pressed on that frame goes back to the
        library. Failing-before: the first error frame focused the disc card's primary
        button (0x4801), which the error card never draws, so that Enter was lost and
        the card stayed."""
        run = self.next_ui_run(
            "supported", ("WAIT_MS=300", "KEY_RETURN", "KEY_RETURN", "WAIT_MS=300"),
            library_titles=4096, timeout=240.0)
        frames = run["frames"]
        assert isinstance(frames, list)
        errors = [i for i, frame in enumerate(frames) if frame["view"] == "error"]
        self.assertTrue(errors, "Add to library on a full library opens the error card")
        self.assertEqual(frames[errors[0]]["error"], "LIBRARY_WRITE_FAILED")
        self.assertEqual(frames[-1]["view"], "library", "the second Enter recovers")
        self.assertEqual(frames[errors[-1] + 1]["next_focus"], str(0x4201),
                         "the recovery button took that Enter")

    def test_game_stop_cards_are_plain_with_restart_and_copy(self) -> None:
        """#1282: a game that ends on its own gets a plain card, not a raw code.

        Failing-before: "Child Process Terminated Early" and "Child Process Error
        Exit" were developer text, the stop card's badge fell back to the raw code
        for the two exit cards, and Back to library was the only action."""
        expected = {
            "RUNTIME_SEMANTIC_BOUNDARY": ("Game_stopped_early", "Game_stopped"),
            "RUNTIME_PREMATURE_EXIT": ("Game_couldn't_start", "Game_didn't_start"),
            "RUNTIME_ERROR_EXIT": ("Game_closed_unexpectedly", "Game_closed"),
        }
        for code, (title, badge) in expected.items():
            with self.subTest(code=code):
                run = self.run_player("library", ("WAIT_MS=50",), error_code=code)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["view"], "error")
                self.assertEqual(frames[0]["error"], code)
                self.assertEqual(frames[0]["error_title"], title)
                self.assertEqual(frames[0]["error_badge"], badge)
                self.assertNotIn("Child", frames[0]["error_title"])
                self.assertEqual(frames[0]["error_retry"], "Restart_game")

        # Copy details: the third button. The report names the problem, its code
        # and the raw boundary, and stays on this computer (clipboard only).
        copied = self.run_player(
            "library", ("WAIT_MS=50", "KEY_RIGHT", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100"),
            error_code="RUNTIME_SEMANTIC_BOUNDARY",
        )
        stdout = str(copied["stdout"])
        self.assert_next_ui_active(stdout)
        report = re.search(r"\[PLAYER_UI_TEST\] copied_details clipboard=(\d) report=(.*)", stdout)
        self.assertIsNotNone(report, stdout)
        assert report is not None
        self.assertEqual(report.group(1), "1", "the report did not reach the clipboard")
        for field in ("Nakagawa Recomp v", "Problem: Game stopped early",
                      "Code: RUNTIME_SEMANTIC_BOUNDARY",
                      "Reason: Stopped at unsupported-import-scenetadhocinit",
                      "tracked in issue 1139", "Last boot events:",
                      "BOOT_EVENT phase=stop reason=semantic-boundary"):
            self.assertIn(field, report.group(2))
        frames = copied["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["view"], "error", "Copy details keeps the card open")
        self.assertEqual(frames[-1]["error_copied"], "1")

    def test_report_this_game_opens_only_links_the_user_clicks(self) -> None:
        """Report this game, See existing reports and a known cause's issue.

        Each is a link the user's browser opens on a click; the regression build
        prints it instead of opening a browser, and the player makes no request.
        The link carries the disc ID and the named boundary, and no path or user
        name. Failing-before: the stop card had no second row of actions, so the
        presses below opened nothing."""
        user = "Synthetic Example"
        run = self.run_player(
            "library",
            ("WAIT_MS=50", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=50", "KEY_RIGHT", "KEY_RETURN",
             "WAIT_MS=50", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=100"),
            error_code="RUNTIME_SEMANTIC_BOUNDARY",
            env_extra={"USERNAME": user, "USER": user},
        )
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        urls = re.findall(r"\[PLAYER_UI_TEST\] open_url=(\S+)", stdout)
        frames = run["frames"]
        assert isinstance(frames, list)
        disc = frames[0]["selected_disc"]
        repo = "https://github.com/Jstar269/nakagawa-recomp"
        # An unsupported ad hoc import leads with its issue, #1139.
        self.assertEqual(len(urls), 3, stdout)
        self.assertEqual(urls[0], f"{repo}/issues/1139")
        report = urlsplit(urls[1])
        self.assertEqual(f"{report.scheme}://{report.netloc}{report.path}",
                         f"{repo}/discussions/new")
        query = parse_qs(report.query)
        self.assertEqual(query["category"], ["compatibility-reports"])
        self.assertTrue(query["title"][0].endswith(
            f"({disc}): stopped at unsupported-import-scenetadhocinit"), query["title"])
        body = query["body"][0]
        for line in (f"- Disc ID: {disc}\n", "- Nakagawa: v",
                     "- Problem: stopped at unsupported-import-scenetadhocinit\n",
                     "### What I did\n", "### What I saw\n"):
            self.assertIn(line, body)
        self.assertLessEqual(len(urls[1]), 2000)
        self.assertEqual(urls[2], f"{repo}/discussions/categories/compatibility-reports"
                                  f"?discussions_q={disc}")
        for url in urls:
            # The checkout's path, not its folder name: a checkout named after the
            # repository (as hosted CI's is) shares that name with every link here.
            for leak in ("Synthetic", "%5C", ".player-ui-test-", "localappdata", "profile",
                         ROOT.as_posix(), quote(ROOT.as_posix(), safe="")):
                self.assertNotIn(leak, url)
        self.assertEqual(frames[-1]["view"], "error", "the links keep the card open")

        # A crash with no known cause: Report this game is the first link.
        crash = self.run_player(
            "library", ("WAIT_MS=50", "KEY_DOWN", "KEY_RETURN", "WAIT_MS=100"),
            error_code="RUNTIME_ERROR_EXIT",
        )
        urls = re.findall(r"\[PLAYER_UI_TEST\] open_url=(\S+)", str(crash["stdout"]))
        self.assertEqual(len(urls), 1, crash["stdout"])
        title = parse_qs(urlsplit(urls[0]).query)["title"][0]
        self.assertTrue(title.endswith(": RUNTIME_ERROR_EXIT, exit code 3"), title)

    def test_restart_game_relaunches_the_stopped_game(self) -> None:
        """#1282: Restart game runs the same launch PLAY does for that game.

        The synthetic library game has no package, so the launch answers with
        its own Game not ready card: the restart reached the launch path.

        Restart game goes back to the library and starts the launch on the
        launch worker (#1298), so the script waits for that launch's card, not
        for a fixed time. NK_UI_TEST_SLOW_START_MS holds the launch for 600 ms,
        longer than any fixed wait the script could guess: the old WAIT_MS=100
        ended on the stopped game's card whenever a slow runner took longer
        than that to reach the package check."""
        # Right-arrow and Tab both move from the primary button to Restart game: the
        # directional move must not depend on how wide the button labels are.
        for move_key in ("KEY_RIGHT", "KEY_TAB"):
            with self.subTest(move_key=move_key):
                run = self.run_player(
                    "library", ("WAIT_MS=50", move_key, "KEY_RETURN", "WAIT_VIEW=error,10000"),
                    error_code="RUNTIME_ERROR_EXIT",
                    env_extra={"NK_UI_TEST_SLOW_START_MS": "600"},
                )
                # The player exits 4 when the launcher can't start, so a run that got here
                # drew the next UI; anything else is a failure, never a skip.
                self.assertIn("[PLAYER_UI_TEST] UI_NEXT_ACTIVE", str(run["stdout"]))
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[0]["error"], "RUNTIME_ERROR_EXIT")
                pending = [frame for frame in frames if frame["launch_pending"] == "1"]
                self.assertTrue(pending, "Restart game started a launch")
                self.assertEqual(pending[0]["view"], "library", "the restart left the stopped game's card")
                self.assertEqual(frames[-1]["view"], "error", run["stdout"])
                self.assertIn(frames[-1]["error"], ("RUNTIME_PACKAGE_NOT_READY",), run["stdout"])
                self.assertEqual(frames[-1]["launch_pending"], "0")
                self.assertNotEqual(frames[-1]["error_retry"], "Restart_game")

    # Enum values of PlayerUiPackageState (src/player/ui/player_ui_nk.h).
    PACKAGE_READY = "1"
    PACKAGE_STARTING = "5"
    PACKAGE_RUNNING = "6"

    # Open the ready title: its PLAY has focus (launcher review B6), so the next
    # Enter presses it.
    PLAY_READY_TITLE = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300")
    TITLE_PRIMARY = str(0x2002)

    def test_play_keeps_drawing_through_a_slow_start(self) -> None:
        """#1298: PLAY answers at once and the launcher keeps drawing while the game starts.

        NK_UI_TEST_SLOW_START_MS makes the launch take 1.5 s before its package
        check, standing in for a retail package whose check hashes several
        hundred MB. Failing-before: the launch ran on the UI thread, so the
        frames stopped for the whole start and PLAY showed nothing until it
        ended (about 20 s for the owner's Hot Shots Tennis package).

        The test checks that frames keep coming through the whole start, not how
        many come: a loaded runner draws fewer frames per second (#2155)."""
        slow_start_ms = 1500
        run = self.run_player(
            "ready", (*self.PLAY_READY_TITLE, "KEY_RETURN", "WAIT_MS=2500"),
            post_build_ready=True, wait_background=True,
            env_extra={"NK_UI_TEST_SLOW_START_MS": str(slow_start_ms)},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        before = [frame for frame in frames if frame["next_primary_label"] == "PLAY"]
        self.assertTrue(before, "the synthetic ready package offers PLAY")
        self.assertEqual(before[-1]["next_focus"], self.TITLE_PRIMARY,
                         "opening a title focuses PLAY, not the LIBRARY tab")
        pending = [frame for frame in frames if frame["launch_pending"] == "1"]
        self.assertGreater(len(pending), 1, run["stdout"])
        # The frame that took the press drew the title before the launch began;
        # every later one shows it starting.
        for frame in pending[1:]:
            # The label ends in an ellipsis, which the harness decodes with the
            # console code page, so compare the words only.
            self.assertTrue(frame["next_primary_label"].startswith("disabled:STARTING"),
                            frame["next_primary_label"])
            self.assertEqual(frame["next_package"], self.PACKAGE_STARTING)
        first = frames.index(pending[0])
        last = frames.index(pending[-1])
        ticks = [int(frame["ticks_ms"]) for frame in frames[first:last + 2]]
        start, end = ticks[0], ticks[-1]
        self.assertGreaterEqual(end - start, slow_start_ms - 100, "the start took its 1.5 s")
        # A launcher that stops drawing leaves one gap as long as the start; one
        # that keeps drawing, however slowly, leaves none longer than half of it.
        gaps = [later - earlier for earlier, later in zip(ticks, ticks[1:], strict=False)]
        self.assertLess(max(gaps), slow_start_ms // 2,
                        f"no frame for {max(gaps)} ms during the start; frame ticks {ticks}")
        # And it drew in every third of the start, not only at its two ends.
        pending_ticks = [int(frame["ticks_ms"]) for frame in pending]
        third = (end - start) / 3
        for part, name in enumerate(("first", "middle", "last")):
            low, high = start + part * third, start + (part + 1) * third
            self.assertTrue(any(low <= tick < high for tick in pending_ticks),
                            f"no frame drawn in the {name} third of the start; "
                            f"frame ticks {ticks}")
        # The synthetic package has no staged disc and no real program, so the
        # start ends with the launch's own card, as a synchronous launch did.
        outcome = frames[-1]
        self.assertEqual(outcome["launch_pending"], "0")
        self.assertIn(outcome["error"], ("RUNTIME_NOT_FOUND", "PROCESS_SPAWN_FAILED",
                                         "RUNTIME_PREMATURE_EXIT", "RUNTIME_ERROR_EXIT"),
                      run["stdout"])

    def test_title_opened_during_the_package_check_gets_play_focus_when_it_ends(self) -> None:
        """A title opened before its package check ends focuses PLAY once PLAY turns on.

        NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS stands in for a check that hashes a large
        package. Failing-before: PLAY was off on the first frame, so focus landed on
        OPEN SAVE FOLDER and stayed there when PLAY came on; Enter (or a pad's A) then
        opened the save folder instead of starting the game."""
        run = self.run_player(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=4000"),
            post_build_ready=True, wait_background=True,
            env_extra={"NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS": "1500"},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        labels = [frame["next_primary_label"] for frame in frames]
        self.assertTrue(any(label.startswith("disabled:") for label in labels),
                        f"PLAY was never off while the check ran: {sorted(set(labels))}")
        self.assertEqual(frames[-1]["next_primary_label"], "PLAY", run["stdout"])
        self.assertEqual(frames[-1]["next_focus"], self.TITLE_PRIMARY,
                         "PLAY has focus once the package check turns it on")

    def test_title_disables_play_while_another_package_rebuilds(self) -> None:
        """#4328: exercise the title adapter with Authentic ready while Ace builds."""
        run = self.run_player(
            "ready", ("WAIT_PACKAGE_STATUS=OK,10000", "KEY_RETURN",
                      "START_OTHER_PACKAGE_BUILD", "END_OTHER_PACKAGE_BUILD"),
            post_build_ready=True, wait_background=True,
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        building = [frame for frame in frames if frame["package_building"] == "1"]
        self.assertTrue(building, run["stdout"])
        for frame in building:
            self.assertEqual(frame["next_route"], "2")  # title
            self.assertEqual(frame["next_package"], self.PACKAGE_READY)
            self.assertTrue(frame["next_primary_label"].startswith("disabled:REBUILDING"),
                            frame["next_primary_label"])
            self.assertEqual(frame["next_primary"], "0")  # PLAYER_UI_PRIMARY_NONE
        after = frames[-1]
        self.assertEqual(after["package_building"], "0")
        self.assertEqual(after["next_route"], "2")
        self.assertEqual(after["next_primary_label"], "PLAY")
        self.assertEqual(after["next_primary"], "1")  # PLAYER_UI_PRIMARY_PLAY

    ROUTE_REBUILD = "7"
    OUTDATED_LABEL = "Built_by_an_older_Nakagawa._Rebuild_for_the_latest_fixes."
    # The scan hashes this checkout's source tree: well under a second here, a few on a
    # loaded hosted runner. The limit only ends a scan that never finishes.
    OUTDATED_SCAN_LIMIT_MS = 60000

    def test_package_built_by_an_older_nakagawa_suggests_a_rebuild_and_still_plays(self) -> None:
        """Owner decision 2026-10-29: a v0.0.1-built package is outdated, not refused.

        The fixture has v0.0.1's package format and ABI epochs (they did not
        change) and records v0.0.1's runtime source digest. The player says so
        once at start (Later here), keeps a library line, labels the title, and
        a PLAY asks once before launching (Play anyway here). Failing-before:
        nothing read the package's build identity, so the package was simply
        ready, with no prompt, label or reminder.

        The script waits for the scan's result, not for a time: the scan hashes the
        source tree on a worker, and a fixed 2.5 s ran out before it on a slow hosted
        runner, so Escape closed the library instead of the prompt (#3735)."""
        run = self.run_player(
            "ready",
            (f"WAIT_OUTDATED_SCAN={self.OUTDATED_SCAN_LIMIT_MS}",
             "KEY_ESCAPE", "WAIT_MS=300",            # the prompt: Later
             "KEY_RETURN", "WAIT_MS=400",            # open the title
             "KEY_RETURN", "WAIT_MS=300",            # PLAY: the reminder
             "KEY_ESCAPE", "WAIT_MS=2000"),          # Play anyway
            post_build_ready=True, wait_background=True,
            package_built_by="v0.0.1",
            # This flow needs tools/nk_cli.py (CLI_INSTALL_ROOT).
            env_extra=self.CLI_INSTALL_ROOT,
        )
        self.assert_next_ui_active(str(run["stdout"]))
        self.assertIn("wait_outdated_scan result=PASS outdated=1 prompt=1", str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        prompted = [frame for frame in frames if frame.get("rebuild_prompt", "0") == "1"]
        self.assertTrue(prompted, run["stdout"])
        self.assertEqual(prompted[0].get("outdated", "0"), "1")
        self.assertEqual(prompted[-1]["next_route"], self.ROUTE_REBUILD)
        self.assertEqual(prompted[0].get("prompt_version", "none"), "none")
        after = frames[frames.index(prompted[-1]) + 1:]
        self.assertTrue(after and all(frame.get("rebuild_prompt", "0") == "0" for frame in after),
                        "Later closes the prompt for good")
        self.assertTrue(all(frame.get("prompt_version", "none") != "none" for frame in after),
                        "the answer is kept in settings for this version")
        self.assertIn("1", [frame.get("rebuild_banner", "0") for frame in after],
                      "the library line stays")
        titled = [frame for frame in after
                  if frame["next_route"] == "2" and frame["next_primary_label"] == "PLAY"]
        self.assertTrue(titled, run["stdout"])
        self.assertEqual(titled[0]["next_detail"], self.OUTDATED_LABEL)
        self.assertEqual(titled[0]["next_package"], self.PACKAGE_READY)
        self.assertIn("next_ui_library_status index=0 status=Older build", str(run["stdout"]))
        reminded = [frame for frame in after if frame.get("rebuild_reminder", "0") == "1"]
        self.assertTrue(reminded, "PLAY on an outdated game asks first")
        self.assertEqual(reminded[-1]["next_route"], self.ROUTE_REBUILD)
        launched = frames[frames.index(reminded[-1]) + 1:]
        self.assertIn("1", [frame["launch_pending"] for frame in launched], run["stdout"])
        self.assertTrue(all(frame.get("rebuild_queue", "0") == "0" for frame in frames),
                        "nothing was queued: Later and Play anyway rebuild nothing")
        # The synthetic package has no real program: the launch ends on the
        # launch's own card, as for any ready package (see the slow-start test).
        self.assertIn(frames[-1]["error"], ("RUNTIME_NOT_FOUND", "PROCESS_SPAWN_FAILED",
                                            "RUNTIME_PREMATURE_EXIT", "RUNTIME_ERROR_EXIT"),
                      run["stdout"])

    @staticmethod
    def queue_texts(run: dict[str, object]) -> list[tuple[str, str, str]]:
        """(count, paused, text) each time the build queue screen drew new text."""
        return re.findall(r"^\[PLAYER_UI_TEST\] queue_text count=(\d+) paused=(\d) text=(.*)$",
                          str(run["stdout"]), re.M)

    def test_next_ui_queue_names_a_cancelled_tools_question_only_for_its_first_game(self) -> None:
        """#4733: a build queue paused because its first game's build tools question was
        cancelled says so, and that Resume asks again for that game. Moved Later, that game is
        no longer first, and Resume goes on with the next: the line goes. So it does once the
        queue is emptied. The screens test draws the line from a model it builds by hand; this
        one reads what the player's own queue screen drew."""
        cancelled = catalog_text("BUILD_QUEUE_TOOLS_CANCELLED")
        start_failed = catalog_text("BUILD_QUEUE_START_FAILED")

        def click(control: int) -> tuple[str, ...]:
            return (f"MOUSE_ON={control}", "WAIT_MS=60", "MOUSE_DOWN", "WAIT_MS=60", "MOUSE_UP",
                    "WAIT_MS=400", "WAIT_LAID_OUT=5000")

        # The library's Queue, then on the queue screen the first row's Later or Remove
        # (PLAYER_UI_ID_LIBRARY_QUEUE, PLAYER_UI_ID_QUEUE_DOWN_BASE, PLAYER_UI_ID_QUEUE_REMOVE_BASE).
        open_queue = ("WAIT_LAID_OUT=5000",) + click(0x4A01)
        env = {"NK_UI_TEST_QUEUE_TOOLS_CANCELLED": "1"}
        reordered = self.next_ui_run("library", open_queue + click(0x4A20), library_titles=2,
                                     env_extra=env)
        emptied = self.next_ui_run("library", open_queue + click(0x4A30) + click(0x4A30),
                                   library_titles=2, env_extra=env)
        for name, run in (("reordered", reordered), ("emptied", emptied)):
            with self.subTest(name):
                self.assertIn("queue_tools_cancelled first=SCAL00000 second=SCAL00001",
                              str(run["stdout"]))
                texts = self.queue_texts(run)
                self.assertTrue(texts, run["stdout"])
                count, paused, text = texts[0]
                self.assertEqual((count, paused), ("2", "1"),
                                 "the queue's step paused it: the first game's build never ran")
                self.assertIn(cancelled, text)
                self.assertNotIn(start_failed, text)
        count, paused, text = self.queue_texts(reordered)[-1]
        self.assertEqual((count, paused), ("2", "1"))
        self.assertNotIn(cancelled, text, "the cancelled game is no longer first")
        self.assertIn(start_failed, text)
        count, _, text = self.queue_texts(emptied)[-1]
        self.assertEqual(count, "0")
        self.assertNotIn(cancelled, text, "an emptied queue promises no retry")

    def test_package_built_by_this_nakagawa_is_not_outdated(self) -> None:
        """The player's own build identity matches what package_cache.py records.

        The package records this checkout's identity, computed in Python
        (source_tree_digest and the tool hashes); the player computes its own
        in C from the same tree. Any disagreement would call every package
        outdated: here nothing is, no prompt shows, and PLAY launches at once.
        The title opens only once the scan's result is in, so "nothing is outdated" is
        the scan's answer, not a scan still running (#3735). The scan needs the source
        tree, found through tools/nk_cli.py: without CLI_INSTALL_ROOT it found none and
        judged no package, so a player whose identity disagreed passed here too."""
        run = self.run_player(
            "ready",
            (f"WAIT_OUTDATED_SCAN={self.OUTDATED_SCAN_LIMIT_MS}",
             "KEY_RETURN", "WAIT_MS=400", "KEY_RETURN", "WAIT_MS=1500"),
            post_build_ready=True, wait_background=True,
            package_built_by="current",
            env_extra=self.CLI_INSTALL_ROOT,
        )
        self.assert_next_ui_active(str(run["stdout"]))
        self.assertIn("wait_outdated_scan result=PASS outdated=0 prompt=0", str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        scanned = [frame for frame in frames if frame.get("outdated_scanned", "0") == "1"]
        self.assertTrue(scanned, run["stdout"])
        self.assertTrue(all(frame.get("outdated", "0") == "0" for frame in frames), run["stdout"])
        self.assertTrue(all(frame.get("rebuild_prompt", "0") == "0" and
                            frame.get("rebuild_reminder", "0") == "0" for frame in frames))
        self.assertIn("1", [frame["launch_pending"] for frame in frames], run["stdout"])

    def title_frame_with_a_game_running(self, running: str) -> dict[str, str]:
        """The open title's last frame while NK_UI_TEST_GAME_RUNNING=`running`.

        A running game makes quitting ask first, so the script closes twice
        with the confirmation unavailable (as the close-confirmation test does)."""
        run = self.run_player(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "CLOSE", "CLOSE"),
            post_build_ready=True, wait_background=True,
            env_extra={"NK_UI_TEST_GAME_RUNNING": running,
                       "NK_UI_TEST_MESSAGEBOX_FAIL": "1"},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        titled = [frame for frame in frames if frame["next_package"] != "-1"]
        self.assertTrue(titled, run["stdout"])
        return titled[-1]

    # The "library" view's tiles at 1280x720: TEST00005, then TEST00006.
    FIRST_TILE = "MOUSE_MOVE=175,260"
    SECOND_TILE = "MOUSE_MOVE=485,260"

    def opened_titles(self, frames: list[dict[str, str]]) -> list[str]:
        """The disc of each title page the run opened, in order."""
        opened: list[str] = []
        previous = None
        for frame in frames:
            route = frame["next_route"]
            if route == "2" and previous != "2":
                opened.append(frame["selected_disc"])
            elif route == "2" and opened and frame["selected_disc"] != opened[-1]:
                opened.append(frame["selected_disc"])
            previous = route
        return opened

    def test_clicking_a_tile_opens_that_tile(self) -> None:
        """#1301: a click opens the tile under the pointer, not the focused one.

        Failing-before: every frame without an action handed the launcher a
        NONE action whose title_index was 0, and the launcher selected that
        index, so each title page it opened showed the first game."""
        run = self.run_player(
            "library",
            ("WAIT_MS=300", self.SECOND_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300"),
            wait_background=True,
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["selected_disc"], "TEST00005", "focus starts on tile 1")
        self.assertEqual(self.opened_titles(frames), ["TEST00006"], run["stdout"])
        self.assertEqual(frames[-1]["next_route"], "2")
        self.assertEqual(frames[-1]["selected_disc"], "TEST00006")

    def test_clicking_a_tile_after_a_build_opens_that_tile(self) -> None:
        """#1301: after a build, with the built title focused, a click opens the clicked tile."""
        run = self.run_player(
            "library",
            ("WAIT_MS=300", "START_SYNTHETIC_BUILD=2", "WAIT_MS=2200",
             # Back in the library, focus the built title, as the owner had it.
             "KEY_RIGHT", "WAIT_MS=200",
             self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300",
             "KEY_ESCAPE", "WAIT_MS=300",
             self.SECOND_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300"),
            wait_background=True, post_build_ready=True,
        )
        self.assert_next_ui_active(str(run["stdout"]))
        self.assertIn("synthetic_build result=PASS index=1 disc=TEST00006", str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        focused_built = [frame for frame in frames
                         if frame["view"] == "ready_library" and frame["next_route"] == "1"
                         and frame["selected_disc"] == "TEST00006"]
        self.assertTrue(focused_built, "the built title had focus before the click")
        self.assertEqual(self.opened_titles(frames), ["TEST00005", "TEST00006"], run["stdout"])

    # Control IDs from src/player/ui/player_ui_nk.h, as the frame records print them.
    TITLE_REMOVE = str(0x2004)
    REMOVE_CANCEL = str(0x4401)
    REMOVE_CONFIRM = str(0x4402)
    ROUTE_REMOVE = "4"

    def library_item(self, index: int) -> str:
        return str(0x10000 + index)

    LIBRARY_ADD = str(0x1002)

    # Remove from library is the title page's lowest control, beside Report a
    # problem: Down presses reach that row whichever action-row buttons are
    # enabled. Down lands on whichever of the two lies nearest the button above
    # (the ENHANCEMENTS card's Play mode label is wide enough to lead to either),
    # so Left settles on Report a problem and Right ends on Remove.
    DOWN_TO_REMOVE = (("KEY_DOWN", "WAIT_MS=80") * 6 +
                      ("KEY_LEFT", "WAIT_MS=80", "KEY_RIGHT", "WAIT_MS=80"))

    def remove_run(self, events: tuple[str, ...],
                   runtime_root_arg: str | None = None) -> list[dict[str, str]]:
        run = self.run_player("library", events, wait_background=True,
                              runtime_root_arg=runtime_root_arg)
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        return frames

    def test_remove_from_library_asks_then_focuses_the_next_tile(self) -> None:
        """#1304: Remove from library asks first, Cancel keeps the game, and Remove
        returns to the library with the next tile focused."""
        open_first = ("WAIT_MS=300", self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
        frames = self.remove_run((*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                                  "KEY_ESCAPE", "WAIT_MS=200"))
        dialog = [frame for frame in frames if frame["next_route"] == self.ROUTE_REMOVE]
        self.assertGreater(len(dialog), 1, "Remove from library opens the dialog")
        # The title frame that took the press pushed the route; the dialog
        # draws from the next frame on, with Cancel focused.
        self.assertEqual(dialog[1]["next_focus"], self.REMOVE_CANCEL, "Cancel has the first focus")
        self.assertEqual(frames[-1]["next_route"], "2", "Back closes the dialog onto the title page")
        self.assertEqual(frames[-1]["next_focus"], self.TITLE_REMOVE)
        self.assertEqual(frames[-1]["games"], frames[0]["games"], "Cancel removes nothing")

        frames = self.remove_run((*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                                  "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=400"))
        confirm = [frame for frame in frames if frame["next_focus"] == self.REMOVE_CONFIRM]
        self.assertTrue(confirm, "the dialog's Remove button takes focus")
        last = frames[-1]
        self.assertEqual(int(last["games"]), int(frames[0]["games"]) - 1, "the title left")
        self.assertEqual(last["next_route"], "1", "Remove returns to the library")
        self.assertEqual(last["next_at_root"], "1")
        # TEST00005 was the first tile, so TEST00006 now holds its place.
        self.assertEqual(last["next_focus"], self.library_item(0))
        self.assertEqual(last["selected_disc"], "TEST00006")

    def test_remove_confirmed_on_a_frame_that_cannot_be_drawn_still_removes(self) -> None:
        """Audit F-47574cfb: the frame that confirms Remove from library closes the
        dialog before it ends. When that frame cannot be drawn (the test build stands in
        for an nk_ui failure on it), the removal still runs. Failing-before: the caller
        applied the frame's action only when it was drawn, so the dialog closed and the
        title stayed."""
        open_first = ("WAIT_MS=300", self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
        run = self.run_player(
            "library", (*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                        "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=400"),
            wait_background=True,
            env_extra={"NK_UI_TEST_FAIL_REMOVE_CONFIRM_FRAME": "1"})
        self.assert_next_ui_active(str(run["stdout"]))
        self.assertIn("[PLAYER_UI_TEST] UI_FRAME_NOT_DRAWN", str(run["stdout"]),
                      "the confirming frame was not drawn")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.REMOVE_CONFIRM, [frame["next_focus"] for frame in frames])
        self.assertEqual(frames[-1]["next_route"], "1", "the dialog closed onto the library")
        self.assertEqual(int(frames[-1]["games"]), int(frames[0]["games"]) - 1,
                         "the title left although its frame was not drawn")

    def test_remove_confirmed_during_a_failed_expose_redraw_still_removes(self) -> None:
        """The expose redraw consumes the confirmation before the normal frame draws."""
        open_first = ("WAIT_MS=300", self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
        run = self.run_player(
            "library", (*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                        "KEY_RIGHT", "WAIT_MS=100", "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=400"),
            wait_background=True,
            env_extra={"NK_UI_TEST_FAIL_REMOVE_CONFIRM_FRAME": "1"})
        stdout = str(run["stdout"])
        self.assert_next_ui_active(stdout)
        self.assertRegex(stdout, r"modal_expose window_id=\d+ launcher_id=\d+\n"
                                 r"\[PLAYER_UI_TEST\] UI_FRAME_NOT_DRAWN\n"
                                 r"\[PLAYER_UI_TEST\] modal_expose presents_before=(\d+)"
                                 r" presents_after=\1\n")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.REMOVE_CONFIRM, [frame["next_focus"] for frame in frames])
        self.assertEqual(frames[-1]["next_route"], "1", "the dialog closed onto the library")
        self.assertEqual(int(frames[-1]["games"]), int(frames[0]["games"]) - 1,
                         "the title left although the expose redraw failed")

    @staticmethod
    def library_order(run: dict[str, object]) -> list[str]:
        """The disc IDs the player's list held at its last frame (NK_UI_TEST_LIST_AFTER_EXPOSE)."""
        lines = [line for line in str(run["stdout"]).splitlines()
                 if line.startswith("[PLAYER_UI_TEST] library_order discs=")]
        assert lines, run["stdout"]
        return lines[-1].split("discs=", 1)[1].split(",")

    def test_game_page_follows_its_image_when_the_library_changes(self) -> None:
        """#4811: move focus on the open page during the expose redraw, so there is
        no held action to restore the selection when the list changes."""
        first, second, third = ("SCAL00000", "SCAL00001", "SCAL00002")
        for change, tile, order in (
            ("insert", self.SECOND_TILE, ["Inserted1", first, second, third]),
            ("remove", self.SECOND_TILE, [second, third]),
            ("reorder", self.SECOND_TILE, [second, first, third]),
            ("remove", self.FIRST_TILE, [second, third]),
        ):
            with self.subTest(change=change, tile=tile):
                gone = tile == self.FIRST_TILE
                run = self.next_ui_run(
                    "library",
                    ("WAIT_MS=300", tile, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300",
                     "MODAL_EXPOSE_AFTER_RIGHT", "WAIT_MS=400"),
                    library_titles=3, wait_background=True,
                    env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": change})
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(self.library_order(run), order)
                self.assertEqual(frames[-1]["next_route"], "1" if gone else "2")
                if gone:
                    self.assertEqual(frames[-1]["next_at_root"], "1")
                self.assertEqual(self.opened_titles(frames), [first if gone else second])
                if not gone:
                    self.assertEqual(frames[-1]["selected"], str(order.index(second)))

    def test_game_page_follows_its_game_into_remove_after_reorder(self) -> None:
        """#4811: open and confirm Remove on ordinary frames after the swap."""
        run = self.next_ui_run(
            "library", (*self.OPEN_FIRST, "MODAL_EXPOSE_AFTER_RIGHT", "WAIT_MS=200",
                        *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                        "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=400"),
            wait_background=True, env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": "reorder"})
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn(self.REMOVE_CONFIRM, [frame["next_focus"] for frame in frames])
        self.assertEqual(self.library_order(run), ["TEST00006"])
        self.assertEqual(frames[-1]["next_at_root"], "1")

    def test_game_page_follows_no_other_image_into_remove(self) -> None:
        """#4811: Remove opens in the expose redraw. The image leaves, and another
        image of the same disc takes its position. Both dialog and page must close."""
        run = self.next_ui_run(
            "library", (*self.OPEN_FIRST, *self.DOWN_TO_REMOVE,
                        "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=400"),
            library_titles=2, library_first_disc_id="SCAL00001", wait_background=True,
            env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": "remove"})
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["games"], "2")
        self.assertEqual(self.opened_titles(frames), ["SCAL00001"])
        self.assertEqual(self.library_order(run), ["SCAL00001"])
        self.assertEqual(frames[-1]["next_route"], "1")
        self.assertEqual(frames[-1]["next_at_root"], "1")

    def test_a_held_remove_names_its_game_not_its_position(self) -> None:
        """#4555: the expose redraw confirms Remove from library, and the library changes
        before the ordinary frame applies it. The removal reaches the game the dialog named,
        wherever it now is, and does nothing (and says so) when that game is gone.
        Failing-before: the action carried the game's position, so it removed whichever game
        then held it."""
        open_first = ("WAIT_MS=300", self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
        events = (*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                  "KEY_RIGHT", "WAIT_MS=100", "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=400")
        runs = {}
        for change in ("unchanged", "insert", "reorder", "remove"):
            runs[change] = self.next_ui_run(
                "library", events, wait_background=True,
                env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": change})
        base = self.library_order(runs["unchanged"])
        # The dialog was opened on the first game, TEST00005, whose place the others took.
        self.assertEqual(base[0], "TEST00006", runs["unchanged"]["stdout"])
        initial = ["TEST00005", *base]
        expected = {
            "insert": ["Inserted1", *initial[1:]],
            "reorder": [initial[1], *initial[2:]],
            "remove": initial[1:],
        }
        for change, order in expected.items():
            with self.subTest(change=change):
                run = runs[change]
                self.assertIn("modal_expose presents_before=", str(run["stdout"]))
                self.assertEqual(self.library_order(run), order, run["stdout"])
        self.assertNotIn("held_action_dropped", str(runs["unchanged"]["stdout"]))
        self.assertIn("held_action_dropped disc=TEST00005", str(runs["remove"]["stdout"]),
                      "a held action whose game is gone says it was dropped")
        self.assert_held_drop_logged(runs["remove"], "TEST00005")

    def test_a_held_remove_with_saves_takes_only_that_games_saves(self) -> None:
        """#4555: with the saves box ticked, the held removal deletes the saves of the game the
        dialog named, never those of the game now at its position, and none when that game is
        gone. Failing-before: the other game's saves went."""
        first, second = (f"TEST0000{n}/PSP/SAVEDATA/TEST0000{n}_SLOT/PARAM.SFO" for n in (5, 6))
        saves = {first: b"first", second: b"second"}
        tick_saves = ("KEY_UP", "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=120",
                      "KEY_DOWN", "WAIT_MS=100", "KEY_LEFT", "WAIT_MS=100")
        for change, ticked in (("unchanged", True), ("insert", True), ("reorder", True),
                               ("remove", True), ("reorder", False)):
            with self.subTest(change=change, ticked=ticked):
                run = self.next_ui_run(
                    "library",
                    (*self.OPEN_FIRST, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200",
                     *(tick_saves if ticked else ()), "KEY_RIGHT", "WAIT_MS=100",
                     "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=400"),
                    wait_background=True, dedicated_data_root=True, save_fixture=saves,
                    env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": change})
                kept = {name: data for name, data in run["save_fixture"].items() if name in saves}
                gone = change == "remove"
                self.assertEqual(kept, saves if gone or not ticked else {second: saves[second]})
                self.assertEqual(self.library_order(run),
                                 ["Inserted1", "TEST00006"] if change == "insert" else ["TEST00006"])
                self.assertEqual("held_action_dropped disc=TEST00005" in str(run["stdout"]), gone)

    def test_a_held_report_link_names_the_game_it_was_drawn_for(self) -> None:
        """#4555: the title page's Report a problem, pressed through the expose redraw, reports
        its own game when the library changes before the ordinary frame applies it, and opens
        nothing (and says so) when that game is gone. Failing-before: it reported the game
        then at the position the page was drawn for."""
        events = (*self.OPEN_FIRST, *("KEY_DOWN", "WAIT_MS=80") * 6, "KEY_LEFT", "WAIT_MS=80",
                  "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=400")
        for change in ("unchanged", "insert", "reorder", "remove"):
            with self.subTest(change=change):
                run = self.next_ui_run(
                    "library", events, wait_background=True,
                    env_extra={"NK_UI_TEST_LIST_AFTER_EXPOSE": change})
                stdout = str(run["stdout"])
                reported = re.findall(r"\[PLAYER_UI_TEST\] open_url=(\S+)", stdout)
                if change == "remove":
                    self.assertEqual(reported, [], stdout)
                    self.assertIn("held_action_dropped disc=TEST00005", stdout)
                    self.assert_held_drop_logged(run, "TEST00005")
                else:
                    self.assertEqual(len(reported), 1, stdout)
                    title = parse_qs(urlsplit(reported[0]).query)["title"][0]
                    self.assertIn("(TEST00005)", title)
                    self.assertNotIn("held_action_dropped", stdout)

    def test_remove_from_library_names_a_plan_it_cannot_make(self) -> None:
        """Audit F-b2900997: when the removal plan cannot be made (here a runtime root so
        long that its packages folder does not fit a path), Remove from library opens a named
        error card instead of doing nothing. Failing-before: no dialog, no card, no log."""
        long_root = str(ROOT / ("r" * 40) / ("x" * 400))
        long_root += "y" * max(0, 500 - len(long_root))
        open_first = ("WAIT_MS=300", self.FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
        frames = self.remove_run((*open_first, *self.DOWN_TO_REMOVE, "KEY_RETURN", "WAIT_MS=200"),
                                 runtime_root_arg=long_root)
        self.assertIn(self.TITLE_REMOVE, [frame["next_focus"] for frame in frames],
                      "Remove from library has focus")
        self.assertNotIn(self.ROUTE_REMOVE, [frame["next_route"] for frame in frames],
                         "no removal dialog opens without a plan")
        self.assertEqual((frames[-1]["view"], frames[-1]["error"]),
                         ("error", "REMOVE_PLAN_FAILED"), "the press opens a named error card")
        self.assertEqual(frames[-1]["games"], frames[0]["games"], "nothing is removed")

    def test_removing_the_last_tile_focuses_the_add_card(self) -> None:
        """#1304: with no tile after the removed one, focus goes to the add card."""
        frames = self.remove_run(("WAIT_MS=300", self.SECOND_TILE, "MOUSE_DOWN", "MOUSE_UP",
                                  "WAIT_MS=300", *self.DOWN_TO_REMOVE, "KEY_RETURN",
                                  "WAIT_MS=200", "KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN",
                                  "WAIT_MS=400"))
        last = frames[-1]
        self.assertEqual(int(last["games"]), int(frames[0]["games"]) - 1, "the title left")
        self.assertEqual(last["next_route"], "1")
        self.assertEqual(last["next_focus"], self.LIBRARY_ADD)
        self.assertEqual(last["selected_disc"], "TEST00005")

    # Build for Android (#3956, player_ui_nk.h), as the frame records print them.
    TITLE_ANDROID = str(0x2024)
    ANDROID_CHOOSE = str(0x4481)
    ANDROID_BUILD = str(0x4482)
    ROUTE_ANDROID = "13"

    def test_build_for_android_opens_its_dialog_and_takes_the_apk_picked(self) -> None:
        """#3956: Build for Android on a game's page opens its dialog with Choose APK
        focused; the APK picked moves the focus to Build; Back returns to the button.
        Nothing is built: the press on Build is never made."""
        apk = str(ROOT / "build" / "synthetic-nakagawa.apk")
        # One game the user added (SCAL00000): the samples offer no Build for Android. Its
        # page opens on Saves; Down passes Fonts and Play mode to Build for Android, beside Add to
        # Steam in the row under the cards.
        to_android = ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=300",
                      *self.DOWN_PAST_FONTS, "KEY_DOWN", "WAIT_MS=80")
        run = self.run_player(
            "library", (*to_android, "KEY_RETURN", "WAIT_MS=200", f"PICK_FILE={apk}",
                        "KEY_RETURN", "WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=200"),
            wait_background=True, library_titles=1, timeout=120.0)
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        focus = [(frame["next_route"], frame["next_focus"]) for frame in frames]
        self.assertIn(("2", self.TITLE_ANDROID), focus, "the title page offers Build for Android")
        dialog = [frame for frame in frames if frame["next_route"] == self.ROUTE_ANDROID]
        self.assertGreater(len(dialog), 1, f"Build for Android opens its dialog: {focus}")
        self.assertEqual(dialog[1]["next_focus"], self.ANDROID_CHOOSE,
                         "with no APK, Choose APK has the first focus")
        self.assertIn("pick_file answered", str(run["stdout"]), "Choose APK asked for the picker")
        self.assertEqual(dialog[-1]["next_focus"], self.ANDROID_BUILD,
                         "the APK picked moves the focus to Build")
        self.assertEqual((frames[-1]["next_route"], frames[-1]["next_focus"]),
                         ("2", self.TITLE_ANDROID), "Back returns to the button")
        self.assertEqual(frames[-1]["view"], frames[0]["view"], "nothing was built")

    ANDROID_BUILD = str(0x4482)
    ANDROID_BACK = str(0x4483)
    ANDROID_OPEN_FOLDER = str(0x4485)

    def test_back_to_build_opens_the_android_dialog_of_a_build_for_android(self) -> None:
        """#5427: Back to build on the "Build already running" card opens the Build for Android
        dialog of the game that builds, on Back and never on Stop build, or on what comes next
        when the build ended meanwhile; Back leaves it for that game's page. With the game gone it
        goes to the library, and a PC build has its card.
        Failing before: the PC build's card opened for Android's build."""
        def run(kind: str) -> list[dict[str, str]]:
            result = self.run_player(
                "library", ("WAIT_MS=1000", f"BUILD_RUNNING_CARD={kind}", "WAIT_LAID_OUT=5000",
                            "KEY_RETURN", "WAIT_MS=300", "WAIT_LAID_OUT=5000",
                            "KEY_ESCAPE", "WAIT_MS=300", "WAIT_LAID_OUT=5000"),
                wait_background=True, library_titles=2, timeout=120.0)
            self.assert_next_ui_active(str(result["stdout"]))
            frames = result["frames"]
            assert isinstance(frames, list)
            self.assertIn("error", [frame["view"] for frame in frames], "the card opened")
            return frames

        with self.subTest("a build for Android"):
            frames = run("android")
            self.assertNotIn("building_package", [frame["view"] for frame in frames])
            dialog = [frame for frame in frames if frame["next_route"] == self.ROUTE_ANDROID]
            self.assertTrue(dialog, "Back to build opens the dialog")
            self.assertEqual(dialog[-1]["next_focus"], self.ANDROID_BACK)
            self.assertEqual(dialog[-1]["selected"], "0", "the game that builds, not the one chosen")
            self.assertEqual((frames[-1]["next_route"], frames[-1]["next_focus"]),
                             ("2", self.TITLE_ANDROID), "Back returns to that game's page")
        for ended, focus in (("done", self.ANDROID_OPEN_FOLDER), ("failed", self.ANDROID_BUILD),
                             ("cancelled", self.ANDROID_BUILD)):
            with self.subTest("a build for Android that ended while the card was up", ended=ended):
                frames = run(f"android-{ended}")
                self.assertNotIn("building_package", [frame["view"] for frame in frames])
                dialog = [frame for frame in frames if frame["next_route"] == self.ROUTE_ANDROID]
                self.assertTrue(dialog, "Back to build opens the dialog")
                self.assertEqual((dialog[-1]["selected"], dialog[-1]["next_focus"]), ("0", focus))
        with self.subTest("its game left the library"):
            frames = run("android-gone")
            self.assertNotIn("building_package", [frame["view"] for frame in frames])
            self.assertNotIn(self.ROUTE_ANDROID, [frame["next_route"] for frame in frames])
            self.assertEqual(self.screens({"frames": frames})[-2:],
                             [self.LIBRARY_VIEW, self.LEAVE_VIEW],
                             "the library itself: the next Back asks to leave (#5343)")
        with self.subTest("a build for this PC"):
            frames = run("pc")
            self.assertIn("building_package", [frame["view"] for frame in frames])
            self.assertNotIn(self.ROUTE_ANDROID, [frame["next_route"] for frame in frames])

    def test_a_view_that_opens_first_drops_the_android_dialog_request(self) -> None:
        """#5427: a view that opens between Back to build and the next frame takes the place of
        the Build for Android dialog. Here S opens Settings, and leaving it shows the library
        with no dialog over it.
        Failing before: the dialog opened once the player was back on the library."""
        result = self.run_player(
            "library", ("WAIT_MS=1000", "BUILD_RUNNING_CARD=android", "WAIT_LAID_OUT=5000",
                        "KEY_RETURN", "KEY_S", "WAIT_MS=300", "WAIT_LAID_OUT=5000",
                        "KEY_ESCAPE", "WAIT_MS=300", "WAIT_LAID_OUT=5000"),
            wait_background=True, library_titles=2, timeout=120.0)
        self.assert_next_ui_active(str(result["stdout"]))
        frames = result["frames"]
        assert isinstance(frames, list)
        self.assertIn("settings", [frame["view"] for frame in frames])
        self.assertEqual(frames[-1]["view"], "library")
        self.assertNotIn(self.ROUTE_ANDROID, [frame["next_route"] for frame in frames])

    def test_a_build_that_starts_first_leaves_the_android_dialog_its_game(self) -> None:
        """#5427: the build for Android has ended and another game's build for this PC starts, as
        the queue's next one does, between Back to build and the next frame. The dialog is still
        the one of the game that was built for Android.
        Failing before: the dialog of the game whose build had just started opened."""
        result = self.run_player(
            "library", ("WAIT_MS=1000", "BUILD_RUNNING_CARD=android-done", "WAIT_LAID_OUT=5000",
                        "KEY_RETURN", "START_OTHER_PACKAGE_BUILD", "WAIT_MS=300",
                        "WAIT_LAID_OUT=5000"),
            wait_background=True, library_titles=2, timeout=120.0)
        self.assert_next_ui_active(str(result["stdout"]))
        frames = result["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[-1]["next_route"], frames[-1]["selected"], frames[-1]["next_focus"]),
                         (self.ROUTE_ANDROID, "0", self.ANDROID_OPEN_FOLDER))

    TITLE_ANDROID_FILE = str(0x2025)

    def test_android_title_page_offers_choose_exported_file(self) -> None:
        """#4212: on an Android host a game with no package offers Choose exported file; the button
        takes the focus and opens the picker, and the file picked goes to the job, which here (a PC
        has no package inbox) refuses with ANDROID_FILE_FAILED and "Nothing was added.", on the
        usual error screen. All of it is the same with Developer mode off and on; only on draws the
        import folder's path (#5509).
        Failing before: the page had no such button and nothing asked for the picker; then the path
        was drawn with Developer mode off too."""
        picked = str(ROOT / "build" / "synthetic-exported.nkandroid")
        for developer_mode in (False, True):
            with self.subTest(developer_mode=developer_mode):
                with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
                    session = Path(tmp) / "session.txt"
                    session.write_bytes(b"")
                    run = self.run_player(
                        "library",
                        ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=500", "KEY_LEFT", "WAIT_MS=200",
                         "KEY_RETURN", "WAIT_MS=300", f"PICK_FILE={picked}", "WAIT_MS=600",
                         "KEY_ESCAPE", "WAIT_MS=200"),
                        wait_background=True, library_titles=1, timeout=120.0,
                        settings={"developer_mode": developer_mode},
                        env_extra={"NK_UI_TEST_ANDROID_TITLE": "1",
                                   "NK_UI_TEST_GAME_EVENTS": str(session)})
                self.assert_next_ui_active(str(run["stdout"]))
                frames = run["frames"]
                assert isinstance(frames, list)
                focus = [(frame["next_route"], frame["next_focus"]) for frame in frames]
                self.assertIn(("2", self.TITLE_ANDROID_FILE), focus,
                              f"the Android title page offers Choose exported file: {focus}")
                draws = re.findall(r"title_draw running=\d (.*)", str(run["stdout"]))
                self.assertTrue(any("CHOOSE EXPORTED FILE" in line.upper() for line in draws),
                                "the page draws the button")
                self.assertEqual(any("package-import" in line for line in draws), developer_mode,
                                 "only Developer mode draws the import folder's path")
                self.assertTrue(any(
                    "Build this game with Build for Android in Nakagawa on a computer, then choose "
                    "its .nkandroid file here." in " ".join(line.split()) for line in draws),
                    "the page asks for the exported file either way")
                self.assertIn("pick_file answered", str(run["stdout"]),
                              "the button asked for the picker")
                self.assertIn("ANDROID_FILE_FAILED", str(run["stderr"]),
                              "the refused file names its code")

    def test_android_page_of_an_installed_game_offers_choose_exported_file(self) -> None:
        """#5524: a game with a build keeps Choose exported file, beside PLAY and never the first
        choice, so a newer build can come in; so does one whose build is too old for this player.
        Here the file is refused, since a PC has no package inbox.
        Failing before: only a page with no package had the button."""
        picked = str(ROOT / "build" / "synthetic-exported.nkandroid")
        for label, status, options in (("ready", "0", {"post_build_ready": True}),
                                       ("too old", "2", {"incompatible_package": True})):
            with self.subTest(package=label):
                with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
                    session = Path(tmp) / "session.txt"
                    session.write_bytes(b"")
                    run = self.run_player(
                        "ready", ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=500", "WAIT_LAID_OUT=5000"),
                        wait_background=True, timeout=120.0,
                        env_extra={"NK_UI_TEST_ANDROID_TITLE": "1",
                                   "NK_UI_TEST_GAME_EVENTS": str(session)}, **options)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(
                    (frames[-1]["next_route"], frames[-1]["selected_disc"],
                     frames[-1]["selected_package_status"]), ("2", "TEST00006", status),
                    "the page of the game that has this build is open")
                self.assertNotEqual(frames[-1]["next_focus"], self.TITLE_ANDROID_FILE)
                draws = re.findall(r"title_draw running=\d (.*)", str(run["stdout"]))
                self.assertIn("CHOOSE EXPORTED FILE", draws[-1].upper())
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            session = Path(tmp) / "session.txt"
            session.write_bytes(b"")
            run = self.run_player(
                "ready",
                ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=500", "KEY_RIGHT", "WAIT_MS=200",
                 "KEY_RETURN", "WAIT_MS=300", f"PICK_FILE={picked}", "WAIT_MS=600"),
                post_build_ready=True, wait_background=True, timeout=120.0,
                env_extra={"NK_UI_TEST_ANDROID_TITLE": "1", "NK_UI_TEST_GAME_EVENTS": str(session)})
        frames = run["frames"]
        assert isinstance(frames, list)
        focus = [frame["next_focus"] for frame in frames if frame["next_route"] == "2"]
        self.assertIn(self.TITLE_PRIMARY, focus, "PLAY has the focus first")
        self.assertIn(self.TITLE_ANDROID_FILE, focus, "the button is next to PLAY")
        self.assertIn("pick_file answered", str(run["stdout"]), "the button asked for the picker")
        self.assertIn("ANDROID_FILE_FAILED", str(run["stderr"]), "the picked file went to the job")

    def test_android_title_page_follows_a_developer_mode_change(self) -> None:
        """#5509: Developer mode turned on in Settings shows the import folder's path when the
        game's page is opened again, in the same run.
        Failing before: the path was there before Developer mode was on."""
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            session = Path(tmp) / "session.txt"
            session.write_bytes(b"")
            run = self.run_player(
                "library",
                ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=300", "WAIT_LAID_OUT=5000",
                 "KEY_ESCAPE", "WAIT_MS=200", "WAIT_LAID_OUT=5000", "KEY_S", "WAIT_MS=200",
                 "WAIT_LAID_OUT=5000", *self.TO_SETTINGS_BUTTONS, "KEY_LEFT", "KEY_RETURN",
                 "WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_LAID_OUT=5000", "KEY_ESCAPE",
                 "WAIT_LAID_OUT=5000", "KEY_ESCAPE", "WAIT_MS=200", "WAIT_LAID_OUT=5000",
                 "KEY_RETURN", "WAIT_MS=300", "WAIT_LAID_OUT=5000"),
                wait_background=True, library_titles=1, timeout=120.0,
                env_extra={"NK_UI_TEST_ANDROID_TITLE": "1", "NK_UI_TEST_GAME_EVENTS": str(session)})
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual((frames[-1]["next_route"], frames[-1]["developer_mode"]), ("2", "1"))
        draws = re.findall(r"title_draw running=\d (.*)", str(run["stdout"]))
        self.assertGreater(len(draws), 1)
        self.assertNotIn("package-import", draws[0], "Developer mode was off on the first visit")
        self.assertIn("package-import", draws[-1], "the page opened again draws the path")

    def test_build_for_android_drops_a_late_apk_reply_from_a_closed_dialog(self) -> None:
        """#4736: Choose APK is asked, the dialog is left and opened again, and only then does the
        picker answer. The reply belongs to the dialog that asked, so the new dialog is not given
        an APK: Choose APK keeps the focus and the log names the dropped reply.
        Failing before: any APK reply filled whichever dialog was open, and Build took the focus."""
        apk = str(ROOT / "build" / "synthetic-late-nakagawa.apk")
        # As the test above: Down passes Fonts and Play mode to Build for Android.
        to_android = ("WAIT_MS=1000", "KEY_RETURN", "WAIT_MS=300",
                      *self.DOWN_PAST_FONTS, "KEY_DOWN", "WAIT_MS=80")
        run = self.run_player(
            "library", (*to_android, "KEY_RETURN", "WAIT_MS=200",  # the dialog opens
                        "KEY_RETURN", "WAIT_MS=200",               # Choose APK: no answer yet
                        "KEY_ESCAPE", "WAIT_MS=200",               # the dialog closes
                        "KEY_RETURN", "WAIT_MS=200",               # a new dialog opens
                        f"PICK_FILE={apk}", "WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=200"),
            wait_background=True, library_titles=1, timeout=120.0)
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        dialog = [frame for frame in frames if frame["next_route"] == self.ROUTE_ANDROID]
        self.assertGreater(len(dialog), 2, "the dialog opened twice")
        self.assertIn("pick_file answered", str(run["stdout"]), "the picker answered")
        self.assertIn("PICK_DROPPED: a late APK file picker reply was not used", str(run["stderr"]))
        self.assertNotIn(self.ANDROID_BUILD, [frame["next_focus"] for frame in dialog],
                         "the late reply gave a dialog it was not asked for an APK")
        self.assertEqual(dialog[-1]["next_focus"], self.ANDROID_CHOOSE)

    def test_a_late_disc_picker_reply_is_dropped_after_the_player_moved_on(self) -> None:
        """#4735: Add disc (O) asks for the picker, the player then opens a game's page, and only
        then does the picker answer. The reply is dropped: no disc card, error or import opens
        over the game's page, and the log names it.
        Failing before: the reply was inspected as it came, opening its card on that page."""
        iso = str(ROOT / "build" / "synthetic-late-disc.iso")
        run = self.run_player(
            "library", ("WAIT_MS=1000", "KEY_O", "WAIT_MS=200",     # the picker is asked for
                        "KEY_RETURN", "WAIT_MS=300",                # a game's page opens
                        f"PICK_FILE={iso}", "WAIT_MS=400"),
            wait_background=True, library_titles=1, timeout=120.0)
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertIn("pick_file answered", str(run["stdout"]), "the picker answered")
        self.assertIn("PICK_DROPPED: a late disc picker reply was not used", str(run["stderr"]))
        self.assertNotIn("pick_taken what=disc", str(run["stdout"]), "the reply was not taken")
        self.assertEqual((frames[-1]["next_route"], frames[-1]["view"]), ("2", "library"),
                         "the game's page stays as it was")

    # The title page's ENHANCEMENTS card (player_ui_nk.h), as the frame records print them.
    TITLE_PLAY_MODE = str(0x200A)
    TITLE_PLAY_OPTIONS = str(0x200B)
    TITLE_60FPS = str(0x2009)
    ENHANCED_PAGE_PART = str(0x4543)  # Settings > Enhanced's first part row, texture filtering
    OPEN_FIRST = ("WAIT_MS=300", FIRST_TILE, "MOUSE_DOWN", "MOUSE_UP", "WAIT_MS=300")
    # From PLAY, one Down reaches Play mode when the Fonts note is absent.
    # With the note, the first Down reaches Get fonts and the second reaches Play mode.
    # Right from Play mode reaches Enhanced options.
    DOWN_TO_PLAY_MODE = ("KEY_DOWN", "WAIT_MS=80")
    DOWN_PAST_FONTS = DOWN_TO_PLAY_MODE * 2
    TO_PLAY_OPTIONS = ("KEY_RIGHT", "WAIT_MS=80")
    # A library default of Enhanced, every part named (a part the block leaves out is off).
    LIBRARY_ENHANCED = {"enhanced": {"default": "enhanced", "af": "16", "text": "on",
                                     "readout": "off", "notice": "on", "smooth": "off"}}

    @staticmethod
    def play_badges(run: dict[str, object], disc: str) -> list[tuple[str, str]]:
        """Each (library badge, title's own choice) a run showed for `disc`, in order."""
        return re.findall(r"next_ui_play_badge index=\d+ disc=" + re.escape(disc) +
                          r" badge=(\S+) chosen=(.+)", str(run["stdout"]))

    @staticmethod
    def held_drops(run: dict[str, object]) -> list[tuple[str, str]]:
        """Each held action the frame loop dropped: the disc it named and the developer log's
        newest line when it was dropped (#4782)."""
        return re.findall(r"^\[PLAYER_UI_TEST\] held_action_dropped disc=(\S+) log=(.*)$",
                          str(run["stdout"]), re.MULTILINE)

    def assert_held_drop_logged(self, run: dict[str, object], disc: str | None) -> None:
        """#4782: a dropped held action writes its developer log line. With a disc, the game
        left the library and the line names it; without one, the Enhanced options page that
        held the choice is gone. Failing-before: the line was not checked, so removing
        player_dev_log_add in player_apply_expose_action passed every test."""
        drops = self.held_drops(run)
        self.assertTrue(drops, run["stdout"])
        for _, line in drops:
            self.assertTrue(line.startswith("[ui] dropped a held "), line)
            if disc is None:
                self.assertIn("Enhanced options", line)
            else:
                self.assertIn(disc, line)
                self.assertIn("left the library", line)

    @staticmethod
    def enhanced_pages(run: dict[str, object]) -> list[dict[str, str]]:
        """Each Settings > Enhanced the run drew: whose page, its play mode and each row."""
        pages = []
        for line in str(run["stdout"]).splitlines():
            if line.startswith("[PLAYER_UI_TEST] next_ui_enhanced_page "):
                fields = line[len("[PLAYER_UI_TEST] next_ui_enhanced_page "):].split("|")
                pages.append(dict(field.split("=", 1) for field in fields))
        return pages

    @staticmethod
    def enhanced_row_focus(part: int) -> str:
        """A part's row on Settings > Enhanced (PLAYER_UI_ID_ENHANCED_PART in player_ui_nk.h)."""
        return str(0x4543 + part if part < 13 else 0x4680 + part - 13)

    def enhanced_tab_rows(self, tab: int, own_page: bool) -> list[str]:
        """One tab's rows as the page lists them, top to bottom: its parts, then Frame pacing
        on Motion and, on a game's own page, the Texture pack folder row on Picture."""
        rows = [self.enhanced_row_focus(part) for part in self.ENHANCED_GROUPS[tab][1]]
        if tab == 1:
            rows.append(self.SETTINGS_FOCUS["pacing"])
        if tab == 0 and own_page:
            rows.append(self.SETTINGS_FOCUS["texpack_choose"])
        return rows
    @staticmethod
    def enhanced_layouts(run: dict[str, object]) -> list[dict[str, str]]:
        """Each test-only layout summary: ordered groups, preset, collapse state and count."""
        layouts = []
        for line in str(run["stdout"]).splitlines():
            if line.startswith("[PLAYER_UI_TEST] next_ui_enhanced_layout "):
                fields = line[len("[PLAYER_UI_TEST] next_ui_enhanced_layout "):].split("|")
                layouts.append(dict(field.split("=", 1) for field in fields))
        return layouts

    @staticmethod
    def title_play(run: dict[str, object]) -> dict[str, object]:
        settings = run["settings"]
        assert isinstance(settings, dict), run["stdout"]
        title_play = settings.get("title_play", {})
        assert isinstance(title_play, dict)
        return title_play

    def test_next_ui_ace_offer_follows_only_a_successful_play(self) -> None:
        """#4263: the game that just ended gets one offer. Not now survives a fresh player,
        leaves the play mode alone and never queues a build."""
        def finish(disc: str = "TEST00006", code: int = 0, available: bool = True,
                   saved: dict[str, object] | None = None,
                   dismiss: bool = False) -> dict[str, object]:
            return self.next_ui_run(
                "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800", f"GAME_EXIT={code}",
                          "WAIT_MS=300", *(("KEY_UP", "WAIT_MS=150", "KEY_RIGHT",
                                           "WAIT_MS=150", "KEY_RETURN", "WAIT_MS=250",
                                           "KEY_UP", "WAIT_MS=100")
                                          if dismiss else ())),
                post_build_ready=True, wait_background=True,
                settings=saved or {"fps_cap": -1},
                enhancement_packages={"TEST00006": "display-smoke-v1"} if available else {},
                env_extra={"NK_UI_TEST_GAME_RUNNING": disc})

        # Another game's choice survives, and must never suppress this game's offer.
        other = {"TEST00005": {"mode": "enhanced", "ace_offer": "shown"}}
        first = finish(saved={"fps_cap": -1, "title_play": other}, dismiss=True)
        self.assertIn("game_exit code=0 result=PASS", first["stdout"])
        self.assertIn(str(0x2012), self.focus_trail(first), "Not now must be reachable")
        self.assertNotIn(self.focus_trail(first)[-1], (str(0x2011), str(0x2012)),
                         "Not now removes the offer immediately")
        self.assertEqual(self.title_play(first), {
            **other, "TEST00006": {"mode": "library", "ace_offer": "shown"},
        })
        self.assertEqual({view for view, _ in self.screens(first)}, {"ready_library"})
        self.assertIn("next_ui_ace_offer disc=TEST00006", first["stdout"])
        saved = first["settings"]
        assert isinstance(saved, dict)
        self.assertNotIn("next_ui_ace_offer", finish(saved=saved)["stdout"])
        already_ace = finish(saved={"title_play": {"TEST00006": {"mode": "ace"}}})
        self.assertNotIn("next_ui_ace_offer", already_ace["stdout"])
        for trial in (finish(available=False), finish(code=7), finish("starting:TEST00006")):
            self.assertNotIn("next_ui_ace_offer", trial["stdout"])
            self.assertEqual(self.title_play(trial), {})

    def test_next_ui_ace_offer_waits_for_its_title_page(self) -> None:
        """Returning to the library during play must not consume the unseen offer."""
        package = {"TEST00006": "display-smoke-v1"}
        run = self.next_ui_run(
            "ready", ("WAIT_MS=1100", "GAME_EXIT=0", "WAIT_MS=250"),
            post_build_ready=True, wait_background=True, settings={"fps_cap": -1},
            enhancement_packages=package, env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006"})
        self.assertNotIn("next_ui_ace_offer", run["stdout"])
        self.assertEqual(self.title_play(run)["TEST00006"],
                         {"mode": "library", "ace_offer": "pending"})
        saved = run["settings"]
        assert isinstance(saved, dict)
        opened = self.next_ui_run(
            "ready", (*self.OPEN_TITLE, "KEY_UP", "WAIT_MS=150", "KEY_RIGHT",
                      "WAIT_MS=150", "KEY_RETURN", "WAIT_MS=250"),
            post_build_ready=True, ace_ready=False, wait_background=True, settings=saved,
            enhancement_packages=package)
        self.assertIn(str(0x2012), self.focus_trail(opened))
        self.assertEqual(self.title_play(opened)["TEST00006"],
                         {"mode": "library", "ace_offer": "shown"})

    def test_next_ui_ace_offer_builds_only_the_requested_missing_variant(self) -> None:
        """An explicit Turn on Ace checks its own variant. A ready build is reused."""
        with tempfile.TemporaryDirectory(prefix=".ace-offer-", dir=ROOT) as tmp:
            install = Path(tmp)
            (install / "tools").mkdir()
            witness = install / "args.json"
            (install / "tools" / "nk_cli.py").write_text(
                "import json, os, pathlib, sys\n"
                "pathlib.Path(os.environ['NK_UI_TEST_BUILD_WITNESS']).write_text("
                "json.dumps(sys.argv), encoding='utf-8')\n"
                "sys.exit(1)\n", encoding="utf-8")
            for ready in (True, False):
                with self.subTest(ready=ready):
                    # Waits on the outcome, not on time: a ready Ace package validated, or the
                    # build's end (the stand-in CLI fails it, after writing its witness) or
                    # the build tools' question on a host without them.
                    settled = ("WAIT_PACKAGE_STATUS=OK,15000" if ready
                               else "WAIT_VIEW=error|prereq_consent,30000")
                    run = self.next_ui_run(
                        "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800", "GAME_EXIT=0",
                                  "WAIT_MS=300", "KEY_UP", "WAIT_MS=100", "KEY_RETURN",
                                  settled),
                        post_build_ready=True, ace_ready=ready, wait_background=True,
                        enhancement_packages={"TEST00006": "display-smoke-v1"},
                        env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006",
                                   "NK_INSTALL_ROOT": str(install),
                                   "NK_UI_TEST_BUILD_WITNESS": str(witness)})
                    self.assertIn(str(0x2011), self.focus_trail(run))
                    self.assertEqual(self.title_play(run)["TEST00006"],
                                     {"mode": "ace", "ace_offer": "shown"})
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    last = frames[-1]
                    if ready:
                        self.assertFalse(witness.exists(), run["stdout"])
                        self.assertEqual(last["next_primary_label"], "PLAY", run["stdout"])
                    elif last["view"] == "prereq_consent" or last["error"] == "BUILD_TOOLCHAIN_MISSING":
                        self.skipTest("the host lacks the build tools")
                    else:
                        self.assertTrue(witness.exists(), run["stdout"])
                        self.assertIn("--experimental-60hz",
                                      json.loads(witness.read_text(encoding="utf-8")))

    def assert_focus_ring_clear_of_prompt_bar(self, shot: Path, label: str) -> None:
        """The focused button's ring is whole above the prompt bar: both horizontal strokes,
        each with a row of something else below it, in the page's right column."""
        width, height, bits, pixels = read_bmp(shot)
        step = bits // 8
        stride = (width * step + 3) & ~3
        rows = [pixels[i:i + width * step] for i in range(0, height * stride, stride)]
        if struct.unpack_from("<i", shot.read_bytes(), 22)[0] > 0:
            rows.reverse()  # positive BMP height stores the bottom row first
        divider = next((y for y in range(height - 1, height // 2, -1)
                        if rows[y].count(bytes.fromhex("2d231c")) > width * .95), None)
        self.assertIsNotNone(divider, f"{label}: no prompt bar divider")
        assert divider is not None
        blue = bytes.fromhex("f09f6b")
        bands = [y for y in range(height // 3, divider)
                 if rows[y][width // 2 * step:].count(blue) >= 80]
        runs: list[list[int]] = []
        for y in bands:
            if runs and y == runs[-1][-1] + 1:
                runs[-1].append(y)
            else:
                runs.append([y])
        self.assertGreaterEqual(len(runs), 2, f"{label}: ring cut by the bar at {divider}: {bands}")
        self.assertGreaterEqual(runs[-1][0] - runs[0][-1], 30,
                                f"{label}: no full button between the strokes: {bands}")
        self.assertLess(runs[-1][-1] + 1, divider, f"{label}: lower stroke meets the bar")

    def test_next_ui_ace_offer_keeps_play_mode_visible_and_reachable(self) -> None:
        """#4263 with #4268: while the Try Ace card is up, stepping Play mode to Authentic keeps
        the focused Play mode button whole above the prompt bar, and Up still reaches the
        card's buttons. Stepping on through Ace removes the offer, and back at the library's
        Authentic the Fonts card is back with Play mode still whole: below PLAY's row since
        PLAY first (#4890), so Down reaches it."""
        play = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800", "GAME_EXIT=0", "WAIT_MS=400")
        to_authentic = ("KEY_RIGHT", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=600")
        offer = {str(0x2011), str(0x2012)}  # PLAYER_UI_ID_TITLE_TURN_ON_ACE / _ACE_NOT_NOW
        with tempfile.TemporaryDirectory(prefix=".ace-offer-mode-", dir=ROOT) as tmp:
            for width, height, size, through_ace in ((1280, 720, 100, False),
                                                     (960, 540, 150, False),
                                                     (960, 540, 150, True)):
                label = f"{width}x{height} {size}% through_ace={through_ace}"
                with self.subTest(label):
                    steps = to_authentic + (("KEY_RETURN", "WAIT_MS=300") * 3 if through_ace
                                            else ())
                    common = dict(width=width, height=height, post_build_ready=True,
                                  wait_background=True,
                                  settings={"fps_cap": -1, "text_size": size},
                                  enhancement_packages={"TEST00006": "display-smoke-v1"},
                                  env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006"})
                    shot = Path(tmp) / f"{width}-{size}-{through_ace}.bmp"
                    run = self.next_ui_run("ready", play + steps, screenshot_path=shot,
                                           **common)  # type: ignore[arg-type]
                    self.assertIn("next_ui_ace_offer disc=TEST00006", run["stdout"])
                    self.assertEqual(self.focus_trail(run)[-2:],
                                     [self.TITLE_PRIMARY, self.TITLE_PLAY_MODE], label)
                    chosen = [mode for _, mode in self.play_badges(run, "TEST00006")]
                    self.assertEqual(chosen, ["Library default", "Authentic"] + (
                        ["Enhanced", "Ace", "Library default"] if through_ace else []), label)
                    self.assert_focus_ring_clear_of_prompt_bar(shot, label)
                    # Down may first take the action row's wrapped line at 150 % text.
                    move = (("KEY_DOWN", "WAIT_MS=300") * 3 if through_ace
                            else ("KEY_UP", "WAIT_MS=300"))
                    moved = self.next_ui_run("ready", play + steps + move,
                                             **common)  # type: ignore[arg-type]
                    trail = self.focus_trail(moved)
                    if through_ace:
                        last = len(trail) - 1 - trail[::-1].index(self.TITLE_PLAY_MODE)
                        self.assertTrue({str(0x200E), str(0x200F)} & set(trail[last:]),
                                        f"{label}: the Fonts card replaces the offer: {trail}")
                    else:
                        self.assertIn(trail[-1], offer, f"{label}: offer unreachable: {trail}")

    def focus_ring_strokes(self, shot: Path) -> list[list[int]]:
        """The rows of the focus ring's horizontal strokes in the page's right column, above
        the prompt bar: each run of at most three adjacent rows of the ring's blue. Taller runs
        are a filled button of the same blue (BUILD PACKAGE, or the focused button's face)."""
        width, height, bits, pixels = read_bmp(shot)
        step = bits // 8
        stride = (width * step + 3) & ~3
        rows = [pixels[i:i + width * step] for i in range(0, height * stride, stride)]
        if struct.unpack_from("<i", shot.read_bytes(), 22)[0] > 0:
            rows.reverse()  # positive BMP height stores the bottom row first
        divider = next((y for y in range(height - 1, height // 2, -1)
                        if rows[y].count(bytes.fromhex("2d231c")) > width * .95), height)
        blue = bytes.fromhex("f09f6b")
        runs: list[list[int]] = []
        for y in range(divider):
            if rows[y][width // 2 * step:].count(blue) < 65:
                continue
            if runs and y == runs[-1][-1] + 1:
                runs[-1].append(y)
            else:
                runs.append([y])
        return [run for run in runs if len(run) <= 3]

    def test_next_ui_play_mode_moved_by_a_library_refresh_stays_in_view(self) -> None:
        """#4505 review: Play mode is focused in the scrolled ENHANCEMENTS card of a disc just
        added, and the game's own Ace declaration arrives while the disc check runs. The
        check's library synchronization reads it and moves Play mode up beside the primary
        action, long after focus last moved. Focus stays on Play mode and the page scrolls it
        back into view, its ring whole, at 960x540 with 150 % text."""
        with tempfile.TemporaryDirectory(prefix=".ace-arrives-", dir=ROOT) as tmp:
            iso_path = Path(tmp) / "synthetic.iso"
            create_test_iso_with_executables(
                iso_path, build_plain_mips_elf(), disc_id="TEST00043",
                title="Synthetic Checked Disc")
            iso = iso_path.read_bytes()
            # An imported disc list, so the check runs with or without the bundled one.
            disc_list = ("<?xml version=\"1.0\"?>\n<datafile>\n<header><name>Synthetic</name>"
                         "<version>1</version></header>\n<game name=\"Synthetic Checked Disc\">"
                         f"<rom name=\"synthetic.iso\" size=\"{len(iso)}\" "
                         f"crc=\"{zlib.crc32(iso):08x}\" "
                         f"sha1=\"{hashlib.sha1(iso).hexdigest()}\"/></game>\n</datafile>\n")
            down, up = ("KEY_DOWN", "WAIT_MS=120"), ("KEY_UP", "WAIT_MS=120")
            # Add the disc, open its page (the library's third tile), then down into the
            # ENHANCEMENTS card and back up to Play mode, the card's first row.
            opened = ("WAIT_VIEW=experimental|unsupported|supported|error,15000", "WAIT_MS=100",
                      "KEY_RETURN", "WAIT_MS=400", "KEY_RIGHT", "WAIT_MS=100", "KEY_RIGHT",
                      "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=400") + down * 4 + up * 2
            # Ace saved for the title with 60 FPS off, and every Enhanced part set, so the
            # card's description runs to several lines.
            parts = {"ssaa": "2", "texscale": "2", "depth": "32", "upscale": "fsr1",
                     "peak": "limit", "load": "auto", "shadow": "soft", "pad": "late",
                     "readout": "on"}
            settings = {"fps_cap": -1, "text_size": 150, "title_play": {
                "TEST00043": {"mode": "ace", "logic_60": "off", **parts}}}
            shots = {arrives: Path(tmp) / f"arrives-{arrives}.bmp" for arrives in (False, True)}
            runs = {}
            for arrives, shot in shots.items():
                # Until the check has ended and a frame after it is drawn, however long the
                # check takes, then time for the page's scroll to settle before the capture.
                events = opened + (("ENHANCEMENT_ARRIVES=TEST00043",) if arrives else ()) + (
                    "WAIT_DISC_CHECK=30000", "WAIT_MS=1500")
                runs[arrives] = self.next_ui_run(
                    "library", events, drop_bytes=("synthetic.iso", iso), disc_list=disc_list,
                    env_extra={"NK_UI_TEST_DISC_CHECK_HOLD_MS": "arrival" if arrives
                               else "1500"},
                    settings=settings, screenshot_path=shot, width=960, height=540)
            strokes = {arrives: self.focus_ring_strokes(shot) for arrives, shot in shots.items()}
        for arrives, run in runs.items():
            stdout = str(run["stdout"])
            frames = run["frames"]
            assert isinstance(frames, list)
            label = f"declaration arrives={arrives}"
            self.assertEqual(re.findall(r"^\[PLAYER\] DISC_CHECK disc=(\S+) result=(\S+)",
                                        stdout, re.M), [("TEST00043", "HASHED")], label)
            self.assertEqual((frames[-1]["next_route"], frames[-1]["selected_disc"]),
                             ("2", "TEST00043"), f"{label}: still on the title page")
            self.assertEqual(frames[-1]["next_focus"], self.TITLE_PLAY_MODE,
                             f"{label}: focus stays on Play mode")
            tags = re.findall(r"next_ui_enhancement_tag disc=TEST00043 tag=(\S+)", stdout)
            self.assertEqual(tags, ["none", "Experimental"] if arrives else ["none"], label)
            runs_of_rows = strokes[arrives]
            self.assertGreaterEqual(len(runs_of_rows), 2,
                                    f"{label}: one stroke of the ring, the other clipped: "
                                    f"{runs_of_rows}")
            self.assertGreaterEqual(runs_of_rows[-1][0] - runs_of_rows[0][-1], 30,
                                    f"{label}: no whole button between the strokes: "
                                    f"{runs_of_rows}")
        arrived = str(runs[True]["stdout"])
        self.assertIn("enhancement_arrives disc=TEST00043 result=PASS", arrived)
        self.assertLess(arrived.index("enhancement_arrives disc=TEST00043"),
                        arrived.index("DISC_CHECK disc=TEST00043"),
                        "the declaration arrived while the check ran")
        self.assertLess(strokes[True][0][0], strokes[False][0][0],
                        "Play mode moved up the page beside the primary action")

    @staticmethod
    def focus_rests(run: dict[str, object], route: str) -> list[tuple[str, str]]:
        """Each (control, whole) focus rested on while `route` showed, in order: whether the last
        frame before focus left it drew that control whole (player_ui_nk.c reports each change of
        the focused control or of how much of it a frame drew)."""
        rests: list[tuple[str, str]] = []
        for focus, at, whole in re.findall(
                r"next_ui_focus_drawn focus=(\d+) route=(\d+) drawn=\d whole=(\d)",
                str(run["stdout"])):
            if at != route:
                continue
            if rests and rests[-1][0] == focus:
                rests[-1] = (focus, whole)
            else:
                rests.append((focus, whole))
        return rests

    def test_next_ui_offer_replacing_the_fonts_card_keeps_focus_in_view(self) -> None:
        """#4505 review: GET FONTS FROM MY PSP is focused when a pending Ace offer replaces the
        Fonts card, with no input: the disc check's library synchronization reads the game's
        own declaration. Focus falls back to another control of the page, and the page scrolls
        that control into view. Walked with a controller before, during and after the change,
        every control focus rests on is drawn whole, and the offer is reachable. A two-line
        title, at 640x480 and 960x540 with 150 % text and at 1280x720 with 100 %."""
        fonts_get = str(0x200E)  # PLAYER_UI_ID_TITLE_FONT_NOTE_GET
        offer = {str(0x2011), str(0x2012)}  # PLAYER_UI_ID_TITLE_TURN_ON_ACE / _ACE_NOT_NOW
        name = "Synthetic Checked Disc Extended Edition"
        with tempfile.TemporaryDirectory(prefix=".ace-offer-focus-", dir=ROOT) as tmp:
            iso_path = Path(tmp) / "synthetic.iso"
            create_test_iso_with_executables(iso_path, build_plain_mips_elf(),
                                             disc_id="TEST00043", title=name)
            iso = iso_path.read_bytes()
        disc_list = ("<?xml version=\"1.0\"?>\n<datafile>\n<header><name>Synthetic</name>"
                     f"<version>1</version></header>\n<game name=\"{name}\">"
                     f"<rom name=\"synthetic.iso\" size=\"{len(iso)}\" "
                     f"crc=\"{zlib.crc32(iso):08x}\" "
                     f"sha1=\"{hashlib.sha1(iso).hexdigest()}\"/></game>\n</datafile>\n")
        pause = "WAIT_MS=300"
        # Add the disc, open its page (the library's third tile): BUILD GAME has focus.
        opened = ("WAIT_VIEW=experimental|unsupported|supported|error,15000", "WAIT_MS=100",
                  "KEY_RETURN", "WAIT_MS=400", "KEY_RIGHT", "WAIT_MS=100", "KEY_RIGHT",
                  "WAIT_MS=100", "KEY_RETURN", "WAIT_MS=400")
        # Down past the action row's wrapped line to the Fonts card's GET FONTS FROM MY PSP,
        # below the action row since PLAY first (#4890), up to the action row and down again.
        before = ("PAD_DPAD_DOWN", pause) * 2 + ("PAD_DPAD_UP", pause, "PAD_DPAD_DOWN", pause)
        # The declaration arrives; the held disc check reads it and the offer replaces the
        # Fonts card while focus sits on GET FONTS. Then down the whole page and back up.
        # The wait is on the check's end and a frame drawn after it, however long the check
        # takes; the pause after it is the walk's own, for the page's scroll to settle.
        change = ("ENHANCEMENT_ARRIVES=TEST00043", "WAIT_DISC_CHECK=30000", pause)
        after = ("PAD_DPAD_DOWN", pause) * 8 + ("PAD_DPAD_UP", pause) * 12
        for width, height, size in ((640, 480, 150), (960, 540, 150), (1280, 720, 100)):
            label = f"{width}x{height} {size}%"
            with self.subTest(label):
                run = self.next_ui_run(
                    "library", opened + before + change + after,
                    drop_bytes=("synthetic.iso", iso), disc_list=disc_list,
                    env_extra={"NK_UI_TEST_DISC_CHECK_HOLD_MS": "arrival"},
                    settings={"fps_cap": -1, "text_size": size,
                              "title_play": {"TEST00043": {"ace_offer": "pending"}}},
                    width=width, height=height)
                stdout = str(run["stdout"])
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(re.findall(r"^\[PLAYER\] DISC_CHECK disc=(\S+) result=(\S+)",
                                            stdout, re.M), [("TEST00043", "HASHED")], label)
                self.assertEqual(
                    re.findall(r"next_ui_enhancement_tag disc=TEST00043 tag=(\S+)", stdout),
                    ["none", "Experimental"], f"{label}: the declaration was read")
                # The script's step count on the first frame after the arrival.
                arrived = re.search(r"enhancement_arrives disc=TEST00043 result=PASS\n"
                                    r"(?:.*\n)*?\[PLAYER_UI_TEST\] frame=.* script_step=(\d+)",
                                    stdout)
                assert arrived is not None, label
                arrives = int(arrived.group(1))
                held = [frame["next_focus"] for frame in frames
                        if int(frame["script_step"]) < arrives and frame["next_route"] == "2"]
                self.assertEqual(held[-1:], [fonts_get],
                                 f"{label}: GET FONTS had focus when the declaration arrived")
                self.assertIn("wait_disc_check result=PASS", stdout, label)
                # The steps of `change` after the arrival: the wait on the check, then the pause.
                settled = [frame for frame in frames
                           if arrives < int(frame["script_step"]) <= arrives + 2]
                self.assertTrue(settled, label)
                self.assertNotIn(settled[-1]["next_focus"], (fonts_get, "0"),
                                 f"{label}: focus left the Fonts card the offer replaced")
                walked = [frame["next_focus"] for frame in frames
                          if int(frame["script_step"]) > arrives + 2]
                self.assertTrue(offer & set(walked), f"{label}: offer unreachable: {walked}")
                rests = self.focus_rests(run, "2")
                self.assertTrue(rests, label)
                self.assertEqual([rest for rest in rests if rest[1] != "1"], [],
                                 f"{label}: focus rested on a control the page did not show "
                                 f"whole: {rests}")
                self.assertEqual(frames[-1]["next_route"], "2", f"{label}: still on the page")

    def test_next_ui_ace_offer_counts_only_once_seen(self) -> None:
        """#4505 review: the one-time offer counts as shown only when a frame on the window drew
        it whole inside the page's visible body, at rest. A page scrolled down to REPORT A
        PROBLEM when the game ends (the card passes through the view for one frame before the
        page scrolls back to the focus), the Saves dialog over the page, and a minimised window
        all leave it pending; it is counted only once the player scrolls up to it, closes the
        dialog or brings the window back."""
        package = {"TEST00006": "display-smoke-v1"}
        common = dict(post_build_ready=True, wait_background=True,
                      enhancement_packages=package,
                      env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006"})
        opened = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800")
        ended = ("GAME_EXIT=0", "WAIT_MS=600")

        def counted_after(run: dict[str, object], step: int, label: str) -> None:
            """The offer was counted once, in a frame after the script's step `step`, and
            frames before that drew the page with the offer still pending."""
            stdout = str(run["stdout"])
            self.assertIn("game_exit code=0 result=PASS", stdout, label)
            self.assertEqual(stdout.count("next_ui_ace_offer disc=TEST00006"), 1, label)
            lines = stdout.splitlines()
            at = next(i for i, line in enumerate(lines) if "next_ui_ace_offer disc=" in line)
            exited = next(i for i, line in enumerate(lines) if "game_exit code=0" in line)
            frame = next(parse_frames(line)[0] for line in lines[at:]
                         if line.startswith("[PLAYER_UI_TEST] frame="))
            self.assertGreaterEqual(int(frame["script_step"]), step,
                                    f"{label}: the offer was counted before it was seen")
            self.assertTrue(any(line.startswith("[PLAYER_UI_TEST] frame=")
                                for line in lines[exited:at]),
                            f"{label}: no frame drew the pending offer first")
            self.assertEqual(self.title_play(run)["TEST00006"],
                             {"mode": "library", "ace_offer": "shown"}, label)

        # 960x540 at 150 %: six Tabs reach REPORT A PROBLEM, at the foot of the page's card
        # column, and the game ends. The offer appears above the view; the wheel over that
        # column scrolls back up to it.
        deep = opened + ("KEY_TAB", "WAIT_MS=150") * 6 + ended
        settings = {"fps_cap": -1, "text_size": 150, **self.LIBRARY_ENHANCED}
        unseen = self.next_ui_run("ready", deep, width=960, height=540, settings=settings,
                                  **common)  # type: ignore[arg-type]
        self.assertIn("game_exit code=0 result=PASS", str(unseen["stdout"]))
        self.assertNotIn("next_ui_ace_offer", str(unseen["stdout"]), "scrolled past is not seen")
        self.assertEqual(self.title_play(unseen)["TEST00006"],
                         {"mode": "library", "ace_offer": "pending"})
        up = ("MOUSE_MOVE=660,330", "WAIT_MS=100", "MOUSE_WHEEL=8", "WAIT_MS=700")
        walked = self.next_ui_run("ready", deep + up, width=960, height=540, settings=settings,
                                  **common)  # type: ignore[arg-type]
        counted_after(walked, len(deep) + 3, "scrolled up to the offer")

        # The Saves dialog covers the page while the game ends; Back shows the offer.
        settings = {"fps_cap": -1, **self.LIBRARY_ENHANCED}
        # While the game runs, Tab goes from STOP GAME to SAVES.
        to_saves = opened + ("KEY_TAB", "WAIT_MS=150", "KEY_RETURN", "WAIT_MS=300")
        covered = to_saves + ended + ("KEY_ESCAPE", "WAIT_MS=400")
        dialog = self.next_ui_run("ready", covered, settings=settings,
                                  **common)  # type: ignore[arg-type]
        frames = dialog["frames"]
        assert isinstance(frames, list)
        self.assertIn(str(8), {frame["next_route"] for frame in frames},  # ROUTE_SAVES
                      f"the Saves dialog opened: {self.focus_trail(dialog)}")
        counted_after(dialog, len(covered) - 1, "the dialog closed")

        # Minimised while the game ends: drawn, never seen; shown again, it counts.
        away = opened + ("WINDOW_MINIMIZED", "WAIT_MS=100") + ended + (
            "WINDOW_RESTORED", "WAIT_MS=400")
        minimised = self.next_ui_run("ready", away, settings=settings,
                                     **common)  # type: ignore[arg-type]
        self.assertIn("window minimized=1", str(minimised["stdout"]))
        counted_after(minimised, len(away) - 1, "the window came back")

        # SDL refuses to present every frame drawn while the game ends (the run's capture
        # target makes SDL_RenderPresent fail for real): none reaches the window, so the offer
        # stays pending, and no refused frame is taken as the one the window shows. The first
        # frame SDL presents afterwards counts it, once, and is itself presented.
        refused = opened + ("PRESENT_FAILS=100000",) + ended
        failing = self.next_ui_run("ready", refused, settings=settings,
                                   **common)  # type: ignore[arg-type]
        self.assertIn("game_exit code=0 result=PASS", str(failing["stdout"]))
        self.assertNotIn("next_ui_ace_offer", str(failing["stdout"]), "a refused frame is seen")
        self.assertIn("The launcher's frame could not be shown", str(failing["stderr"]))
        self.assertEqual(self.title_play(failing)["TEST00006"],
                         {"mode": "library", "ace_offer": "pending"})
        frames = failing["frames"]
        assert isinstance(frames, list)
        after = [frame["presented"] for frame in frames
                 if int(frame["script_step"]) > len(opened) + 1]
        self.assertTrue(after, "frames were drawn while SDL refused them")
        self.assertEqual(set(after), {"0"}, "a refused frame counted as presented")
        shown = refused + ("PRESENT_FAILS=0", "WAIT_MS=400")
        presented = self.next_ui_run("ready", shown, settings=settings,
                                     **common)  # type: ignore[arg-type]
        counted_after(presented, len(refused) + 1, "SDL presents again")
        self.assertIn("frames are shown again", str(presented["stderr"]))
        lines = str(presented["stdout"]).splitlines()
        at = next(i for i, line in enumerate(lines) if "next_ui_ace_offer disc=" in line)
        counting = next(parse_frames(line)[0] for line in lines[at:]
                        if line.startswith("[PLAYER_UI_TEST] frame="))
        self.assertEqual(counting["presented"], "1",
                         "the offer was counted by a frame the window did not get")

    def test_next_ui_ace_offer_retired_by_a_clean_ace_play(self) -> None:
        """#4505 review: an offer still pending when the player chooses Ace (the page was
        scrolled past it when the game ended) is retired by the next clean play in Ace, so it
        never appears once the game has been played in Ace. A failed Ace play keeps it
        pending. Each run starts from the settings the one before saved."""
        package = {"TEST00006": "display-smoke-v1"}
        common = dict(post_build_ready=True, wait_background=True,
                      enhancement_packages=package)
        running = {"NK_UI_TEST_GAME_RUNNING": "TEST00006"}
        # 960x540 at 150 %: the game ends with REPORT A PROBLEM focused, the offer above the
        # view (test_next_ui_ace_offer_counts_only_once_seen); then up to the primary action,
        # right to Play mode, which steps Library default to Authentic, Enhanced and Ace.
        deep = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800") + ("KEY_TAB", "WAIT_MS=150") * 6 + (
            "GAME_EXIT=0", "WAIT_MS=600")
        to_ace = ("KEY_UP", "WAIT_MS=150") * 4 + ("KEY_RIGHT", "WAIT_MS=150") + (
            "KEY_RETURN", "WAIT_MS=300") * 3
        chose = self.next_ui_run(
            "ready", deep + to_ace, width=960, height=540,
            settings={"fps_cap": -1, "text_size": 150, **self.LIBRARY_ENHANCED},
            env_extra=running, **common)  # type: ignore[arg-type]
        self.assertIn("game_exit code=0 result=PASS", str(chose["stdout"]))
        self.assertNotIn("next_ui_ace_offer", str(chose["stdout"]))
        self.assertEqual(self.title_play(chose)["TEST00006"],
                         {"mode": "ace", "ace_offer": "pending"},
                         f"Ace chosen with the offer unseen: {self.focus_trail(chose)}")
        saved = chose["settings"]
        assert isinstance(saved, dict)

        def play_ace(code: int) -> dict[str, object]:
            """A play in Ace from the saved choice, from the library, ending with `code` once it
            has lasted the second GAME_EXIT needs to count a code of 0 as a clean exit."""
            return self.next_ui_run("ready", ("WAIT_MS=1200", f"GAME_EXIT={code}", "WAIT_MS=600"),
                                    settings=saved, env_extra=running,
                                    **common)  # type: ignore[arg-type]

        failed = play_ace(7)
        self.assertNotIn("next_ui_ace_offer", str(failed["stdout"]))
        self.assertEqual(self.title_play(failed)["TEST00006"],
                         {"mode": "ace", "ace_offer": "pending"}, "a failed play retires nothing")
        played = play_ace(0)
        self.assertIn("game_exit code=0 result=PASS", str(played["stdout"]))
        self.assertNotIn("next_ui_ace_offer", str(played["stdout"]))
        self.assertEqual(self.title_play(played)["TEST00006"],
                         {"mode": "ace", "ace_offer": "shown"}, "the Ace play retired the offer")
        after = played["settings"]
        assert isinstance(after, dict)
        # Back on the page with no game running: with Ace chosen, three Tabs reach Play mode
        # (one fewer than TITLE_TO_PLAY_MODE, which starts from Library default), which steps
        # Ace to Library default, and Up leaves it for the page above, never for an offer.
        back = self.next_ui_run(
            "ready", (*self.OPEN_TITLE, *(("KEY_TAB", "WAIT_MS=80") * 3), "KEY_RETURN", "WAIT_MS=600",
                      "KEY_UP", "WAIT_MS=300"),
            settings=after, **common)  # type: ignore[arg-type]
        self.assertNotIn("next_ui_ace_offer", str(back["stdout"]))
        trail = self.focus_trail(back)
        self.assertIn(self.TITLE_PLAY_MODE, trail, "Tab reaches Play mode")
        self.assertEqual([mode for _, mode in self.play_badges(back, "TEST00006")][-1],
                         "Library default", f"Play mode stepped from Ace: {trail}")
        self.assertNotIn(trail[-1], (str(0x2011), str(0x2012)), f"the offer came back: {trail}")
        self.assertEqual(self.title_play(back)["TEST00006"],
                         {"mode": "library", "ace_offer": "shown"})

    def test_next_ui_ace_offer_retired_by_a_clean_ace_play_without_a_declaration(self) -> None:
        """#4505 review: a clean play in Ace retires an offer still pending even when the
        title's enhancement declaration is unavailable at the exit (Ace chosen with 60 FPS game
        logic off stays chosen and PLAY still runs it); the offer is not shown once the
        declaration returns. A declaration is
        still needed to create an offer, not to retire one."""
        package = {"TEST00006": "display-smoke-v1"}
        common = dict(post_build_ready=True, wait_background=True)
        running = {"NK_UI_TEST_GAME_RUNNING": "TEST00006"}
        deep = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800") + ("KEY_TAB", "WAIT_MS=150") * 6 + (
            "GAME_EXIT=0", "WAIT_MS=600")
        to_ace = ("KEY_UP", "WAIT_MS=150") * 4 + ("KEY_RIGHT", "WAIT_MS=150") + (
            "KEY_RETURN", "WAIT_MS=300") * 3
        chose = self.next_ui_run(
            "ready", deep + to_ace, width=960, height=540,
            settings={"fps_cap": -1, "text_size": 150, **self.LIBRARY_ENHANCED,
                      "title_play": {"TEST00006": {"mode": "library", "logic_60": "off"}}},
            env_extra=running, enhancement_packages=package,
            **common)  # type: ignore[arg-type]
        self.assertEqual(self.title_play(chose)["TEST00006"],
                         {"mode": "ace", "logic_60": "off", "ace_offer": "pending"},
                         f"Ace chosen with the offer unseen: {self.focus_trail(chose)}")
        saved = chose["settings"]
        assert isinstance(saved, dict)
        # The same clean Ace play, with no enhancement declaration for the title.
        played = self.next_ui_run(
            "ready", ("WAIT_MS=1200", "GAME_EXIT=0", "WAIT_MS=600"), settings=saved,
            ace_ready=False, env_extra=running, **common)  # type: ignore[arg-type]
        self.assertIn("game_exit code=0 result=PASS", str(played["stdout"]))
        self.assertIn("tag=none", str(played["stdout"]), "the declaration was unavailable")
        self.assertEqual(self.title_play(played)["TEST00006"],
                         {"mode": "ace", "logic_60": "off", "ace_offer": "shown"},
                         "the clean Ace play retired the offer without a declaration")
        after = played["settings"]
        assert isinstance(after, dict)
        # The declaration returns: Ace to Library default, then Up never reaches an offer.
        back = self.next_ui_run(
            "ready", (*self.OPEN_TITLE, *(("KEY_TAB", "WAIT_MS=80") * 3), "KEY_RETURN", "WAIT_MS=600",
                      "KEY_UP", "WAIT_MS=300"),
            settings=after, enhancement_packages=package, **common)  # type: ignore[arg-type]
        self.assertNotIn("next_ui_ace_offer", str(back["stdout"]))
        trail = self.focus_trail(back)
        self.assertNotIn(trail[-1], (str(0x2011), str(0x2012)), f"the offer came back: {trail}")
        self.assertEqual(self.title_play(back)["TEST00006"]["ace_offer"], "shown")

    def test_next_ui_title_play_mode_button_steps_its_modes(self) -> None:
        """#2055: the title page's Play mode button steps Library default, Authentic, Enhanced
        and, only for a game with a package of its own, Ace; the choice is saved for that game
        alone, and the library card's badge follows it."""
        presses = ("KEY_RETURN", "WAIT_MS=120") * 4
        run = self.next_ui_run(
            "library", (*self.OPEN_FIRST, *self.DOWN_PAST_FONTS, *presses),
            wait_background=True)
        self.assertIn(self.TITLE_PLAY_MODE, self.focus_trail(run), "Down reaches Play mode")
        chosen = [mode for _, mode in self.play_badges(run, "TEST00005")]
        self.assertEqual(chosen, ["Library default", "Authentic", "Enhanced", "Library default",
                                  "Authentic"],
                         "without a package of its own, Ace is skipped")
        badges = [badge for badge, _ in self.play_badges(run, "TEST00005")]
        self.assertEqual(badges, ["none", "none", "Enhanced", "none", "none"])
        self.assertEqual(self.title_play(run), {"TEST00005": {"mode": "authentic"}},
                         "the choice is saved for that game alone")
        self.assertEqual(self.play_badges(run, "TEST00006"), [("none", "Library default")],
                         "the other game keeps the library's default")

        # A sample game never has a package (player_read_title_enhancement), so the packaged
        # case is the "ready" fixture's TEST00006, opened with Enter.
        packaged = self.next_ui_run(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.DOWN_PAST_FONTS,
                      *presses),
            post_build_ready=True, wait_background=True,
            enhancement_packages={"TEST00006": "display-smoke-v1"})
        self.assertIn(self.TITLE_PLAY_MODE, self.focus_trail(packaged),
                      [hex(int(focus)) for focus in self.focus_trail(packaged)])
        steps = self.play_badges(packaged, "TEST00006")
        self.assertEqual(steps, [("none", "Library default"), ("none", "Authentic"),
                                 ("Enhanced", "Enhanced"), ("Ace", "Ace"),
                                 ("none", "Library default")],
                         "with its package, Ace follows Enhanced and the badge says Ace")
        self.assertEqual(self.title_play(packaged), {}, "back to the library: nothing is kept")

    def test_next_ui_play_mode_stays_visible_after_ace_returns_to_authentic(self) -> None:
        """#4268. Switching to Authentic inserts the Fonts card above the same focus."""
        # No package of its own: Play mode stays in the ENHANCEMENTS card below PLAY, where the
        # Fonts card can push it under the prompt bar. With a package it sits beside PLAY
        # (#4263; test_next_ui_ace_offer_keeps_play_mode_visible_and_reachable).
        # With 60 FPS off, PLAY starts enabled and one Down reaches Play mode.
        ace = {"mode": "ace", "logic_60": "off"}
        settings = {"text_size": 125, "title_play": {"TEST00006": ace}}
        down = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "KEY_DOWN", "WAIT_MS=300")
        with tempfile.TemporaryDirectory(prefix=".title-focus-", dir=ROOT) as tmp:
            for activate in (False, True):
                with self.subTest(activate=activate):
                    shot = Path(tmp) / ("activated.bmp" if activate else "down.bmp")
                    events = down + (("KEY_RETURN", "WAIT_MS=4000") if activate else ())
                    run = self.next_ui_run(
                        "ready", events, width=1280, height=720, screenshot_path=shot,
                        post_build_ready=True, wait_background=True, settings=settings)
                    self.assertEqual(self.focus_trail(run)[-2:],
                                     [self.TITLE_PRIMARY, self.TITLE_PLAY_MODE])
                    frames = run["frames"]
                    assert isinstance(frames, list)
                    self.assertEqual(frames[-1]["next_primary_label"], "PLAY")
                    self.assertEqual(self.play_badges(run, "TEST00006"),
                                     [("Ace", "Ace")] + ([("none", "Library default")]
                                                         if activate else []))

                    width, height, bits, pixels = read_bmp(shot)
                    self.assertEqual((width, height), (1280, 720))
                    step = bits // 8
                    stride = width * step  # already aligned at this width
                    rows = [pixels[i:i + stride] for i in range(0, height * stride, stride)]
                    if struct.unpack_from("<i", shot.read_bytes(), 22)[0] > 0:
                        rows.reverse()  # positive BMP height stores the bottom row first

                    # The bar starts at the full-width divider, above its fill.
                    divider = height - 56
                    self.assertGreater(rows[divider].count(bytes.fromhex("2d231c")), width * .95)
                    self.assertGreater(rows[divider + 1].count(bytes.fromhex("211812")), width * .95)
                    # Look for BOTH horizontal strokes in the right column. With
                    # the bottom clipped, the top alone still clears the divider.
                    # The 44 px button has a 3 px gap and a 3 px ring on each side.
                    blue = bytes.fromhex("f09f6b")
                    bands = {y for y in range(height // 2, divider)
                             if rows[y][width // 2 * step:].count(blue) >= 80}
                    strokes = {y for y in bands if {y + 1, y + 2} <= bands}
                    self.assertTrue(any(y + 53 in strokes for y in strokes),
                                    f"Missing full PLAY MODE ring above {divider}: {sorted(bands)}")

        # The step above must bring the Fonts card (player_app_font_note), the layout change
        # this test is about: Up from Play mode reaches one of its buttons before PLAY.
        fonts = {str(0x200E), str(0x200F)}  # PLAYER_UI_ID_TITLE_FONT_NOTE_GET / _HIDE
        run = self.next_ui_run(
            "ready", down + ("KEY_RETURN", "WAIT_MS=300", "KEY_UP", "WAIT_MS=300"),
            width=1280, height=720, post_build_ready=True, wait_background=True,
            settings=settings)
        trail = self.focus_trail(run)
        self.assertEqual(self.play_badges(run, "TEST00006"),
                         [("Ace", "Ace"), ("none", "Library default")])
        self.assertIn(trail[-1], fonts, f"no Fonts card below PLAY: {trail}")

    def test_next_ui_play_mode_step_keeps_a_later_move(self) -> None:
        """#4268. A move right after Enter on Play mode wins over the reveal that the step asks
        for: the mode steps once, focus stays on Enhanced options, and the next Enter opens
        them instead of stepping the mode again."""
        # Right in the very next frame, with no wait: the harness sends one scripted step per
        # main-loop pass (player_ui_test_step_script) and draws every pass, so a key and the
        # next one meet in one frame only when nk_ui holds input for a new layout (the
        # held-release case, test_next_ui_play_mode_step_in_a_frame_with_a_later_move).
        # Every other key waits for a frame laid out after the one before (WAIT_LAID_OUT), not
        # a fixed time: on a busy PC a key could land before the title page was ready (#4995).
        settings = {"text_size": 125,
                    "title_play": {"TEST00006": {"mode": "ace", "logic_60": "off"}}}
        events = ("WAIT_LAID_OUT=5000", "KEY_RETURN", "WAIT_LAID_OUT=5000", "KEY_DOWN",
                  "WAIT_LAID_OUT=5000", "KEY_RETURN", "KEY_RIGHT", "WAIT_LAID_OUT=5000",
                  "KEY_RETURN", "WAIT_VIEW=ace_settings,10000", "WAIT_MS=150")
        run = self.next_ui_run(
            "ready", events, width=1280, height=720, post_build_ready=True,
            wait_background=True, settings=settings,
            enhancement_packages={"TEST00006": "display-smoke-v1"})
        trail = self.focus_trail(run)
        self.assertEqual(self.play_badges(run, "TEST00006"),
                         [("Ace", "Ace"), ("none", "Library default")],
                         "Enter stepped the mode once; the second Enter did not step it again")
        self.assertIn(self.TITLE_PLAY_OPTIONS, trail, trail)
        moved = trail.index(self.TITLE_PLAY_OPTIONS)
        self.assertEqual(trail[moved - 1], self.TITLE_PLAY_MODE, trail)
        self.assertNotIn(self.TITLE_PLAY_MODE, trail[moved:], "focus went back to Play mode")
        modes = [page.get("mode") for page in self.enhanced_pages(run)
                 if page.get("title") == "TEST00006"]
        self.assertTrue(modes and all(str(mode).startswith("Library") for mode in modes),
                        f"Enter on Enhanced options opens them in the new mode: {modes}")

    def test_next_ui_right_from_enhanced_options_reaches_the_60_fps_switch(self) -> None:
        """#4530 review: the game page's 60 FPS switch is not as wide as the button it
        replaced, so where Play mode shares the ENHANCEMENTS card's row the switch can start
        its next line (at 1312 x 800 with 125% text). A game with a usable Ace package has
        Play mode beside PLAY (#4263), so its row is Enhanced options and the switch, on one
        line at 1312 and 1320 x 800; the wrapped row is test_title_ace_row_keeps_its_order in
        tests/native/test_player_screens.c. Play mode stepped to Ace, then Tab to Enhanced
        options, Right reaches the switch and Enter turns 60 FPS game logic on: it never opens
        Enhanced options instead."""
        settings = {"text_size": 125,
                    "title_play": {"TEST00006": {"mode": "authentic", "logic_60": "off"}}}
        events = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "KEY_RIGHT", "WAIT_MS=200",
                  "KEY_RETURN", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.ACE_TO_OPTIONS,
                  "KEY_RIGHT", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=350")
        wrapped: dict[int, bool] = {}
        for width in (1312, 1320):
            with self.subTest(width=width):
                run = self.next_ui_run(
                    "ready", events, width=width, height=800, post_build_ready=True,
                    ace_ready=True, wait_background=True, settings=settings,
                    enhancement_packages={"TEST00006": "display-smoke-v1"})
                self.assertEqual(self.play_badges(run, "TEST00006")[-1], ("Ace", "Ace"),
                                 "Play mode stepped Authentic, Enhanced, Ace")
                trail = self.focus_trail(run)
                self.assertIn(self.TITLE_PLAY_MODE, trail, trail)
                self.assertEqual(trail[-2:], [self.TITLE_PLAY_OPTIONS, self.TITLE_60FPS], trail)
                self.assertNotIn("ace_settings", [view for view, _ in self.screens(run)],
                                 "Enter did not open Enhanced options")
                saved = run["settings"]
                assert isinstance(saved, dict), saved
                self.assertEqual(saved.get("title_play"), {"TEST00006": {"mode": "ace"}},
                                 "Enter turned 60 FPS game logic on (no saved off)")
                # Where each stood when Right moved between them (Enter then relabels the
                # switch ON, which changes its width).
                frames = run["frames"]
                assert isinstance(frames, list)
                drawn = [frame.get("next_focus_rect") for frame in frames
                         if frame["next_focus"] == self.TITLE_60FPS and frame.get("next_focus_rect")]
                self.assertTrue(drawn, "the switch has a drawn place")
                x, y, w, h = (int(part) for part in str(drawn[0]).split(","))
                self.assertTrue(w > 0 and h > 0 and x + w <= width and y + h <= 800, drawn[0])
                options = [frame.get("next_focus_rect") for frame in frames
                           if frame["next_focus"] == self.TITLE_PLAY_OPTIONS
                           and frame.get("next_focus_rect")]
                self.assertTrue(options, "Enhanced options has a drawn place")
                wrapped[width] = y > int(str(options[-1]).split(",")[1])
        self.assertEqual(wrapped, {1312: False, 1320: False},
                         "with Play mode beside PLAY the switch sits beside Enhanced options")

    def test_next_ui_down_to_60_fps_and_up_to_enhanced_options(self) -> None:
        """At 1444 to 1448 x 800 with 150% text the old button wrapped just before the
        narrower switch would, so with Play mode in the row Down from Enhanced options
        reaches the wrapped switch and Up comes back (test_title_ace_vertical_wrap in
        tests/native/test_player_screens.c). A game with a usable Ace package has Play mode
        beside PLAY (#4263), and its row of Enhanced options and the switch stays on one line
        there: Right reaches the switch, Left comes back, and Enter turns it on."""
        settings = {"text_size": 150,
                    "title_play": {"TEST00006": {"mode": "authentic", "logic_60": "off"}}}
        events = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "KEY_RIGHT", "WAIT_MS=200",
                  "KEY_RETURN", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.ACE_TO_OPTIONS,
                  "KEY_RIGHT", "WAIT_MS=200", "KEY_LEFT", "WAIT_MS=200", "KEY_RIGHT",
                  "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=350")
        for width in (1444, 1448):
            with self.subTest(width=width):
                run = self.next_ui_run(
                    "ready", events, width=width, height=800, post_build_ready=True,
                    ace_ready=True, wait_background=True, settings=settings,
                    enhancement_packages={"TEST00006": "display-smoke-v1"})
                trail = self.focus_trail(run)
                self.assertIn(self.TITLE_PLAY_MODE, trail, trail)
                self.assertEqual(trail[-4:], [self.TITLE_PLAY_OPTIONS, self.TITLE_60FPS,
                                              self.TITLE_PLAY_OPTIONS, self.TITLE_60FPS], trail)
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertNotIn(self.ROUTE_ANDROID, [frame["next_route"] for frame in frames])
                saved = run["settings"]
                assert isinstance(saved, dict), saved
                self.assertEqual(saved.get("title_play"), {"TEST00006": {"mode": "ace"}},
                                 "Enter on the switch turned 60 FPS game logic on")

    def test_next_ui_play_mode_step_in_a_frame_with_a_later_move(self) -> None:
        """#4268. A click on Play mode and a move away taken in the same frame: the mode
        steps, focus stays where the move took it, and the next Enter opens Enhanced
        options instead of stepping the mode again."""
        # Enter steps Ace to Library default, which brings the Fonts card the frame after. A
        # press on Play mode in that frame registers the card's buttons before their first
        # layout, so nk_ui_begin holds the release one frame and takes it with the Down
        # that follows: release and move share a frame. At 150 % text Play mode overlaps
        # (700, 616) in both layouts, and Enhanced options sits below it; Right finds
        # nothing beside Play mode while its label reads Library default. No package of its
        # own, so Play mode stays in the ENHANCEMENTS card (with one it sits beside PLAY).
        settings = {"text_size": 150,
                    "title_play": {"TEST00006": {"mode": "ace", "logic_60": "off"}}}
        events = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", "KEY_DOWN", "WAIT_MS=300",
                  "MOUSE_MOVE=700,616", "WAIT_MS=100", "KEY_RETURN", "MOUSE_DOWN", "MOUSE_UP",
                  "KEY_DOWN", "WAIT_MS=350", "KEY_RETURN", "WAIT_MS=350")
        run = self.next_ui_run(
            "ready", events, width=1280, height=720, post_build_ready=True,
            wait_background=True, settings=settings)
        self.assertEqual([mode for _, mode in self.play_badges(run, "TEST00006")],
                         ["Ace", "Library default", "Authentic"],
                         "Enter and the click each stepped the mode; the last Enter did not")
        # The badge shows a step in the frame after it. The click's step must show after the
        # Down's frame, so the release was held and taken with the Down.
        step = 0
        down = events.index("MOUSE_UP") + 2  # script_step counts steps from 1
        for line in str(run["stdout"]).splitlines():
            frame = re.search(r"\] frame=\d+ .* script_step=(\d+) ", line)
            if frame:
                step = int(frame.group(1))
            elif "disc=TEST00006 badge=none chosen=Authentic" in line:
                break
        self.assertEqual(step, down, "the click's release and the Down share one frame")
        trail = self.focus_trail(run)
        self.assertIn(self.TITLE_PLAY_OPTIONS, trail, trail)
        moved = trail.index(self.TITLE_PLAY_OPTIONS)
        self.assertEqual(trail[moved - 1], self.TITLE_PLAY_MODE, trail)
        self.assertNotIn(self.TITLE_PLAY_MODE, trail[moved:], "focus went back to Play mode")
        self.assertEqual([page.get("mode") for page in self.enhanced_pages(run)
                          if page.get("title") == "TEST00006"], ["Authentic"],
                         "Enter on Enhanced options opens them in the mode the click chose")

    def test_next_ui_enhanced_page_mode_cycles_without_unavailable_ace(self) -> None:
        """Review #2644 D3: on the page of a game with no package of its own, the Play mode row
        steps Library default, Authentic and Enhanced and never stops at Ace, which that game
        cannot use: the select button, Right and a controller's d-pad all go round the three."""
        to_mode = (*self.OPEN_FIRST, *self.DOWN_TO_PLAY_MODE, *self.TO_PLAY_OPTIONS,
                   "KEY_RETURN", "WAIT_MS=250", "KEY_DOWN", "WAIT_MS=80")
        leave = ("KEY_ESCAPE", "WAIT_MS=150")
        for name, step in (("select", "KEY_RETURN"), ("right", "KEY_RIGHT"),
                           ("d-pad", "PAD_DPAD_RIGHT")):
            with self.subTest(step=name):
                run = self.next_ui_run("library", to_mode + (step, "WAIT_MS=120") * 4 + leave,
                                       wait_background=True, settings=self.LIBRARY_ENHANCED)
                self.assertIn(self.SETTINGS_FOCUS["ace_mode"], self.focus_trail(run),
                              "Down from Graphics preset is the Play mode row")
                pages = [page for page in self.enhanced_pages(run)
                         if page.get("title") == "TEST00005"]
                self.assertEqual([page.get("mode") for page in pages],
                                 ["Library (Enhanced)", "Authentic", "Enhanced",
                                  "Library (Enhanced)", "Authentic"],
                                 "four steps go round the three modes this game has")
                self.assertEqual(self.title_play(run).get("TEST00005"), {"mode": "authentic"},
                                 "the fourth step is saved for that game")
        back = self.next_ui_run("library", to_mode + ("KEY_LEFT", "WAIT_MS=120") * 2 + leave,
                                wait_background=True, settings=self.LIBRARY_ENHANCED)
        self.assertEqual([page.get("mode") for page in self.enhanced_pages(back)
                          if page.get("title") == "TEST00005"],
                         ["Library (Enhanced)", "Enhanced", "Authentic"],
                         "Left goes round the other way, past Ace as well")

    def test_next_ui_enhanced_page_steps_from_a_saved_ace_without_its_package(self) -> None:
        """Audit 2026-11-17, F-a919f78f: a game saved as Ace whose package has gone shows Ace
        on its page, which its three modes do not list. Right and Left step from where Ace
        sits, after Enhanced, as the select button does: Right is Library default, Left is
        Enhanced (Right stepped from Library, to Authentic). Its Ace-only rows stay dimmed:
        Right and Enter on Controls' Analog stick row change nothing."""
        # fps_cap marks the file as the settings the run reads back, changed or not.
        settings = {**self.LIBRARY_ENHANCED, "fps_cap": -1,
                    "title_play": {"TEST00005": {"mode": "ace"}}}
        # By Tab (TITLE_TO_PLAY_MODE) to the ENHANCEMENTS card's Play mode, one more to
        # Enhanced options (the card lays its buttons out otherwise for a saved Ace with no
        # package).
        to_mode = (*self.OPEN_FIRST, *self.TITLE_TO_PLAY_MODE, "KEY_TAB", "WAIT_MS=80",
                   "KEY_RETURN", "WAIT_MS=250", "KEY_DOWN", "WAIT_MS=80")
        leave = ("KEY_ESCAPE", "WAIT_MS=150")
        for step, mode, saved in (("KEY_RIGHT", "Library (Enhanced)", "library"),
                                  ("KEY_LEFT", "Enhanced", "enhanced")):
            with self.subTest(step=step):
                run = self.next_ui_run("library", to_mode + (step, "WAIT_MS=120") + leave,
                                       wait_background=True, settings=settings)
                self.assertIn(self.SETTINGS_FOCUS["ace_mode"], self.focus_trail(run),
                              "Down from Graphics preset is the Play mode row")
                pages = [page for page in self.enhanced_pages(run)
                         if page.get("title") == "TEST00005"]
                self.assertEqual([page.get("mode") for page in pages], ["Ace", mode],
                                 "one step from the saved Ace")
                self.assertEqual(self.title_play(run).get("TEST00005", {}).get("mode", "library"),
                                 saved, "the step is saved for that game")
        stick = self.enhanced_row_focus(self.ENHANCED_PART_KEYS.index("stick"))
        dimmed = self.next_ui_run(
            "library",
            to_mode + ("KEY_DOWN", "WAIT_MS=80") + ("KEY_E", "WAIT_MS=80") * 3 +
            ("KEY_DOWN", "WAIT_MS=80", "KEY_RIGHT", "WAIT_MS=120", "KEY_RETURN", "WAIT_MS=120") +
            leave,
            wait_background=True, settings=settings)
        self.assertIn(stick, self.focus_trail(dimmed), "Down from the Controls tab is its row")
        self.assertEqual(self.title_play(dimmed).get("TEST00005"), {"mode": "ace"},
                         "an Ace-only row of a game with no package changes nothing")

    def open_play_options_page(self, default: str) -> tuple[str, ...]:
        """Keys that open a game's Settings > Enhanced page from the library: its Play mode
        row is one Down below PLAY, or two when the Fonts note is there (an Authentic default,
        without PSP fonts), and Right from it is Enhanced options."""
        down = self.DOWN_PAST_FONTS if default == "authentic" else self.DOWN_TO_PLAY_MODE
        return (*self.OPEN_FIRST, *down, *self.TO_PLAY_OPTIONS, "KEY_RETURN", "WAIT_MS=200")

    def test_deferred_enhanced_choices_belong_to_the_exposed_page(self) -> None:
        """#4478: the redraw takes Right, then navigation may precede the ordinary frame."""
        for row, steps, default, saved in (
            ("mode", 1, "authentic", {"mode": "authentic"}),
            ("part", 3, "enhanced", {"mode": "library", "af": "16"}),
        ):
            settings = {"fps_cap": 0, "enhanced": {"default": default, "af": "8"}}
            page = self.open_play_options_page(default)
            focus = page + ("KEY_DOWN", "WAIT_MS=80") * steps
            before = self.next_ui_run("library", focus, wait_background=True, settings=settings)
            self.assertIsInstance(before["settings_json"], bytes)
            for target in ("TEST00006", "close", "TEST00005", ""):
                with self.subTest(row=row, target=target):
                    run = self.next_ui_run(
                        "library", (*focus, "MODAL_EXPOSE_AFTER_RIGHT", "WAIT_MS=150"),
                        wait_background=True, settings=settings,
                        env_extra={"NK_UI_TEST_AFTER_EXPOSE": target})
                    self.assertIn("modal_expose presents_before=", str(run["stdout"]))
                    pages = self.enhanced_pages(run)
                    self.assertEqual(pages[0]["title"], "TEST00005")
                    if target == "close":
                        self.assertEqual(self.screens(run)[-1][0], "library")
                    else:
                        self.assertEqual(pages[-1]["title"], target or "TEST00005")
                    if target:
                        self.assertEqual(run["settings_json"], before["settings_json"],
                                         "a stale choice must leave the entire file untouched")
                    else:
                        self.assertEqual(self.title_play(run), {"TEST00005": saved})

    def test_deferred_enhanced_cycles_belong_to_the_exposed_page(self) -> None:
        """#4555: the same page guard covers the two CYCLE choices, and a dropped choice says so."""
        for row, steps, default in (("mode", 1, "authentic"), ("part", 3, "enhanced")):
            settings = {"fps_cap": 0, "enhanced": {"default": default, "af": "8"}}
            page = self.open_play_options_page(default)
            focus = page + ("KEY_DOWN", "WAIT_MS=80") * steps
            before = self.next_ui_run("library", focus, wait_background=True, settings=settings)
            self.assertIsInstance(before["settings_json"], bytes)
            for target in ("TEST00006", "close", "TEST00005", ""):
                with self.subTest(row=row, target=target):
                    run = self.next_ui_run(
                        "library", (*focus, "MODAL_EXPOSE_AFTER_RETURN", "WAIT_MS=150"),
                        wait_background=True, settings=settings,
                        env_extra={"NK_UI_TEST_AFTER_EXPOSE": target})
                    stdout = str(run["stdout"])
                    self.assertIn("modal_expose presents_before=", stdout)
                    if target:
                        self.assertEqual(run["settings_json"], before["settings_json"],
                                         "a stale cycle must leave the entire file untouched")
                        self.assertIn("held_action_dropped", stdout)
                        self.assert_held_drop_logged(run, None)
                    else:
                        self.assertNotEqual(run["settings_json"], before["settings_json"],
                                            "a cycle from the page that is still open is applied")
                        self.assertNotIn("held_action_dropped", stdout)

    def test_next_ui_title_enhanced_options_are_that_games_and_back_returns(self) -> None:
        """#2055: Enhanced options opens Settings > Enhanced for that game: its rows show the
        game's own values and change only them, and Escape returns to its title page with
        Enhanced options focused."""
        settings_with_auto_load = {"enhanced": {**self.LIBRARY_ENHANCED["enhanced"], "load": "auto"}}
        run = self.next_ui_run(
            "library",
            (*self.OPEN_FIRST, *self.DOWN_TO_PLAY_MODE, *self.TO_PLAY_OPTIONS,
             "KEY_RETURN", "WAIT_MS=200",
             # Down from Graphics preset: Play mode, the Picture tab, then its first row.
             *(("KEY_DOWN", "WAIT_MS=80") * 3),
             "KEY_RETURN", "WAIT_MS=120", "KEY_RETURN", "WAIT_MS=120",
             "KEY_ESCAPE", "WAIT_MS=200"),
            wait_background=True, settings=settings_with_auto_load)
        trail = self.focus_trail(run)
        self.assertIn(self.TITLE_PLAY_OPTIONS, trail, "Right reaches Enhanced options")
        self.assertIn(self.ENHANCED_PAGE_PART, trail, "Down reaches the first part's row")
        self.assertIn("ace_settings", [view for view, _ in self.screens(run)])
        pages = self.enhanced_pages(run)
        self.assertTrue(pages, run["stdout"])
        self.assertEqual({page["title"] for page in pages}, {"TEST00005"},
                         "the page is that game's")
        self.assertEqual(pages[0]["af"], "Library (16x)", "a part follows the library first")
        self.assertEqual(pages[0]["load"], "Library (Automatic)",
                         "a title in Enhanced follows Automatic loading without an Ace package")
        self.assertIn(catalog_text("ADAPTER_ACE_PACKAGE_REQUIRED"), pages[0]["sentence"],
                      "a game with no package of its own says why it has no Ace")
        self.assertEqual(pages[-1]["af"], "8x", "the row shows the game's own value")
        title_play = self.title_play(run)
        self.assertEqual(title_play, {"TEST00005": {"mode": "library", "af": "8"}})
        settings = run["settings"]
        assert isinstance(settings, dict)
        self.assertEqual(settings["enhanced"]["af"], "16", "the library's value is kept")
        last = run["frames"][-1]  # type: ignore[index]
        self.assertEqual((last["view"], last["next_route"]), ("library", "2"),
                         "Escape returns to the title page, not Settings")
        self.assertEqual(last["next_focus"], self.TITLE_PLAY_OPTIONS,
                         "with Enhanced options focused")

    def test_next_ui_enhanced_options_do_nothing_while_a_game_runs(self) -> None:
        """#2055: while a game runs, the title page's Enhanced options and Play mode change
        nothing (NK_UI_TEST_GAME_RUNNING fakes the running game)."""
        run = self.next_ui_run(
            "library",
            (*self.OPEN_FIRST, *self.DOWN_TO_PLAY_MODE, "KEY_RETURN", "WAIT_MS=120",
             *self.TO_PLAY_OPTIONS, "KEY_RETURN", "WAIT_MS=200", "CLOSE", "CLOSE"),
            wait_background=True,
            env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006",
                       "NK_UI_TEST_MESSAGEBOX_FAIL": "1"})
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertTrue(all(frame["game_running"] == "1" for frame in frames))
        self.assertEqual({view for view, _ in self.screens(run)}, {"library"},
                         "Enhanced options opens nothing while a game runs")
        self.assertEqual([mode for _, mode in self.play_badges(run, "TEST00005")],
                         ["Library default"], "Play mode changes nothing while a game runs")

    def smooth_at_60_run(self, title: dict[str, str],
                         to_options: tuple[str, ...]) -> tuple[list[str], dict[str, str]]:
        """The packaged TEST00006 with smooth motion on in the library and `title` as its own
        play choice: its title page's play lines, then its Settings > Enhanced page, which
        `to_options` reaches from the title page's first focus."""
        settings = {"enhanced": {**self.LIBRARY_ENHANCED["enhanced"], "smooth": "x2"},
                    "title_play": {"TEST00006": title}}
        run = self.next_ui_run(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *to_options,
                      "KEY_RETURN", "WAIT_MS=300"),
            post_build_ready=True, wait_background=True, settings=settings,
            enhancement_packages={"TEST00006": "display-smoke-v1"})
        trail = [hex(int(focus)) for focus in self.focus_trail(run)]
        self.assertIn(hex(int(self.TITLE_PLAY_OPTIONS)), trail, trail)
        lines = re.findall(r"next_ui_title_play_line disc=TEST00006 line=(.+)",
                           str(run["stdout"]))
        pages = self.enhanced_pages(run)
        # The title page's arrows move by layout, so a path that stops on another control
        # (Play mode steps the mode instead) shows here with the focus trail.
        self.assertTrue(lines and pages, f"Enhanced options not opened; focus trail {trail}")
        self.assertEqual(pages[-1]["title"], "TEST00006", run["stdout"])
        return lines, pages[-1]

    @staticmethod
    def enhancement_tags(run: dict[str, object], disc: str) -> list[str]:
        """Each tag the ENHANCEMENTS card took for `disc`, in order, from the title model."""
        return re.findall(r"next_ui_enhancement_tag disc=" + re.escape(disc) + r" tag=(\S+)",
                          str(run["stdout"]))

    def test_next_ui_enhancement_tag_reads_optional_only_for_the_released_shipped_package(
            self) -> None:
        """Contract section 9.10 (#1732): the ENHANCEMENTS card's tag comes from where the
        title's package was found. A package in the source tree's assets/enhancements that
        declares "experimental": false reads Optional; the same package without the flag, or
        a copy in the user's data folder that declares it, reads Experimental."""
        # The "ready" fixture reads the title's package when its play mode changes, so the run
        # opens the title and steps Play mode once (to Authentic; the card stays for the package).
        events = ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.DOWN_PAST_FONTS,
                  "KEY_RETURN", "WAIT_MS=200")
        package = {"id": "fixture-60hz", "target_title_id": "display-smoke-v1"}
        released = {"experimental": False}
        own = self.next_ui_run("ready", events, post_build_ready=True, wait_background=True,
                               enhancement_packages={"TEST00006": "display-smoke-v1"},
                               enhancement_package_fields=released)
        self.assertEqual(self.enhancement_tags(own, "TEST00006")[-1:], ["Experimental"],
                         own["stdout"])
        with tempfile.TemporaryDirectory(prefix=".shipped-package-", dir=ROOT) as tmp:
            source = Path(tmp)
            (source / "tools").mkdir()
            (source / "tools" / "nk_cli.py").write_text("# fixture\n", encoding="utf-8")
            shipped = source / "assets" / "enhancements"
            shipped.mkdir(parents=True)
            leaf = shipped / "test00006-60hz.json"
            for fields, tag in ((released, "Optional"), ({}, "Experimental")):
                leaf.write_text(json.dumps({**package, **fields}), encoding="utf-8")
                run = self.next_ui_run("ready", events, post_build_ready=True,
                                       wait_background=True,
                                       env_extra={"NK_INSTALL_ROOT": str(source)})
                self.assertEqual(self.enhancement_tags(run, "TEST00006")[-1:], [tag],
                                 run["stdout"])

    def test_next_ui_smooth_motion_says_why_it_is_off_at_60_fps(self) -> None:
        """Contract 10.5 (#2085; #2074 delta review B1): a game launched with its 60 FPS game
        logic runs with smooth motion off, and its launch line says smooth=off. Its title page
        and its Settings > Enhanced page say so and why, instead of showing smooth motion on;
        with that logic off, both show the choice as it is."""
        # The "ready" fixture does not read the saved Ace's package at start, so PLAY is
        # disabled and the title page opens on Saves; Down from there reaches Enhanced options,
        # the control below it in the ENHANCEMENTS row.
        lines, page = self.smooth_at_60_run({"mode": "ace"}, ("KEY_DOWN", "WAIT_MS=80"))
        self.assertIn("Ace for this game: 60 FPS game logic", lines[-1])
        self.assertIn("Smooth motion is off while it runs at 60 FPS", lines[-1])
        self.assertEqual(page["smooth"], "Off (this game runs at 60 FPS)")

        lines, page = self.smooth_at_60_run({"mode": "ace", "logic_60": "off"},
                                            (*self.DOWN_TO_PLAY_MODE, *self.TO_PLAY_OPTIONS))
        self.assertNotIn("60 FPS game logic", lines[-1])
        self.assertIn("smooth motion", lines[-1], "smooth motion is among the parts on")
        self.assertNotIn("Smooth motion is off", lines[-1])
        self.assertEqual(page["smooth"], "Library (On)")

    EVERY_PART_ON = {"default": "enhanced", "af": "16", "text": "on", "readout": "on",
                     "notice": "on", "wide": "fill", "smooth": "x2", "sas": "sinc", "tess": "2",
                     "cull": "on", "upscale": "fsr1"}
    EVERY_PART_WORDS = ("16x texture filtering", "crisp system text", "speed readout",
                        "game badge", "widescreen", "clean pitched sound", "2x finer patches",
                        "wider culling", "sharper enlarging")

    def every_part_play_line(self, title: dict[str, str]) -> str:
        """The title page's play line for the packaged TEST00006 with every Enhanced part on in
        the library and `title` as its own play choice: the line player_ui_nk.c builds."""
        settings = {"enhanced": dict(self.EVERY_PART_ON), "title_play": {"TEST00006": title}}
        run = self.next_ui_run(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300"),
            post_build_ready=True, wait_background=True, settings=settings,
            enhancement_packages={"TEST00006": "display-smoke-v1"})
        lines = re.findall(r"next_ui_title_play_line disc=TEST00006 line=(.+?)\r?$",
                           str(run["stdout"]), re.M)
        self.assertTrue(lines, run["stdout"])
        return lines[-1]

    def test_next_ui_play_line_names_every_part(self) -> None:
        """The game page's play line with every part on names each one and ends whole: on main
        the parts list (160 bytes) cut "sharper enlarging" to "sharper e", and the Ace line (256 bytes) was
        cut mid-word, with no ellipsis for the page test to see."""
        enhanced = self.every_part_play_line({"mode": "enhanced"})
        self.assertTrue(enhanced.startswith("Enhanced for this game: "), enhanced)
        self.assertTrue(enhanced.endswith("smooth motion, clean pitched sound, 2x finer patches, "
                                          "wider culling, sharper enlarging."), enhanced)
        for words in self.EVERY_PART_WORDS:
            self.assertIn(words, enhanced)
        ace = self.every_part_play_line({"mode": "ace"})
        self.assertTrue(ace.startswith("Ace for this game: 60 FPS game logic, "), ace)
        self.assertTrue(ace.endswith("Smooth motion is off while it runs at 60 FPS: this build "
                                     "smooths only 30 FPS games."), ace)
        for words in self.EVERY_PART_WORDS:
            self.assertIn(words, ace)

    def test_next_ui_play_line_names_texture_scaling_and_smart_2d(self) -> None:
        """The game page's play line names Texture scaling with its factor and the Smart 2D filter
        (with its capital D) when the settings file turns them on, at the library's level and at
        the title's own, and names neither while they are off."""
        def play_line(enhanced: dict[str, str], title: dict[str, str]) -> str:
            settings = {"enhanced": {"default": "enhanced", **enhanced},
                        "title_play": {"TEST00006": title}}
            run = self.next_ui_run(
                "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300"),
                post_build_ready=True, wait_background=True, settings=settings,
                enhancement_packages={"TEST00006": "display-smoke-v1"})
            lines = re.findall(r"next_ui_title_play_line disc=TEST00006 line=(.+?)\r?$",
                               str(run["stdout"]), re.M)
            self.assertTrue(lines, run["stdout"])
            return str(lines[-1])

        off = play_line({}, {"mode": "enhanced"})
        self.assertTrue(off.startswith("Enhanced for this game: "), off)
        self.assertNotIn("texture scaling", off)
        self.assertNotIn("smart 2", off)
        library = play_line({"texscale": "4", "smart2d": "on"}, {"mode": "enhanced"})
        self.assertTrue(library.endswith("4x texture scaling, smart 2D filter."), library)
        own = play_line({"texscale": "4", "smart2d": "on"},
                        {"mode": "enhanced", "texscale": "6", "smart2d": "off"})
        self.assertTrue(own.endswith("6x texture scaling."), own)
        self.assertNotIn("smart 2", own)

    def culling_play_line(self, steps: int, culling: dict[str, object]) -> str:
        """The packaged TEST00006's play line with every part on in the library (Wider culling
        among them) and `culling` as its culling package, its own play mode stepped `steps`
        times from Authentic: once to Enhanced, which reads its packages (the "ready" fixture
        reads none at start, so Ace is offered only after that), twice to Ace."""
        settings = {"enhanced": dict(self.EVERY_PART_ON),
                    "title_play": {"TEST00006": {"mode": "authentic"}}}
        run = self.next_ui_run(
            "ready", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.DOWN_PAST_FONTS,
                      *(("KEY_RETURN", "WAIT_MS=200") * steps)),
            post_build_ready=True, wait_background=True, settings=settings,
            enhancement_packages={"TEST00006": "display-smoke-v1"},
            culling_packages={"TEST00006": culling})
        lines = re.findall(r"next_ui_title_play_line disc=TEST00006 line=(.+?)\r?$",
                           str(run["stdout"]), re.M)
        self.assertTrue(lines, run["stdout"])
        return lines[-1]

    def test_a_result_for_another_build_of_the_title_is_not_counted_as_its_check(
            self) -> None:
        """The frame record's titles_* counts use the player's own package key, the build
        variant included (player_runtime_package_cache_entry_is_for): turning Wider culling
        off in the library's Settings > Enhanced changes which build the Ace title launches,
        and the result checked for the culling build does not answer for the build without
        it. Counted by disc, title and executable alone, the stale result read as checked."""
        settings = {"enhanced": dict(self.EVERY_PART_ON),
                    "title_play": {"TEST00006": {"mode": "authentic"}}}
        culling = {"id": "fixture-cull", "target_title_id": "display-smoke-v1",
                   "category": "guest_memory_code_hook"}
        # Wider culling's place on Settings > Enhanced: its tab on the strip, its row under it.
        cull = self.ENHANCED_PART_KEYS.index("cull")
        tab = next(index for index, (_, parts) in enumerate(self.ENHANCED_GROUPS)
                   if cull in parts)
        row = self.ENHANCED_GROUPS[tab][1].index(cull)
        run = self.next_ui_run(
            "ready",
            # Open the title and step its Play mode to Enhanced, then Ace (with culling),
            # and let that build's check finish.
            ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300", *self.DOWN_PAST_FONTS,
             "KEY_RETURN", "WAIT_MS=200", "KEY_RETURN", "WAIT_MS=800",
             # Back to the library, Settings (F1), its Play mode row opens the library's
             # Settings > Enhanced. Down from Graphics preset is Play mode, then the active
             # tab; E moves along the strip to Wider culling's tab, Down reaches its row and
             # Enter turns it off.
             "KEY_ESCAPE", "WAIT_MS=200", "KEY_F1", "WAIT_MS=200", *self.OPEN_ENHANCED,
             *("KEY_DOWN", "WAIT_MS=50") * 2,
             *("KEY_E", "WAIT_MS=80") * tab, *("KEY_DOWN", "WAIT_MS=50") * (row + 1),
             "KEY_RETURN", "WAIT_MS=300"),
            post_build_ready=True, wait_background=True, settings=settings,
            enhancement_packages={"TEST00006": "display-smoke-v1"},
            culling_packages={"TEST00006": culling})
        self.assertIn(self.enhanced_row_focus(cull), self.focus_trail(run),
                      "the walk reaches Wider culling's row: " + str(run["stdout"]))
        play_lines = re.findall(r"next_ui_title_play_line disc=TEST00006 line=(.+?)\r?$",
                                str(run["stdout"]), re.M)
        self.assertTrue(play_lines and play_lines[-1].startswith("Ace for this game: ") and
                        "wider culling" in play_lines[-1], play_lines)
        # The first frame drawn with Wider culling off is the one the switch happened in.
        toggled = None
        seen_off = False
        for line in str(run["stdout"]).splitlines():
            if (line.startswith("[PLAYER_UI_TEST] next_ui_enhanced_page title=library") and
                    "|cull=Off|" in line):
                seen_off = True
            elif seen_off and line.startswith("[PLAYER_UI_TEST] frame="):
                toggled = parse_frames(line)[0]
                break
        self.assertIsNotNone(toggled, "Wider culling was not turned off: " + str(run["stdout"]))
        assert toggled is not None
        self.assertEqual(toggled["selected_disc"], "TEST00006", toggled)
        self.assertGreaterEqual(int(toggled["titles_pending"]) + int(toggled["titles_unclaimed"]),
                                1, f"the culling build's result counted as checked: {toggled}")

    def test_next_ui_play_line_names_an_unusable_culling_package(self) -> None:
        """Contract 11.3.6 (#2302): with Wider culling on in an Ace launch, a culling package the
        player cannot use leaves the title's other build in place, and the title page's play
        line says why by name instead of dropping it silently. A usable package, or a title on
        Enhanced, adds nothing to the line."""
        other_game = {"id": "fixture-cull", "target_title_id": "other-title",
                      "category": "guest_memory_code_hook"}
        ace = self.culling_play_line(2, other_game)   # Authentic -> Enhanced -> Ace
        self.assertTrue(ace.startswith("Ace for this game: "), ace)
        self.assertTrue(ace.endswith(" Wider culling does nothing in this game. Its culling "
                                     "package is for another game."), ace)
        usable = self.culling_play_line(2, {**other_game,
                                            "target_title_id": "display-smoke-v1"})
        self.assertTrue(usable.startswith("Ace for this game: "), usable)
        self.assertNotIn("Wider culling does nothing", usable)
        enhanced = self.culling_play_line(1, other_game)   # Authentic -> Enhanced
        self.assertTrue(enhanced.startswith("Enhanced for this game: "), enhanced)
        self.assertNotIn("Wider culling does nothing", enhanced)

    def test_focus_disc_import_recognizes_results_without_a_tier(self) -> None:
        """#4320: the Add game card uses the same recorded results as the library."""
        for disc, kind in (("ULUS10390", "1"), ("UCUS98744", "1"), ("SCAL00000", "2")):
            with self.subTest(disc=disc), tempfile.TemporaryDirectory(dir=ROOT) as tmp:
                iso = Path(tmp) / "synthetic.iso"
                create_test_iso_with_executables(
                    iso, build_plain_mips_elf(), disc_id=disc, title="Synthetic Disc",
                )
                run = self.next_ui_run(
                    "library", ("WAIT_VIEW=experimental|unsupported|supported|error,15000",
                                "WAIT_MS=100"),
                    drop_bytes=(iso.name, iso.read_bytes()),
                )
                card, _ = self.disc_card(run)
                self.assertEqual((card.get("kind"), card.get("add")), (kind, "1"), card)

    def test_focus_disc_reports_are_distinct_from_untested_games(self) -> None:
        """#4320: use the real library and title models with synthetic, unbuilt discs. A game
        nothing is known about has no words at all: its page shows no What to expect card."""
        for disc, evidence in (
            ("ULUS10390", "Bespin"), ("ULUS-10390", "Bespin"),
            ("UCUS98744", "tutorial"), ("UCUS-98744", "tutorial"),
            ("UCUS98701", "Story Mode"), ("UCUS-98701", "Story Mode"),
            ("SCAL00000", None),
        ):
            with self.subTest(disc=disc):
                run = self.run_player(
                    "library", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=100"),
                    library_titles=1, library_first_disc_id=disc, wait_background=True,
                )
                frames = run["frames"]
                assert isinstance(frames, list)
                expect = frames[-1]["next_expect"].replace("_", " ")
                if evidence is None:
                    self.assertEqual(expect, "none")
                else:
                    self.assertIn(evidence, expect)
                statuses = re.findall(r"next_ui_library_status index=0 status=([^\r\n]+)",
                                      str(run["stdout"]))
                self.assertTrue(statuses)
                self.assertEqual("Untested" in statuses, disc == "SCAL00000", statuses)

    def test_an_unrecorded_game_has_words_only_once_it_has_started(self) -> None:
        """#4320: with no compatibility record, a game the player has seen start keeps its What to
        expect words, and one it has not has none, imported as experimental or not."""
        identified, boots = 1, 4  # NkGameSupportStatus (src/core/nk_types.h)
        started = "This game starts, but no one has checked how far it plays. It may stop early."
        boundary = "Starts, then stops at a part Nakagawa does not support yet."
        for fields, expect in (
            ({"status": boots}, started),
            ({"status": identified}, "none"),
            ({"status": boots, "is_experimental": False}, boundary),
            ({"status": identified, "is_experimental": False}, "none"),
        ):
            with self.subTest(fields=fields):
                run = self.run_player(
                    "library", ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=100"),
                    library_titles=1, library_first_fields=fields, wait_background=True,
                )
                frames = run["frames"]
                assert isinstance(frames, list)
                self.assertEqual(frames[-1]["next_expect"].replace("_", " "), expect)

    def test_compatibility_records_carry_a_player_tier(self) -> None:
        """#1297, #4320: recorded Experimental results have no tier. Tennis is Playable.

        The category -> tier table itself is pinned against docs/COMPATIBILITY.md
        by test_player_screens.c; this checks the per-title records the
        launcher really uses."""
        run = self.run_player(
            "library", ("WAIT_MS=100",),
            env_extra={"NK_UI_TEST_REPORT_COMPATIBILITY": "1"},
        )
        records = {}
        for line in str(run["stdout"]).splitlines():
            match = re.match(
                r"\[PLAYER_UI_TEST\] compatibility key=(\S+) category_tier=(.+?) tier=(.+)$",
                line,
            )
            if match:
                records[match.group(1)] = (match.group(2), match.group(3))
        self.assertIn("UCUS98701", records, run["stdout"])
        for key in ("ULUS10390", "ULUS-10390", "UCUS98744", "UCUS-98744"):
            self.assertEqual(records.pop(key, None), ("none", "none"), key)
        tiers = {"Perfect", "Playable", "In-game", "Menu", "Title screen", "Won't boot"}
        for key, (category_tier, tier) in records.items():
            with self.subTest(key=key):
                self.assertIn(category_tier, tiers, "the record's docs category has a tier")
                self.assertIn(tier, tiers)
        self.assertEqual(records["UCUS98701"], ("Title screen", "Playable"))
        self.assertEqual(records["UCUS-98701"], ("Title screen", "Playable"))
        self.assertEqual(records["PAC-MAN_Championship_Edition"][1], "In-game")
        self.assertEqual(records["pspdev-phase5-v1"][1], "Won't boot")

    def test_title_page_while_the_game_runs(self) -> None:
        """#1297: the running game's title page follows the package, not the STOP GAME action.

        The drawn texts are checked by test_player_screens.c; this pins the
        state the launcher hands the screen."""
        cases = {
            "TEST00006": ("STOP_GAME", self.PACKAGE_RUNNING),
            "starting:TEST00006": ("STOP_GAME", self.PACKAGE_STARTING),
        }
        for running, (label, state) in cases.items():
            with self.subTest(running=running):
                last = self.title_frame_with_a_game_running(running)
                self.assertEqual(last["selected_disc"], "TEST00006")
                self.assertEqual(last["selected_runtime"], "1", "the package is ready")
                self.assertEqual(last["next_primary_label"], label)
                self.assertEqual(last["next_package"], state)
                self.assertNotIn("boundary", last["next_expect"])
        # Another game running leaves this title's package card alone.
        other = self.title_frame_with_a_game_running("TEST00001")
        self.assertEqual(other["next_package"], self.PACKAGE_READY)

    LEAVE_CANCEL = str(0x4413)  # PLAYER_UI_ID_LEAVE_CANCEL
    LEAVE_FULL_SCREEN = str(0x4414)  # PLAYER_UI_ID_LEAVE_FULL_SCREEN
    LEAVE_QUIT = str(0x4415)  # PLAYER_UI_ID_LEAVE_QUIT
    LIBRARY_VIEW, TITLE_VIEW = ("library", "1"), ("library", "2")
    LEAVE_VIEW = ("library", "14")  # PLAYER_UI_ROUTE_LEAVE

    def leave_run(self, *events: str, view: str = "library", **kwargs: object
                  ) -> tuple[dict[str, object], list[str], bool]:
        """A run, the focuses the leave question showed, and whether a choice quit the player:
        it then closed before the script's last steps."""
        script = ("WAIT_MS=100", *events, "WAIT_MS=200", "WAIT_MS=100")
        run = self.next_ui_run(view, script, **kwargs)
        frames = run["frames"]
        assert isinstance(frames, list)
        trail: list[str] = []
        for frame in frames:
            if frame["next_route"] == self.LEAVE_VIEW[1] and trail[-1:] != [frame["next_focus"]]:
                trail.append(frame["next_focus"])
        self.assertNotIn("QUIT_DIALOG", str(run["stdout"]), "no box a controller cannot answer")
        return run, trail, int(frames[-1]["script_step"]) < len(script)

    def test_back_at_the_library_asks_to_leave(self) -> None:
        """#5343: every Back at the library opens the question on Cancel; the next closes it."""
        for back in ("KEY_ESCAPE", "PAD_EAST", "KEY_AC_BACK", "KEY_BACKSPACE"):
            with self.subTest(back=back):
                run, trail, quit = self.leave_run(back, "WAIT_MS=100", back)
                self.assertEqual(self.screens(run),
                                 [self.LIBRARY_VIEW, self.LEAVE_VIEW, self.LIBRARY_VIEW])
                self.assertEqual((trail, quit), ([self.LEAVE_CANCEL], False))
        run, _, quit = self.leave_run("KEY_ESCAPE_HOLD", "WAIT_MS=100", "KEY_ESCAPE_REPEAT",
                                      "WAIT_MS=50", "KEY_ESCAPE_REPEAT", "KEY_ESCAPE_UP")
        self.assertEqual((self.screens(run), quit),
                         ([self.LIBRARY_VIEW, self.LEAVE_VIEW], False), "a held Esc asks once")
        run, _, quit = self.leave_run("KEY_ESCAPE", view="empty")
        self.assertEqual((self.screens(run)[-1], quit), (self.LEAVE_VIEW, False),
                         "a library with no games asks too")

    def test_cancel_returns_focus_to_the_same_control(self) -> None:
        """#5343: Cancel puts focus back where it was, not on the library's first control."""
        run, trail, quit = self.leave_run("KEY_RIGHT", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100",
                                          "KEY_RETURN")
        self.assertEqual((trail, quit), ([self.LEAVE_CANCEL], False))
        frames = run["frames"]
        assert isinstance(frames, list)
        asked = next(i for i, f in enumerate(frames) if f["next_route"] == self.LEAVE_VIEW[1])
        before = frames[asked - 1]["next_focus"]
        self.assertNotEqual(before, frames[0]["next_focus"], "the arrow moved the focus")
        self.assertEqual(frames[-1]["next_route"], self.LIBRARY_VIEW[1])
        self.assertEqual(frames[-1]["next_focus"], before)

    def test_android_offers_no_leave_full_screen(self) -> None:
        """#5343: Android's full-screen setting hides the system bars, so it has Cancel and Quit
        only: one Right from Cancel is Quit."""
        _, trail, quit = self.leave_run(
            "KEY_F11", "WAIT_MS=100", "KEY_ESCAPE", "WAIT_MS=100", "KEY_RIGHT", "WAIT_MS=100",
            "KEY_RETURN", env_extra={"NK_UI_TEST_ANDROID_LEAVE": "1"})
        self.assertEqual((trail, quit), ([self.LEAVE_CANCEL, self.LEAVE_QUIT], True))

    def test_back_on_a_games_page_goes_to_the_library_first(self) -> None:
        """#5343: a game's page always has the library to go back to; the next Back asks."""
        for select, back in (("KEY_RETURN", "KEY_ESCAPE"), ("PAD_SOUTH", "PAD_EAST")):
            with self.subTest(back=back):
                run, trail, quit = self.leave_run(select, "WAIT_MS=100", back, "WAIT_MS=100",
                                                     back)
                self.assertEqual(self.screens(run), [self.LIBRARY_VIEW, self.TITLE_VIEW,
                                                     self.LIBRARY_VIEW, self.LEAVE_VIEW])
                self.assertEqual((trail, quit), ([self.LEAVE_CANCEL], False))

    def test_the_leave_question_does_what_each_choice_says(self) -> None:
        """#5343, by keyboard alone and by controller alone (F11 only sets full screen up)."""
        for back, right, select in (("KEY_ESCAPE", "KEY_RIGHT", "KEY_RETURN"),
                                    ("PAD_EAST", "PAD_DPAD_RIGHT", "PAD_SOUTH")):
            with self.subTest(back=back, choice="cancel"):
                run, _, quit = self.leave_run(back, "WAIT_MS=100", select)
                self.assertEqual((self.screens(run)[-1], quit), (self.LIBRARY_VIEW, False))
            with self.subTest(back=back, choice="quit from a window"):
                _, trail, quit = self.leave_run(back, "WAIT_MS=100", right, "WAIT_MS=100",
                                                   select)
                self.assertEqual((trail, quit), ([self.LEAVE_CANCEL, self.LEAVE_QUIT], True))
            with self.subTest(back=back, choice="leave full screen"):
                run, trail, quit = self.leave_run(
                    "KEY_F11", "WAIT_MS=100", back, "WAIT_MS=100", right, "WAIT_MS=100", select,
                    "WAIT_MS=100", back, "WAIT_MS=100", right)
                self.assertEqual(self.screens(run), [self.LIBRARY_VIEW, self.LEAVE_VIEW] * 2)
                self.assertEqual((trail, quit),
                                 ([self.LEAVE_CANCEL, self.LEAVE_FULL_SCREEN, self.LEAVE_CANCEL,
                                   self.LEAVE_QUIT], False),
                                 "the second question is a window's, so the first left full screen")
            with self.subTest(back=back, choice="quit from full screen"):
                _, trail, quit = self.leave_run(
                    "KEY_F11", "WAIT_MS=100", back, "WAIT_MS=100", right, "WAIT_MS=100", right,
                    "WAIT_MS=100", select)
                self.assertEqual((trail, quit),
                                 ([self.LEAVE_CANCEL, self.LEAVE_FULL_SCREEN, self.LEAVE_QUIT],
                                  True))

    def test_the_leave_question_is_the_only_one_with_a_game_running(self) -> None:
        """#5343: a controller cannot answer the host's box, so quitting here never opens it."""
        def drawn(run: dict[str, object]) -> str:
            texts = re.findall(r"leave_text text=(.*)", str(run["stdout"]))
            self.assertTrue(texts, "the question's text was reported")
            return " ".join(texts[-1].split())

        run, trail, quit = self.leave_run(
            "PAD_EAST", "WAIT_MS=100", "PAD_DPAD_RIGHT", "WAIT_MS=100", "PAD_SOUTH",
            env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00005",
                       "NK_UI_TEST_MESSAGEBOX_FAIL": "1"})
        self.assertEqual((trail, quit), ([self.LEAVE_CANCEL, self.LEAVE_QUIT], True))
        self.assertIn("Nakagawa Test Program is still running. Quitting closes it, and anything "
                      "since the game's last save is lost.", drawn(run))
        run, _, _ = self.leave_run("PAD_EAST", "WAIT_MS=100")
        self.assertNotIn("is still running", drawn(run))

    def test_back_in_the_find_box_closes_only_its_keyboard(self) -> None:
        """#5343: the first Back closes the find box; the library's question needs another."""
        for back in ("KEY_ESCAPE", "PAD_EAST", "KEY_AC_BACK"):
            with self.subTest(back=back):
                run, trail, quit = self.leave_run("KEY_SLASH", "TEXT=synth", "WAIT_MS=100",
                                                     back)
                self.assertEqual((self.screens(run), trail, quit), ([self.LIBRARY_VIEW], [], False))
                run, _, _ = self.leave_run("KEY_SLASH", "TEXT=synth", "WAIT_MS=100", back,
                                           "WAIT_MS=100", back)
                self.assertEqual(self.screens(run), [self.LIBRARY_VIEW, self.LEAVE_VIEW])

    ADD_BUILD_VIEW = ("library", "15")  # PLAYER_UI_ROUTE_ADD_BUILD
    ADD_BUILD_CANCEL = str(0x4416)  # PLAYER_UI_ID_ADD_BUILD_CANCEL
    ADD_BUILD_ADD = str(0x4417)  # PLAYER_UI_ID_ADD_BUILD_ADD

    def add_build_run(self, *events: str, ask: str = "import") -> tuple[list[tuple[str, str]], list[str]]:
        """A run that opens a game's page, asks "Add this game build?" and gives events: the
        screens it showed, and the focuses the question had. The game has no package, so Add,
        which runs the player's own launch, ends on its "Game not ready" card."""
        run = self.next_ui_run(
            "library", ("WAIT_MS=500", "KEY_RETURN", "WAIT_MS=300", "WAIT_LAID_OUT=5000",
                        f"ASK_ADD_BUILD={ask}", "WAIT_MS=200", "WAIT_LAID_OUT=5000", *events,
                        "WAIT_MS=1500"), library_titles=1, wait_background=True, timeout=120.0)
        frames = run["frames"]
        assert isinstance(frames, list)
        focus = [frame["next_focus"] for frame in frames if frame["next_route"] == self.ADD_BUILD_VIEW[1]]
        return self.screens(run), [f for i, f in enumerate(focus) if i == 0 or focus[i - 1] != f]

    def test_a_game_build_is_added_only_after_add(self) -> None:
        """"Add this game build?" opens on Cancel. Cancel, Back, B and a press beside the card
        close it and the game's page is back with nothing started; Add starts the launch. By
        keyboard, controller, mouse and touch. A press on the card or on the bars closes nothing."""
        page = self.TITLE_VIEW
        beside, on_card, on_bar = "MOUSE_MOVE=30,360", "MOUSE_MOVE=640,345", "MOUSE_MOVE=30,10"
        no = {
            "keyboard Cancel": ("KEY_RETURN",), "Esc": ("KEY_ESCAPE",), "B": ("PAD_EAST",),
            "Android Back": ("KEY_AC_BACK",), "controller Cancel": ("PAD_SOUTH",),
            "a tap beside the card": (beside, "TOUCH_DOWN", "TOUCH_UP"),
            "a click beside the card": (beside, "MOUSE_DOWN", "MOUSE_UP"),
            "a click on Cancel": (f"MOUSE_ON={self.ADD_BUILD_CANCEL}", "MOUSE_DOWN", "MOUSE_UP"),
        }
        for label, events in no.items():
            for ask in ("import", "replace"):
                with self.subTest(answer=label, ask=ask):
                    screens, focus = self.add_build_run(*events, ask=ask)
                    self.assertEqual(focus[0], self.ADD_BUILD_CANCEL)
                    self.assertEqual(screens[-2:], [self.ADD_BUILD_VIEW, page])
        yes = {
            "keyboard": ("KEY_RIGHT", "WAIT_MS=100", "KEY_RETURN"),
            "controller": ("PAD_DPAD_RIGHT", "WAIT_MS=100", "PAD_SOUTH"),
            "touch": (f"MOUSE_ON={self.ADD_BUILD_ADD}", "TOUCH_DOWN", "TOUCH_UP"),
        }
        for label, events in yes.items():
            with self.subTest(add=label):
                screens, focus = self.add_build_run(*events)
                self.assertEqual(focus[0], self.ADD_BUILD_CANCEL)
                self.assertEqual(screens[-1][0], "error", "the launch ran, for a game with no package")
        # Leaving the app with Add in focus and coming back starts at Cancel again.
        screens, focus = self.add_build_run("KEY_RIGHT", "WAIT_MS=100", "FOCUS_LOST", "WAIT_MS=300",
                                            "FOCUS_GAINED", "WAIT_MS=300")
        self.assertEqual(focus, [self.ADD_BUILD_CANCEL, self.ADD_BUILD_ADD, self.ADD_BUILD_CANCEL])
        self.assertEqual(screens[-1], self.ADD_BUILD_VIEW)
        # A card over the question ends it, also with the focus on Add; the page is back after it.
        for card in ("ASK_ADD_BUILD=card-over", "ASK_ADD_BUILD=view-over"):
            with self.subTest(over=card):
                screens, focus = self.add_build_run(
                    "KEY_RIGHT", "WAIT_MS=100", card, "WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=300")
                self.assertEqual(focus, [self.ADD_BUILD_CANCEL, self.ADD_BUILD_ADD])
                self.assertEqual(screens.count(self.ADD_BUILD_VIEW), 1, f"it does not come back: {screens}")
                self.assertIn("error", [view for view, _ in screens])
                self.assertEqual(screens[-1][0], "library")
        for label, events in {"on the card": (on_card, "MOUSE_DOWN", "MOUSE_UP"),
                              "on the top bar": (on_bar, "MOUSE_DOWN", "MOUSE_UP"),
                              "beside, let go on the card": (beside, "MOUSE_DOWN", on_card, "MOUSE_UP"),
                              "on the card, let go beside": (on_card, "MOUSE_DOWN", beside, "MOUSE_UP")}.items():
            with self.subTest(press=label):
                screens, _ = self.add_build_run(*events)
                self.assertEqual(screens[-1], self.ADD_BUILD_VIEW, "the question stays")

    STOP_ROUTE = "6"  # PLAYER_UI_ROUTE_STOP
    STOP_KEEP = str(0x4411)  # PLAYER_UI_ID_STOP_KEEP

    def startup_stop_draws(self, events: str, *, android: bool = False) -> tuple[str, str]:
        """The same session file receives desktop stderr or Android's title log pump."""
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            path = Path(tmp) / "session.txt"
            path.write_bytes(("BOOT_EVENT phase=window_ready backend=vulkan\n" + events).encode())
            run = self.run_player(
                "ready",
                ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=800", "GAME_EXIT=0",
                 "WAIT_MS=300", "CLOSE"),
                post_build_ready=True, wait_background=True,
                env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006",
                           "NK_UI_TEST_GAME_EVENTS": str(path),
                           **({"NK_UI_TEST_ANDROID_TITLE": "1"} if android else {})},
            )
        draws = re.findall(r"title_draw running=(\d) (.*)", str(run["stdout"]))

        def page(running: str) -> str:
            pages = [" ".join(line.split()) for state, line in draws if state == running]
            self.assertTrue(pages, f"No title page with running={running}")
            return pages[-1]

        return page("1"), page("0")

    def test_startup_stop_notice_and_last_run(self) -> None:
        for source, ending in (("Windows", "\r\n"), ("Android title log", "\n")):
            with self.subTest(source=source):
                live, ended = self.startup_stop_draws(
                    "SEMANTIC_BOUNDARY: PGD_SETUP_UNAVAILABLE: synthetic detail" + ending,
                    android=source != "Windows")
                with self.subTest(view="notice"):
                    self.assertIn("This game needs something Nakagawa can't do yet", live)
                    self.assertIn("DETAILS", live.upper())
                    self.assertIn("PGD_SETUP_UNAVAILABLE", live)
                    self.assertIn("QUIT TO LIBRARY", live.upper())
                    self.assertNotIn("synthetic detail", live)
                with self.subTest(view="page"):
                    self.assertIn("STOPPED", ended.upper())
                    self.assertNotIn("READY", ended.upper())
                    self.assertIn("PGD_SETUP_UNAVAILABLE", ended)

    def test_startup_stop_opens_the_games_page_from_the_library(self) -> None:
        """#5593: the page was opened without naming its game, so with no page opened before it
        went straight back to the library."""
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            path = Path(tmp) / "session.txt"
            path.write_bytes(b"BOOT_EVENT phase=window_ready backend=vulkan\n"
                             b"SEMANTIC_BOUNDARY: PGD_SETUP_UNAVAILABLE: synthetic detail\n")
            run = self.run_player(
                "ready", ("WAIT_MS=1100", "GAME_EXIT=0", "WAIT_MS=500", "CLOSE"),
                post_build_ready=True, wait_background=True,
                env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006", "NK_UI_TEST_GAME_EVENTS": str(path),
                           "NK_UI_TEST_GAME_EVENTS_IN_LIBRARY": "1"})
        self.assertEqual(self.screens(run)[-1], ("ready_library", self.TITLE_VIEW[1]))
        draws = re.findall(r"title_draw running=0 (.*)", str(run["stdout"]))
        self.assertTrue(draws and "PGD_SETUP_UNAVAILABLE" in draws[-1], draws[-1:])

    def test_startup_stop_rejects_malformed_issue(self) -> None:
        stop = "BOOT_EVENT phase=stop reason=semantic-boundary boundary=unsupported-interpreter-form"
        for suffix in (" garbage issue=308", " issue=+308", " issue=0308", " issue=308 extra"):
            with self.subTest(suffix=suffix):
                live, ended = self.startup_stop_draws(stop + suffix + "\n")
                self.assertNotIn("QUIT TO LIBRARY", live.upper())
                self.assertIn("READY", ended.upper())

    def test_startup_stop_diagnostic_is_not_a_frame(self) -> None:
        live, ended = self.startup_stop_draws(
            "SEMANTIC_BOUNDARY: PGD_SETUP_UNAVAILABLE: diagnostic BOOT_EVENT phase=first_frame\n"
            "BOOT_EVENT phase=first_frame source=gpu presented=1 extra\n")
        self.assertIn("QUIT TO LIBRARY", live.upper())
        self.assertIn("STOPPED", ended.upper())

    def test_startup_stop_needs_a_named_boundary_and_no_frame(self) -> None:
        for lines in ("unrelated SEMANTIC_BOUNDARY: FAKE: ignored\n",
                      "SEMANTIC_BOUNDARY: bad/path: ignored\n",
                      "BOOT_EVENT phase=first_frame source=cpu nonzero_pixels=0 total_pixels=12 t_ns=1\n"
                      "SEMANTIC_BOUNDARY: LATE: ignored\n",
                      "SEMANTIC_BOUNDARY: RECOVERED: ignored\n"
                      "BOOT_EVENT phase=first_frame source=gpu presented=1 t_ns=123\r\n",
                      "BOOT_EVENT phase=first_frame source=gpu presented=1\nSEMANTIC_BOUNDARY: LATE: ignored\n",
                      "SEMANTIC_BOUNDARY: RECOVERED: ignored\n"
                      "BOOT_EVENT phase=first_frame source=cpu nonzero_pixels=1 total_pixels=12\n"):
            with self.subTest(lines=lines):
                live, ended = self.startup_stop_draws(lines)
                self.assertNotIn("QUIT TO LIBRARY", live.upper())
                self.assertIn("READY", ended.upper())

    def test_stop_game_asks_first(self) -> None:
        """The walkthrough: STOP GAME ended the game at once. It asks first.

        Enter on STOP GAME opens the question with KEEP PLAYING focused; Esc,
        and Enter on KEEP PLAYING, go back with the game still running; only
        STOP GAME in the question stops it. Failing-before: the first Enter
        stopped the game, and no frame showed the question's route."""
        run = self.run_player(
            "ready",
            ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300",  # open the running game's title page
             "KEY_RETURN", "WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=300",  # ask, then Esc
             "KEY_RETURN", "WAIT_MS=300", "KEY_RETURN", "WAIT_MS=300",  # ask, then KEEP PLAYING
             "KEY_RETURN", "WAIT_MS=300", "KEY_RIGHT", "KEY_RETURN", "WAIT_MS=300",  # STOP GAME
             "CLOSE", "CLOSE"),
            post_build_ready=True, wait_background=True,
            env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006",
                       "NK_UI_TEST_MESSAGEBOX_FAIL": "1"},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        # Each change of route, focus or running state, in order.
        steps: list[tuple[str, str, str]] = []
        for frame in frames:
            step = (frame["next_route"], frame["next_focus"], frame["game_running"])
            if not steps or steps[-1] != step:
                steps.append(step)
        asked = [i for i, (route, _focus, _running) in enumerate(steps) if route == self.STOP_ROUTE]
        self.assertTrue(asked, f"STOP GAME never asked: {steps}")
        first = steps[asked[0]]
        self.assertEqual(first[2], "1", "the game stopped before the question")
        on_keep = [step for step in steps if step[0] == self.STOP_ROUTE and step[1] == self.STOP_KEEP]
        self.assertTrue(on_keep, f"KEEP PLAYING never had the focus: {steps}")
        stopped = [i for i, step in enumerate(steps) if step[2] == "0"]
        self.assertTrue(stopped, f"STOP GAME in the question did not stop the game: {steps}")
        before_stop = steps[:stopped[0]]
        # Esc and KEEP PLAYING each went back to the title page with the game running.
        returns = [i for i in range(1, len(before_stop))
                   if before_stop[i][0] == "2" and before_stop[i - 1][0] == self.STOP_ROUTE]
        self.assertEqual(len(returns), 2, f"Esc and KEEP PLAYING did not both return: {steps}")
        self.assertTrue(all(step[2] == "1" for step in before_stop))
        # The game stopped from the question, which then closed.
        self.assertEqual(steps[stopped[0] - 1][0], self.STOP_ROUTE)
        self.assertEqual(steps[stopped[0]][0], "2")

    def game_exit_steps(self, exit_code: int,
                        before_exit: tuple[str, ...] = ()) -> list[tuple[str, str, str, str, str]]:
        """Each change of (route, focus, running, view, error) while a game run from its
        title page ends with `exit_code`, then Esc twice. `before_exit` runs on the page
        first."""
        run = self.run_player(
            "ready",
            ("WAIT_MS=300", "KEY_RETURN", "WAIT_MS=700",  # open the running game's title page
             *before_exit,
             f"GAME_EXIT={exit_code}", "WAIT_MS=300",  # the game ends on its own
             "KEY_ESCAPE", "WAIT_MS=300", "KEY_ESCAPE", "WAIT_MS=300", "CLOSE"),
            post_build_ready=True, wait_background=True,
            env_extra={"NK_UI_TEST_GAME_RUNNING": "TEST00006"},
        )
        self.assert_next_ui_active(str(run["stdout"]))
        self.assertIn(f"game_exit code={exit_code} result=PASS", str(run["stdout"]))
        frames = run["frames"]
        assert isinstance(frames, list)
        steps: list[tuple[str, str, str, str, str]] = []
        for frame in frames:
            step = (frame["next_route"], frame["next_focus"], frame["game_running"],
                    frame["view"], frame["error"])
            if not steps or steps[-1] != step:
                steps.append(step)
        return steps

    def test_a_game_that_ends_returns_to_its_title_page(self) -> None:
        """#2002: Quit to library ends the game cleanly, and the launcher is still on that
        game's page, with its focus: the run never left the page, and the exit is reaped
        without a view change (player_app_monitor_game_session). Focus is moved off the
        page's first control before the exit, so a reset to it cannot pass as kept."""
        steps = self.game_exit_steps(0, ("KEY_DOWN", "WAIT_MS=200"))
        ended = [i for i, step in enumerate(steps) if step[2] == "0"]
        self.assertTrue(ended, f"the game never ended: {steps}")
        running = steps[ended[0] - 1]
        after = steps[ended[0]]
        opened = next(step for step in steps if step[0] == "2")
        self.assertEqual(running[0], "2", f"the game was not run from its page: {steps}")
        self.assertNotEqual(running[1], opened[1], f"Down did not move the focus: {steps}")
        self.assertEqual(after[0], "2", f"the title page did not survive the exit: {steps}")
        self.assertEqual(after[1], running[1], f"the page lost its focus: {steps}")
        self.assertEqual(after[3], running[3], f"a clean exit changed the view: {steps}")
        self.assertEqual(after[4], "NONE", f"a clean exit raised a card: {steps}")
        # Esc then leaves the page for the library, and the second Esc asks there (#5343).
        later = steps[ended[0] + 1:]
        self.assertTrue(later, f"Esc did not leave the page: {steps}")
        self.assertEqual(later[0][0], "1", f"Esc did not return to the library: {steps}")
        self.assertEqual(later[-1][0], self.LEAVE_VIEW[1],
                         f"the second Esc did not ask at the library: {steps}")
        self.assertTrue(all(step[2] == "0" for step in later), steps)

    def test_a_game_that_crashes_shows_its_card_over_its_title_page(self) -> None:
        """#2002: a game that exits with an error shows its card, and leaving the card
        lands on the same game's page."""
        steps = self.game_exit_steps(3)
        ended = [i for i, step in enumerate(steps) if step[2] == "0"]
        self.assertTrue(ended, f"the game never ended: {steps}")
        after = steps[ended[0]]
        self.assertEqual(after[3], "error", f"a crash showed no card: {steps}")
        self.assertEqual(after[4], "RUNTIME_ERROR_EXIT", f"the wrong card: {steps}")
        self.assertEqual(after[0], "2", f"the title page went under the card: {steps}")
        dismissed = [step for step in steps[ended[0]:] if step[3] != "error"]
        self.assertTrue(dismissed, f"Esc did not leave the card: {steps}")
        self.assertEqual(dismissed[0][0], "2", f"leaving the card left the page: {steps}")

    def test_preflight_refusal_is_not_a_build_failure(self) -> None:
        """#1286: a build refused at preflight never started, so its card is not
        "Package Build Failed" and its badge is not a code."""
        run = self.run_player("library", ("WAIT_MS=50",), error_code="PACKAGE_BUILD_REFUSED")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "error")
        self.assertEqual(frames[0]["error_title"], "Build_not_started")
        self.assertEqual(frames[0]["error_badge"], "Build_not_started")
        self.assertEqual(frames[0]["error_retry"], "Try_again")
        # Every code the player raises has its own badge (#2007)...
        named = self.run_player("library", ("WAIT_MS=50",), error_code="PYTHON_NOT_FOUND")
        named_frames = named["frames"]
        assert isinstance(named_frames, list)
        self.assertEqual(named_frames[0]["error_badge"], "Build_tools_needed")
        # ...and a code it has never heard of still gets a plain badge.
        other = self.run_player("library", ("WAIT_MS=50",), error_code="SOME_UNKNOWN_CODE")
        other_frames = other["frames"]
        assert isinstance(other_frames, list)
        self.assertEqual(other_frames[0]["error_badge"], "Problem")

    def test_tools_download_for_a_title_that_left_the_library_says_so(self) -> None:
        """Audit 2026-11-17 F-7dc315bd: the build after a tools download resumes for the title
        it was started for, by its disc ID and image. When that title has left the library,
        the card says so by name instead of building another game or reporting a package
        "completed without its library title"."""
        screenshots = os.environ.get("NAKAGAWA_PLAYER_UI_SP_SCREENSHOTS")
        run = self.run_player(
            "library", ("WAIT_MS=50",), error_code="PREREQUISITE_TITLE_GONE",
            screenshot_path=(Path(screenshots) / "prerequisite-title-gone.bmp"
                             if screenshots else None))
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["view"], "error")
        self.assertEqual(frames[0]["error"], "PREREQUISITE_TITLE_GONE")
        self.assertEqual(frames[0]["error_title"], "Game_not_in_the_library")
        self.assertEqual(frames[0]["error_badge"], "Game_not_in_library")
        self.assertEqual(frames[0]["package_building"], "0", "nothing was built")

    def test_failed_close_confirmation_needs_a_second_explicit_close(self) -> None:
        run = self.run_player(
            "library",
            ("CLOSE", "CLOSE"),
            width=640, height=480,
            env_extra={
                "NK_UI_TEST_GAME_RUNNING": "1",
                "NK_UI_TEST_MESSAGEBOX_FAIL": "1",
            },
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["game_running"], "1")
        self.assertEqual((frames[1]["running"], frames[1]["game_running"]), ("1", "1"),
                         "The first close must keep the launcher and game running")
        self.assertEqual(len(frames), 3, "The second close quits")
        # The draw list is reported before its frame record. Read just the
        # frame between the two close requests, even if the text wraps.
        first_close = str(run["stdout"]).split("[PLAYER_UI_TEST] frame=")[1]
        lines = re.findall(r"^\[PLAYER_UI_TEST\] quit_notice text=(.*)$", first_close, re.M)
        self.assertEqual(" ".join(line.strip() for line in lines),
                         "A game is still running. Close again to quit and lose anything it hasn't saved.")
        self.assertEqual(frames[-1]["game_running"], "1")
        self.assertEqual(frames[-1]["running"], "0")
        self.assertIn("Repeat the close request", run["stderr"])
        self.assertIn("explicit force-quit", run["stderr"])
        # The first close asked; the second, after the box failed, did not.
        dialogs = self.quit_dialogs(str(run["stdout"]))
        self.assertEqual(len(dialogs), 1, run["stdout"])
        self.assertEqual(dialogs[0]["message"],
                         "A game is still running.\nQuitting closes it, and anything "
                         "since the game's last save is lost.")

    def test_close_without_a_game_needs_no_confirmation(self) -> None:
        run = self.run_player("library", ("CLOSE",), env_extra={"NK_UI_TEST_MESSAGEBOX_FAIL": "1"})
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[0]["game_running"], "0")
        self.assertEqual(frames[1]["running"], "0")
        self.assertNotIn("QUIT_DIALOG", run["stdout"])
        self.assertNotIn("quit_notice", run["stdout"])

    # SDL3's Windows message box does not widen a button for a long label: it
    # showed "Close game and quit" as "ose game and qu". Labels this short fit.
    DIALOG_BUTTON_LABEL_MAX = 12

    def quit_dialogs(self, stdout: str) -> list[dict[str, object]]:
        """Each quit confirmation the player asked, as the host box would show it,
        with its buttons checked against what fits and what is the default.

        The player writes the message's line break as a backslash and an n, to
        keep each report on one line; this turns it back into a line break."""
        dialogs: list[dict[str, object]] = []
        prefix = "[PLAYER_UI_TEST] QUIT_DIALOG "
        for line in stdout.splitlines():
            if not line.startswith(prefix):
                continue
            body = line[len(prefix):]
            if body.startswith("title="):
                dialogs.append({"title": body[len("title="):], "buttons": []})
            elif body.startswith("message="):
                dialogs[-1]["message"] = body[len("message="):].replace("\\n", "\n")
            else:
                match = re.fullmatch(
                    r"button id=(\d+) return_default=([01]) escape_default=([01]) label=(.*)",
                    body)
                self.assertIsNotNone(match, line)
                assert match is not None
                buttons = dialogs[-1]["buttons"]
                assert isinstance(buttons, list)
                buttons.append(match.groups())
        for dialog in dialogs:
            self.assertEqual(dialog["title"], "Quit Nakagawa?")
            # Cancel is the Return and Escape default, so a stray Enter never
            # ends the game; Quit is button 1, which the player acts on.
            self.assertEqual(dialog["buttons"],
                             [("0", "1", "1", "Cancel"), ("1", "0", "0", "Quit")])
            buttons = dialog["buttons"]
            assert isinstance(buttons, list)
            for button in buttons:
                self.assertLessEqual(len(button[3]), self.DIALOG_BUTTON_LABEL_MAX, button)
        return dialogs

    def test_quit_confirmation_names_the_running_game(self) -> None:
        run = self.run_player(
            "library",
            ("CLOSE",),
            env_extra={
                "NK_UI_TEST_GAME_RUNNING": "TEST00005",
                "NK_UI_TEST_MESSAGEBOX_FAIL": "1",
            },
        )
        dialogs = self.quit_dialogs(str(run["stdout"]))
        self.assertEqual(len(dialogs), 1, run["stdout"])
        self.assertEqual(dialogs[0]["message"],
                         "Nakagawa Test Program is still running.\nQuitting "
                         "closes it, and anything since the game's last save is lost.")
        frames = run["frames"]
        assert isinstance(frames, list)
        self.assertEqual(frames[-1]["game_running"], "1")

    def test_hidden_window_answers_the_quit_box_with_cancel(self) -> None:
        """SR_WINDOW_HIDDEN (every test and agent run): the quit confirmation opens no box,
        writes its title and text to stderr and takes Cancel, its Escape default, so the
        running game is not closed and the close is not taken as a failed confirmation.
        Failing before: the player asked SDL for the box whatever SR_WINDOW_HIDDEN said
        (the dummy driver here has none, so it failed instead of opening one).

        The faked game then ends (GAME_EXIT, which passes only while it still runs), so the
        route's closing quit needs no confirmation: a run whose every close answers Cancel
        would never end."""
        run = self.run_player(
            "library",
            ("WAIT_MS=1000", "CLOSE", "WAIT_MS=200", "GAME_EXIT=0", "WAIT_MS=300"),
            env_extra={"NK_UI_TEST_GAME_RUNNING": "1", "SR_WINDOW_HIDDEN": "1"},
        )
        stderr = str(run["stderr"])
        self.assertEqual(
            [line for line in stderr.splitlines() if "DIALOG_HIDDEN" in line],
            ["[PLAYER] DIALOG_HIDDEN (SR_WINDOW_HIDDEN is set, so no box opened): Quit Nakagawa?: "
             "A game is still running.\\nQuitting closes it, and anything since the game's last "
             "save is lost. [answered: Cancel]"],
            stderr)
        self.assertNotIn("Close confirmation failed", stderr)
        self.assertEqual(len(self.quit_dialogs(str(run["stdout"]))), 1, run["stdout"])
        # Cancel left the game running until it ended on its own.
        self.assertIn("game_exit code=0 result=PASS", str(run["stdout"]))

def library_disc_ids(scratch: Path) -> list[str]:
    """Disc IDs in every library.json this run wrote below its isolated LOCALAPPDATA."""
    ids: list[str] = []
    for path in scratch.rglob("library.json"):
        data = json.loads(path.read_text(encoding="utf-8"))
        ids.extend(entry["disc_id"] for entry in data.get("games", []))
    return ids


class FirstRunRouteTests(unittest.TestCase):
    """First-run routes: --iso= persistence and --launch-index on an empty library.

    An inspected disc is stored only when the user chooses ADD TO LIBRARY, as the
    file picker and setup wizard already do; --launch-now is the exception, since it
    must launch and a launch needs a library record. --launch-index names a library
    entry, so an empty library is an error and bundled demo entries are named SAMPLE.
    """

    def scratch_env(self, scratch: Path) -> dict[str, str]:
        profile = scratch / "profile"
        for name in ("appdata", "localappdata", "profile"):
            (scratch / name).mkdir(exist_ok=True)
        env = os.environ.copy()
        env.update(
            {
                "SDL_VIDEODRIVER": "dummy",
                "SDL_RENDER_DRIVER": "software",
                "SDL_AUDIODRIVER": "dummy",
                "APPDATA": str(scratch / "appdata"),
                "LOCALAPPDATA": str(scratch / "localappdata"),
                "USERPROFILE": str(profile),
                "HOME": str(profile),
                "XDG_CONFIG_HOME": str(profile / "config"),
                "XDG_DATA_HOME": str(profile / "data"),
                "XDG_CACHE_HOME": str(profile / "cache"),
            }
        )
        return env

    def run_route(self, scratch: Path, args: Sequence[str], *,
                  env_extra: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        env = self.scratch_env(scratch)
        if env_extra:
            env.update(env_extra)
        return subprocess.run(
            [str(PLAYER_EXE), *args, f"--runtime-root={scratch / 'runtime'}"],
            cwd=ROOT, env=env, capture_output=True, text=True,
            timeout=120, check=False,
        )

    def test_window_startup_failures_report_the_error_and_show_a_box(self) -> None:
        """Each of the three failures shows its own box, and each box says what to do if it keeps
        happening (#5055). Failing before: one sentence, a graphics driver update, for all three."""
        # No script or capture on an interactive start. The dummy video driver
        # keeps even the successful CreateWindow off the desktop.
        messages = {}
        for operation, failure in (
            ("SDL_Init", {"SDL_VIDEO_DRIVER": "missing-video-driver"}),
            ("SDL_CreateWindow", {"NK_UI_TEST_WINDOW_FAIL": "1"}),
            ("SDL_CreateRenderer", {"SDL_RENDER_DRIVER": "missing-render-driver"}),
        ):
            with self.subTest(operation=operation), tempfile.TemporaryDirectory(dir=ROOT) as tmp:
                scratch = Path(tmp)
                result = self.run_route(
                    scratch, [f"--user-data-root={scratch / 'data'}"],
                    env_extra={"SDL_VIDEO_DRIVER": "dummy", "SR_WINDOW_HIDDEN": "1", **failure})
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertRegex(result.stderr, rf"(?m)^{operation} failed: \S.*$")
                boxes = [line for line in result.stderr.splitlines() if "DIALOG_HIDDEN" in line]
                self.assertEqual(len(boxes), 1, result.stderr)
                box = re.fullmatch(
                    r"\[PLAYER\] DIALOG_HIDDEN \(SR_WINDOW_HIDDEN is set, so no box opened\): "
                    r"Nakagawa Recomp can't start: (.+) \[answered: OK\]", boxes[0])
                self.assertIsNotNone(box, boxes[0])
                assert box is not None
                self.assertIn("If it keeps happening, report it", box[1])
                messages[operation] = box[1]
        self.assertEqual(len(set(messages.values())), 3, messages)

    def test_window_startup_failure_stays_quiet_for_captures_and_scripts(self) -> None:
        for option in ("--screenshot", "--ui-test-events=CLOSE"):
            with self.subTest(option=option), tempfile.TemporaryDirectory(dir=ROOT) as tmp:
                scratch = Path(tmp)
                arg = f"--screenshot={scratch / 'shot.bmp'}" if option == "--screenshot" else option
                result = self.run_route(
                    scratch, [f"--user-data-root={scratch / 'data'}", arg],
                    env_extra={"SDL_VIDEO_DRIVER": "missing-video-driver", "SR_WINDOW_HIDDEN": "1"})
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn("SDL_Init failed:", result.stderr)
                self.assertNotIn("DIALOG_HIDDEN", result.stderr)

    def test_window_startup_failure_stays_quiet_for_headless_launch(self) -> None:
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            scratch = Path(tmp)
            result = self.run_route(
                scratch, ["--headless-launch"],
                env_extra={"SDL_VIDEO_DRIVER": "dummy",
                           "SDL_RENDER_DRIVER": "missing-render-driver",
                           "SR_WINDOW_HIDDEN": "1"})
            self.assertEqual(result.returncode, 1, result.stderr)
            self.assertIn("SDL_CreateRenderer failed: missing-render-driver not available",
                          result.stderr.splitlines())
            self.assertNotIn("DIALOG_HIDDEN", result.stderr)

    def test_headless_experimental_refusal_exits_without_the_launcher(self) -> None:
        """#4901: a --launch-now --headless-launch run that refuses an Experimental disc ends
        there with exit code 3, the code for a disc staging cannot set up. Failing before: it
        went on to open the launcher, which the renderer failure here ends with exit code 1."""
        with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "experimental.iso"
            executable = build_plain_mips_elf() + bytes(i % 251 for i in range(70000))
            create_test_iso_with_executables(
                iso, executable, disc_id="ULUS99998", title="Experimental Fixture")
            result = self.run_route(
                scratch, [f"--iso={iso}", "--launch-now", "--headless-launch"],
                env_extra={"SDL_VIDEO_DRIVER": "dummy",
                           "SDL_RENDER_DRIVER": "missing-render-driver",
                           "SR_WINDOW_HIDDEN": "1"})
            self.assertEqual(result.returncode, 3, result.stderr)
            self.assertIn("EXPERIMENTAL_LAUNCH_UNAVAILABLE", result.stderr)
            self.assertNotIn("SDL_Init failed", result.stderr)
            self.assertNotIn("SDL_CreateRenderer failed", result.stderr)
            self.assertNotIn("DIALOG_HIDDEN", result.stderr)
            self.assertEqual(library_disc_ids(scratch), [], "the refused disc was not added")

    def test_a_missing_startup_iso_says_so(self) -> None:
        """#5363: a missing file given as --iso, of any kind, gets the missing file's card."""
        for name in ("moved.iso", "moved.cso", "EBOOT.PBP"):
            with (self.subTest(name=name),
                  tempfile.TemporaryDirectory(prefix=".missing-iso-", dir=ROOT) as tmp):
                scratch = Path(tmp)
                runtime_root = scratch / "runtime"
                runtime_root.mkdir()
                completed = subprocess.run(
                    [str(PLAYER_EXE), f"--iso={scratch / 'gone' / name}",
                     "--ui-test-events=WAIT_VIEW=error,5000;KEY_RETURN;WAIT_MS=100;QUIT",
                     f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
                     f"--runtime-root={runtime_root}"],
                    cwd=ROOT, env=self.scratch_env(scratch), capture_output=True,
                    text=True, timeout=30, check=False,
                )
                self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
                frames = parse_frames(completed.stdout)
                card = next(frame for frame in frames if frame["view"] == "error")
                self.assertEqual(card["error"], "SOURCE_NOT_FOUND", completed.stdout)
                self.assertEqual(frames[-1]["view"], "library")
                self.assertEqual(frames[-1]["picker"], "1")

    def test_bad_startup_iso_opens_error_card_and_keeps_launcher_running(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".first-run-invalid-iso-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            bad_iso = scratch / "not a PSP disc.iso"
            bad_iso.write_bytes(b"synthetic non-ISO input\n")
            runtime_root = scratch / "runtime"
            runtime_root.mkdir()
            screenshot = scratch / "last-frame.bmp"
            completed = subprocess.run(
                [
                    str(PLAYER_EXE), f"--iso={bad_iso}",
                    "--ui-test-events=WAIT_VIEW=error,5000;KEY_RETURN;WAIT_MS=100;QUIT",
                    f"--ui-test-screenshot={screenshot}",
                    f"--runtime-root={runtime_root}",
                ],
                cwd=ROOT, env=self.scratch_env(scratch), capture_output=True,
                text=True, timeout=30, check=False,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            frames = parse_frames(completed.stdout)
            self.assertTrue(frames, completed.stdout + completed.stderr)
            error_frame = next((frame for frame in frames if frame["view"] == "error"), None)
            self.assertIsNotNone(error_frame, completed.stdout + completed.stderr)
            assert error_frame is not None
            self.assertEqual(error_frame["view"], "error")
            self.assertEqual(error_frame["error"], "ISO_CORRUPT")
            self.assertEqual(error_frame["bad_disc_notice"], "1")
            self.assertEqual(frames[-1]["view"], "library")
            self.assertEqual(frames[-1]["picker"], "1")
            self.assertTrue(screenshot.is_file())

    def test_iso_route_stores_nothing_until_add_to_library(self) -> None:
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import create_test_iso

        with tempfile.TemporaryDirectory(prefix=".first-run-iso-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "supported.iso"
            create_test_iso(iso, disc_id="TEST00002", title="Café® ™",
                            volume_id="TEST00001")
            completed = self.run_route(scratch, [
                f"--iso={iso}",
                "--ui-test-events=WAIT_VIEW=supported,10000;QUIT",
                f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
            ])
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            views = [frame["view"] for frame in parse_frames(completed.stdout)]
            self.assertIn("supported", views, completed.stdout)
            self.assertEqual(library_disc_ids(scratch), [],
                             "the card still offers ADD TO LIBRARY, so nothing may be stored yet")

    def test_add_to_library_on_the_iso_card_stores_the_disc(self) -> None:
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import create_test_iso

        with tempfile.TemporaryDirectory(prefix=".first-run-add-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "supported.iso"
            create_test_iso(iso, disc_id="TEST00002", title="Café® ™",
                            volume_id="TEST00001")
            completed = self.run_route(scratch, [
                f"--iso={iso}",
                "--ui-test-events=WAIT_VIEW=supported,10000;KEY_RETURN;WAIT_VIEW=library,10000;QUIT",
                f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
            ])
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertEqual(library_disc_ids(scratch), ["TEST00002"])

    def test_add_to_library_on_a_compressed_disc_stores_its_expansion(self) -> None:
        """A compressed disc given as --iso is expanded once into the per-title folder;
        ADD TO LIBRARY stores the expanded .iso for every later step and the picked file
        for the user. Adding a file with the same bytes again reuses the expansion: it is
        read whole for its identity, and nothing is expanded or written."""
        sys.path.insert(0, str(ROOT / "tools"))
        from test_disc_expand import build_cso
        from test_iso_parity import create_test_iso

        with tempfile.TemporaryDirectory(prefix=".first-run-compressed-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "supported.iso"
            create_test_iso(iso, disc_id="TEST00002", title="Compressed Disc",
                            volume_id="TEST00001")
            cso = scratch / "supported.cso"
            cso.write_bytes(build_cso(iso.read_bytes()))
            events = "--ui-test-events=WAIT_VIEW=supported,15000;KEY_RETURN;WAIT_VIEW=library,10000;QUIT"
            completed = self.run_route(scratch, [
                f"--iso={cso}", events, f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
            ])
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            # Taken once the window is open, as a picked file: read and expanded on the
            # conversion worker, never as a wait before the window appears.
            self.assertIn("[PLAYER] Disc image cso: reading it, then expanding it unless it was "
                          "added before", completed.stdout)
            self.assertIn("[PLAYER] Disc image cso expanded into TEST00002", completed.stdout)
            self.assertNotIn("[PLAYER] Reading disc image", completed.stdout)
            libraries = list(scratch.rglob("library.json"))
            self.assertEqual(len(libraries), 1)
            games = json.loads(libraries[0].read_text(encoding="utf-8"))["games"]
            self.assertEqual([game["disc_id"] for game in games], ["TEST00002"])
            expanded = Path(games[0]["iso_path"])
            # <DISC_ID>.<the first 16 hex digits of the source's SHA-256>.cso.iso
            self.assertRegex(expanded.name, r"^TEST00002\.[0-9a-f]{16}\.cso\.iso$")
            self.assertEqual(expanded.parent.name, "TEST00002")
            self.assertEqual(expanded.parent.parent.name, "discs")
            self.assertEqual(expanded.read_bytes(), iso.read_bytes())
            self.assertEqual(Path(games[0]["source_image_path"]), cso)

            again = self.run_route(scratch, [
                f"--iso={cso}", "--ui-test-events=WAIT_VIEW=supported,15000;QUIT",
                f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
            ])
            self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
            self.assertNotIn("expanded into", again.stdout)
            self.assertIn("[PLAYER] Disc image cso: using its expanded disc image for TEST00002",
                          again.stdout)
            self.assertIn("supported", [frame["view"] for frame in parse_frames(again.stdout)])

    def test_add_to_library_sets_up_an_archive_disc_before_saving_it(self) -> None:
        """ADD TO LIBRARY on an archive disc runs the wizard's staging worker.

        Failing-before: the card saved the disc without its files, so PLAY then
        found the game's data missing. Now the card hands the disc to the same
        staging transaction (progress, cancel, retry, calm messages) and the
        game reaches the library only with its files in place.
        """
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import (
            archive_title_manifest,
            build_plain_mips_elf,
            create_archive_title_iso,
        )

        with tempfile.TemporaryDirectory(prefix=".first-run-card-archive-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "archive.iso"
            create_archive_title_iso(iso, disc_id="ULUS99996", title="Synthetic Archive",
                                     executable=build_plain_mips_elf())
            user_root = scratch / "user-data"
            (user_root / "manifests").mkdir(parents=True)
            (user_root / "manifests" / "archive.json").write_text(
                json.dumps(archive_title_manifest("ULUS99996", "archive-ulus99996")),
                encoding="utf-8",
            )
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={user_root}", f"--iso={iso}",
                 "--ui-test-events=WAIT_VIEW=supported,10000;KEY_RETURN;"
                 "WAIT_VIEW=ready_library,30000;QUIT",
                 f"--ui-test-screenshot={scratch / 'last-frame.bmp'}"],
                cwd=ROOT, env=self.scratch_env(scratch), capture_output=True, text=True,
                timeout=120, check=False,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            views = [frame["view"] for frame in parse_frames(completed.stdout)]
            self.assertIn("supported", views, completed.stdout)
            self.assertEqual(views[-1], "ready_library", completed.stdout)
            library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
            self.assertEqual([game["disc_id"] for game in library["games"]], ["ULUS99996"])
            game = library["games"][0]
            self.assertTrue(game["assets_staged"])
            prepared = Path(game["prepared_root"])
            self.assertEqual(prepared.resolve(), (user_root / "games" / "ULUS99996").resolve())
            member = prepared / "xbdata" / "menu" / "assets.xb.d" / "data" / "raw.bin"
            self.assertEqual(member.read_bytes(), b"synthetic archive member")

    def test_launch_now_on_experimental_iso_reports_the_unavailable_boundary(self) -> None:
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import build_plain_mips_elf, create_test_iso_with_executables

        with tempfile.TemporaryDirectory(prefix=".first-run-experimental-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "experimental.iso"
            executable = build_plain_mips_elf() + bytes(i % 251 for i in range(70000))
            create_test_iso_with_executables(
                iso, executable, disc_id="ULUS99998", title="Experimental Fixture"
            )
            completed = self.run_route(scratch, [
                f"--iso={iso}",
                "--launch-now",
                "--ui-test-events=WAIT_MS=100;QUIT",
                f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
            ])

        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        frames = parse_frames(completed.stdout)
        self.assertTrue(frames, completed.stdout)
        self.assertEqual(frames[0]["view"], "error")
        self.assertEqual(frames[0]["error"], "EXPERIMENTAL_LAUNCH_UNAVAILABLE")
        self.assertIn("isn't supported yet.", completed.stderr)
        self.assertNotIn("(#308)", completed.stderr)
        self.assertEqual(library_disc_ids(scratch), [])

    def test_stage_route_runs_the_wizard_worker_for_an_archive_disc(self) -> None:
        """--stage drives the setup wizard's own staging worker.

        The disc's data ships in an XB archive below USRDIR/xbdata. The worker
        runs the shared staging transaction, the game lands in the library with
        its files promoted into the per-user data root, and the wizard ends on
        the ready library card.
        """
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import (
            archive_title_manifest,
            build_plain_mips_elf,
            create_archive_title_iso,
        )

        with tempfile.TemporaryDirectory(prefix=".first-run-archive-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "archive.iso"
            create_archive_title_iso(iso, disc_id="ULUS99996", title="Synthetic Archive",
                                     executable=build_plain_mips_elf())
            user_root = scratch / "user-data"
            (user_root / "manifests").mkdir(parents=True)
            (user_root / "manifests" / "archive.json").write_text(
                json.dumps(archive_title_manifest("ULUS99996", "archive-ulus99996")),
                encoding="utf-8",
            )
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={user_root}", f"--iso={iso}", "--stage",
                 "--ui-test-events=WAIT_VIEW=ready_library,30000;QUIT",
                 f"--ui-test-screenshot={scratch / 'last-frame.bmp'}"],
                cwd=ROOT, env=self.scratch_env(scratch), capture_output=True, text=True,
                timeout=120, check=False,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            frames = parse_frames(completed.stdout)
            self.assertTrue(frames, completed.stdout)
            self.assertEqual(frames[-1]["view"], "ready_library", completed.stdout)
            self.assertEqual(frames[-1]["selected_staged"], "1")
            library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
            self.assertEqual([game["disc_id"] for game in library["games"]], ["ULUS99996"])
            game = library["games"][0]
            self.assertTrue(game["assets_staged"])
            prepared = Path(game["prepared_root"])
            self.assertEqual(prepared.resolve(), (user_root / "games" / "ULUS99996").resolve())
            member = prepared / "xbdata" / "menu" / "assets.xb.d" / "data" / "raw.bin"
            self.assertEqual(member.read_bytes(), b"synthetic archive member")
            self.assertFalse((user_root / "games" / ".staging_ULUS99996").exists())
            self.assertEqual(library_disc_ids(scratch / "localappdata"), [],
                             "--user-data-root keeps the library out of the default data folder")

    def test_headless_launch_now_sets_up_archive_files_before_play(self) -> None:
        """--launch-now stands in for PLAY NOW on a disc whose files are not set up.

        The same staging transaction runs first, the game is recorded with its
        files in place, and the launch then reaches PLAY's own next boundary
        (no package has been built here) instead of a missing data folder.
        """
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import (
            archive_title_manifest,
            build_plain_mips_elf,
            create_archive_title_iso,
        )

        with tempfile.TemporaryDirectory(prefix=".first-run-launch-now-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "archive.iso"
            create_archive_title_iso(iso, disc_id="ULUS99996", title="Synthetic Archive",
                                     executable=build_plain_mips_elf())
            for requested_frames in (None, "--headless-accept-presented-frames=1"):
                with self.subTest(requested_frames=requested_frames):
                    user_root = scratch / ("acceptance-data" if requested_frames else "user-data")
                    (user_root / "manifests").mkdir(parents=True)
                    (user_root / "manifests" / "archive.json").write_text(
                        json.dumps(archive_title_manifest("ULUS99996", "archive-ulus99996")),
                        encoding="utf-8",
                    )
                    args = [f"--user-data-root={user_root}", f"--iso={iso}",
                            "--launch-now", "--headless-launch"]
                    if requested_frames:
                        args.append(requested_frames)
                    completed = subprocess.run(
                        [str(PLAYER_EXE), *args],
                        cwd=ROOT, env=self.scratch_env(scratch), capture_output=True, text=True,
                        timeout=120, check=False,
                    )
                    output = completed.stdout + completed.stderr
                    self.assertIn("STAGING_RESULT status=PASS", completed.stdout, output)
                    self.assertEqual(completed.returncode, 4, output)
                    self.assertIn("--launch-now failed: Runtime package is missing", completed.stderr)
                    self.assertNotIn("data folder", completed.stderr)
                    self.assertNotIn("Spawning runtime:", completed.stdout)
                    self.assertEqual(
                        [line for line in output.splitlines() if "HEADLESS_ACCEPTANCE" in line],
                        ["[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=runtime_unavailable"]
                        if requested_frames else [],
                        output,
                    )
                    library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
                    self.assertEqual([game["disc_id"] for game in library["games"]], ["ULUS99996"])
                    self.assertTrue(library["games"][0]["assets_staged"])
                    self.assertTrue((user_root / "games" / "ULUS99996" / "xbdata" / "menu" /
                                     "assets.xb.d" / "data" / "raw.bin").is_file())

    def test_dropped_uncatalogued_disc_keeps_its_profile_under_the_runtime_root(self) -> None:
        """Audit 2026-11-17 F-1fc4e8af: the runtime root owns experimental profiles.

        With --user-data-root and --runtime-root apart, the profile of an uncatalogued disc
        is written where the build's preflight, the package build and the manifest load at
        start read it: under the runtime root. Failing before: the writer used the per-user
        data folder, so the profile landed under --user-data-root and the title page's
        preflight refused the build with TITLE_PROFILE."""
        with tempfile.TemporaryDirectory(prefix=".first-run-runtime-profile-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "experimental.iso"
            executable = build_plain_mips_elf() + bytes(i % 251 for i in range(70000))
            create_test_iso_with_executables(
                iso, executable, disc_id="ULUS99995", title="Runtime Root Profile"
            )
            user_root = scratch / "user data"
            user_root.mkdir()
            runtime_root = scratch / "runtime"
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={user_root}", f"--iso={iso}",
                 "--ui-test-events=WAIT_VIEW=experimental,15000;WAIT_MS=100;KEY_RETURN;"
                 "WAIT_VIEW=library,10000;WAIT_MS=300;KEY_RETURN;WAIT_MS=500;QUIT",
                 f"--ui-test-screenshot={scratch / 'last-frame.bmp'}",
                 f"--runtime-root={runtime_root}"],
                cwd=ROOT, env=self.scratch_env(scratch), capture_output=True, text=True,
                timeout=120, check=False,
            )
            output = completed.stdout + completed.stderr
            self.assertEqual(completed.returncode, 0, output)
            self.assertTrue(
                (runtime_root / "experimental" / "ULUS99995" / "profile.json").is_file(), output)
            self.assertFalse((user_root / "experimental").exists(),
                             "nothing of the profile is written under the user-data root")
            library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
            self.assertEqual([game["disc_id"] for game in library["games"]], ["ULUS99995"])
            self.assertTrue(library["games"][0]["is_experimental"])
            title_frames = [frame for frame in parse_frames(completed.stdout)
                            if frame.get("next_route") == "2"]
            self.assertTrue(title_frames, output)
            self.assertNotEqual(title_frames[-1]["next_preflight_code"], "TITLE_PROFILE",
                                title_frames[-1]["next_preflight_detail"])

    def launch_index_layout_run(self, scratch: Path,
                                play: dict[str, str] | None) -> subprocess.CompletedProcess:
        """--launch-index=0 on a library of the catalogued TEST00006 whose runtime root holds
        only a developer layout (no v1 package) and the title's 60 FPS enhancement package;
        `play` is the title's saved play choice (settings.json title_play), if any."""
        user_root = scratch / "user data"
        user_root.mkdir(exist_ok=True)
        if play is not None:
            # --user-data-root keeps the settings in its config folder.
            (user_root / "config").mkdir(exist_ok=True)
            (user_root / "config" / "settings.json").write_text(json.dumps(
                {"schema_version": 2, "enhanced": {"default": "authentic"},
                 "title_play": {"TEST00006": play}}), encoding="utf-8")
        (user_root / "library.json").write_text(json.dumps({"schema_version": 1, "games": [
            {"disc_id": "TEST00006", "title_name": "Synthetic Display Smoke",
             "iso_path": str(scratch / "display.iso"), "title_id": "display-smoke-v1"},
        ]}), encoding="utf-8")
        runtime_root = scratch / "runtime"
        layout = runtime_root / "build" / "display-smoke-v1"
        layout.mkdir(parents=True, exist_ok=True)
        # The launcher finds a developer layout by path existence; these empty files are
        # synthetic sentinels.
        (layout / "display-smoke-v1.exe").write_bytes(b"")
        (layout / "display-smoke-v1").write_bytes(b"")
        (layout / "display-smoke-v1_image.bin").write_bytes(b"")
        (runtime_root / "tests" / "fixtures" / "display_smoke").mkdir(parents=True,
                                                                      exist_ok=True)
        enhancements = runtime_root / "enhancements"
        enhancements.mkdir(exist_ok=True)
        (enhancements / "test00006-60hz.json").write_text(
            json.dumps({"id": "fixture-60hz", "target_title_id": "display-smoke-v1"}),
            encoding="utf-8")
        return self.run_route(scratch, [f"--user-data-root={user_root}",
                                        "--launch-index=0", "--headless-launch"])

    def test_launch_index_never_stands_a_developer_layout_in_for_an_enhanced_build(
            self) -> None:
        """Audit 2026-11-17 F-f8907a6e: one rule says whether a title's runtime is there.

        A developer layout stands in for a missing authentic package, never for an enhanced
        build. Failing before: --launch-index left the enhancement term out, so for a title
        saved as Ace (60 FPS game logic) it printed "PLAY NOW available" although its enhanced
        build is missing, and failed later in the launch worker instead of exiting 3."""
        with tempfile.TemporaryDirectory(prefix=".first-run-enhanced-layout-", dir=ROOT) as tmp:
            enhanced = self.launch_index_layout_run(Path(tmp), {"mode": "ace"})
        output = enhanced.stdout + enhanced.stderr
        self.assertEqual(enhanced.returncode, 3, output)
        self.assertIn("Launch index 0 has no prepared runtime; PLAY NOW is unavailable.",
                      enhanced.stderr)
        self.assertNotIn("PLAY NOW available", enhanced.stdout)

        # The same layout still stands in for the authentic package.
        with tempfile.TemporaryDirectory(prefix=".first-run-authentic-layout-", dir=ROOT) as tmp:
            authentic = self.launch_index_layout_run(Path(tmp), None)
        self.assertIn("Launch index 0: PLAY NOW available for TEST00006", authentic.stdout,
                      authentic.stdout + authentic.stderr)
        self.assertNotEqual(authentic.returncode, 3, authentic.stdout + authentic.stderr)

    def test_headless_acceptance_preflights_stock_with_ace_saved(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".acceptance-stock-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "display.iso"
            eboot = build_plain_mips_elf()
            create_test_iso_with_executables(iso, eboot, disc_id="TEST00006",
                                             title="Synthetic Display Smoke")
            user_root = scratch / "user-data"
            (user_root / "config").mkdir(parents=True)
            settings = user_root / "config" / "settings.json"
            settings.write_text(json.dumps({
                "schema_version": 2, "enhanced": {"default": "authentic"},
                "title_play": {"TEST00006": {"mode": "ace"}},
            }), encoding="utf-8")
            saved_settings = settings.read_bytes()
            runtime_root = scratch / "runtime"
            enhancements = runtime_root / "enhancements"
            enhancements.mkdir(parents=True)
            (enhancements / "test00006-60hz.json").write_text(json.dumps({
                "id": "fixture-60hz", "target_title_id": "display-smoke-v1",
            }), encoding="utf-8")
            synthetic_ready_package(runtime_root, eboot)
            args = ["--empty", f"--user-data-root={user_root}", "--headless-launch"]
            checkpoint = "--headless-accept-presented-frames=1"

            # The package has the correct stock metadata and a non-runnable executable.
            # The worker must prepare the session and try it before the route fails.
            for route in ([f"--iso={iso}", "--launch-now"], ["--launch-index=0"]):
                with self.subTest(route=route):
                    completed = self.run_route(scratch, [*args, *route, checkpoint])
                    output = completed.stdout + completed.stderr
                    self.assertIn("Preparing launch session for TEST00006", output)
                    self.assertIn("Spawning runtime:", output)
                    self.assertIn("display-smoke-v1.exe", output)
                    self.assertNotEqual(completed.returncode, 0, output)
                    self.assertNotIn("HEADLESS_ACCEPTANCE status=PASS", output)
                    self.assertEqual(settings.read_bytes(), saved_settings)

            # A fresh process reloads the saved Ace setting and still needs the timing package.
            ordinary = self.run_route(scratch, [*args, "--launch-index=0"])
            output = ordinary.stdout + ordinary.stderr
            self.assertEqual(ordinary.returncode, 3, output)
            self.assertNotIn("Preparing launch session", output)

    def test_launch_index_on_an_empty_library_fails_with_a_clear_message(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".first-run-empty-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            completed = self.run_route(scratch, ["--launch-index=0", "--headless-launch"])
        self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
        self.assertIn("library is empty", completed.stderr)
        self.assertNotIn("has no prepared runtime", completed.stderr)

    def test_headless_acceptance_reports_missing_runtime_before_launch(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".first-run-no-runtime-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            user_root = scratch / "user data"
            user_root.mkdir()
            (user_root / "library.json").write_text(json.dumps({
                "schema_version": 1,
                "games": [{
                    "disc_id": "TEST00006", "title_name": "Synthetic Display Smoke",
                    "iso_path": str(scratch / "display.iso"), "title_id": "display-smoke-v1",
                }],
            }), encoding="utf-8")
            args = ["--empty", f"--user-data-root={user_root}", "--launch-index=0",
                    "--headless-launch"]
            for requested_frames in (None, "--headless-accept-presented-frames=1"):
                with self.subTest(requested_frames=requested_frames):
                    completed = self.run_route(
                        scratch, [*args, requested_frames] if requested_frames else args,
                    )
                    output = completed.stdout + completed.stderr
                    self.assertEqual(completed.returncode, 3, output)
                    self.assertIn("Launch index 0 has no prepared runtime; PLAY NOW is unavailable.",
                                  completed.stderr)
                    self.assertNotIn("PLAY NOW available", completed.stdout)
                    self.assertEqual(
                        [line for line in output.splitlines() if "HEADLESS_ACCEPTANCE" in line],
                        ["[PLAYER] HEADLESS_ACCEPTANCE status=FAIL reason=runtime_unavailable"]
                        if requested_frames else [],
                        output,
                    )
            self.assertEqual(list((user_root / "cache").glob("player-boot-*.events")), [])

    def test_launch_title_names_a_library_game_by_disc_id(self) -> None:
        """#2152: --launch-title (what an Add to Steam shortcut runs) finds the game by its
        disc ID, or disc ID and image SHA-1 when two images share it, and takes the
        --launch-index route; a missing, shared or malformed value is refused by name."""
        with tempfile.TemporaryDirectory(prefix=".first-run-launch-title-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            user_root = scratch / "user data"
            user_root.mkdir()
            # A record keeps both image hashes or neither (nk_library.c).
            games = [
                {"disc_id": "ULUS10001", "title_name": "Synthetic One",
                 "iso_path": str(scratch / "one.iso"), "title_id": "synthetic-one"},
                {"disc_id": "ULUS10002", "title_name": "Synthetic Retail",
                 "iso_path": str(scratch / "retail.iso"), "title_id": "synthetic-two",
                 "content_sha1": "b" * 40, "content_crc32": "b" * 8},
                {"disc_id": "ULUS10002", "title_name": "Synthetic Translation",
                 "iso_path": str(scratch / "translation.iso"), "title_id": "synthetic-two",
                 "content_sha1": "c" * 40, "content_crc32": "c" * 8},
            ]
            (user_root / "library.json").write_text(
                json.dumps({"schema_version": 1, "games": games}), encoding="utf-8")
            base = [f"--user-data-root={user_root}", "--headless-launch"]

            found = self.run_route(scratch, [*base, "--launch-title=ULUS10001"])
            # Found, then the launch route's own check: no runtime in the scratch root.
            self.assertEqual(found.returncode, 3, found.stdout + found.stderr)
            self.assertIn("PLAY NOW is unavailable", found.stderr)
            self.assertIn("is not built for this PC yet", found.stderr)

            by_image = self.run_route(scratch, [*base, "--launch-title=ULUS10002:" + "C" * 40])
            self.assertEqual(by_image.returncode, 3, by_image.stdout + by_image.stderr)
            self.assertIn("Synthetic Translation is not built", by_image.stderr)

            shared = self.run_route(scratch, [*base, "--launch-title=ULUS10002"])
            self.assertEqual(shared.returncode, 2, shared.stdout + shared.stderr)
            self.assertIn("Several disc images in this library have disc ID ULUS10002",
                          shared.stderr)

            missing = self.run_route(scratch, [*base, "--launch-title=ULUS99999"])
            self.assertEqual(missing.returncode, 2, missing.stdout + missing.stderr)
            self.assertIn("No game with disc ID ULUS99999", missing.stderr)

            malformed = self.run_route(scratch, [*base, "--launch-title=../ULUS10001"])
            self.assertEqual(malformed.returncode, 2, malformed.stdout + malformed.stderr)
            self.assertIn("needs a game's disc ID", malformed.stderr)

            both = self.run_route(scratch, [*base, "--launch-title=ULUS10001",
                                            "--launch-index=0"])
            self.assertEqual(both.returncode, 2, both.stdout + both.stderr)
            self.assertIn("not both", both.stderr)

    # A synthetic stand-in for a game's runtime: it reads "<token> <exit code> <sleep ms>" from
    # child-say.txt beside itself, writes the token to stdout and stderr, then exits.
    COMMAND_LINE_CHILD_SOURCE = r"""
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#define CHILD_NAP(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define CHILD_NAP(ms) usleep((useconds_t)(ms) * 1000u)
#endif
int main(int argc, char **argv) {
    char path[4096];
    char token[128] = "";
    int code = 0, sleep_ms = 0;
    (void)argc;
    snprintf(path, sizeof(path), "%s", argv[0]);
    char *cut = strrchr(path, '/');
    char *back = strrchr(path, '\\');
    if (back && (!cut || back > cut)) cut = back;
    if (cut) cut[1] = '\0'; else path[0] = '\0';
    strncat(path, "child-say.txt", sizeof(path) - strlen(path) - 1);
    FILE *say = fopen(path, "r");
    if (!say) return 99;
    int got = fscanf(say, "%127s %d %d", token, &code, &sleep_ms);
    fclose(say);
    if (got != 3) return 98;
    printf("CHILD_STDOUT %s\n", token);
    fflush(stdout);
    fprintf(stderr, "CHILD_STDERR %s\n", token);
    fflush(stderr);
    if (sleep_ms > 0) CHILD_NAP(sleep_ms);
    return code;
}
"""

    def command_line_fixture(self, scratch: Path) -> tuple[Path, Path]:
        """Library entry TEST00006 whose runtime is the synthetic child, and a last log holding
        an earlier run. Returns (user data root, runtime layout folder)."""
        compiler = shutil.which("gcc") or shutil.which("cc")
        if compiler is None:
            self.skipTest("no C compiler for the synthetic runtime child")
        create_test_iso_with_executables(scratch / "display.iso", build_plain_mips_elf(),
                                         disc_id="TEST00006",
                                         title="Synthetic Display Smoke")
        user_root = scratch / "user data"
        user_root.mkdir()
        (user_root / "library.json").write_text(json.dumps({"schema_version": 1, "games": [
            {"disc_id": "TEST00006", "title_name": "Synthetic Display Smoke",
             "iso_path": str(scratch / "display.iso"), "title_id": "display-smoke-v1"},
        ]}), encoding="utf-8")
        runtime_root = scratch / "runtime"
        layout = runtime_root / "build" / "display-smoke-v1"
        layout.mkdir(parents=True)
        (runtime_root / "tests" / "fixtures" / "display_smoke").mkdir(parents=True)
        (layout / "display-smoke-v1_image.bin").write_bytes(b"")
        source = scratch / "child.c"
        source.write_text(self.COMMAND_LINE_CHILD_SOURCE, encoding="utf-8")
        child = layout / "display-smoke-v1.exe"
        built = subprocess.run([compiler, "-O1", "-o", str(child), str(source)],
                               capture_output=True, text=True, timeout=120, check=False)
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        # The developer layout's two names (nk_launch.c): the same child under both.
        shutil.copy2(child, layout / "display-smoke-v1")
        (user_root / "logs").mkdir()
        (user_root / "logs" / "game-TEST00006-last.txt").write_bytes(b"EARLIER RUN BYTES\n")
        return user_root, layout

    def command_line_args(self, scratch: Path, user_root: Path, layout: Path, token: str,
                          code: int, sleep_ms: int, route: Sequence[str],
                          headless: bool) -> tuple[list[str], dict[str, str]]:
        """The player's command line and environment for one run of the synthetic child. Boxes
        are hidden (SR_WINDOW_HIDDEN), so a box the player asks for is a stderr line."""
        (layout / "child-say.txt").write_text(f"{token} {code} {sleep_ms}\n", encoding="utf-8")
        env = self.scratch_env(scratch)
        env["SR_WINDOW_HIDDEN"] = "1"
        args = [str(PLAYER_EXE), f"--user-data-root={user_root}",
                *(["--headless-launch"] if headless else []), *route,
                f"--runtime-root={scratch / 'runtime'}"]
        return args, env

    def test_command_line_launch_keeps_its_output_as_the_last_log(self) -> None:
        """#4201: a game started from the command line (a Steam shortcut's --launch-title, or
        --launch-index) keeps its output as logs/game-<disc>-last.txt once it ends, the
        earlier run moves to -prev.txt, and the cache file goes. Each run rotates once. When
        the log cannot be written, the cache file stays as the run's only output and the exit
        status is the child's; a windowed --launch-title also shows the warning in a box.
        Failing before: the route only waited for the child, so the last log kept an earlier
        run and every start left a player-boot-*.events file."""
        with tempfile.TemporaryDirectory(prefix=".cli-run-log-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            user_root, layout = self.command_line_fixture(scratch)
            logs = user_root / "logs"
            cache = user_root / "cache"
            last = logs / "game-TEST00006-last.txt"
            prev = logs / "game-TEST00006-prev.txt"

            def run(token: str, code: int, sleep_ms: int, route: Sequence[str],
                    headless: bool = True) -> subprocess.CompletedProcess:
                args, env = self.command_line_args(scratch, user_root, layout, token, code,
                                                   sleep_ms, route, headless)
                return subprocess.run(args, cwd=ROOT, env=env, capture_output=True, text=True,
                                      timeout=120, check=False)

            def boot_files() -> list[Path]:
                return sorted(cache.glob("player-boot-*.events"))

            # 1. A shortcut's start: the new run is the last log, the earlier one the previous.
            first = run("RUN-ONE", 0, 0, ["--launch-title=TEST00006"])
            output = first.stdout + first.stderr
            self.assertEqual(first.returncode, 0, output)
            self.assertIn("[PLAYER] Headless launch child exited with code 0.", first.stdout)
            kept = last.read_text(encoding="utf-8")
            self.assertIn("CHILD_STDOUT RUN-ONE", kept, output)
            self.assertIn("CHILD_STDERR RUN-ONE", kept)
            self.assertEqual(prev.read_bytes(), b"EARLIER RUN BYTES\n")
            self.assertEqual(boot_files(), [], output)

            # 2. --launch-index with the child's own exit status: one rotation per run.
            second = run("RUN-TWO", 5, 0, ["--launch-index=0"])
            output = second.stdout + second.stderr
            self.assertEqual(second.returncode, 5, output)
            self.assertIn("[PLAYER] Headless launch child exited with code 5.", second.stdout)
            self.assertIn("CHILD_STDOUT RUN-TWO", last.read_text(encoding="utf-8"))
            self.assertNotIn("RUN-ONE", last.read_text(encoding="utf-8"))
            self.assertIn("CHILD_STDOUT RUN-ONE", prev.read_text(encoding="utf-8"))
            self.assertNotIn("RUN-TWO", prev.read_text(encoding="utf-8"))
            self.assertEqual(boot_files(), [], output)

            # 2b. The Steam shortcut itself: a windowed --launch-title. The child's own nonzero
            #     status is the result, the new run is the last log, RUN-TWO moves to the
            #     previous one exactly once, the cache file goes and no box opens.
            shortcut = run("RUN-SHORTCUT", 11, 0, ["--launch-title=TEST00006"], headless=False)
            output = shortcut.stdout + shortcut.stderr
            self.assertEqual(shortcut.returncode, 11, output)
            self.assertIn("[PLAYER] Launch argv contains --gui: yes", shortcut.stdout)
            self.assertIn("[PLAYER] --launch-title child exited with code 11.", shortcut.stdout)
            self.assertIn("CHILD_STDOUT RUN-SHORTCUT", last.read_text(encoding="utf-8"), output)
            self.assertIn("CHILD_STDOUT RUN-TWO", prev.read_text(encoding="utf-8"), output)
            self.assertNotIn("RUN-SHORTCUT", prev.read_text(encoding="utf-8"))
            self.assertEqual(boot_files(), [], output)
            self.assertNotIn("DIALOG_HIDDEN", shortcut.stderr)

            # 3. A frame checkpoint the child reports reached (exit 42, NK_LAUNCH_EXIT_ACCEPTANCE_REACHED).
            third = run("RUN-THREE", 42, 0,
                        ["--launch-index=0", "--headless-accept-presented-frames=1"])
            output = third.stdout + third.stderr
            self.assertEqual(third.returncode, 0, output)
            self.assertIn("HEADLESS_ACCEPTANCE status=PASS presented_frames=1 child_exit=42",
                          third.stdout)
            self.assertIn("CHILD_STDOUT RUN-THREE", last.read_text(encoding="utf-8"))
            self.assertIn("CHILD_STDOUT RUN-SHORTCUT", prev.read_text(encoding="utf-8"))
            self.assertEqual(boot_files(), [], output)

            # 4. A checkpoint that times out: the player stops the child and keeps its output once.
            fourth = run("RUN-FOUR", 0, 60000,
                         ["--launch-index=0", "--headless-accept-presented-frames=1",
                          "--headless-timeout-ms=3000"])
            output = fourth.stdout + fourth.stderr
            self.assertEqual(fourth.returncode, 7, output)
            self.assertIn("HEADLESS_ACCEPTANCE status=FAIL reason=timeout", fourth.stderr)
            self.assertNotIn("could not be kept", fourth.stderr)
            self.assertIn("Game output kept in ", fourth.stdout)
            self.assertIn(last.name, fourth.stdout)
            self.assertIn("CHILD_STDOUT RUN-FOUR", last.read_text(encoding="utf-8"))
            self.assertIn("CHILD_STDOUT RUN-THREE", prev.read_text(encoding="utf-8"))
            self.assertEqual(boot_files(), [], output)

            # 5. The log cannot be written (its temporary name is taken by a folder): nothing
            #    rotates, the cache file stays as the run's only output, the status is the child's.
            (logs / "game-TEST00006-last.txt.next").mkdir()
            fifth = run("RUN-FIVE", 3, 0, ["--launch-title=TEST00006"])
            output = fifth.stdout + fifth.stderr
            self.assertEqual(fifth.returncode, 3, output)
            self.assertIn("[PLAYER] Headless launch child exited with code 3.", fifth.stdout)
            self.assertIn("could not be kept in the logs folder", fifth.stderr)
            self.assertNotIn("DIALOG_HIDDEN", fifth.stderr)  # a headless run opens no box
            self.assertIn("CHILD_STDOUT RUN-FOUR", last.read_text(encoding="utf-8"))
            self.assertIn("CHILD_STDOUT RUN-THREE", prev.read_text(encoding="utf-8"))
            left = boot_files()
            self.assertEqual(len(left), 1, output)
            self.assertIn("CHILD_STDOUT RUN-FIVE", left[0].read_text(encoding="utf-8"))

            # A stopped run also identifies its own surviving output without rotating twice.
            before = (last.read_bytes(), prev.read_bytes())
            sixth = run("RUN-SIX", 0, 60000,
                        ["--launch-index=0", "--headless-accept-presented-frames=1",
                         "--headless-timeout-ms=3000"])
            self.assertEqual(sixth.returncode, 7, sixth.stdout + sixth.stderr)
            self.assertIn("reason=timeout", sixth.stderr)
            self.assertIn("could not be kept in the logs folder", sixth.stderr)
            remaining = set(boot_files()) - set(left)
            self.assertEqual(len(remaining), 1)
            saved = remaining.pop()
            self.assertIn(saved.name, sixth.stderr)
            self.assertIn("CHILD_STDOUT RUN-SIX", saved.read_text(encoding="utf-8"))
            self.assertEqual((last.read_bytes(), prev.read_bytes()), before)

            # 7. The same failure on a windowed --launch-title, a shortcut with no console:
            #    stderr may be the unusable logs folder itself, so a box names the cache file.
            boxed = run("RUN-BOXED", 12, 0, ["--launch-title=TEST00006"], headless=False)
            output = boxed.stdout + boxed.stderr
            self.assertEqual(boxed.returncode, 12, output)
            self.assertIn("could not be kept in the logs folder", boxed.stderr)
            fresh = set(boot_files()) - set(left) - {saved}
            self.assertEqual(len(fresh), 1, output)
            boxed_file = fresh.pop()
            self.assertIn("CHILD_STDOUT RUN-BOXED", boxed_file.read_text(encoding="utf-8"))
            dialog = [line for line in boxed.stderr.splitlines() if "DIALOG_HIDDEN" in line]
            self.assertEqual(len(dialog), 1, boxed.stderr)
            self.assertIn("Nakagawa Recomp could not keep the game's log: ", dialog[0])
            self.assertIn(boxed_file.name, dialog[0])
            self.assertEqual((last.read_bytes(), prev.read_bytes()), before)

    def test_command_line_headless_timeout_names_where_its_output_went(self) -> None:
        """#4201: a --headless-launch run without a frame checkpoint that has not ended inside
        the player's fixed 120 s bound is stopped and exits 7, and the player names where the
        run's output went: the kept last log, or, when the log cannot be written, the cache
        file that still holds it. The two runs use separate data folders and run side by
        side, so the test waits out the bound once."""
        with tempfile.TemporaryDirectory(prefix=".cli-timeout-kept-", dir=ROOT) as kept_tmp, \
                tempfile.TemporaryDirectory(prefix=".cli-timeout-blocked-", dir=ROOT) as blocked_tmp:
            folders = {"kept": Path(kept_tmp), "blocked": Path(blocked_tmp)}
            roots: dict[str, Path] = {}
            procs: dict[str, subprocess.Popen] = {}
            results: dict[str, tuple[int, str, str]] = {}
            try:
                for name, scratch in folders.items():
                    user_root, layout = self.command_line_fixture(scratch)
                    roots[name] = user_root
                    if name == "blocked":
                        # The log's staging name (-last.txt.next, #4450) is taken by a folder,
                        # so it cannot be kept.
                        (user_root / "logs" / "game-TEST00006-last.txt.next").mkdir()
                    # The child outlives the bound; the player ends it.
                    args, env = self.command_line_args(scratch, user_root, layout,
                                                       f"RUN-{name.upper()}", 0, 180000,
                                                       ["--launch-title=TEST00006"], True)
                    procs[name] = subprocess.Popen(args, cwd=ROOT, env=env, text=True,
                                                   stdout=subprocess.PIPE,
                                                   stderr=subprocess.PIPE)
                for name, proc in procs.items():
                    out, err = proc.communicate(timeout=300)
                    results[name] = (proc.returncode, out, err)
            finally:
                for proc in procs.values():
                    if proc.poll() is None:
                        proc.kill()
                        proc.communicate()

            for name, (code, out, err) in results.items():
                with self.subTest(run=name):
                    self.assertEqual(code, 7, out + err)
                    self.assertIn("[PLAYER] Headless launch did not finish within 120000 ms; "
                                  "stopping the child.", err)

            code, out, err = results["kept"]
            logs = roots["kept"] / "logs"
            kept_lines = [line for line in out.splitlines()
                          if line.startswith("[PLAYER] Game output kept in ")]
            self.assertEqual(len(kept_lines), 1, out + err)
            self.assertTrue(kept_lines[0].endswith("game-TEST00006-last.txt"), kept_lines[0])
            self.assertNotIn("could not be kept", err)
            self.assertIn("CHILD_STDOUT RUN-KEPT",
                          (logs / "game-TEST00006-last.txt").read_text(encoding="utf-8"))
            self.assertEqual((logs / "game-TEST00006-prev.txt").read_bytes(),
                             b"EARLIER RUN BYTES\n")
            self.assertEqual(sorted((roots["kept"] / "cache").glob("player-boot-*.events")), [])

            code, out, err = results["blocked"]
            logs = roots["blocked"] / "logs"
            left = sorted((roots["blocked"] / "cache").glob("player-boot-*.events"))
            self.assertEqual(len(left), 1, out + err)
            self.assertIn("CHILD_STDOUT RUN-BLOCKED", left[0].read_text(encoding="utf-8"))
            warning = [line for line in err.splitlines()
                       if "Game output could not be kept in the logs folder; it stays in " in line]
            self.assertEqual(len(warning), 1, out + err)
            self.assertTrue(warning[0].endswith(left[0].name), warning[0])
            self.assertNotIn("Game output kept in ", out)
            self.assertEqual((logs / "game-TEST00006-last.txt").read_bytes(),
                             b"EARLIER RUN BYTES\n")
            self.assertFalse((logs / "game-TEST00006-prev.txt").exists())

    def test_hidden_window_keeps_the_launch_title_box_off_the_desktop(self) -> None:
        """SR_WINDOW_HIDDEN (set for every test and agent run) opens no message box. A refused
        --launch-title start, what a Steam shortcut runs, writes the box's title and text to
        stderr and ends as if the user had clicked OK. Failing before: the player asked SDL
        for the box whatever SR_WINDOW_HIDDEN said, and a release check's
        --launch-title=TEST00007 left one on the owner's desktop until it was clicked.

        SDL's dummy video driver (scratch_env) has no message boxes, so neither run here can
        open a real one: with SR_WINDOW_HIDDEN=0 the player asks SDL, which refuses, and the
        player names the refusal."""
        title = "Nakagawa Recomp could not start the game"
        refusal = "No game with disc ID TEST00007 is in this Nakagawa library."
        runs: dict[str, subprocess.CompletedProcess[str]] = {}
        with tempfile.TemporaryDirectory(prefix=".first-run-hidden-dialog-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            user_root = scratch / "user data"
            user_root.mkdir()
            for hidden in ("1", "0"):
                env = self.scratch_env(scratch)
                env.update({"SR_WINDOW_HIDDEN": hidden, "SDL_VIDEO_DRIVER": "dummy"})
                runs[hidden] = subprocess.run(
                    [str(PLAYER_EXE), f"--user-data-root={user_root}", "--launch-title=TEST00007",
                     f"--runtime-root={scratch / 'runtime'}"],
                    cwd=ROOT, env=env, capture_output=True, text=True, timeout=120, check=False,
                )
        for hidden, run in runs.items():
            with self.subTest(SR_WINDOW_HIDDEN=hidden):
                self.assertEqual(run.returncode, 2, run.stdout + run.stderr)
                self.assertIn(f"[PLAYER] --launch-title: {refusal}", run.stderr)
        lines = [line for line in runs["1"].stderr.splitlines() if "DIALOG_HIDDEN" in line]
        self.assertEqual(len(lines), 1, runs["1"].stderr)
        self.assertTrue(lines[0].startswith(
            "[PLAYER] DIALOG_HIDDEN (SR_WINDOW_HIDDEN is set, so no box opened): "
            f"{title}: {refusal}"), lines[0])
        self.assertTrue(lines[0].endswith("choose Add to Steam on its page again. [answered: OK]"),
                        lines[0])
        self.assertNotIn("could not be shown", runs["1"].stderr, "SDL was asked for a box")
        self.assertNotIn("DIALOG_HIDDEN", runs["0"].stderr)
        self.assertIn(f'[PLAYER] The message box "{title}" could not be shown', runs["0"].stderr)

    def test_demo_launch_index_names_its_bundled_entry_as_a_sample(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".first-run-demo-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            completed = self.run_route(scratch, ["--demo", "--launch-index=0", "--headless-launch"])
        # No runtime is built in the scratch root, so the bounded launch refuses.
        self.assertEqual(completed.returncode, 3, completed.stdout + completed.stderr)
        self.assertIn("SAMPLE", completed.stderr)

    def test_launch_index_that_is_not_a_whole_number_is_refused(self) -> None:
        """Audit 2026-11-17: --launch-index was read with atoi, so a value that is not a whole
        number (a typo in a shortcut, or an empty value) became 0 and launched the first entry.

        Failing before: --demo --launch-index=abc reached the first SAMPLE entry (exit 3, no
        runtime) instead of refusing the argument with exit 2."""
        with tempfile.TemporaryDirectory(prefix=".first-run-demo-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for value in ("abc", "", "1x", "-1", "99999999999"):
                with self.subTest(value=value):
                    completed = self.run_route(
                        scratch, ["--demo", f"--launch-index={value}", "--headless-launch"])
                    self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                    # An empty value is refused by the shared parser, by name.
                    self.assertIn("--launch-index needs a value" if not value
                                  else "--launch-index must be a whole number", completed.stderr)
                    self.assertNotIn("SAMPLE", completed.stdout + completed.stderr)

    def test_fresh_screenshot_checks_both_bundled_demos(self) -> None:
        """#4270: the one frame a screenshot saves must not present unchecked demos as missing."""
        with tempfile.TemporaryDirectory(prefix=".demo-shot-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            # Discovery looks beside the executable. Keep these packages out of the
            # shared test player's sandbox, which must have no demos for other tests.
            exe = scratch / PLAYER_EXE.name
            shutil.copy2(PLAYER_EXE, exe)
            for dll in PLAYER_EXE.parent.glob("*.dll"):
                shutil.copy2(dll, scratch / dll.name)
            demos = scratch / "demos"
            (demos / "images").mkdir(parents=True)
            source = b"synthetic demo executable"
            for disc_id, title_id in (("TEST00007", "showcase-scene-v1"),
                                      ("TEST00008", "showcase-breakout-v1")):
                synthetic_art_iso(demos / "images" / f"{disc_id}.iso", source_executable=source)
                synthetic_ready_package(demos, source, disc_id=disc_id, title_id=title_id)

            def capture(name: str, *, settle: bool = False, delay: bool = False) -> bytes:
                shot = scratch / f"{name}.bmp"
                env = self.scratch_env(scratch)
                if delay:
                    env["NK_UI_TEST_SCREENSHOT_DELAY_MS"] = "250"
                args = (["--view=library", "--ui-test-events=", "--ui-test-wait-background",
                         f"--ui-test-screenshot={shot}"] if settle else [f"--screenshot={shot}"])
                run = subprocess.run(
                    [str(exe), f"--user-data-root={scratch / name}",
                     f"--runtime-root={scratch / 'runtime'}", *args],
                    cwd=ROOT, env=env, capture_output=True, encoding="utf-8", errors="replace",
                    timeout=120, check=False,
                )
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertTrue(shot.is_file(), run.stdout)
                # The last status drawn for each demo, after any interactive frames.
                shown = {disc: (pending, word) for disc, pending, word in re.findall(
                    r"demo_status disc=(\S+) pending=(\d) text=\S+ (.+)", run.stdout)}
                status = ("0", "READY") if settle else ("1", "CHECKING")
                expected = {"TEST00008": status}
                if name != "missing":
                    expected["TEST00007"] = status
                self.assertEqual(shown, expected, run.stdout)
                return shot.read_bytes()

            self.assertTrue(capture("fresh") == capture("delayed", delay=True),
                            "a delay changed the demo screenshot")
            capture("settled", settle=True)
            # A genuinely missing package must still fail discovery.
            (demos / "packages" / "TEST00007" / "package.json").unlink()
            capture("missing")

    def test_screenshot_that_is_not_saved_fails_the_run(self) -> None:
        """Audit 2026-11-17: --screenshot logged a failed save and still exited 0, and a
        --width or --height of zero or less (read with atoi) went on to draw.

        Failing before: a capture into a folder that does not exist exited 0, and --width=0
        drew a frame instead of refusing the argument."""
        with tempfile.TemporaryDirectory(prefix=".first-run-screenshot-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            missing = scratch / "no-such-folder" / "shot.bmp"
            completed = self.run_route(scratch, ["--view=library", f"--screenshot={missing}"])
            self.assertNotEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertIn("Failed saving screenshot", completed.stderr)
            self.assertFalse(missing.exists())
            shot = scratch / "shot.bmp"
            for size in ("--width=0", "--height=-5", "--width=abc", "--height="):
                with self.subTest(size=size):
                    completed = self.run_route(
                        scratch, ["--view=library", size, f"--screenshot={shot}"])
                    self.assertEqual(completed.returncode, 2, completed.stdout + completed.stderr)
                    self.assertIn("--height needs a value" if size == "--height="
                                  else "--width and --height must be whole numbers",
                                  completed.stderr)
                    self.assertFalse(shot.exists())
            completed = self.run_route(
                scratch, ["--view=library", "--width=640", "--height=360", f"--screenshot={shot}"])
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            self.assertTrue(shot.is_file())

    def test_stage_route_finishes_when_the_completion_event_is_lost(self) -> None:
        """Audit 2026-11-17: the staging worker's completion reached the launcher only as an
        SDL event. If SDL refused the push (a full queue), the wizard stayed extracting for
        the rest of the session. NK_UI_TEST_DROP_WORKER_EVENT models that refusal.

        Failing before: the --stage route never reached the ready library card. The frame
        loop now finishes a staging job whose worker is done, as it does for a PSN job."""
        sys.path.insert(0, str(ROOT / "tools"))
        from test_iso_parity import (
            archive_title_manifest,
            build_plain_mips_elf,
            create_archive_title_iso,
        )

        with tempfile.TemporaryDirectory(prefix=".first-run-archive-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            iso = scratch / "archive.iso"
            create_archive_title_iso(iso, disc_id="ULUS99996", title="Synthetic Archive",
                                     executable=build_plain_mips_elf())
            user_root = scratch / "user-data"
            (user_root / "manifests").mkdir(parents=True)
            (user_root / "manifests" / "archive.json").write_text(
                json.dumps(archive_title_manifest("ULUS99996", "archive-ulus99996")),
                encoding="utf-8",
            )
            env = self.scratch_env(scratch)
            env["NK_UI_TEST_DROP_WORKER_EVENT"] = "1"
            completed = subprocess.run(
                [str(PLAYER_EXE), f"--user-data-root={user_root}", f"--iso={iso}", "--stage",
                 "--ui-test-events=WAIT_VIEW=ready_library,30000;QUIT",
                 f"--ui-test-screenshot={scratch / 'last-frame.bmp'}"],
                cwd=ROOT, env=env, capture_output=True, text=True, timeout=120, check=False,
            )
            self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
            frames = parse_frames(completed.stdout)
            self.assertTrue(frames, completed.stdout)
            self.assertEqual(frames[-1]["view"], "ready_library", completed.stdout)
            self.assertEqual(frames[-1]["extracting"], "0")
            library = json.loads((user_root / "library.json").read_text(encoding="utf-8"))
            self.assertEqual([game["disc_id"] for game in library["games"]], ["ULUS99996"])


class ScreenshotDeterminismTests(unittest.TestCase):
    """#2124: two --screenshot captures of one view from one build are the same bytes.

    Failing-before: the launcher drew its one captured frame at the time since SDL
    started, so the background waves (which step with that clock at 30 Hz) and any
    progress sweep came out different from run to run. --screenshot now draws at a
    held time.

    The second capture of each view waits NK_UI_TEST_SCREENSHOT_DELAY_MS (a test-only
    hook) before it draws, so the two runs are always at least seven wave steps apart
    on the real clock. Without the held time, the test therefore fails every time,
    not only when two runs happen to land in different steps.

    Each run has its own data folder, as in the issue's repro. The Settings page
    prints that folder's path ("Saves: ..."), so there the two captures may differ
    only within one line of text."""

    VIEWS = ("library", "settings", "developer-log", "accessibility-settings", "psp-fonts",
             "updates", "wizard", "building", "empty")
    DELAY_MS = "250"  # 7.5 steps of the waves' 30 Hz clock
    TEXT_LINE_ROWS = 16

    def capture(self, scratch: Path, view: str, run: int, delay_ms: str | None) -> bytes:
        # Same-length folder names, so only the run number differs in the printed path.
        data = scratch / f"data-{run}"
        shutil.rmtree(data, ignore_errors=True)
        profile = data / "profile"
        for folder in (data / "appdata", data / "localappdata", profile):
            folder.mkdir(parents=True)
        env = os.environ.copy()
        env.update({
            "SDL_VIDEODRIVER": "dummy", "SDL_RENDER_DRIVER": "software", "SDL_AUDIODRIVER": "dummy",
            "APPDATA": str(data / "appdata"), "LOCALAPPDATA": str(data / "localappdata"),
            "USERPROFILE": str(profile), "HOME": str(profile),
            "XDG_CONFIG_HOME": str(profile / "config"), "XDG_DATA_HOME": str(profile / "data"),
            "XDG_CACHE_HOME": str(profile / "cache"),
        })
        env.pop("NK_UI_TEST_SCREENSHOT_DELAY_MS", None)
        if delay_ms is not None:
            env["NK_UI_TEST_SCREENSHOT_DELAY_MS"] = delay_ms
        shot = scratch / f"{view}-{run}.bmp"
        completed = subprocess.run(
            [str(PLAYER_EXE), f"--view={view}", f"--screenshot={shot}", "--width=1280",
             "--height=720", f"--user-data-root={data / 'user'}", f"--runtime-root={data / 'runtime'}"],
            cwd=ROOT, env=env, capture_output=True, text=True, timeout=120, check=False,
        )
        # A bare capture prints no UI_NEXT_ACTIVE marker (that needs a --ui-test-* option), so
        # the marker cannot tell a host without the launcher from a broken view: a capture
        # that fails, exits nonzero or saves no frame is a failure, never a skip.
        report = f"--view={view}:\n{completed.stdout}\n{completed.stderr}"
        self.assertEqual(completed.returncode, 0, f"the player failed; {report}")
        self.assertIn("[PLAYER] Screenshot saved", completed.stdout, f"no screenshot; {report}")
        self.assertTrue(shot.is_file(), f"no screenshot file; {report}")
        return shot.read_bytes()

    @staticmethod
    def differing_rows(scratch: Path, view: str) -> list[int]:
        width, height, bpp, a = read_bmp(scratch / f"{view}-1.bmp")
        _, _, _, b = read_bmp(scratch / f"{view}-2.bmp")
        stride = (width * (bpp // 8) + 3) & ~3
        return [row for row in range(height)
                if a[row * stride:(row + 1) * stride] != b[row * stride:(row + 1) * stride]]

    def test_two_captures_of_each_view_are_the_same_bytes(self) -> None:
        with tempfile.TemporaryDirectory(prefix=".screenshot-twice-", dir=ROOT) as tmp:
            scratch = Path(tmp)
            for view in self.VIEWS:
                with self.subTest(view=view):
                    first = self.capture(scratch, view, 1, None)
                    second = self.capture(scratch, view, 2, self.DELAY_MS)
                    if first == second:
                        continue
                    rows = self.differing_rows(scratch, view)
                    if view == "settings" and rows and rows[-1] - rows[0] < self.TEXT_LINE_ROWS:
                        continue  # only the printed data folder's path
                    self.fail(f"--view={view}: the two captures differ in {len(rows)} rows "
                              f"({rows[0]} to {rows[-1]})" if rows else
                              f"--view={view}: the two captures differ")


class PlayerVersionIdentityTests(unittest.TestCase):
    """The About page's build date comes from SOURCE_DATE_EPOCH when it is set.

    A dry run of the player link shows the define the build passes; nothing is
    compiled. The date itself (MM-DD-YYYY from the epoch) is checked by
    tests/native/test_player_screens.c.

    `player-ui-regressions` runs this module under `make -j4 --output-sync=target`,
    and that make's MAKEFLAGS (its jobserver and its output-sync mutex handle) reach
    the dry run through the environment. The handle is a raw Windows handle number
    the child never inherits, so a dry run that used it could wait on whatever
    handle has that number in its own process: hosted runs hung for the whole
    timeout holding jobserver tokens. `-j1 --output-sync=none` makes the dry run
    a standalone make while keeping the variables the shard passes (CC, VULKAN_SDK).
    """

    # A dry run takes about 13 s on a Windows desktop, and the shard that runs both
    # of them takes 41-67 s on hosted Windows runners; 180 s is about three times
    # that whole shard, so a stuck dry run fails in minutes, not after ten.
    DRY_RUN_TIMEOUT_S = 180
    # The Makefile's stops for a host without SDL3 or a Vulkan SDK (Makefile, mk/pipeline.mk).
    MISSING_DEPENDENCY = re.compile(r"SDL3 discovery failed|No usable Vulkan SDK found")

    def _player_defines(self, env_extra: dict[str, str]) -> list[str]:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("make is not on PATH")
        env = dict(os.environ)
        env.update(env_extra)
        with tempfile.TemporaryDirectory(prefix="nk-player-identity-") as scratch:
            build_root = Path(scratch).as_posix()
            exe = f"{build_root}/nakagawa_player{'.exe' if os.name == 'nt' else ''}"
            run = subprocess.run(
                [make, "--no-print-directory", "-j1", "--output-sync=none", "-n", "-B",
                 f"BUILD_ROOT={build_root}", exe],
                cwd=ROOT, env=env, capture_output=True, text=True,
                timeout=self.DRY_RUN_TIMEOUT_S,
            )
        if run.returncode != 0:
            # Only the Makefile's own missing-dependency stops are a reason to skip; any
            # other failing dry run (a Makefile error, a missing rule) is a failure.
            if self.MISSING_DEPENDENCY.search(run.stderr):
                self.skipTest(f"the player dry run needs its build dependencies: {run.stderr[-400:]}")
            self.fail(f"the player dry run failed ({run.returncode}): {run.stderr[-2000:]}")
        return re.findall(r"-DNK_PLAYER_BUILD_[A-Z]+=\S+", run.stdout)

    def test_a_failing_dry_run_is_a_failure_not_a_skip(self) -> None:
        """A Makefile stop that is not a missing build dependency fails the identity check.
        Failing-before: every nonzero dry run was a skip, so a malformed SOURCE_DATE_EPOCH,
        which the Makefile refuses by name (mk/runtime_sources.mk), read as a skip."""
        try:
            self._player_defines({"SOURCE_DATE_EPOCH": "not-a-timestamp"})
        except unittest.SkipTest as skipped:
            if "make is not on PATH" in str(skipped) or self.MISSING_DEPENDENCY.search(str(skipped)):
                raise
            self.fail(f"a Makefile error was reported as a skip: {skipped}")
        except self.failureException as failed:
            self.assertIn("SOURCE_DATE_EPOCH must be a decimal Unix timestamp", str(failed))
        else:
            self.fail("the dry run accepted a malformed SOURCE_DATE_EPOCH")

    def test_source_date_epoch_fixes_the_build_date(self) -> None:
        defines = self._player_defines({"SOURCE_DATE_EPOCH": "1792713600"})
        self.assertIn("-DNK_PLAYER_BUILD_EPOCH=1792713600LL", defines)
        again = self._player_defines({"SOURCE_DATE_EPOCH": "1792713600"})
        self.assertEqual(defines, again, "the same epoch gives the same defines")


class PlayerUiStringSourceTests(unittest.TestCase):
    """Keep launcher copy in the English catalog, including text built before draw calls."""

    SOURCES = ("src/player/ui", "src/ui")
    # The in-game overlay's pages (#2953) resolve the same catalog through the shared UI core.
    OVERLAY_SOURCES = ("src/rt/overlay",)
    # The update check's and installer's errors (#2953) reach the launcher's error page.
    UPDATE_CHECK_SOURCE = "src/player/update_check.c"
    # These files provide data or backend diagnostics rather than composing screen text.
    # Still check their text-sink calls. New files get the full check by default.
    SINK_ONLY = frozenset({
        # The overlay host's errors are stderr diagnostics for gui.c, never drawn on a page.
        "src/rt/overlay/overlay_host.c",
        "src/player/ui/love_all_credits.c",
        "src/player/ui/player_ui_art.c",
        "src/player/ui/player_ui_at3.c",
        # The mixer reports errors and state tokens to the adapter, which owns screen copy.
        "src/player/ui/player_ui_music.c",
        "src/player/ui/player_ui_snd0.c",
        "src/player/ui/player_ui_sound.c",
        "src/player/ui/player_ui_vorbis.c",
        "src/ui/backend/nk_ui_sdlr.c",
        "src/ui/backend/nk_ui_vk.c",
        "src/ui/nk_ui_assets.c",
        "src/ui/nk_ui_clay.c",
        "src/ui/nk_ui_dump.c",
        "src/ui/nk_ui_image.c",
        "src/ui/nk_ui_ttf.c",
    })
    TEXT_SINKS = frozenset({
        "nk_ui_badge", "nk_ui_button", "nk_ui_button_between", "nk_ui_button_width",
        "nk_ui_caps", "nk_ui_draw_add_text", "nk_ui_draw_add_text_centered",
        "nk_ui_draw_add_text_spaced", "nk_ui_eyebrow", "nk_ui_frame_text",
        "nk_ui_hero", "nk_ui_label", "nk_ui_prompt_bar", "nk_ui_status_pill",
        "nk_ui_tag", "nk_ui_text", "nk_ui_text_break", "nk_ui_text_clamp",
        "nk_ui_text_role", "nk_ui_text_width", "nk_ui_add_tile", "nk_ui_tile",
        "nk_ui_top_bar", "nk_ui_section_tabs", "scr_flow_end", "scr_flow_eyebrow",
    })
    # Strings passed to these calls are consumed as keys/paths or diagnostic records.
    NON_COPY_CALLS = frozenset({
        "getenv", "memcmp", "nk_fopen_utf8", "nk_platform_env_utf8",
        "nk_ui_clay_report_own", "nk_ui_fail", "player_dev_log_add",
        "strcmp", "strncmp", "strstr",
    })
    C_TOKEN = re.compile(
        r'(?P<comment>//[^\n]*|/\*.*?\*/)'
        r"|(?P<char>'(?:\\.|[^'\\])*')"
        r'|(?P<string>(?:u8|[LuU])?"(?:\\.|[^"\\])*")'
        r"|(?P<name>[A-Za-z_]\w*)|(?P<other>[^\s])",
        re.S,
    )
    PRINTF_FIELD = re.compile(
        r"%(?:\d+\$)?[-+#0 ']*(?:\d+|\*\d*\$?)?"
        r"(?:\.(?:\d*|\*\d*\$?))?(?:hh|ll|[hljztL])?[diuoxXfFeEgGaAcspn%]"
    )
    C_ESCAPE = re.compile(r"\\(x[0-9a-fA-F]+|u[0-9a-fA-F]{4}|U[0-9a-fA-F]{8}|[0-7]{1,3}|.)", re.S)
    COMPATIBILITY_CATEGORIES = frozenset({
        '"Works"', '"Partially works"', '"Boots to a named boundary"',
        '"Not started"', '"Not supported"', '"Experimental"', '"Untested"',
    })
    COMPATIBILITY_KEYS = frozenset({
        '"display-smoke-v1"', '"synthetic-allegrex-v1"', '"pspdev-phase5-v1"',
        '"synthetic-title2-v1"', '"showcase-scene-v1"', '"showcase-breakout-v1"',
        '"UCUS98701"', '"UCUS-98701"', '"PAC-MAN Championship Edition"',
        '"ULUS10390"', '"ULUS-10390"', '"UCUS98744"', '"UCUS-98744"',
    })
    OVERLAY_KEY_NAMES = frozenset({
        '"up"', '"down"', '"left"', '"right"', '"lshift"', '"rshift"',
        '"lctrl"', '"rctrl"', '"lalt"', '"ralt"',
    })
    OVERLAY_GE_FORMATS = frozenset({
        '"CLUT4"', '"CLUT8"', '"CLUT16"', '"CLUT32"', '"DXT1"', '"DXT3"', '"DXT5"', '"DEPTH16"',
    })
    # File names and download fields the update check formats, never shown as words.
    UPDATE_CHECK_FILE_NAMES = frozenset({
        '"nakagawa-recomp-%s-windows-x64.zip"', '"nakagawa-recomp-%s-linux-x64.tar.gz"',
        '"nakagawa-recomp-%s-android-arm64.apk"', '"%s.sha256"', '"%s.minisig"', '"%s.minisig2"',
        '"%s.partial"',
        '"%.*s%cSTART HERE.txt"', '"%.*s%cunins000.exe"', '"%s\\\\SHA256SUMS.txt"', '"SHA256SUMS.txt"',
        '"%s\\\\tar.exe"', '"%s\\\\bin\\\\nakagawa_player.exe"', '"bin\\\\nakagawa_player.exe"',
        # The Linux archive's release folder and player (#5102).
        '"%.*s%cSHA256SUMS.txt"', '"%s/SHA256SUMS.txt"', '"%s/bin/nakagawa_player"',
        '"bin/nakagawa_player"',
        '"nakagawa-update"', '"github.com"',
    })
    # These strings are protocol names, paths, units or proper names. Keep the
    # source/call context with each exception to catch the same word in copy.
    DATA_CONTEXTS = {
        "src/player/ui/launcher_themes.h": {
            '"standard"': r"#\s*define\s+LAUNCHER_THEME_STANDARD_ID\s*$",
            '"wave"': r"#\s*define\s+LAUNCHER_THEME_(?:WAVE_ID|UNLOCK_WAVE)\s*$",
        },
        "src/player/ui/player_ui_music.h": {
            '"assets/music/launcher/ChillLofi.ogg"': r"#\s*define\s+PLAYER_UI_MUSIC_TRACK\s*$",
        },
        "src/player/ui/player_ui_snd0.h": {
            '"PSP_GAME/SND0.AT3"': r"#\s*define\s+PLAYER_UI_SND0_PATH\s*$",
        },
        "src/player/ui/player_ui_nk.c": {
            '"Windows"': r"\?\s*$",
            '"KB"': r"bytes\s*>=\s*1024u\s*\?\s*$",
            '"cpython-embed-amd64"': r"\bPLAYER_PREREQ_BOOTSTRAP\s*\?\s*$",
            '"nakagawa_player"': r"\?\s*base\s*:\s*$",
            '"GAME_MUSIC_DAMAGED"': r"\bPLAYER_UI_SND0_DAMAGED\s*\?\s*$",
            '"GAME_MUSIC_NO_DEVICE"': r"^\s*:\s*$",
            '"LAUNCHER_MUSIC_MISSING"': r"\bPLAYER_UI_MUSIC_MISSING\s*\?\s*$",
            '"LAUNCHER_MUSIC_DAMAGED"': r"\bPLAYER_UI_MUSIC_DAMAGED\s*\?\s*$",
            '"LAUNCHER_MUSIC_NO_DEVICE"': r"^\s*:\s*$",
        },
    }

    @classmethod
    def has_words(cls, token: str) -> bool:
        """Remove printf fields and decode C escapes before checking for letters."""
        text = token[token.index('"') + 1:-1]
        fragments = bytearray()
        i = 0
        for m in cls.C_ESCAPE.finditer(text):
            fragments.extend(text[i:m.start()].encode("utf-8"))
            escape = m.group(1)
            if escape.startswith("x"):
                fragments.append(int(escape[1:], 16) & 255)
            elif escape[0] in "uU" and len(escape) > 1:
                fragments.extend(chr(int(escape[1:], 16)).encode("utf-8", errors="replace"))
            elif escape[0] in "01234567":
                fragments.append(int(escape, 8) & 255)
            # The remaining valid C escapes produce punctuation or control bytes.
            i = m.end()
        fragments.extend(text[i:].encode("utf-8"))
        value = cls.PRINTF_FIELD.sub("", fragments.decode("utf-8", errors="replace"))
        return any(char.isalpha() for char in value)

    @staticmethod
    def regression_arm_lines(source: str) -> set[int]:
        """The positive UI-regression preprocessor arms contain protocol and fixtures."""
        scopes: list[bool] = []
        test_lines = set()
        for number, line in enumerate(source.splitlines(), 1):
            directive = re.match(r"\s*#\s*(ifn?def|if|else|elif|endif)\b(.*)", line)
            if directive:
                kind, expr = directive.groups()
                if kind in {"if", "ifdef", "ifndef"}:
                    scopes.append(
                        (kind == "ifdef" and expr.strip() == "NK_PLAYER_UI_REGRESSION_TEST")
                        or (kind == "if" and expr.strip() == "defined(NK_PLAYER_UI_REGRESSION_TEST)")
                    )
                elif scopes and kind == "endif":
                    scopes.pop()
                elif scopes:
                    scopes[-1] = False
            if any(scopes):
                test_lines.add(number)
        return test_lines

    @classmethod
    def keep_data_literal(
        cls, path: str, token: str, before: str, after: str, in_compatibility_lookup: bool,
        call: str = "",
    ) -> bool:
        """Data displayed verbatim or consumed by a specific non-text declaration."""
        context = cls.DATA_CONTEXTS.get(path, {}).get(token)
        if context and re.search(context, before):
            return True
        if path == "src/player/ui/player_ui_nk.h":
            return (re.fullmatch(r'"\d+\.\d+\.\d+(?:[-+][a-zA-Z0-9.+-]+)?"', token) is not None
                    and re.search(r"#\s*define\s+NK_PLAYER_VERSION\s*$", before) is not None)
        if path == "src/player/ui/scr_title.c":
            # Raw docs/COMPATIBILITY.md keys compared by player_ui_tier_for_category.
            return (token in cls.COMPATIBILITY_CATEGORIES
                    and re.match(r"\s*,\s*PLAYER_UI_TIER_\w+\s*\}", after) is not None)
        if path == "src/player/ui/player_ui_nk.c":
            if token in cls.COMPATIBILITY_KEYS:
                return before.strip() == "{" and re.match(r'\s*,\s*"', after) is not None
            if token in cls.COMPATIBILITY_CATEGORIES:
                return (re.match(r"\s*,\s*(?:PLAYER_UI_TIER_|NK_UI_STR\(ADAPTER_COMPAT_)", after) is not None
                        or (in_compatibility_lookup and re.search(r"\breturn\s*$", before) is not None))
        if path == "src/player/ui/ui_keyboard.c":
            # Physical rows of keyboard characters, never translated as words.
            return token in {'"qwertyuiop"', '"asdfghjkl\'"', '"zxcvbnm,.-"'}
        if path == "src/player/ui/scr_about.c":
            # A live source URL and version prefix are shown verbatim.
            return (token == '"github.com/Jstar269/nakagawa-recomp"'
                    or (token == '"v"' and re.match(r"\s*NK_PLAYER_VERSION\b", after) is not None))
        if path == "src/player/ui/scr_shared.h":
            return (token == '"host[:lobby_port[,data_port]]"'
                    and "SCR_ONLINE_PLAY_OWN_FORMAT" in before)
        if path == "src/ui/nk_ui_prompts.c":
            return re.fullmatch(r'"input-prompts/[a-z0-9_]+\.png"', token) is not None
        if path == "src/ui/nk_ui_theme.c":
            return re.fullmatch(r'"assets/fonts/ui/[\w/-]+\.ttf"', token) is not None
        if path == "src/rt/overlay/overlay_controls.c":
            # Input-profile key names looked up by nk_host_key_from_name, never shown.
            return (token in cls.OVERLAY_KEY_NAMES
                    and re.search(r"\bk_(?:arrows|shift|ctrl|alt)\[\]\s*=\s*\{", before) is not None)
        if path == cls.UPDATE_CHECK_SOURCE:
            # Error codes, GitHub release JSON keys, file names, tar's arguments and the
            # marker file's line are data. The titles and bodies beside them are copy.
            if re.fullmatch(r'"[A-Z][A-Z0-9_]*"', token):
                return call in {"set_error", "download_error"}
            if call in {"json_string", "nk_json_obj_get"}:
                return re.fullmatch(r'"[a-z_]+"', token) is not None
            if call == "snprintf":
                return token in cls.UPDATE_CHECK_FILE_NAMES
            if call == "fputs":
                return token == '"Nakagawa is unpacking an update here.\\n"'
            if call == "fdopen":
                return token in {'"rb"', '"w+b"'}
            if call == "memfd_create":
                return token == '"nakagawa-update"'
            if call == "" and token == '"PATH=/usr/bin:/bin"':
                return re.search(r"\bunpack_environment\[\]\s*=\s*\{\s*$", before) is not None
            if call == "" and token == '"/proc/self/fd/0"':
                return re.search(r"\bunpack_archive\s*=\s*$", before) is not None
            # The system's tar by its fixed paths on Linux and its options (#5102) are data as well.
            return token in {'"https://"', '"-xf"', '"-C"', '"/usr/bin/tar"', '"/bin/tar"',
                             '"--no-same-owner"', '"--no-same-permissions"'} and call == ""
        if path == "src/rt/overlay/overlay_dev.c":
            # The GE's texture format mnemonics and a hexadecimal guest address, shown verbatim.
            return ((token in cls.OVERLAY_GE_FORMATS and re.fullmatch(r'\s*(?:"\w+",\s*)*', before) is not None)
                    or token == '"0x%08X"')
        return False

    @classmethod
    def problems(cls, path: str, source: str) -> list[str]:
        # Text producers receive a lexical sweep so descriptor arrays, model fields,
        # return values, and formatting intermediates are checked even when separated
        # from the draw call. The known lower-level files get a weaker call-site check,
        # which does not follow strings assigned to a local before a text-sink call.
        calls: list[str] = []
        previous = ""
        problems = []
        test_lines = cls.regression_arm_lines(source) if path.startswith("src/player/ui/") else set()
        lookup = (re.search(r"\bplayer_ui_compatibility_words\([^;]*?\)\s*\{.*?^\}",
                            source, re.S | re.M)
                  if path == "src/player/ui/player_ui_nk.c" else None)
        for m in cls.C_TOKEN.finditer(source):
            if m.lastgroup == "comment":
                continue
            token = m.group()
            if token == "(":
                if previous == "fprintf" and re.match(r"\s*(?:stderr|stdout)\s*,", source[m.end():]):
                    calls.append("fprintf(stream)")
                else:
                    calls.append(previous)
            elif token == ")" and calls:
                calls.pop()
            elif m.lastgroup == "string":
                in_sink = any(call in cls.TEXT_SINKS for call in calls)
                if not in_sink and path in cls.SINK_ONLY:
                    previous = token
                    continue
                line = source.count("\n", 0, m.start()) + 1
                before = source[source.rfind("\n", 0, m.start()) + 1:m.start()]
                after = source[m.end():]
                call = calls[-1] if calls else ""
                in_compatibility_lookup = lookup is not None and lookup.start() < m.start() < lookup.end()
                if (cls.has_words(token)
                    and not re.match(r"\s*#\s*(include|pragma|error)\b", before)
                    and not (token == '"C"' and re.search(r"\bextern\s*$", before))
                    and call not in cls.NON_COPY_CALLS
                    and call != "fprintf(stream)"
                    and not (call == "player_app_set_error"
                             and re.fullmatch(r'"(?:SAVES_\w+|REMOVE_PLAN)_FAILED"', token))
                    and not (not in_sink and line in test_lines)
                    and not cls.keep_data_literal(path, token, before, after, in_compatibility_lookup,
                                                  call)):
                    problems.append(f"{path}:{line}: use NK_UI_STR for {token}")
            previous = token
        return problems

    def test_launcher_strings_come_from_the_catalog(self) -> None:
        problems = []
        for directory in self.SOURCES:
            for path in sorted((ROOT / directory).rglob("*")):
                relative = path.relative_to(ROOT).as_posix()
                if path.suffix not in {".c", ".h", ".inc"} or relative == "src/ui/nk_ui_text.h":
                    continue
                problems.extend(self.problems(relative, path.read_text(encoding="utf-8")))
        self.assertEqual(problems, [], "\n".join(problems))

    def test_overlay_strings_come_from_the_catalog(self) -> None:
        """#2953: the in-game overlay's pages take their copy from the catalog too."""
        problems = []
        scanned = 0
        for directory in self.OVERLAY_SOURCES:
            for path in sorted((ROOT / directory).rglob("*")):
                if path.suffix not in {".c", ".h", ".inc"}:
                    continue
                scanned += 1
                problems.extend(self.problems(path.relative_to(ROOT).as_posix(),
                                              path.read_text(encoding="utf-8")))
        self.assertGreater(scanned, 0, "no overlay sources found")
        self.assertEqual(problems, [], "\n".join(problems))

    def test_update_check_strings_come_from_the_catalog(self) -> None:
        """#2953: the update check's titles and bodies come from the catalog."""
        path = ROOT / self.UPDATE_CHECK_SOURCE
        problems = self.problems(self.UPDATE_CHECK_SOURCE, path.read_text(encoding="utf-8"))
        self.assertEqual(problems, [], "\n".join(problems))

    def test_guard_finds_update_check_copy_and_keeps_its_data(self) -> None:
        source = (
            'set_error(error, "UPDATE_OFFLINE", NK_UI_STR(UPDATE_TITLE_OFFLINE), "Try again later.");\n'
            'const char *tag = json_string(release, "tag_name");\n'
            'snprintf(sums, sizeof(sums), "SHA256SUMS.txt");\n'
            'snprintf(text, sizeof(text), "Unpacking left out %.200s.", missing);\n'
            'set_error(error, "Update failed", NK_UI_STR(UPDATE_TITLE_OFFLINE), text);\n'
            'const char *code = "UPDATE_OFFLINE";\n'
            'const char *label = json_string(release, "Release notes");\n'
            'fputs("Nakagawa is unpacking an update here.\\n", file);\n'
            'fputs("Unpacking an update", file);\n'
            'const char *argv[] = { tar_exe, "-xf", zip_path, "-C", staging, NULL };\n'
        )
        problems = self.problems(self.UPDATE_CHECK_SOURCE, source)
        self.assertEqual([p.split(":")[1] for p in problems], ["1", "4", "5", "6", "7", "9"])
        # Another file gets no update-check exemptions.
        self.assertEqual(len(self.problems("src/player/ui/scr_future.c", source)), 12)

    def test_guard_checks_unpack_configuration_in_its_source_context(self) -> None:
        source = (
            'FILE *archive = fdopen(fd, "rb");\n'
            'FILE *snapshot = fdopen(fd, "w+b");\n'
            'fd = memfd_create("nakagawa-update", flags);\n'
            'const char *const unpack_environment[] = { "PATH=/usr/bin:/bin", NULL };\n'
            'unpack_archive = "/proc/self/fd/0";\n'
            'set_error(error, "UPDATE_UNPACK_FAILED", title, "PATH=/usr/bin:/bin");\n'
            'set_error(error, "UPDATE_UNPACK_FAILED", title, "/proc/self/fd/0");\n'
        )
        problems = self.problems(self.UPDATE_CHECK_SOURCE, source)
        self.assertEqual([p.split(":")[1] for p in problems], ["6", "7"])

    def test_guard_finds_overlay_copy_and_keeps_its_data(self) -> None:
        source = (
            'static const char *const k_arrows[] = {"up", "down", "left", "right"};\n'
            'static const NkUiPromptItem prompts[] = {{NK_UI_PROMPT_ACT_BACK, "Back"}};\n'
            'key_group(keys, taken, count, k_arrows, 4u, "Arrow keys", words, list);\n'
            'nk_ui_button(ui, NK_OVERLAY_ID_RESUME, NK_UI_STR(OVERLAY_BUTTON_RESUME), 0u);\n'
        )
        problems = self.problems("src/rt/overlay/overlay_controls.c", source)
        self.assertEqual([p.split(":")[1] for p in problems], ["2", "3"])
        # Key names are data only in the controls file's key tables.
        self.assertEqual(len(self.problems("src/rt/overlay/overlay_pause.c", source)), 6)
        source = (
            'static const char *const names[] = {\n'
            '    "5650", "CLUT4", "DXT1",\n'
            '};\n'
            '(void)snprintf(text, sizeof(text), "0x%08X", (unsigned)w->addr);\n'
            'return "UNKNOWN";\n'
            'nk_ui_text(ui, DEV_ID_EMPTY, "CLUT4", &empty);\n'
        )
        problems = self.problems("src/rt/overlay/overlay_dev.c", source)
        self.assertEqual([p.split(":")[1] for p in problems], ["5", "6"])
        # The host's diagnostics stay literal, but a string drawn there still needs the catalog.
        host = ('host_error(error, error_size, "out of memory");\n'
                'nk_ui_text(ui, id, "Raw overlay copy", &style);\n')
        self.assertEqual([p.split(":")[1] for p in self.problems("src/rt/overlay/overlay_host.c", host)],
                         ["2"])

    def test_guard_finds_direct_descriptor_and_formatted_copy(self) -> None:
        source = (
            'nk_ui_button(ui, id, "Open this game", 0);\n'
            'static const NkUiPromptItem prompt[] = {{NK_UI_PROMPT_ACT_BACK, "Go back"}};\n'
            'snprintf(buffer, sizeof buffer, "%u games wait", count);\n'
            'model.message = "Ready to play";\n'
            'nk_ui_text_role(ui, id, buffer, NK_UI_TYPE_BODY, colour);\n'
        )
        problems = self.problems("src/player/ui/scr_future.c", source)
        self.assertEqual([p.split(":")[1] for p in problems], ["1", "2", "3", "4"])

    def test_guard_keeps_paths_keys_glyphs_and_diagnostics(self) -> None:
        source = (
            '#include "player_ui_nk.h"\n'
            '/* "Inside a comment" */\n'
            'file = nk_fopen_utf8("assets/fonts/example.ttf", "rb");\n'
            'if (strcmp(getenv("NK_UI_TEST_X"), "record") == 0) {\n'
            '    fprintf(stderr, "Could not open the diagnostic log");\n'
            '    nk_ui_status_pill(ui, id, "\\xE2\\x97\\x8F", NK_UI_STR(TEST_READY), tone);\n'
            '}\n'
        )
        self.assertEqual(self.problems("src/player/ui/scr_future.c", source), [])
        # Even known lower-level files must catalog literals passed into a draw call.
        source += 'nk_ui_text(ui, id, "Raw text", &style);\n'
        self.assertEqual(len(self.problems("src/ui/backend/nk_ui_vk.c", source)), 1)

    def test_guard_does_not_skip_draw_copy_in_test_arms(self) -> None:
        source = (
            '#ifdef NK_PLAYER_UI_REGRESSION_TEST\n'
            'snprintf(now, sizeof now, "title=%s|tab=%d", title, tab);\n'
            'nk_ui_text(ui, id, "Raw test copy", &style);\n'
            '#else\n'
            'const char *label = "Raw production copy";\n'
            '#endif\n'
        )
        problems = self.problems("src/player/ui/player_ui_nk.c", source)
        self.assertEqual([p.split(":")[1] for p in problems], ["3", "5"])


_PSEUDO_CATALOG_ROW = re.compile(r"^#define\s+NK_UI_EN_([A-Z0-9_]+)[ \t]+(.+)$", re.MULTILINE)
_PSEUDO_LITERAL = re.compile(r'"(?:\\.|[^"\\])*"')
_PSEUDO_TOKEN = re.compile(
    r"\\(?:x[0-9a-fA-F]+|[0-7]{1,3}|u[0-9a-fA-F]{4}|U[0-9a-fA-F]{8}|.)"
    r"|%[A-Z_][A-Z0-9_]*%"
    r"|%(?:%|(?:[0-9]+\$)?[-+' #0]*(?:[0-9]+|\*(?:[0-9]+\$)?)?"
    r"(?:\.(?:[0-9]*|\*(?:[0-9]+\$)?))?(?:hh|ll|I32|I64|[hljztL])?[diouxXfFeEgGaAcspn])"
    r"|[A-Za-z]{2,}"
)
_PSEUDO_ACCENTS = dict(zip("AEIOUCNYaeioucny", "ÀÉÎÖÜÇÑÝàéîöüçñý", strict=True))
_PSEUDO_CHECKED_FORMAT = """\
#include <stdio.h>
#if defined(__MINGW_PRINTF_FORMAT)
__attribute__((format(__MINGW_PRINTF_FORMAT, 5, 6)))
#elif defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 5, 6)))
#endif
int nk_ui_pseudo_snprintf(const char *file, int line, char *dest, size_t cap,
                          const char *format, ...);
#undef snprintf
#define snprintf(...) nk_ui_pseudo_snprintf(__FILE__, __LINE__, __VA_ARGS__)
"""


def _pseudo_literal(match: re.Match[str]) -> str:
    def translate_word(token: re.Match[str]) -> str:
        word = token[0]
        if not word.isascii() or not word.isalpha():
            return word  # C escapes and printf conversions
        for index, letter in enumerate(word):
            accent = _PSEUDO_ACCENTS.get(letter)
            if accent is not None:
                # A single accented glyph keeps the word recognisable. Use UTF-8
                # octal escapes so the generated header compiles in any locale.
                glyph = "".join(f"\\{byte:03o}" for byte in accent.encode("utf-8"))
                return word[:index] + glyph * (2 if len(word) >= 4 else 1) + word[index + 1 :]
        return word

    return '"' + _PSEUDO_TOKEN.sub(translate_word, match[0][1:-1]) + '"'


def write_pseudo_catalog(catalog: Path, output: Path) -> None:
    """Derive a build-time pseudo catalog from the canonical English expressions."""
    source = catalog.read_text(encoding="utf-8").replace("\\\n", "")
    entries = {}
    for key, expression in _PSEUDO_CATALOG_ROW.findall(source):
        if key in entries:
            raise ValueError(f"duplicate English catalog key: {key}")
        if not _PSEUDO_LITERAL.search(expression):
            raise ValueError(f"English catalog key has no C literal: {key}")
        entries[key] = _PSEUDO_LITERAL.sub(_pseudo_literal, expression)
    if not entries:
        raise ValueError(f"no English catalog entries in {catalog}")
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(
        "/* Generated by the launcher pseudo-translation test. */\n"
        "#ifndef NK_UI_PSEUDO_TEXT_GENERATED_H\n#define NK_UI_PSEUDO_TEXT_GENERATED_H\n"
        "#ifdef NK_UI_PSEUDO_LAYOUT_TEST\n" + _PSEUDO_CHECKED_FORMAT + "#endif\n"
        "#ifdef NK_UI_TRANSLATION_HEADER\n"
        f"#define NK_UI_PSEUDO_CATALOG_COUNT {len(entries)}\n"
        + "".join(f"#define NK_UI_LOCAL_{key} {expression}\n" for key, expression in entries.items())
        + "#endif\n#endif /* NK_UI_PSEUDO_TEXT_GENERATED_H */\n",
        encoding="utf-8",
    )


_PSEUDO_FINDING = re.compile(
    r"^PSEUDO (CLIPPED|OFF_WINDOW|RUN_OVERFLOW|BUFFER_TRUNCATED|FRAME_FAILED) "
    r"case=([0-9]+) window=([0-9]+x[0-9]+) text=([0-9]+)% id=(\S+) "
    r"lost=([0-9]+)\b",
    re.MULTILINE,
)


def _pseudo_findings(report: str) -> dict[tuple[str, ...], list[int]]:
    findings: dict[tuple[str, ...], list[int]] = {}
    for kind, case, window, text_size, element, pixels in _PSEUDO_FINDING.findall(report):
        if case == "0":  # The known clipped control used to verify the checker.
            continue
        findings.setdefault((kind, case, window, text_size, element), []).append(int(pixels))
    for losses in findings.values():
        losses.sort(reverse=True)
    return findings


def _pseudo_worsened(reference: list[int], translated: list[int]) -> bool:
    # Compare every affected line in worst-first order at this same viewport.
    return len(translated) > len(reference) or any(
        actual > prior for prior, actual in zip(reference, translated, strict=False)
    )


def _print_pseudo_findings(label: str, findings: dict[tuple[str, ...], list[int]]) -> None:
    groups: dict[tuple[str, str, str], list[tuple[int, str, str]]] = {}
    for (kind, case, window, text_size, element), losses in findings.items():
        groups.setdefault((kind, case, element), []).append((losses[0], window, text_size))
    for (kind, case, element), locations in sorted(groups.items()):
        lost, window, text_size = max(locations)
        unit = "bytes" if kind == "BUFFER_TRUNCATED" else "px"
        print(f"{label} {kind} case={case} id={element} viewports={len(locations)} "
              f"worst={lost}{unit} at {window} text={text_size}%")


def check_pseudo_layout(english: Path, pseudo: Path, directory: Path) -> int:
    results: dict[str, dict[tuple[str, ...], list[int]]] = {}
    totals = {}
    for locale, executable in (("english", english), ("pseudo", pseudo)):
        run = subprocess.run([str(executable.resolve()), f"--{locale}-layout"],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False)
        report = run.stdout.decode("utf-8", errors="replace").replace("\r\n", "\n")
        log = directory / f"launcher-{locale}-layout.log"
        log.write_bytes(run.stdout)
        summary = re.search(rf"^PSEUDO SUMMARY locale={locale} frames=(\d+) .*findings=(\d+)$",
                            report, re.MULTILINE)
        if run.returncode not in (0, 1) or summary is None or int(summary[1]) == 0:
            print(f"Layout reporter failed for {locale} (exit {run.returncode}). See {log}.",
                  file=sys.stderr)
            return 2
        findings = _pseudo_findings(report)
        if sum(map(len, findings.values())) != int(summary[2]):
            print(f"Layout reporter lost {locale} findings. See {log}.", file=sys.stderr)
            return 2
        results[locale] = findings
        totals[locale] = int(summary[1])
        print(summary[0])
        print(f"Complete {locale} diagnostics in {log}")

    baseline = results["english"]
    translated = results["pseudo"]
    _print_pseudo_findings("ENGLISH", baseline)
    _print_pseudo_findings("PSEUDO", translated)
    regressions = {key: losses for key, losses in translated.items()
                   if _pseudo_worsened(baseline.get(key, []), losses)}
    _print_pseudo_findings("NEW_OR_WORSE", regressions)
    if totals["english"] != totals["pseudo"] or any(key[0] == "FRAME_FAILED" for key in baseline | translated):
        print("Layout coverage is incomplete. See the frame diagnostics.", file=sys.stderr)
        return 2
    print(f"PSEUDO_LAYOUT_REPORT new_or_worse_viewports={len(regressions)}")
    return int(bool(regressions))


class PlayerUiPseudoCatalogTests(unittest.TestCase):
    def test_pseudo_catalog_preserves_format_and_c_tokens(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            catalog = Path(folder) / "canonical.h"
            output = Path(folder) / "output.h"
            catalog.write_text(
                '#define NK_UI_EN_LABEL "Play %s (%08llX, %.3f, %%, %2$*3$ld): %" PRIu64 \\\n'
                '    " now" "\\xC2\\xB7" "\\u2192" "\\n"\n',
                encoding="utf-8",
            )
            write_pseudo_catalog(catalog, output)
            generated = output.read_text(encoding="utf-8")
            self.assertIn(r"Pl\303\240\303\240y", generated)
            self.assertIn(r'%s (%08llX, %.3f, %%, %2$*3$ld): %" PRIu64', generated)
            self.assertIn(r'"\xC2\xB7" "\u2192" "\n"', generated)
            self.assertIn("#define NK_UI_PSEUDO_CATALOG_COUNT 1", generated)
            self.assertIn("%USERPROFILE%", _PSEUDO_LITERAL.sub(_pseudo_literal, '"Path: %USERPROFILE%"'))

    def test_pseudo_catalog_rejects_duplicate_keys(self) -> None:
        with tempfile.TemporaryDirectory() as folder:
            catalog = Path(folder) / "canonical.h"
            output = Path(folder) / "output.h"
            catalog.write_text('#define NK_UI_EN_KEY "One"\n#define NK_UI_EN_KEY "Two"\n', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "duplicate English catalog key"):
                write_pseudo_catalog(catalog, output)
            self.assertFalse(output.exists())

    def test_pseudo_report_compares_all_affected_lines(self) -> None:
        report = 'PSEUDO CLIPPED case=2 window=960x540 text=150% id=AB000001 lost=34\n'
        report += 'PSEUDO CLIPPED case=2 window=960x540 text=150% id=AB000001 lost=12\n'
        only = _pseudo_findings(report)
        self.assertEqual(only, {("CLIPPED", "2", "960x540", "150", "AB000001"): [34, 12]})
        self.assertFalse(_pseudo_worsened([34, 12], [34, 11]))
        self.assertTrue(_pseudo_worsened([34, 12], [34, 13]))
        self.assertTrue(_pseudo_worsened([34], [17, 12]))



def check_pseudo_launcher() -> int:
    """Run the real SDL launcher and observe localized settings values and copy."""
    if not _PLAYER_EXE_BUILD_PATH.is_file():
        print("PSEUDO_LAUNCHER status=FAIL reason=missing-executable", file=sys.stderr)
        return 1

    test = NativePlayerUiTests()
    try:
        run = test.next_ui_run(
            "settings",
            ("WAIT_VIEW=settings,10000", "WAIT_MS=100")
            + ("KEY_DOWN",) * 4
            + ("KEY_RETURN", "WAIT_VIEW=ace_settings,10000", "WAIT_MS=150", "QUIT"),
            settings={"enhanced": {"default": "enhanced", "load": "auto"}},
            timeout=35.0,
        )
        frames = run["frames"]
        assert isinstance(frames, list)
        test.assertEqual(frames[-1]["view"], "ace_settings", run["stdout"])
        pages = [page for page in test.enhanced_pages(run) if page.get("title") == "library"]
        test.assertTrue(pages, run["stdout"])
        # player_ui_nk.c supplies ADAPTER_MODE_LIBRARY_DESCRIPTION to the screen.
        # Its existing trace records the same model fields passed to the renderer.
        expected = "Thé dééfault för éévery gààme; ééach gààme's pààge çan ççhoose îts öwn."
        test.assertEqual(pages[-1]["sentence"], expected)
        test.assertEqual(pages[-1]["load"], "ÀÀutomatic")
    except subprocess.TimeoutExpired as exc:
        print(f"PSEUDO_LAUNCHER status=FAIL reason=timeout limit={exc.timeout}", file=sys.stderr)
        return 1
    except (AssertionError, OSError, ValueError) as exc:
        print(f"PSEUDO_LAUNCHER status=FAIL reason=launcher\n{exc}", file=sys.stderr)
        return 1

    print("PSEUDO_LAUNCHER status=PASS view=ace_settings adapter=ADAPTER_MODE_LIBRARY_DESCRIPTION "
          "load=ADAPTER_LOADING_AUTOMATIC")
    return 0


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--write-pseudo-catalog":
        write_pseudo_catalog(ROOT / "src/ui/nk_ui_text.h", Path(sys.argv[2]))
    elif len(sys.argv) == 5 and sys.argv[1] == "--check-pseudo-layout":
        sys.exit(check_pseudo_layout(*(Path(value) for value in sys.argv[2:])))
    elif len(sys.argv) == 2 and sys.argv[1] == "--check-pseudo-launcher":
        sys.exit(check_pseudo_launcher())
    else:
        unittest.main()
