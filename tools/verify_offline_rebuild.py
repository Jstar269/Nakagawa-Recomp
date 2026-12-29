#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check a portable ZIP and its prerequisite sources, then rebuild a guest offline on Linux (#6170)."""

import argparse
import ctypes
import errno
import json
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import package_notices  # noqa: E402
import publish_audit  # noqa: E402
import stage_install  # noqa: E402
import stage_runtime_dlls  # noqa: E402
from nk_core.prereq_fetcher import verify_bundle, verify_source_archive  # noqa: E402


def _deny_network() -> None:
    """Install once in this process, before extraction. Make and all its children inherit the filter."""
    if sys.platform != "linux":
        raise RuntimeError("REBUILD_OFFLINE_UNAVAILABLE: Linux seccomp is required")
    try:
        lib = ctypes.CDLL("libseccomp.so.2")
    except OSError as exc:
        raise RuntimeError("REBUILD_OFFLINE_UNAVAILABLE: libseccomp.so.2 is required") from exc
    lib.seccomp_init.restype = ctypes.c_void_p
    allow = 0x7fff0000  # SCMP_ACT_ALLOW
    deny = 0x00050000 | errno.EPERM  # SCMP_ACT_ERRNO
    ctx = ctypes.c_void_p(lib.seccomp_init(allow))
    if not ctx:
        raise RuntimeError("REBUILD_OFFLINE_UNAVAILABLE: seccomp_init failed")
    try:
        for name in (b"socket", b"connect", b"io_uring_setup"):
            number = lib.seccomp_syscall_resolve_name(name)
            if number < 0 or lib.seccomp_rule_add(ctx, deny, number, 0):
                raise RuntimeError(f"REBUILD_OFFLINE_UNAVAILABLE: cannot block {name.decode()}")
        if lib.seccomp_load(ctx):
            raise RuntimeError("REBUILD_OFFLINE_UNAVAILABLE: seccomp_load failed")
    finally:
        lib.seccomp_release(ctx)


def _build(source: Path, work: Path, commit: str) -> None:
    # Select one target from the documented group. Never execute text from a page.
    command = "make CC=gcc GAME_NAME=ci BUILD_DIR=build/slt-check"
    target = "cpu-lle-selftest"
    guide = (source / "docs/LINUX_DEVELOPMENT.md").read_text(encoding="utf-8")
    if not any(line.startswith(command + " ") and target in line.split()
               for line in guide.replace("\\\n", " ").splitlines()):
        raise RuntimeError("REBUILD_INSTRUCTIONS: the Linux guide lacks the CPU selftest command")
    if (source / "build").exists():
        raise RuntimeError("REBUILD_NOT_CLEAN: source/build already exists")

    tools = work / "tools"
    tools.mkdir()
    for name in ("make", "gcc", "as", "ld", "uname", "mkdir", "pkg-config"):
        path = shutil.which(name, path="/usr/bin:/bin")
        if not path:
            raise RuntimeError(f"REBUILD_TOOL_MISSING: {name}")
        (tools / name).symlink_to(path)
    python = tools / "python"
    python.write_text(f'#!/bin/sh\nexec {shlex.quote(sys.executable)} -S -B "$@"\n', encoding="utf-8")
    python.chmod(0o700)
    env = {"PATH": str(tools), "HOME": str(work), "TMPDIR": str(work),
           "SR_SOURCE_COMMIT": commit, "LC_ALL": "C"}
    result = subprocess.run([*command.split(), target], cwd=source, env=env, capture_output=True, text=True)
    build = source / "build/slt-check"
    if (result.returncode or "cpu-lle selftest: OK" not in result.stdout.splitlines()
            or not (build / "cpu_lle_aot_flow_fixture.c").is_file() or not (build / "cpu_lle_selftest.exe").is_file()):
        raise RuntimeError(f"REBUILD_FAILED: {result.stdout}{result.stderr}")
    stamp = build / f".flight-identity-{commit}-none"
    if stamp.read_text(encoding="ascii") != f"# build profile {commit}-none\n":
        raise RuntimeError("REBUILD_IDENTITY: the build stamp differs from the source pin")
    print(result.stdout, end="")


def _unpack(layout: Path) -> None:
    """Put the packed source tree and build tools where the launcher unpacks them (#4266). The audit read them all."""
    for name in publish_audit.ARTIFACT_PACKS:
        with zipfile.ZipFile(layout / name) as archive:
            archive.extractall(layout)
        (layout / name).unlink()
    (layout / publish_audit.ARTIFACT_UNPACK_LIST).unlink()


