# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Manifest-driven production-route checks for the two profile-zero fixtures."""

from __future__ import annotations

import contextlib
import csv
import hashlib
import io
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from typing import Any, Iterator


ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import ge_stat_windows  # noqa: E402
import linux_portable  # noqa: E402
import prxload  # noqa: E402
import scratch_dir  # noqa: E402
import vulkan_sdk  # noqa: E402
from test_build_truth import _scratch_build_root  # noqa: E402
from ci_test_shards import nightly_tier  # noqa: E402
from makefile_text import read_makefile  # noqa: E402


MANIFEST_PATHS = (
    ROOT / "assets" / "titles" / "synthetic.json",
    ROOT / "assets" / "titles" / "synthetic-title2.json",
)
CASE_EVIDENCE = {
    "program-image": "SOURCE_SHAPE",
    "aot-generation": "SOURCE_SHAPE",
    "runtime-dispatch": "PRODUCTION_DISPATCH",
    "scheduler-vblank-input": "PRODUCTION_DISPATCH",
    "ge-presentation": "PRODUCTION_DISPATCH",
    "audio-helper": "PRODUCTION_HELPER",
    "savedata-roundtrip": "PRODUCTION_DISPATCH",
}
SAVE_BYTES = b"PROFILE_ZERO_SAVE_V1\n"
VBLANK_SCRIPT = "12 4000 4\n240 0008 4\n"
# What the profile-zero package produces on the deterministic guest clock
# (SR_DETERMINISTIC_CLOCK=1), pinned once and checked on every host that runs the route: Windows
# (windows_runtime, routes part) and Linux (native_tools, routes part, and linux_arm64) in hosted CI, and macOS
# (#329) and Android (#360) as they arrive. Guest time there is a function of the guest's work
# alone, so these are pure functions of the guest bytes and the runtime source. Values:
# sha256 of RESULT.TXT and ROUNDTRIP.BIN, and the vblank and sha256 of the first frame
# snapshot that shows the rasterized primitive (#306).
# 2026-11-18: first_frame re-pinned. The GE now reads the VRAM word at 0x04084000 as VRAM, not as
# the CPU's GE status shim, so pixel (0, 264) of the cleared frame holds the clear colour instead of
# status bits; that one pixel is the only change (same digest on Windows and hosted Linux).
# 2026-12-28: result_txt re-pinned. A display step on the virtual clock ends at the next VBLANK. It
# used to add a whole period to the part that had already passed, which lost a VBLANK now and then
# (#6101). So the program draws 236 frames, not 232, before the scripted START at VBLANK 240. FRAMES
# and GE_PRIMITIVES, which repeats it, are the only lines that changed.
CROSS_HOST_DIGESTS: dict[str, dict[str, str]] = {
    "synthetic-allegrex-v1": {
        "result_txt": "271ca96e47d979552a2cc1a7890f6cdf58c6031e998d76faca251e3d49fad1b3",
        "save_bin": "52abb30ce3f156d815824a3f06c75fa094dd814c8fef673a0c72319d86581f99",
        "first_frame": "vblank=60 84b48de0710aa8df364ee3e26963d396aaed56d915f1718fef0dc8b067ce8168",
    },
    "synthetic-title2-v1": {
        "result_txt": "271ca96e47d979552a2cc1a7890f6cdf58c6031e998d76faca251e3d49fad1b3",
        "save_bin": "52abb30ce3f156d815824a3f06c75fa094dd814c8fef673a0c72319d86581f99",
        "first_frame": "vblank=60 84b48de0710aa8df364ee3e26963d396aaed56d915f1718fef0dc8b067ce8168",
    },
}
# Set by the hosted CI steps: the route must run there, so a missing dependency fails.
PROFILE_ZERO_REQUIRED = "NK_PROFILE_ZERO_REQUIRED"
# PSPDEV build output of tests/fixtures/profile_zero/{main.c,Makefile}. Only the digests
# (SHA256SUMS) are committed: the repository stores no generated executable (#1100,
# OpenSSF OSPS-QA-05.01). Hosted CI builds the bytes from source in the
# profile-zero steps of the guest_fixtures job and hands them to the route jobs; a host with PSPDEV
# rebuilds them itself. Either way they must match the pinned digests, and they are
# reproducible only with the distribution pinned by assets/upstream/pspdev.lock.json (#708).
PREBUILT_DIR = ROOT / "tests" / "fixtures" / "profile_zero" / "prebuilt"
PREBUILT_SUMS = PREBUILT_DIR / "SHA256SUMS"
PREBUILT_EBOOT = PREBUILT_DIR / "EBOOT.PBP"
PREBUILT_GUEST = PREBUILT_DIR / "profile_zero_guest.prx"
PSPDEV_LOCK_PATH = ROOT / "assets" / "upstream" / "pspdev.lock.json"
PSPDEV_EVIDENCE_PATH = ROOT / "assets" / "upstream" / "pspdev.evidence.json"
PSPDEV_README_PATH = ROOT / "tests" / "fixtures" / "profile_zero" / "README.md"
PSPDEV_REQUIRED_TOOLS = ("psp-config", "psp-gcc", "psp-prxgen", "pack-pbp")
# Where docs/SETUP.md and docs/LINUX_DEVELOPMENT.md install PSPDEV.
PSPDEV_DEFAULT_BIN = Path("/usr/local/pspdev/bin")


def _manifest(path: Path) -> dict:
    returned: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    return returned


def _wsl_executable() -> str | None:
    return shutil.which("wsl.exe") or shutil.which("wsl")


def _pspdev_backend() -> tuple[str, str | None] | None:
    """Where PSPDEV runs: ("host", its folder when that is not on PATH) or ("wsl", wsl.exe).

    WSL holds the tools of a Windows host only. A Linux shell inside WSL finds wsl.exe too, but
    its own PSPDEV is on the host it runs on, whose paths need no conversion (#4800).
    """
    if all(shutil.which(tool) for tool in PSPDEV_REQUIRED_TOOLS):
        return ("host", None)
    if sys.platform != "win32":
        folder = str(PSPDEV_DEFAULT_BIN)
        if all(shutil.which(tool, path=folder) for tool in PSPDEV_REQUIRED_TOOLS):
            return ("host", folder)
        return None
    wsl = _wsl_executable()
    if not wsl:
        return None
    try:
        check = subprocess.run(
            [
                wsl,
                "-d",
                "Ubuntu",
                "--",
                "bash",
                "-lc",
                "test -x /usr/local/pspdev/bin/psp-config && "
                "test -x /usr/local/pspdev/bin/psp-gcc && "
                "test -x /usr/local/pspdev/bin/psp-prxgen && "
                "test -x /usr/local/pspdev/bin/pack-pbp && "
                "test -f \"$(/usr/local/pspdev/bin/psp-config --pspsdk-path)/lib/build.mak\"",
            ],
            capture_output=True,
            text=True,
            timeout=20,
            check=False,
        )
    except subprocess.TimeoutExpired as error:
        print(f"PSPDEV probe in WSL timed out after {error.timeout}s", file=sys.stderr)
        return None
    return ("wsl", wsl) if check.returncode == 0 else None