def _verify(args: argparse.Namespace, work: Path) -> None:
    reference = publish_audit.load_artifact_reference(args.artifact_reference)
    if args.revision != reference.source_commit:
        raise RuntimeError("REBUILD_SOURCE_MISMATCH: the reference names another commit")
    # Audit the same private copy we will unpack. The auditor rejects links and unsafe member names.
    package = work / "portable.zip"
    shutil.copyfile(args.package, package)
    publish_audit.audit_artifact(package, reference)
    for name in ("LICENSE", "NOTICE.md", "bin/SOURCE.txt", "bin/RELINK.md", "bin/THIRD_PARTY_NOTICES/index.json",
                 "bin/runtime-manifest.json", "source/Makefile", "source/docs/LINUX_DEVELOPMENT.md",
                 "source/assets/prereq_manifest.json"):
        if name not in reference.files or not reference.files[name].size:
            raise RuntimeError(f"REBUILD_MISSING: {name}")

    layout = work / "layout"
    layout.mkdir()
    record = json.loads(args.record.read_bytes())
    if not isinstance(record, dict) or type(record.get("source_date_epoch")) is not int:
        raise RuntimeError("REBUILD_RECORD_MISMATCH: missing ZIP date")
    epoch = record["source_date_epoch"]
    with zipfile.ZipFile(package) as archive:
        date = stage_install._zip_date_time(epoch)
        if any(entry.date_time != (*date[:5], date[5] & ~1) for entry in archive.infolist()):
            raise RuntimeError("REBUILD_RECORD_MISMATCH: wrong ZIP date")
        archive.extractall(layout)
    files, empty = stage_install._stage_tree(layout)
    total = sum(path.stat().st_size for _name, path in files)
    summary = stage_install._portable_summary(layout / publish_audit.ARTIFACT_SUMS, package, len(files), empty, total, epoch,
                                              args.revision)
    summary.update(zip=str(args.package), zip_bytes=package.stat().st_size)
    if record != json.loads(stage_install.portable_zip_record(summary)):
        raise RuntimeError("REBUILD_RECORD_MISMATCH: check the portable ZIP record")
    _unpack(layout)
    binary = layout / "bin"
    stage_runtime_dlls.verify_runtime_manifest(binary)
    index = json.loads((binary / "THIRD_PARTY_NOTICES/index.json").read_bytes())
    notice = package_notices.render_source_notice(index["source"], index["components"])
    if (index["source"]["commit"] != args.revision or index["source"].get("local_changes")
            or (binary / "SOURCE.txt").read_bytes() != notice.encode("utf-8")):
        raise RuntimeError("REBUILD_SOURCE_MISMATCH: check bin/SOURCE.txt")

    source = layout / "source"
    sources = work / "sources.zip"
    shutil.copyfile(args.source_archive, sources)
    manifest = source / "assets/prereq_manifest.json"
    verify_bundle(manifest, layout / "prereqs")
    receipt = verify_source_archive(manifest, sources)
    saved = json.loads(args.source_record.read_bytes())
    if saved != receipt and saved != {"event": "sources-staged", **receipt}:
        raise RuntimeError("REBUILD_SOURCES_MISMATCH: check the prerequisite source record")
    originals = stage_install.original_input_files(args.original_bytes)
    for path in (sources, package):
        stage_install.scan_original_bytes(path, originals)
    _build(source, work, args.revision)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", type=Path)
    parser.add_argument("--revision", required=True, help="full approved commit ID")
    parser.add_argument("--artifact-reference", type=Path, required=True, help="approved pin JSON")
    parser.add_argument("--record", type=Path, required=True, help="portable ZIP record")
    parser.add_argument("--source-archive", type=Path, required=True, help="prerequisite source ZIP")
    parser.add_argument("--source-record", type=Path, required=True, help="stage_sources JSON result")
    parser.add_argument("--original-bytes", type=Path, action="append", required=True)
    args = parser.parse_args()
    try:
        _deny_network()
        with tempfile.TemporaryDirectory() as folder:
            _verify(args, Path(folder))
    except (OSError, RuntimeError, ValueError, KeyError, TypeError, zipfile.BadZipFile) as exc:
        print(f"offline rebuild: FAIL: {exc}", file=sys.stderr)
        return 1
    print(f"offline rebuild: PASS {args.revision}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