def _pspdev_host_environment(folder: str | None) -> dict[str, str]:
    """The environment of a PSPDEV build on this host, with its folder first on PATH when given.

    The guest build is its own make, not a submake of `make profile-zero-e2e`: an inherited
    MAKEFLAGS carries that command line's overrides (CC=gcc on Linux), which beat PSPSDK's
    CC=psp-gcc and fail the build with "gcc: unrecognized option -G0".
    """
    environment = os.environ.copy()
    for key in ("MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES"):
        environment.pop(key, None)
    if folder:
        environment["PATH"] = folder + os.pathsep + environment.get("PATH", "")
    return environment


def _wsl_path(wsl: str, path: Path) -> str:
    """The path as Ubuntu in WSL spells it. A path that is not a Windows one is already that."""
    if not PureWindowsPath(path).drive:
        return path.as_posix()
    converted = subprocess.run(
        [wsl, "-d", "Ubuntu", "--", "wslpath", "-u", path.as_posix()],
        capture_output=True,
        text=True,
        timeout=20,
        check=False,
    )
    if converted.returncode:
        raise AssertionError(
            f"WSL path conversion failed (Windows to Linux) for {path}: {converted.stderr.strip()}"
        )
    return converted.stdout.strip()


def _build_guest(manifest: dict, output_dir: Path, backend: tuple[str, str | None]) -> Path:
    profile = manifest["profile_zero"]
    build = profile["build"]
    source_dir = (ROOT / build["working_directory"]).resolve()
    makefile = (ROOT / build["makefile"]).resolve()
    # The pinned digests are of the PRX built as TARGET=profile_zero_guest, as the
    # profile-zero steps of CI's guest_fixtures job build it; the PRX embeds its target
    # name, so a rebuild under the title's game_name could never reproduce them (#306).
    target_name = PREBUILT_GUEST.stem
    output_dir.mkdir(parents=True, exist_ok=True)

    if backend[0] == "wsl":
        assert backend[1] is not None
        wsl = backend[1]
        completed = subprocess.run(
            [
                wsl,
                "-d",
                "Ubuntu",
                "--",
                "/usr/bin/env",
                "PSPDEV=/usr/local/pspdev",
                "PATH=/usr/local/pspdev/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
                "make",
                "-j4",
                "--no-print-directory",
                "-B",
                "-f",
                _wsl_path(wsl, makefile),
                "-C",
                _wsl_path(wsl, output_dir),
                f"VPATH={_wsl_path(wsl, source_dir)}",
                f"TARGET={target_name}",
                str(build["target"]),
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=300,
            check=False,
        )
    else:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            raise AssertionError("PSPDEV is installed but GNU Make is unavailable")
        environment = _pspdev_host_environment(backend[1])
        ucrt = Path("C:/msys64/ucrt64/bin")
        if os.name == "nt" and ucrt.is_dir():
            environment["PATH"] = str(ucrt) + os.pathsep + environment.get("PATH", "")
        completed = subprocess.run(
            [
                make,
                "-j4",
                "--no-print-directory",
                "-B",
                "-f",
                str(makefile),
                "-C",
                str(output_dir),
                f"VPATH={source_dir}",
                f"TARGET={target_name}",
                str(build["target"]),
            ],
            cwd=ROOT,
            env=environment,
            capture_output=True,
            text=True,
            timeout=300,
            check=False,
        )
    if completed.returncode:
        raise AssertionError(
            f"PSPDEV fixture build failed for {manifest['id']} "
            f"(exit {completed.returncode}):\n{completed.stdout}\n{completed.stderr}"
        )
    eboot = output_dir / str(build["target"])
    guest = output_dir / PREBUILT_GUEST.name
    if not eboot.is_file() or not guest.is_file():
        raise AssertionError(
            f"PSPDEV did not produce both {build['target']} and {guest.name} "
            f"for {manifest['id']}"
        )
    return guest


def _sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def _pinned_fixture_digests() -> dict[str, str]:
    """Read the committed digest list; fail closed when it is missing or malformed."""
    if not PREBUILT_SUMS.is_file():
        raise AssertionError(
            f"committed profile-zero fixture digest list is missing: {PREBUILT_SUMS} "
            "(rebuild it with PSPDEV; see tests/fixtures/profile_zero/README.md)"
        )
    digests: dict[str, str] = {}
    for line in PREBUILT_SUMS.read_text(encoding="ascii").splitlines():
        if not line.strip():
            continue
        parts = line.split()
        if len(parts) != 2 or not re.fullmatch(r"[0-9a-f]{64}", parts[0]) or parts[1] in digests:
            raise AssertionError(f"malformed line in {PREBUILT_SUMS}: {line!r}")
        digests[parts[1]] = parts[0]
    for required in (PREBUILT_EBOOT.name, PREBUILT_GUEST.name):
        if required not in digests:
            raise AssertionError(f"{PREBUILT_SUMS} does not cover {required}")
    return digests


def _fixture_bytes_present() -> bool:
    return PREBUILT_EBOOT.is_file() and PREBUILT_GUEST.is_file()


def _verify_committed_fixture() -> dict[str, str]:
    """Fail closed unless the staged fixture bytes match the pinned digest list.

    The bytes are not committed. Without them (no CI artifact and no PSPDEV rebuild)
    the caller SKIPs with the reason instead of passing silently.
    """
    digests = _pinned_fixture_digests()
    if not _fixture_bytes_present():
        raise unittest.SkipTest(
            "NOT_RUN: the profile-zero fixture bytes are absent. Hosted CI builds them in "
            "the profile-zero steps of the guest_fixtures job; locally, install the pinned PSPDEV (see "
            "tests/fixtures/profile_zero/README.md)."
        )
    present = {
        path.name
        for path in PREBUILT_DIR.iterdir()
        if path.is_file() and path.name != PREBUILT_SUMS.name
    }
    if present != set(digests):
        raise AssertionError(
            f"committed profile-zero fixture files {sorted(present)} do not match "
            f"the digest list {sorted(digests)}"
        )
    for name, expected in sorted(digests.items()):
        actual = _sha256(PREBUILT_DIR / name)
        if actual != expected:
            raise AssertionError(
                f"committed profile-zero fixture {name} does not match SHA256SUMS: "
                f"expected {expected}, got {actual}"
            )
    return digests


def _materialize_committed_fixture(manifest: dict, output_dir: Path) -> Path:
    """Stage the committed PSPDEV build output where the route expects it."""
    digests = _verify_committed_fixture()
    build = manifest["profile_zero"]["build"]
    game_name = manifest.get("game_name") or manifest["id"].replace("-", "_")
    output_dir.mkdir(parents=True, exist_ok=True)
    eboot = output_dir / str(build["target"])
    guest = output_dir / f"{game_name}.prx"
    shutil.copyfile(PREBUILT_EBOOT, eboot)
    shutil.copyfile(PREBUILT_GUEST, guest)
    if _sha256(eboot) != digests[PREBUILT_EBOOT.name] or _sha256(guest) != digests[PREBUILT_GUEST.name]:
        raise AssertionError(f"staged profile-zero fixture drifted for {manifest['id']}")
    return guest


def _verify_rebuild_matches_committed(manifest: dict, output_dir: Path, guest: Path) -> None:
    """Fail closed when a PSPDEV rebuild differs from the pinned digests."""
    digests = _pinned_fixture_digests()
    build = manifest["profile_zero"]["build"]
    for path, expected in (
        (output_dir / str(build["target"]), digests[PREBUILT_EBOOT.name]),
        (guest, digests[PREBUILT_GUEST.name]),
    ):
        if not path.is_file():
            raise AssertionError(
                f"PSPDEV rebuild for {manifest['id']} produced no {path.name}"
            )
        actual = _sha256(path)
        if actual != expected:
            raise AssertionError(
                f"PSPDEV rebuild for {manifest['id']} does not reproduce the committed "
                f"fixture {path.name}: expected sha256 {expected}, got {actual}. "
                "Regenerate and explain tests/fixtures/profile_zero/prebuilt (see "
                "tests/fixtures/profile_zero/README.md); drift must never be tolerated silently."
            )


def _pspdev_authority() -> dict:
    """Fail closed unless the lock pins the exact distribution and tool bytes."""
    try:
        lock = json.loads(PSPDEV_LOCK_PATH.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise AssertionError(
            f"cannot read the PSPDEV lock {PSPDEV_LOCK_PATH}: {exc}"
        ) from exc
    distribution = lock.get("distribution")
    if not isinstance(distribution, dict):
        raise AssertionError(f"{PSPDEV_LOCK_PATH} has no distribution block")
    release = distribution.get("release")
    asset = distribution.get("archive_asset")
    if not release or not asset:
        raise AssertionError(
            f"{PSPDEV_LOCK_PATH} must pin an exact distribution release and "
            "archive_asset; the profile-zero rebuild contract is authoritative "
            "only for the distribution the lock names"
        )
    tool_versions = (lock.get("local_verification") or {}).get("tool_versions")
    if not isinstance(tool_versions, dict):
        raise AssertionError(f"{PSPDEV_LOCK_PATH} records no local tool evidence")
    tools: dict[str, tuple[int, str]] = {}
    for name in PSPDEV_REQUIRED_TOOLS:
        record = tool_versions.get(name)
        if not isinstance(record, str):
            raise AssertionError(
                f"{PSPDEV_LOCK_PATH} records no {name} identity in "
                "local_verification.tool_versions"
            )
        size = re.search(r"size=(\d+)", record)
        digest = re.search(r"sha256=([0-9a-f]{64})", record)
        if size is None or digest is None:
            raise AssertionError(
                f"{PSPDEV_LOCK_PATH} tool_versions.{name} must record size and sha256"
            )
        tools[name] = (int(size.group(1)), digest.group(1))
    return {"release": release, "asset": asset, "tools": tools}


def _wsl_tool_identity(wsl: str, tool: str) -> tuple[int, str]:
    probe = subprocess.run(
        [
            wsl,
            "-d",
            "Ubuntu",
            "--",
            "bash",
            "-c",
            f"stat -c %s /usr/local/pspdev/bin/{tool}; "
            f"sha256sum /usr/local/pspdev/bin/{tool}",
        ],
        capture_output=True,
        text=True,
        timeout=20,
        check=False,
    )
    lines = [line for line in probe.stdout.splitlines() if line.strip()]
    if probe.returncode or len(lines) < 2:
        raise AssertionError(
            f"cannot identify the WSL PSPDEV tool {tool} against the pinned "
            f"distribution: {probe.stderr.strip()}"
        )
    return int(lines[0]), lines[1].split()[0]


def _verify_backend_matches_authority(backend: tuple[str, str | None]) -> None:
    """Fail closed when the installed PSPDEV is not the distribution the lock pins.

    The committed fixture bytes are reproducible only from the pinned release
    asset. Debian-archive or other-release installations ship different tool
    binaries and must be rejected with an explicit identity mismatch instead of
    a confusing byte-drift error (#708).
    """
    authority = _pspdev_authority()
    mismatches = []
    for name in PSPDEV_REQUIRED_TOOLS:
        expected_size, expected_sha = authority["tools"][name]
        if backend[0] == "wsl":
            assert backend[1] is not None
            actual_size, actual_sha = _wsl_tool_identity(backend[1], name)
        else:
            located = shutil.which(name, path=backend[1])
            if not located:
                raise AssertionError(f"PSPDEV tool {name} disappeared from PATH")
            resolved = Path(located)
            actual_size = resolved.stat().st_size
            actual_sha = _sha256(resolved)
        if (actual_size, actual_sha) != (expected_size, expected_sha):
            mismatches.append(
                f"{name}: found size={actual_size} sha256={actual_sha}, "
                f"lock records size={expected_size} sha256={expected_sha}"
            )
    if mismatches:
        raise AssertionError(
            "the installed PSPDEV is not the distribution pinned by "
            f"{PSPDEV_LOCK_PATH} ({authority['release']}, {authority['asset']}); "
            "the committed profile-zero fixture is reproducible only from that "
            "exact release asset, so the rebuild-and-compare refuses to run "
            "(see tests/fixtures/profile_zero/README.md):\n" + "\n".join(mismatches)
        )


def _runtime_build_environment(test: unittest.TestCase) -> tuple[dict[str, str], str]:
    make = shutil.which("mingw32-make") or shutil.which("make")
    if not make:
        prefix = "WINDOWS_ONLY: " if os.name == "nt" else ""
        raise unittest.SkipTest(f"{prefix}GNU Make is unavailable for the package contract")
    environment = os.environ.copy()
    ucrt = Path("C:/msys64/ucrt64/bin")
    if os.name == "nt" and ucrt.is_dir():
        environment["PATH"] = str(ucrt) + os.pathsep + environment.get("PATH", "")
        sdk_value = environment.get("VULKAN_SDK")
        if sdk_value and sdk_value.rstrip("/") == "/ucrt64":
            sdk_value = "C:/msys64/ucrt64"
            environment["VULKAN_SDK"] = sdk_value
        try:
            sdk = vulkan_sdk.discover_vulkan_sdk(environment=sdk_value)
        except vulkan_sdk.VulkanSdkError as exc:
            raise unittest.SkipTest(
                f"SKIP: production package runtime requires a usable Vulkan SDK: {exc}"
            ) from exc
        environment["VULKAN_SDK"] = sdk.as_posix()
    environment["MAKEFLAGS"] = "-j4"
    # A scratch BUILD_ROOT, exported to the probe and to every Make run the package route
    # makes with this environment: parsing a Makefile writes its SDL3 discovery fragment
    # beneath BUILD_ROOT, which must not be the checkout's build/.
    build_root = _scratch_build_root(test, "profile-zero")
    environment["BUILD_ROOT"] = build_root.as_posix()
    probe = subprocess.run(
        [make, "--no-print-directory", "sdl3-check", f"BUILD_ROOT={build_root.as_posix()}"],
        cwd=ROOT,
        env=environment,
        capture_output=True,
        text=True,
        timeout=60,
        check=False,
    )
    probe_text = (probe.stdout or "") + (probe.stderr or "")
    lowered = probe_text.lower()
    if probe.returncode and any(
        marker in lowered
        for marker in (
            "sdl3 dependency is missing",
            "explicit sdl3 directory does not exist",
            "no usable vulkan sdk found",
            "cannot find -lvulkan",
        )
    ):
        raise unittest.SkipTest(f"SKIP: public runtime link dependency is unavailable: {probe_text.strip()}")
    if probe.returncode:
        raise AssertionError(f"runtime dependency preflight failed:\n{probe_text}")
    return environment, make


def _read_ppm_metrics(path: Path) -> tuple[int, int]:
    raw = path.read_bytes().split(b"\n", 3)
    if len(raw) != 4 or raw[0] != b"P6":
        raise AssertionError(f"runtime framebuffer evidence is not a P6 image: {path}")
    width, height = (int(value) for value in raw[1].split())
    pixels = raw[3]
    if len(pixels) != width * height * 3:
        raise AssertionError("runtime framebuffer evidence is truncated")
    background = bytes((16, 24, 32))
    colors = {pixels[offset : offset + 3] for offset in range(0, len(pixels), 3)}
    foreground = sum(
        pixels[offset : offset + 3] != background
        for offset in range(0, len(pixels), 3)
    )
    return len(colors), foreground


def _finish_package_run(
    title_id: str, output: str, run_command: list[str],
    environment: dict[str, str], package_dir: Path,
) -> None:
    """Check the #306 digests, then require the dummy audio device the route records through.

    Under SR_DETERMINISTIC_CLOCK=1 the guest-time audio queue answers the same whether the
    host has an output device or none (src/rt/hle_audio.c), and RESULT.TXT's AUDIO_RESULT is
    that queue's count. The digest check therefore runs before the audio SKIP: a host without
    SDL's dummy driver still proves the cross-host contract, and only the host-audio evidence
    is skipped.
    """
    _check_cross_host_digests(
        title_id,
        _deterministic_run_digests(run_command, environment, package_dir, title_id),
    )
    if "audio: initialized SDL3 audio output (driver: dummy," not in output:
        if "audio: host audio output unavailable" in output:
            raise unittest.SkipTest(
                f"SKIP: SDL3 dummy audio is unavailable for {title_id}"
            )
        raise AssertionError(f"SDL3 dummy audio initialization is unproven for {title_id}")


def _run_package(manifest_path: Path, guest: Path, package_dir: Path,
                 build_environment: dict[str, str], make: str) -> dict[str, str]:
    manifest = _manifest(manifest_path)
    game_name = manifest.get("game_name") or manifest["id"].replace("-", "_")
    package_dir.mkdir(parents=True, exist_ok=True)
    command = [
        sys.executable,
        str(TOOLS / "title_codegen_plan.py"),
        str(manifest_path),
        "--package",
        "--public-safe",
        "--profile",
        "none",
        "--game-name",
        game_name,
        "--game-elf",
        str(guest),
        "--output-dir",
        str(package_dir),
        "--make-command",
        make,
        "--funcs-per-chunk",
        "256",
    ]
    built = subprocess.run(
        command,
        cwd=ROOT,
        env=build_environment,
        capture_output=True,
        text=True,
        timeout=600,
        check=False,
    )
    if built.returncode:
        raise AssertionError(
            f"package contract failed for {manifest['id']} "
            f"(exit {built.returncode}):\n{built.stdout}\n{built.stderr}"
        )

    package = json.loads((package_dir / "package.json").read_text(encoding="utf-8"))
    report = json.loads((package_dir / "build-report.json").read_text(encoding="utf-8"))
    if package.get("format") != "nakagawa-aot-package":
        raise AssertionError(f"{manifest['id']} did not produce the package contract")
    if package.get("title", {}).get("id") != manifest["id"]:
        raise AssertionError(f"package identity changed for {manifest['id']}")
    if report.get("artifacts", {}).get("executable") != package["executable"]["path"]:
        raise AssertionError(f"build report does not bind the package executable for {manifest['id']}")
    if (
        manifest.get("codegen_profile", "none") != "none"
        or package.get("cache", {}).get("codegen_options", {}).get("profile") != "none"
    ):
        raise AssertionError(f"{manifest['id']} selected an HST codegen profile")
    # Package schema 3 keeps no compiler objects; the build report records the
    # objects the build compiled and linked.
    if package.get("generated_objects") != []:
        raise AssertionError(f"runtime package declares compiler objects for {manifest['id']}")
    if not report.get("artifacts", {}).get("compiled_objects"):
        raise AssertionError(f"AOT code was not generated for {manifest['id']}")

    executable = package_dir / package["executable"]["path"]
    image = package_dir / f"{game_name}_image.bin"
    if not executable.is_file() or not image.is_file():
        raise AssertionError(f"package executable or guest image is missing for {manifest['id']}")
    if expected := build_environment.get("NK_PROFILE_ZERO_EXPECT_MACHINE"):
        machine = linux_portable.elf_facts(executable)[0]
        if machine != expected:
            raise AssertionError(f"{manifest['id']} executable: expected {expected}, got {machine}")

    memstick = package_dir / "memstick"
    memstick.mkdir()
    padscript = package_dir / "padscript.txt"
    padscript.write_text(VBLANK_SCRIPT, encoding="ascii")
    boot_log = package_dir / "boot-events.log"
    perf_csv = package_dir / "perf.csv"
    environment = os.environ.copy()
    environment.update({
        "SR_DISPATCH_FATAL": "1",
        "SR_MEMSTICK": str(memstick),
        "SR_PADSCRIPT": str(padscript),
        "SR_INLOG": "1",
        "SR_NOINPUT": "1",
        "SR_GESTAT": "1",
        "SR_FBSNAP": "1",
        "SR_AUDIOSTAT": "1",
        "SR_AUDIO_BACKEND": "sdl",
        "SR_CALLCOUNT_ALL": "1",
        "SR_PERF": "1",
        "SR_PERF_CSV": str(perf_csv),
        "SR_BOOT_EVENT_FILE": str(boot_log),
        "SDL_VIDEODRIVER": "dummy",
        "SDL_AUDIODRIVER": "dummy",
    })
    if os.name == "nt" and Path("C:/msys64/ucrt64/bin").is_dir():
        ucrt = str(Path("C:/msys64/ucrt64/bin"))
        environment["PATH"] = ucrt + os.pathsep + environment.get("PATH", "")
    run_command = [
        str(executable),
        "--image",
        str(image),
        f"0x{int(manifest['executable']['base']):08x}",
        package["runtime"]["run_entry"],
        "none",
        "none",
        "--sched",
    ]
    run = subprocess.run(
        run_command,
        cwd=package_dir,
        env=environment,
        capture_output=True,
        text=True,
        timeout=30,
        check=False,
    )
    output = (run.stdout or "") + (run.stderr or "")
    if run.returncode:
        raise AssertionError(
            f"production runtime failed for {manifest['id']} (exit {run.returncode}):\n{output}"
        )
    for marker in (
        "BOOT_EVENT phase=init public_safe=1",
        "BOOT_EVENT phase=image_loaded",
        "BOOT_EVENT phase=runtime_registered",
        "BOOT_EVENT phase=guest_start mode=scheduler",
    ):
        if not boot_log.is_file() or marker not in boot_log.read_text(encoding="utf-8", errors="replace"):
            raise AssertionError(f"runtime omitted {marker!r} for {manifest['id']}")
    guest_start = (
        f"BOOT_EVENT phase=guest_start mode=scheduler "
        f"entry=0x{int(manifest['executable']['entry']):08x}"
    )
    if guest_start not in boot_log.read_text(encoding="utf-8", errors="replace"):
        raise AssertionError(f"runtime did not start the manifest entry for {manifest['id']}")
    for forbidden in ("UNKNOWN NID", "NONPLT_MISS", "INTERP_REJECT", "DISPATCH_FATAL"):
        if forbidden in output:
            raise AssertionError(f"production runtime reported {forbidden} for {manifest['id']}")

    result_path = memstick / "PROFILE_ZERO" / "RESULT.TXT"
    save_path = memstick / "PROFILE_ZERO" / "ROUNDTRIP.BIN"
    if not result_path.is_file() or not save_path.is_file():
        raise AssertionError(f"guest did not write its result and save files for {manifest['id']}")
    result_text = result_path.read_text(encoding="ascii")
    fields = dict(line.split("=", 1) for line in result_text.splitlines() if "=" in line)
    expected_guest_state = {
        "ENTRY": "1",
        "EXIT": "0",
        "SCHEDULER_VBLANKS": "2",
        "SCHEDULER_OK": "1",
        "INPUT_CROSS": "1",
        "INPUT_START": "1",
        "AUDIO_RESULT": "512",
        "SAVE_ROUNDTRIP": "1",
    }
    for key, expected in expected_guest_state.items():
        if fields.get(key) != expected:
            raise AssertionError(
                f"guest state {key}={fields.get(key)!r}, expected {expected!r} "
                f"for {manifest['id']}"
            )
    if save_path.read_bytes() != SAVE_BYTES:
        raise AssertionError(f"savedata bytes did not round-trip for {manifest['id']}")
    if not save_path.resolve().is_relative_to(memstick.resolve()):
        raise AssertionError(f"savedata escaped the declared writable root for {manifest['id']}")
    if int(fields.get("FRAMES", "0")) < 60:
        raise AssertionError(f"guest exited before its GE framebuffer checkpoint for {manifest['id']}")

    if not perf_csv.is_file():
        raise AssertionError(f"runtime wrote no VBLANK evidence for {manifest['id']}")
    with perf_csv.open(encoding="utf-8", newline="") as stream:
        rows = list(csv.reader(stream))
    if len(rows) < 2 or rows[0][0] != "vblank_total" or int(rows[-1][0]) < 60:
        raise AssertionError(f"runtime VBLANK evidence is incomplete for {manifest['id']}")
    intervals = [dict(zip(rows[0], row, strict=True)) for row in rows[1:]]
    audio_calls = sum(int(row.get("audio_output_calls", "0")) for row in intervals)
    audio_frames = sum(int(row.get("audio_output_frames", "0")) for row in intervals)
    if audio_calls < 1 or audio_frames < 512:
        raise AssertionError(f"production audio helper submitted no sample for {manifest['id']}")
    if "-> 0x4000" not in output:
        raise AssertionError(f"controller replay was not sampled for {manifest['id']}")

    # The checkpoint is the first GE statistics window that rasterized the primitive, at
    # whatever vblank closed it: a loaded host pushes both later (tools/ge_stat_windows.py).
    window = ge_stat_windows.first_window(output, require=("tri2d", "px2d"))
    if window is None:
        raise AssertionError(f"GE did not rasterize the source-owned primitive for {manifest['id']}")
    ppm = package_dir / window.snapshot_name
    if not ppm.is_file():
        raise AssertionError(f"runtime framebuffer capture is missing for {manifest['id']}")
    colors, foreground = _read_ppm_metrics(ppm)
    if colors < 2 or foreground < 1000:
        raise AssertionError(
            f"runtime framebuffer is empty for {manifest['id']} "
            f"(colors={colors}, foreground={foreground})"
        )

    _finish_package_run(manifest["id"], output, run_command, environment, package_dir)
    return fields


def _deterministic_run_digests(run_command: list[str], base_environment: dict[str, str],
                               package_dir: Path, title_id: str) -> dict[str, str]:
    """Run the package again on the deterministic guest clock and digest what the guest made.

    #306: guest time on SR_DETERMINISTIC_CLOCK=1 is a function of the guest's own work, never
    the host clock, so every output below is a pure function of the guest bytes and the
    runtime source. The same digests must come out on every host (Windows, Linux, and later
    macOS #329 and Android #360). RESULT.TXT holds the guest's own scheduler, input, audio and
    frame counts, ROUNDTRIP.BIN went through the savedata VFS, and the frame is the GE's output;
    a host whose scheduler, VFS, HLE or rasterizer differs changes one of them.
    """
    run_dir = package_dir / "deterministic"
    memstick = run_dir / "memstick"
    memstick.mkdir(parents=True)
    environment = dict(base_environment)
    environment.update({
        "SR_MEMSTICK": str(memstick),
        "SR_NOVBPACE": "1",
        "SR_DETERMINISTIC_CLOCK": "1",
        "SR_BOOT_EVENT_FILE": str(run_dir / "boot-events.log"),
        "SR_PERF_CSV": str(run_dir / "perf.csv"),
    })
    for key in ("SR_DETERMINISTIC_SLICE_US", "SR_FPS_CAP", "SR_EXIT_AT_VBLANK"):
        environment.pop(key, None)
    run = subprocess.run(
        run_command, cwd=run_dir, env=environment, capture_output=True, text=True,
        timeout=30, check=False,
    )
    output = (run.stdout or "") + (run.stderr or "")
    if run.returncode:
        raise AssertionError(
            f"deterministic-clock run failed for {title_id} (exit {run.returncode}):\n{output}"
        )
    window = ge_stat_windows.first_window(output, require=("tri2d", "px2d"))
    if window is None:
        raise AssertionError(f"deterministic-clock run drew no primitive for {title_id}")
    ppm = run_dir / window.snapshot_name
    result = memstick / "PROFILE_ZERO" / "RESULT.TXT"
    save = memstick / "PROFILE_ZERO" / "ROUNDTRIP.BIN"
    for path in (ppm, result, save):
        if not path.is_file():
            raise AssertionError(f"deterministic-clock run did not write {path.name} for {title_id}")
    return {
        "result_txt": hashlib.sha256(result.read_bytes()).hexdigest(),
        "save_bin": hashlib.sha256(save.read_bytes()).hexdigest(),
        "first_frame": f"vblank={window.frame} "
                       + hashlib.sha256(ppm.read_bytes()).hexdigest(),
    }


def _check_cross_host_digests(title_id: str, digests: dict[str, str]) -> None:
    for key, value in sorted(digests.items()):
        print(f"PROFILE_ZERO_DIGEST id={title_id} {key}={value}", file=sys.stderr, flush=True)
    pinned = CROSS_HOST_DIGESTS.get(title_id)
    if pinned is None:
        raise AssertionError(f"no cross-host digests are pinned for {title_id}")
    differing = [
        f"{key}: pinned {pinned.get(key)!r}, this host {value!r}"
        for key, value in sorted(digests.items()) if pinned.get(key) != value
    ]
    if differing or set(pinned) != set(digests):
        raise AssertionError(
            f"{title_id} on the deterministic clock differs from the output every host must "
            "produce (#306); a deliberate runtime change re-pins CROSS_HOST_DIGESTS after "
            "checking the new values on Windows and Linux alike:\n  " + "\n  ".join(differing)
        )


class ProfileZeroManifestTests(unittest.TestCase):
    def test_manifest_build_contract_resolves_source(self) -> None:
        for path in MANIFEST_PATHS:
            with self.subTest(manifest=path.name):
                manifest = _manifest(path)
                profile = manifest["profile_zero"]
                build = profile["build"]
                self.assertTrue((ROOT / build["makefile"]).is_file(), build["makefile"])
                self.assertTrue((ROOT / build["working_directory"]).is_dir(),
                                build["working_directory"])
                for source in profile["source_program"]["source_files"]:
                    self.assertTrue((ROOT / source).is_file(), source)
                self.assertEqual(build["target"], "EBOOT.PBP")
                self.assertEqual(build["toolchain"], "PSPDEV/PSPSDK (locally installed)")

    def test_manifests_declare_the_same_fail_closed_case_matrix(self) -> None:
        for path in MANIFEST_PATHS:
            with self.subTest(manifest=path.name):
                manifest = _manifest(path)
                cases = {
                    case["id"]: case
                    for case in manifest["profile_zero"]["acceptance"]["cases"]
                }
                self.assertTrue(manifest["profile_zero"]["runnable"])
                self.assertEqual(manifest["profile_zero"]["acceptance"]["status"], "ready")
                self.assertEqual(set(cases), set(CASE_EVIDENCE))
                for case_id, evidence in CASE_EVIDENCE.items():
                    self.assertEqual(cases[case_id]["evidence_class"], evidence)
                    self.assertEqual(cases[case_id]["status"], "implemented")
                    self.assertEqual(cases[case_id]["gate"], "profile-zero-e2e")
                self.assertFalse(manifest["profile_zero"]["acceptance"]["private_inputs_allowed"])

    def test_make_and_hosted_platform_ladder_name_the_gate(self) -> None:
        makefile = read_makefile(ROOT)
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        self.assertIn("profile-zero-e2e:", makefile)
        self.assertIn("profile-zero-e2e", workflow)

    def test_make_gate_runs_the_route_case_on_windows_and_linux(self) -> None:
        """#306: the route ran nowhere in hosted CI. The Windows routes step skipped it as
        NIGHTLY_TIER (its job never sets NK_TEST_TIER) and the Linux Python shards skip it
        for want of SDL3, so the make gate itself asks for the full tier, and both hosted
        steps require the route to run."""
        makefile = read_makefile(ROOT)
        self.assertIn("profile-zero-e2e: export NK_TEST_TIER := full", makefile)
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        for step, command in (
            ("Build and run the profile-zero production route on Linux",
             "make --no-print-directory CC=gcc profile-zero-e2e"),
            ("Build and run profile-zero production routes",
             "mingw32-make --no-print-directory CC=gcc VULKAN_SDK=/ucrt64 profile-zero-e2e"),
        ):
            with self.subTest(step=step):
                start = workflow.index(f"      - name: {step}\n")
                end = workflow.find("\n      - name: ", start + 1)
                block = workflow[start:end if end >= 0 else len(workflow)]
                self.assertIn(f'{PROFILE_ZERO_REQUIRED}: "1"', block)
                self.assertIn(command, block)

    def test_arm64_route_refuses_an_x86_64_package_before_launch(self) -> None:
        # #3444: check the executable named by package.json, even on a host that can run both.
        from test_linux_portable import _elf

        path = MANIFEST_PATHS[0]
        manifest = _manifest(path)
        package = {"format": "nakagawa-aot-package", "title": {"id": manifest["id"]},
                   "cache": {"codegen_options": {"profile": "none"}}, "runtime": {"run_entry": "0"},
                   "executable": {"path": "game"}, "generated_objects": []}
        report = {"artifacts": {"executable": "game", "compiled_objects": ["game.o"]}}
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "package.json").write_text(json.dumps(package), encoding="utf-8")
            (root / "build-report.json").write_text(json.dumps(report), encoding="utf-8")
            (root / "game").write_bytes(_elf(machine=62))
            (root / f"{manifest['game_name']}_image.bin").touch()
            with mock.patch.object(subprocess, "run", side_effect=[
                subprocess.CompletedProcess([], 0), AssertionError("attempted to launch the wrong executable"),
            ]) as run:
                with self.assertRaisesRegex(AssertionError, "expected aarch64, got x86_64"):
                    _run_package(path, root / "guest.prx", root, {"NK_PROFILE_ZERO_EXPECT_MACHINE": "aarch64"}, "make")
                run.assert_called_once()

    def test_cross_host_digests_cover_every_manifest(self) -> None:
        ids = {_manifest(path)["id"] for path in MANIFEST_PATHS}
        self.assertEqual(set(CROSS_HOST_DIGESTS), ids)
        expected_save = hashlib.sha256(SAVE_BYTES).hexdigest()
        for title_id, digests in CROSS_HOST_DIGESTS.items():
            with self.subTest(title=title_id):
                self.assertEqual(set(digests), {"result_txt", "save_bin", "first_frame"})
                self.assertRegex(digests["first_frame"], r"^vblank=\d+ [0-9a-f]{64}$")
                for key in ("result_txt", "save_bin"):
                    self.assertRegex(digests[key], r"^[0-9a-f]{64}$")
                # The save is the guest's fixed payload on every host.
                self.assertEqual(digests["save_bin"], expected_save)

    def test_cross_host_check_names_each_differing_output(self) -> None:
        title_id = _manifest(MANIFEST_PATHS[0])["id"]
        pinned = dict(CROSS_HOST_DIGESTS[title_id])
        with self.assertRaisesRegex(AssertionError, r"result_txt: pinned"):
            _check_cross_host_digests(title_id, dict(pinned, result_txt="0" * 64))
        _check_cross_host_digests(title_id, pinned)

    def test_a_host_without_dummy_audio_still_runs_the_digest_check(self) -> None:
        """#306: the cross-host digest check must not sit behind the host-audio SKIP.

        The deterministic digest is a pure function of the guest and the runtime source;
        under SR_DETERMINISTIC_CLOCK=1 the guest-time audio queue answers the same with no
        host output device (src/rt/hle_audio.c), so a host without SDL's dummy driver can
        still prove the contract. Before: the SKIP fired first and the check never ran.
        """
        module = sys.modules[__name__]
        calls: list[str] = []

        def digests(run_command: list[str], environment: dict[str, str],
                    package_dir: Path, title_id: str) -> dict[str, str]:
            calls.append("digests")
            return {"result_txt": "0" * 64}

        def check(title_id: str, values: dict[str, str]) -> None:
            calls.append("check")

        with (
            mock.patch.object(module, "_deterministic_run_digests", digests),
            mock.patch.object(module, "_check_cross_host_digests", check),
        ):
            with self.assertRaises(unittest.SkipTest):
                _finish_package_run(
                    "synthetic-allegrex-v1",
                    "audio: host audio output unavailable: no audio device\n",
                    ["nakagawa"], {}, Path("."),
                )
        self.assertEqual(calls, ["digests", "check"])

    def test_pspdev_wsl_probe_timeout_leaves_the_backend_unavailable_for_this_call(self) -> None:
        with (
            mock.patch.object(sys, "platform", "win32"),
            mock.patch.object(shutil, "which", side_effect={"wsl.exe": "wsl.exe"}.get),
            mock.patch.object(subprocess, "run", side_effect=[
                subprocess.TimeoutExpired("wsl.exe", 20),
                subprocess.CompletedProcess("wsl.exe", 0),
            ]),
            contextlib.redirect_stderr(io.StringIO()) as diagnostics,
        ):
            self.assertIsNone(_pspdev_backend())
            self.assertIn("PSPDEV probe in WSL timed out", diagnostics.getvalue())
            self.assertEqual(_pspdev_backend(), ("wsl", "wsl.exe"))

    def test_a_linux_host_uses_its_own_pspdev_and_never_wsl(self) -> None:
        """#4800: Linux inside WSL finds wsl.exe on PATH. Failing before: its PSPDEV, installed
        where the guide says but not on PATH, was run through wsl.exe with converted paths."""
        with scratch_dir.TemporaryDirectory(prefix="pspdev_host_") as tmp:
            folder = Path(tmp)

            def which(tool: str, path: str | None = None) -> str | None:
                if path is not None:
                    found = Path(path) / tool
                    return str(found) if found.is_file() else None
                return "/mnt/c/Windows/System32/wsl.exe" if tool == "wsl.exe" else None

            with (
                mock.patch.object(sys, "platform", "linux"),
                mock.patch.object(sys.modules[__name__], "PSPDEV_DEFAULT_BIN", folder),
                mock.patch.object(shutil, "which", side_effect=which),
                mock.patch.object(subprocess, "run", side_effect=AssertionError("ran wsl.exe")),
            ):
                self.assertIsNone(_pspdev_backend())
                for tool in PSPDEV_REQUIRED_TOOLS:
                    (folder / tool).write_bytes(b"")
                self.assertEqual(_pspdev_backend(), ("host", str(folder)))
            path = _pspdev_host_environment(str(folder))["PATH"]
            self.assertEqual(path.split(os.pathsep)[0], str(folder))

    def test_wsl_path_converts_a_windows_path_only(self) -> None:
        with mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess(
                "wsl.exe", 0, stdout="/mnt/d/src/repo\n", stderr="")) as run:
            self.assertEqual(_wsl_path("wsl.exe", Path("/srv/repo")), "/srv/repo")
            run.assert_not_called()
            self.assertEqual(_wsl_path("wsl.exe", Path("D:/src/repo")), "/mnt/d/src/repo")
            self.assertEqual(run.call_args.args[0][-3:], ["wslpath", "-u", "D:/src/repo"])
        with mock.patch.object(subprocess, "run", return_value=subprocess.CompletedProcess(
                "wsl.exe", 1, stdout="", stderr="wslpath: bad path\n")):
            with self.assertRaisesRegex(
                    AssertionError,
                    r"\(Windows to Linux\) for D:.src.repo: wslpath: bad path$"):
                _wsl_path("wsl.exe", Path("D:/src/repo"))

    def test_required_route_fails_a_skip_raised_inside_a_manifest_subtest(self) -> None:
        """NK_PROFILE_ZERO_REQUIRED=1 turns a per-manifest SKIP into a failure.

        The fixture-absent SKIP is raised inside each manifest's subTest, which records it
        as a skipped subtest instead of re-raising it to the route's outer guard.
        """
        route = ProfileZeroManifestTests.test_package_and_runtime_route_assert_all_profile_zero_cases
        # Undo the nightly-tier skip wrapper so the real route body runs here.
        route = getattr(route, "__wrapped__", route)

        class Probe(ProfileZeroManifestTests):
            def runTest(self) -> None:
                route(self)

        module = sys.modules[__name__]

        def run_probe(required: bool) -> unittest.TestResult:
            result = unittest.TestResult()
            with (
                mock.patch.dict(os.environ),
                mock.patch.object(module, "_pspdev_backend", return_value=None),
                mock.patch.object(module, "_runtime_build_environment", return_value=({}, "make")),
                mock.patch.object(module, "_fixture_bytes_present", return_value=False),
            ):
                os.environ.pop(PROFILE_ZERO_REQUIRED, None)
                if required:
                    os.environ[PROFILE_ZERO_REQUIRED] = "1"
                Probe().run(result)
            return result

        required = run_probe(required=True)
        self.assertEqual(required.skipped, [])
        self.assertEqual(len(required.failures), len(MANIFEST_PATHS))
        for _case, trace in required.failures:
            self.assertIn(f"{PROFILE_ZERO_REQUIRED}=1, but the route did not run", trace)
            self.assertIn("the profile-zero fixture bytes are absent", trace)

        optional = run_probe(required=False)
        self.assertEqual(optional.failures, [])
        self.assertEqual(optional.errors, [])
        self.assertEqual(len(optional.skipped), len(MANIFEST_PATHS))

    def test_repository_stores_only_the_fixture_digests(self) -> None:
        """No generated executable is committed (#1100, OpenSSF OSPS-QA-05.01)."""
        if not (ROOT / ".git").exists():
            self.skipTest("NOT_RUN: not a git checkout")
        tracked = subprocess.run(
            ["git", "ls-files", "--", "tests/fixtures/profile_zero/prebuilt"],
            cwd=ROOT, capture_output=True, text=True, check=True,
        ).stdout.split()
        self.assertEqual(tracked, ["tests/fixtures/profile_zero/prebuilt/SHA256SUMS"])

    def test_committed_fixture_matches_its_digests_and_manifest_entries(self) -> None:
        digests = _verify_committed_fixture()
        self.assertIn(PREBUILT_EBOOT.name, digests)
        self.assertIn(PREBUILT_GUEST.name, digests)
        for path in MANIFEST_PATHS:
            with self.subTest(manifest=path.name):
                manifest = _manifest(path)
                game_name = manifest.get("game_name") or manifest["id"].replace("-", "_")
                with tempfile.TemporaryDirectory(prefix="nk-profile-zero-prebuilt-") as temporary:
                    guest = _materialize_committed_fixture(manifest, Path(temporary))
                    self.assertEqual(guest.name, f"{game_name}.prx")
                    image = prxload.load_program_image(
                        guest,
                        base=int(manifest["executable"]["base"]),
                    )
                    self.assertIsInstance(image, prxload.ProgramImage)
                    self.assertGreater(len(image.executable_intervals), 0)
                    self.assertEqual(
                        image.entry_point,
                        int(manifest["executable"]["entry"]),
                        "manifest entry must match the committed PSPDEV guest module",
                    )

    def test_lock_evidence_and_readme_name_one_authoritative_distribution(self) -> None:
        """The lock, its evidence, and the fixture README pin the same asset (#708)."""
        authority = _pspdev_authority()
        evidence = json.loads(PSPDEV_EVIDENCE_PATH.read_text(encoding="utf-8"))
        self.assertEqual(evidence["release"], authority["release"])
        self.assertEqual(evidence["archive"]["asset_name"], authority["asset"])
        self.assertIn(authority["asset"], evidence["archive"]["download_url"])
        self.assertTrue(evidence["archive"]["verified"])
        readme = PSPDEV_README_PATH.read_text(encoding="utf-8")
        self.assertIn(authority["release"], readme)
        self.assertIn(authority["asset"], readme)

    @nightly_tier
    def test_package_and_runtime_route_assert_all_profile_zero_cases(self) -> None:
        with self._required_route():
            self._run_package_and_runtime_route()

    @contextlib.contextmanager
    def _required_route(self) -> Iterator[None]:
        """Turn a SKIP into a failure where the hosted step requires the route.

        Each manifest runs in its own subTest, and a subTest records a SkipTest raised in
        its body as a skipped subtest without re-raising it, so the guard must also wrap
        every subTest body, not only the whole route.
        """
        try:
            yield
        except unittest.SkipTest as skipped:
            if os.environ.get(PROFILE_ZERO_REQUIRED) == "1":
                self.fail(f"{PROFILE_ZERO_REQUIRED}=1, but the route did not run: {skipped}")
            raise

    def _run_package_and_runtime_route(self) -> None:
        backend = _pspdev_backend()
        if backend is None:
            print(
                "profile-zero-e2e: PSPDEV/PSPSDK is unavailable; the route runs on the "
                "fixture bytes staged in tests/fixtures/profile_zero/prebuilt (the CI artifact "
                "built from source), checked against the pinned digests",
                file=sys.stderr,
                flush=True,
            )
        else:
            print(
                "profile-zero-e2e: PSPDEV/PSPSDK is present; verifying it matches the "
                "distribution pinned by assets/upstream/pspdev.lock.json, then "
                "rebuilding the fixture and checking it byte-for-byte against the "
                "pinned digests",
                file=sys.stderr,
                flush=True,
            )
            _verify_backend_matches_authority(backend)
        build_environment, make = _runtime_build_environment(self)
        with scratch_dir.TemporaryDirectory(prefix="nk-profile-zero-e2e-") as temporary:
            root = Path(temporary)
            for manifest_path in MANIFEST_PATHS:
                with self.subTest(manifest=manifest_path.name), self._required_route():
                    manifest = _manifest(manifest_path)
                    if backend is not None:
                        rebuild_dir = root / manifest["id"] / "psp-rebuild"
                        rebuilt_guest = _build_guest(manifest, rebuild_dir, backend)
                        _verify_rebuild_matches_committed(manifest, rebuild_dir, rebuilt_guest)
                        if not _fixture_bytes_present():
                            # Stage the verified rebuild (gitignored) for the route below.
                            target = rebuild_dir / str(manifest["profile_zero"]["build"]["target"])
                            shutil.copyfile(target, PREBUILT_EBOOT)
                            shutil.copyfile(rebuilt_guest, PREBUILT_GUEST)
                    guest = _materialize_committed_fixture(
                        manifest,
                        root / manifest["id"] / "psp-build",
                    )
                    image = prxload.load_program_image(
                        guest,
                        base=int(manifest["executable"]["base"]),
                    )
                    self.assertIsInstance(image, prxload.ProgramImage)
                    self.assertGreater(len(image.executable_intervals), 0)
                    self.assertEqual(
                        image.entry_point,
                        int(manifest["executable"]["entry"]),
                        "manifest entry must match the PSPDEV ELF module entry",
                    )
                    self.assertTrue(any(
                        span.start <= image.entry_point < span.end
                        for span in image.executable_intervals
                    ))
                    fields = _run_package(
                        manifest_path,
                        guest,
                        root / manifest["id"] / "package",
                        build_environment,
                        make,
                    )
                    self.assertEqual(fields["ENTRY"], "1")
                    self.assertEqual(fields["EXIT"], "0")


if __name__ == "__main__":
    unittest.main()
