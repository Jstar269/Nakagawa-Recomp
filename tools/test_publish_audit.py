# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

import contextlib
import gzip
import io
import json
from pathlib import Path, PurePath
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Literal
import hashlib
import os
import random
import struct
import tarfile
import time
import unittest
from unittest import mock
import warnings
import zipfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))

import provenance_ledger
import publication_policy
import public_export
import publish_audit
import stage_install
from nk_core import package_cache
from nk_core.git_isolation import isolated_git_env, run_git
from test_policy_sync import merge_from_main

LF = bytes([10])
CRLF = bytes([13, 10])
NUL = bytes([0])
BOM = bytes([0xEF, 0xBB, 0xBF])
UTF16LE = bytes([0xFF, 0xFE])
UTF16BE = bytes([0xFE, 0xFF])


class ReleaseArtifactTests(unittest.TestCase):
    """The real artifact entry point reads an external pin set and the finished bytes."""

    commit = "a" * 40

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.pins = self.root / "reference.json"
        self.members = {"toolchain.json": json.dumps({"candidate": {"commit": self.commit}}).encode(),
                        "source/README.md": b"original source bytes", "docs/SETUP.md": b"documentation"}

    @staticmethod
    def _digest(data: bytes) -> str:
        return hashlib.sha256(data).hexdigest()

    def _reference(self, files: dict[str, bytes]) -> dict[str, bytes]:
        self.pins.write_text(json.dumps({
            "format": "nakagawa-release-artifact-reference", "schema_version": 1,
            "source_commit": self.commit, "empty_folders": ["bin/empty/"],
            "files": [{"path": name, "role": publish_audit._artifact_role(name),
                       "size": len(data), "sha256": self._digest(data)} for name, data in files.items()],
        }), encoding="utf-8")
        sums = "".join(f"{self._digest(files[name])}  {name}\n" for name in sorted(files))
        return {**files, "SHA256SUMS.txt": sums.encode()}

    @staticmethod
    def _entry(name: str) -> zipfile.ZipInfo:
        """An entry in the form the release packer gives it."""
        entry: zipfile.ZipInfo = stage_install._zip_info(name, (2026, 1, 2, 3, 4, 6), directory=name.endswith("/"))
        return entry

    def _zip(self, files: dict[str, bytes]) -> Path:
        out = self.root / "package.zip"
        with zipfile.ZipFile(out, "w") as archive:
            archive.writestr(self._entry("bin/empty/"), b"")
            for name, data in files.items():
                archive.writestr(self._entry(name), data)
        return out

    def _audit(self, artifact: Path) -> tuple[int, str]:
        with contextlib.redirect_stdout(io.StringIO()) as stdout, contextlib.redirect_stderr(io.StringIO()) as stderr:
            code = publish_audit.main(["--artifact", str(artifact), "--artifact-reference", str(self.pins), "--json"])
        return code, stdout.getvalue() if code == 0 else stderr.getvalue()

    def test_directory_and_zip_match_the_same_approved_bytes(self):
        files = self._reference(self.members)
        folder = self.root / "package"
        (folder / "bin/empty").mkdir(parents=True)
        for name, data in files.items():
            path = folder / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        zip_report = self._audit(self._zip(files))
        self.assertEqual(zip_report, self._audit(folder))
        self.assertEqual(zip_report[0], 0)
        self.assertEqual(json.loads(zip_report[1]), {"event": "artifact-audit", "source_commit": self.commit,
                                                    "files": 4, "empty_folders": 1})

    def test_altered_bytes_and_missing_members_fail_closed(self):
        files = self._reference(self.members)
        cases = (
            ({**files, "source/README.md": b"Original source bytes"}, "ARTIFACT_MEMBER_DIGEST: source/README.md"),
            ({n: b for n, b in files.items() if n != "docs/SETUP.md"}, "ARTIFACT_MEMBER_MISSING: docs/SETUP.md"),
            ({**files, "docs/surprise.txt": b"extra"}, "ARTIFACT_MEMBER_UNEXPECTED: docs/surprise.txt"),
            ({**files, "SHA256SUMS.txt": files["SHA256SUMS.txt"].replace(b" ", b"-", 1)}, "ARTIFACT_MEMBER_DIGEST: SHA256SUMS.txt"),
        )
        for content, code in cases:
            with self.subTest(code=code):
                status, problem = self._audit(self._zip(content))
                self.assertEqual(status, 1)
                self.assertIn(code, problem)

    def test_renamed_guest_header_is_refused_even_with_a_size_and_hash_pin(self):
        def elf(byte_order: Literal["little", "big"], machine: int) -> bytes:
            return (b"\x7fELF\x01" + bytes([1 if byte_order == "little" else 2]) + bytes(12)
                    + machine.to_bytes(2, byte_order))

        cases = ((b"\0PSF synthetic", "PSP PSF"), (b"\0PBP synthetic", "PSP PBP"),
                 (elf("little", 8), "MIPS ELF"), (elf("big", 8), "MIPS ELF"),
                 (bytes(0x8001) + b"CD001", "ISO9660 image"))
        for data, kind in cases:
            with self.subTest(kind=kind):
                files = self._reference({**self.members, "docs/note.txt": data})
                status, problem = self._audit(self._zip(files))
                self.assertEqual(status, 1)
                self.assertIn(f"ARTIFACT_GUEST_CONTENT: docs/note.txt contains {kind}", problem)
        byte_orders: tuple[Literal["little", "big"], ...] = ("little", "big")
        for byte_order in byte_orders:
            with self.subTest(byte_order=byte_order):
                files = self._reference({**self.members, "source/test-header.txt": elf(byte_order, 62)})
                self.assertEqual(self._audit(self._zip(files))[0], 0)

    _TAR_ROOT = "nakagawa-recomp-0.0.2-linux-x64"

    def _tar(self, files: dict[str, bytes], *, extra: tuple[tarfile.TarInfo, ...] = (),
             root: str | None = None, tar_format: int = tarfile.PAX_FORMAT,
             modes: dict[str, int] | None = None) -> Path:
        """The Linux archive form: every member under one folder named after the archive (#306).

        Folders are 0755 and files 0644 unless ``modes`` names one (``""`` is the folder itself).
        """
        root = self._TAR_ROOT if root is None else root
        modes = modes or {}
        out = self.root / f"{self._TAR_ROOT}.tar.gz"
        out.unlink(missing_ok=True)

        def folder(name: str) -> tarfile.TarInfo:
            info = tarfile.TarInfo(name)
            info.type, info.mode = tarfile.DIRTYPE, modes.get(name.removeprefix(root).lstrip("/"), 0o755)
            return info

        with tarfile.open(out, "w:gz", format=tar_format) as archive:
            for name in (root, f"{root}/bin", f"{root}/bin/empty", f"{root}/docs", f"{root}/source"):
                archive.addfile(folder(name))
            for name, data in files.items():
                info = tarfile.TarInfo(f"{root}/{name}")
                info.size, info.mode = len(data), modes.get(name, 0o644)
                archive.addfile(info, io.BytesIO(data))
            for info in extra:
                archive.addfile(info, io.BytesIO(bytes(info.size)) if info.isreg() else None)
        return out

    def test_linux_archive_matches_the_same_approved_bytes_as_the_zip(self):
        files = self._reference(self.members)
        zip_report = self._audit(self._zip(files))
        self.assertEqual(zip_report[0], 0)
        self.assertEqual(self._audit(self._tar(files)), zip_report)
        # A closed archive under a temporary name is read by its gzip magic, with the folder given.
        partial = self.root / "out.tar.gz.part"
        self._tar(files).rename(partial)
        reference = publish_audit.load_artifact_reference(self.pins)
        publish_audit.audit_artifact(partial, reference, tar_root=self._TAR_ROOT)
        with self.assertRaisesRegex(publish_audit.ArtifactAuditError, "ARTIFACT_TAR_OUTSIDE_ROOT"):
            publish_audit.audit_artifact(partial, reference, tar_root="another-root")

    def test_linux_archive_refuses_altered_extra_and_unsafe_members(self):
        files = self._reference(self.members)

        def member(name: str, kind: bytes = tarfile.REGTYPE, *, size: int = 0, link: str = "",
                   mode: int = 0o644) -> tarfile.TarInfo:
            info = tarfile.TarInfo(name)
            info.type, info.size, info.linkname, info.mode = kind, size, link, mode
            return info

        root = self._TAR_ROOT

        def tar(*args, **kwargs) -> bytes:
            return self._tar(*args, **kwargs).read_bytes()

        long_escape = member("short-name", size=1)
        long_escape.pax_headers = {"path": "../" + "x" * 120}
        cases = (
            (tar({**files, "source/README.md": b"Original source bytes"}), "ARTIFACT_MEMBER_DIGEST: source/README.md"),
            (tar({**files, "docs/surprise.txt": b"extra"}), "ARTIFACT_MEMBER_UNEXPECTED: docs/surprise.txt"),
            (tar({n: b for n, b in files.items() if n != "toolchain.json"}), "ARTIFACT_MEMBER_MISSING: toolchain.json"),
            (tar(files, extra=(member(f"{root}/docs/link.md", tarfile.SYMTYPE, link="../../etc/passwd"),)),
             "ARTIFACT_MEMBER_TYPE"),
            (tar(files, extra=(member(f"{root}/docs/hard.md", tarfile.LNKTYPE, link=f"{root}/docs/SETUP.md"),)),
             "ARTIFACT_MEMBER_TYPE"),
            (tar(files, extra=(member(f"{root}/docs/tty", tarfile.CHRTYPE),)), "ARTIFACT_MEMBER_TYPE"),
            (tar(files, extra=(member(f"{root}/docs/fifo", tarfile.FIFOTYPE),)), "ARTIFACT_MEMBER_TYPE"),
            (tar(files, extra=(member("outside.txt", size=1),)), "ARTIFACT_TAR_OUTSIDE_ROOT"),
            (tar(files, extra=(member("/etc/evil", size=1),)), "ARTIFACT_TAR_OUTSIDE_ROOT"),
            (tar(files, extra=(member(f"{root}/../evil", size=1),)), "ARTIFACT_MEMBER_PATH"),
            (tar(files, extra=(member(f"{root}/docs/SETUP.md", size=1),)), "ARTIFACT_MEMBER_DUPLICATE"),
            (tar(files, extra=(member(f"{root}/docs/run", size=1, mode=0o4755),)), "ARTIFACT_MEMBER_MODE"),
            (tar(files, extra=(long_escape,)), "ARTIFACT_TAR_OUTSIDE_ROOT"),
            (tar(files, extra=(member(f"{root}/" + "d" * 120 + "/../../escape", size=1),),
                       tar_format=tarfile.GNU_FORMAT), "ARTIFACT_MEMBER_PATH"),
            (tar(files, root="another-root"), "ARTIFACT_TAR_OUTSIDE_ROOT"),
        )
        for artifact_bytes, code in cases:
            with self.subTest(code=code):
                artifact = self.root / f"{self._TAR_ROOT}.tar.gz"
                artifact.write_bytes(artifact_bytes)
                status, problem = self._audit(artifact)
                self.assertEqual(status, 1)
                self.assertIn(code, problem)

    def test_linux_archive_member_modes_are_the_ones_the_writer_gives(self):
        """Failing-before: the audit dropped the mode bits, so a player at 0644 passed (#306)."""
        player = b"\x7fELF\x02\x01\x01" + bytes(9) + (2).to_bytes(2, "little") + (62).to_bytes(2, "little")
        files = self._reference({**self.members, "bin/nakagawa_player": player})
        runs = {"bin/nakagawa_player": 0o755}
        self.assertEqual(self._audit(self._tar(files, modes=runs))[0], 0)
        self.assertEqual(self._audit(self._tar(files, modes={**runs, "docs/SETUP.md": 0o755}))[0], 0)
        cases = (
            ({"bin/nakagawa_player": 0o644}, "bin/nakagawa_player is a program and must be 0755, not 0644"),
            ({"bin/nakagawa_player": 0o700}, "has mode 0700; a file must be 0644 or 0755"),
            ({**runs, "docs/SETUP.md": 0o600}, "has mode 0600; a file must be 0644 or 0755"),
            ({**runs, "docs/SETUP.md": 0o664}, "has mode 0664; a file must be 0644 or 0755"),
            ({**runs, "docs/SETUP.md": 0o777}, "has mode 0777; a file must be 0644 or 0755"),
            ({**runs, "docs": 0o700}, "has mode 0700; a folder must be 0755"),
            ({**runs, "docs": 0o775}, "has mode 0775; a folder must be 0755"),
            ({**runs, "": 0o750}, "has mode 0750; a folder must be 0755"),
        )
        for modes, message in cases:
            with self.subTest(modes=modes):
                status, problem = self._audit(self._tar(files, modes=modes))
                self.assertEqual(status, 1)
                self.assertIn("ARTIFACT_MEMBER_MODE", problem)
                self.assertIn(message, problem)

    def test_linux_archive_gzip_stream_is_read_through_its_trailer(self):
        """Failing-before: the tar reader stopped at the end marker, so a changed CRC-32 passed (#306)."""
        files = self._reference(self.members)
        good = self._tar(files).read_bytes()
        self.assertEqual(self._audit(self._tar(files))[0], 0)
        crc, length = bytearray(good), bytearray(good)
        crc[-8] ^= 0x01
        length[-1] ^= 0x01
        cases = (
            (bytes(crc), "incorrect data check"),
            (bytes(length), "incorrect length check"),
            (good[:-4], "ends before its CRC-32 and length trailer"),
            (good + b"\0", "data follows the archive's one gzip stream"),
            (good + gzip.compress(b"", mtime=0), "data follows the archive's one gzip stream"),
        )
        for artifact_bytes, message in cases:
            with self.subTest(message=message, size=len(artifact_bytes)):
                artifact = self.root / f"{self._TAR_ROOT}.tar.gz"
                artifact.write_bytes(artifact_bytes)
                status, problem = self._audit(artifact)
                self.assertEqual(status, 1)
                self.assertIn("ARTIFACT_TAR_GZIP", problem)
                self.assertIn(message, problem)

    def test_linux_archive_without_its_folder_entry_or_name_is_refused(self):
        files = self._reference(self.members)
        out = self.root / f"{self._TAR_ROOT}.tar.gz"
        with tarfile.open(out, "w:gz", format=tarfile.PAX_FORMAT) as archive:
            for name, data in files.items():
                info = tarfile.TarInfo(f"{self._TAR_ROOT}/{name}")
                info.size = len(data)
                archive.addfile(info, io.BytesIO(data))
        status, problem = self._audit(out)
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_TAR_ROOT_MISSING", problem)
        good = self._tar(files)
        renamed = self.root / "package.gz"
        renamed.write_bytes(good.read_bytes())
        status, problem = self._audit(renamed)
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_TAR_NAME", problem)

    # ---- The Windows ZIP, whose source tree and build tools are packed (#4266) ----

    def _packed_reference(self) -> dict[str, bytes]:
        """The files of a small whole layout, pinned; two of them stay outside the archives."""
        self.members.update({f"source/{name}": name.encode() for name in
                             (*package_cache.ANALYZER_SOURCES, "tools/codegen.py", "tools/title_codegen_plan.py")})
        self.members.update({"source/Makefile": b"all:\n", "source/src/rt/a.c": b"int a;\n", "bin/assets/m.ogg": b"music",
                             "prereqs/python/python.exe": b"python", "prereqs/installed.json": b"{}"})
        self._reference(self.members)
        return dict(self.members)

    def _packed_zip(self, files: dict[str, bytes], *, change: dict[str, bytes | None] | None = None,
                    inner: dict[str, dict[str, bytes]] | None = None, folder: bool = False) -> Path:
        """``files`` as the packer writes them. ``inner`` adds members to an archive; ``change`` replaces a file of
        the ZIP, or leaves it out (None). SHA256SUMS.txt always covers what the ZIP then holds."""
        held = {name: data for name, data in files.items() if name.startswith(("bin/", "docs/")) or "/" not in name
                or name in ("source/README.md", "prereqs/installed.json")}
        for pack, prefix in publish_audit.ARTIFACT_PACKS.items():
            packed = io.BytesIO()
            with zipfile.ZipFile(packed, "w") as archive:
                for name, data in files.items():
                    if name.startswith(prefix) and name not in held:
                        archive.writestr(self._entry(name), data)
                for name, data in (inner or {}).get(pack, {}).items():
                    archive.writestr(self._entry(name), data)
            held[pack] = packed.getvalue()
        source = self.root / "identity"
        for name, data in self.members.items():
            if name.startswith("source/"):
                (source / name).parent.mkdir(parents=True, exist_ok=True)
                (source / name).write_bytes(data)
        listed = {**{name: data for name, data in self.members.items() if name.startswith(("source/", "prereqs/"))},
                  "source/assets/m.ogg": self.members["bin/assets/m.ogg"]}
        identity = package_cache.source_build_identity(source / "source")
        held["prereqs/unpack-list.txt"] = (f"nakagawa-unpack-list 1 {' '.join(identity)}\n" + "".join(
            f"{self._digest(listed[name])} {len(listed[name])} {name}\n" for name in sorted(listed))).encode()
        held.update({name: data for name, data in (change or {}).items() if data is not None})
        for name in [name for name, data in (change or {}).items() if data is None]:
            del held[name]
        sums = "".join(f"{self._digest(held[name])}  {name}\n" for name in sorted(held) if name != "SHA256SUMS.txt")
        held.setdefault("SHA256SUMS.txt", sums.encode())
        if not folder:
            return self._zip(held)
        root = self.root / "unpacked"
        (root / "bin/empty").mkdir(parents=True)
        for name, data in held.items():
            (root / name).parent.mkdir(parents=True, exist_ok=True)
            (root / name).write_bytes(data)
        return root

    def test_a_packed_zip_matches_the_reference_of_the_whole_layout(self):
        files = self._packed_reference()
        report = self._audit(self._zip(self._reference(self.members)))
        self.assertEqual(self._audit(self._packed_zip(files)), report)
        self.assertEqual(self._audit(self._packed_zip(files, folder=True)), report)
        self.assertEqual(report[0], 0)

    def test_every_file_inside_the_archives_is_checked_like_one_outside(self):
        files = self._packed_reference()
        code = "source/src/rt/a.c"
        tool = "prereqs/python/python.exe"
        for change, problem in (({code: b"int b;\n"}, f"ARTIFACT_MEMBER_DIGEST: {code}"),
                                ({code: b"int abc;\n"}, f"ARTIFACT_MEMBER_SIZE: {code}"),
                                ({tool: b"Python"}, f"ARTIFACT_MEMBER_DIGEST: {tool}")):
            with self.subTest(problem):
                self.assertIn(problem, self._refused(self._packed_zip({**files, **change})))
        without = {name: data for name, data in files.items() if name != tool}
        self.assertIn(f"ARTIFACT_MEMBER_MISSING: {tool}", self._refused(self._packed_zip(without)))
        for pack, name, problem in (
                ("source.zip", "source/extra.txt", "ARTIFACT_MEMBER_UNEXPECTED: source/extra.txt"),
                ("source.zip", "source/README.md", "ARTIFACT_MEMBER_DUPLICATE: source/README.md"),
                ("source.zip", "source/SRC/rt/b.c", "ARTIFACT_MEMBER_COLLISION: source/"),
                ("source.zip", "source/../bin/evil.dll", "ARTIFACT_MEMBER_PATH"),
                ("source.zip", "source/folder/", "ARTIFACT_PACK_MEMBER: source.zip holds source/folder/"),
                ("source.zip", tool, f"ARTIFACT_PACK_MEMBER: source.zip holds {tool}"),
                ("prereqs/build-tools.zip", "bin/evil.dll", "ARTIFACT_PACK_MEMBER: prereqs/build-tools.zip holds bin/")):
            with self.subTest(name), warnings.catch_warnings():
                warnings.simplefilter("ignore", UserWarning)  # zipfile warns of a name it writes twice
                self.assertIn(problem, self._refused(self._packed_zip(files, inner={pack: {name: b""}})))

    def test_game_content_inside_an_archive_is_refused_even_with_a_pin(self):
        self.members["source/assets/a.bin"] = b"\0PSF synthetic"
        self.members["source/a.dll"] = b"MZ" + bytes(58) + (64).to_bytes(4, "little") + b"PE\0\0"
        files = self._packed_reference()
        self.assertIn("ARTIFACT_GUEST_CONTENT: source/assets/a.bin contains PSP PSF",
                      self._refused(self._packed_zip(files)))
        del self.members["source/assets/a.bin"]
        files = self._packed_reference()
        self.assertIn("ARTIFACT_BINARY_ROLE: unexpected PE location source/a.dll", self._refused(self._packed_zip(files)))

    def test_the_unpack_list_and_the_checksums_are_derived_never_trusted(self):
        files = self._packed_reference()
        with zipfile.ZipFile(self._packed_zip(files)) as archive:
            listed, sums = archive.read("prereqs/unpack-list.txt"), archive.read("SHA256SUMS.txt")
        head, _, rows = listed.partition(b"\n")
        identity = head[:-1] + (b"0" if head[-1:] != b"0" else b"1")
        for changed in (identity + b"\n" + rows, head + b"\n" + rows.partition(b"\n")[2], listed + b"\n",
                        listed.replace(b" 5 source/assets/m.ogg\n", b" 6 source/assets/m.ogg\n")):
            with self.subTest(changed=changed[:60]):
                self.assertNotEqual(changed, listed)
                self.assertIn("ARTIFACT_MEMBER_DIGEST: prereqs/unpack-list.txt",
                              self._refused(self._packed_zip(files, change={"prereqs/unpack-list.txt": changed})))
        self.assertIn("ARTIFACT_MEMBER_DIGEST: SHA256SUMS.txt",
                      self._refused(self._packed_zip(files, change={"SHA256SUMS.txt": sums.replace(b" ", b"-", 1)})))
        for name in ("source.zip", "prereqs/build-tools.zip", "prereqs/unpack-list.txt"):
            with self.subTest(name):
                self.assertIn(f"ARTIFACT_MEMBER_MISSING: {name}", self._refused(self._packed_zip(files, change={name: None})))
        self.assertIn("ARTIFACT_UNREADABLE", self._refused(self._packed_zip(files, change={"source.zip": b"no ZIP"})))
        twice = self._packed_zip(files)
        with zipfile.ZipFile(twice) as archive:
            again = archive.read("source.zip")
        with zipfile.ZipFile(twice, "a") as archive, warnings.catch_warnings():
            warnings.simplefilter("ignore", UserWarning)
            archive.writestr("source.zip", again)
        self.assertIn("ARTIFACT_MEMBER_UNEXPECTED: source.zip", self._refused(twice))

    @staticmethod
    def _hide(archive: bytes, where: str, hidden: bytes) -> bytes:
        """``archive`` with ``hidden`` in it where no reader of its files looks; every offset still fits."""
        if where == "before the first entry":
            return hidden + archive
        if where in ("an extra field", "an entry comment", "the archive comment"):
            out = io.BytesIO()
            with zipfile.ZipFile(io.BytesIO(archive)) as old, zipfile.ZipFile(out, "w") as new:
                for number, info in enumerate(old.infolist()):
                    data = old.read(info)
                    if number == 0 and where == "an extra field":
                        info.extra = struct.pack("<HH", 0x9999, len(hidden)) + hidden
                    elif number == 0 and where == "an entry comment":
                        info.comment = hidden
                    new.writestr(info, data)
                if where == "the archive comment":
                    new.comment = hidden
            return out.getvalue()
        # The last entry ends where the directory starts, so the rest goes there.
        with zipfile.ZipFile(io.BytesIO(archive)) as old:
            last = old.infolist()[-1]
            data = old.read(last)
        changed = bytearray(archive)
        directory, = struct.unpack_from("<I", changed, len(changed) - 6)
        record = changed.rindex(b"PK\x01\x02")
        at = directory
        if where == "the end of the last file":
            # Its packed data gives `hidden` after the file, while both headers still give the file's own size and CRC.
            packer = zlib.compressobj(9, zlib.DEFLATED, -zlib.MAX_WBITS)
            longer = packer.compress(data + hidden) + packer.flush()
            struct.pack_into("<I", changed, last.header_offset + 18, len(longer))
            struct.pack_into("<I", changed, record + 20, len(longer))
            struct.pack_into("<I", changed, len(changed) - 6, directory - last.compress_size + len(longer))
            changed[directory - last.compress_size:directory] = longer
            return bytes(changed)
        if where == "the last local header":
            at = last.header_offset + 30 + len(last.filename.encode())
            struct.pack_into("<H", changed, last.header_offset + 28, len(hidden))
        elif where == "the last packed data":
            struct.pack_into("<I", changed, last.header_offset + 18, last.compress_size + len(hidden))
            struct.pack_into("<I", changed, record + 20, last.compress_size + len(hidden))
        struct.pack_into("<I", changed, len(changed) - 6, directory + len(hidden))
        changed[at:at] = hidden
        return bytes(changed)

    def _changed(self, files: dict[str, bytes], pack: str, changed: bytes) -> Path:
        """The release ZIP with ``changed`` as its inner archive ``pack``, or as itself."""
        if pack != "the ZIP":
            return self._packed_zip(files, change={pack: changed})
        whole = self.root / "changed.zip"
        whole.write_bytes(changed)
        return whole

    def test_a_zip_holds_nothing_but_its_entries(self):
        files = self._packed_reference()
        whole = self._packed_zip(files)
        with zipfile.ZipFile(whole) as archive:
            packs = {name: archive.read(name) for name in publish_audit.ARTIFACT_PACKS}
        packs["the ZIP"] = whole.read_bytes()
        hidden = bytes(14000)
        for pack, data in packs.items():
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                first, last = archive.namelist()[0], archive.namelist()[-1]
            for where, problem in (
                    ("before the first entry", f"holds other bytes before {first}"),
                    ("between the last entry and the directory", "holds other bytes after its entries"),
                    ("an extra field", f"gives {first} an extra field"),
                    ("an entry comment", f"gives {first} a comment"),
                    ("the archive comment", "has an archive comment"),
                    ("the last local header", f"gives {last} an extra field"),
                    ("the last packed data", f"holds other bytes in the packed data of {last}")):
                with self.subTest(pack=pack, where=where):
                    changed = self._hide(data, where, hidden)
                    # Its files still read whole, so only the archive's own bytes can tell.
                    with zipfile.ZipFile(io.BytesIO(changed)) as archive:
                        self.assertIsNone(archive.testzip())
                    self.assertEqual(self._refused(self._changed(files, pack, changed)),
                                     f"artifact audit: FAIL: ARTIFACT_ZIP_BYTES: {pack} {problem}\n")
            # Failing-before: one byte more than the entry's size was unpacked and never looked at.
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                self.assertEqual(archive.infolist()[-1].compress_type, zipfile.ZIP_DEFLATED)
            for more in (1, 2, 300):
                with self.subTest(pack=pack, where="the end of the last file", more=more):
                    changed = self._hide(data, "the end of the last file", b"\x5a" * more)
                    with zipfile.ZipFile(io.BytesIO(changed)) as archive:
                        self.assertIsNone(archive.testzip())
                    self.assertEqual(self._refused(self._changed(files, pack, changed)),
                                     f"artifact audit: FAIL: ARTIFACT_ZIP_BYTES: {pack} holds other bytes in the packed "
                                     f"data of {last}\n")

    def test_every_header_byte_of_a_zip_is_the_packers(self):
        """Failing-before: both readers of the files skip most of these fields, so foreign bytes passed there. And
        where only an entry's first header was changed, the audit passed an archive that the launcher refuses."""
        files = self._packed_reference()
        whole = self._packed_zip(files)
        with zipfile.ZipFile(whole) as archive:
            source = archive.read("source.zip")
        for pack, data in (("source.zip", source), ("the ZIP", whole.read_bytes())):
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                publish_audit._artifact_check_zip_bytes(pack, data, archive)
                entries = archive.infolist()
            first, second, last = entries[0], entries[1], entries[-1]
            directory, = struct.unpack_from("<I", data, len(data) - 6)
            for where, start, size in (
                    ("the first header", first.header_offset, 30), ("the last header", last.header_offset, 30),
                    ("the first record", directory, 46), ("the last record", data.rindex(b"PK\x01\x02"), 46),
                    ("the end record", len(data) - 22, 22)):
                for at in range(start, start + size):
                    changed = bytearray(data)
                    changed[at] ^= 1
                    # What audit_artifact turns into a refusal.
                    with self.subTest(pack=pack, where=where, byte=at - start), \
                            self.assertRaises((publish_audit.ArtifactAuditError, zipfile.BadZipFile, RuntimeError)), \
                            zipfile.ZipFile(io.BytesIO(changed)) as archive:
                        publish_audit._artifact_check_zip_bytes(pack, bytes(changed), archive)
            for where, at, problem in (
                    ("a date", first.header_offset + 10, f"gives {second.filename} a header the packer does not write"),
                    ("a CRC-32 in the first header only", last.header_offset + 14,
                     f"gives {last.filename} a directory record that does not fit it"),
                    ("the end record's count", len(data) - 14, "has an end record that does not fit it")):
                with self.subTest(pack=pack, where=where):
                    changed = bytearray(data)
                    changed[at] ^= 1
                    self.assertEqual(self._refused(self._changed(files, pack, bytes(changed))),
                                     f"artifact audit: FAIL: ARTIFACT_ZIP_BYTES: {pack} {problem}\n")

    def test_a_name_in_a_zip_has_the_packers_form(self):
        """Failing-before: the audit believed an entry's own flag for a UTF-8 name. A name in the old DOS letters,
        without the flag, passed, and the launcher opens no archive that has one."""
        accent = "source/src/rt/\u00e9t\u00e9.c"
        self.members[accent] = b"int accent;\n"
        files = self._packed_reference()
        with zipfile.ZipFile(self._packed_zip(files)) as archive:
            source = archive.read("source.zip")

        class DosName(zipfile.ZipInfo):
            __slots__ = ()

            def _encodeFilenameFlags(self) -> tuple[bytes, int]:  # noqa: N802 - zipfile's own name
                return self.filename.encode("cp437"), 0

        class FlaggedName(zipfile.ZipInfo):
            __slots__ = ()

            def _encodeFilenameFlags(self) -> tuple[bytes, int]:  # noqa: N802 - zipfile's own name
                return self.filename.encode("utf-8"), 0x800

        for name, form in ((accent, DosName), ("source/src/rt/a.c", FlaggedName)):
            changed = io.BytesIO()
            with zipfile.ZipFile(io.BytesIO(source)) as archive, zipfile.ZipFile(changed, "w") as out:
                for old in archive.infolist():
                    entry = self._entry(old.filename)
                    if old.filename == name:
                        entry.__class__ = form
                    out.writestr(entry, archive.read(old))
            with self.subTest(name=name), zipfile.ZipFile(changed) as archive:
                self.assertIn(name, archive.namelist())
                self.assertEqual(self._refused(self._packed_zip(files, change={"source.zip": changed.getvalue()})),
                                 f"artifact audit: FAIL: ARTIFACT_ZIP_BYTES: source.zip gives {name} a header the "
                                 "packer does not write\n")

    def test_the_archives_of_the_release_packer_pass(self):
        self.members.update({"source/src/rt/\u00e9t\u00e9.c": b"int accent;\n", "source/src/rt/empty.h": b"",
                             "source/src/rt/big.c": b"int big;\n" * 20000})
        files = self._packed_reference()
        with zipfile.ZipFile(self._packed_zip(files)) as archive:
            held = {name: zipfile.ZipFile(io.BytesIO(archive.read(name))).namelist()
                    for name in publish_audit.ARTIFACT_PACKS}
        packs = {}
        for pack, names in held.items():
            staged = []
            for name in names:
                (self.root / "stage" / name).parent.mkdir(parents=True, exist_ok=True)
                (self.root / "stage" / name).write_bytes(files[name])
                staged.append((name, self.root / "stage" / name))
            packs[pack] = stage_install._packed_zip(staged, (2026, 1, 2, 3, 4, 6))
        self.assertEqual(self._audit(self._packed_zip(files, change=packs))[0], 0)

    def _refused(self, artifact: Path) -> str:
        status, problem = self._audit(artifact)
        self.assertEqual(status, 1)
        return problem

    def test_toolchain_file_must_identify_the_reference_commit(self):
        files = self._reference({**self.members, "toolchain.json": b'{"candidate":{"commit":"other"}}'})
        status, problem = self._audit(self._zip(files))
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_TOOLCHAIN_COMMIT", problem)

    def test_zip_audit_rejects_a_corrupted_empty_directory_header(self):
        files = self._reference(self.members)
        good = self._zip(files)
        self.assertEqual(self._audit(good)[0], 0)

        with zipfile.ZipFile(good) as archive:
            directory = archive.getinfo("bin/empty/")
            first = archive.infolist()[0]
        data = bytearray(good.read_bytes())
        corrupt = self.root / "corrupt-directory.zip"
        data[directory.header_offset:directory.header_offset + 4] = b"PK\x00\x00"
        corrupt.write_bytes(data)
        status, problem = self._audit(corrupt)
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_UNREADABLE", problem)

        data = bytearray(good.read_bytes())
        end = data.rfind(b"PK\x05\x06")
        central = int.from_bytes(data[end + 16:end + 20], "little")
        width = len(first.orig_filename)
        for name_offset in (first.header_offset + 30, central + 46):
            data[name_offset:name_offset + width] = b"\xff" * width
        for flag_offset in (first.header_offset + 6, central + 8):
            flags = int.from_bytes(data[flag_offset:flag_offset + 2], "little") | 0x800
            data[flag_offset:flag_offset + 2] = flags.to_bytes(2, "little")
        undecodable = self.root / "undecodable-name.zip"
        undecodable.write_bytes(data)
        status, problem = self._audit(undecodable)
        self.assertEqual(status, 1)
        self.assertIn("ARTIFACT_UNREADABLE", problem)

    def test_complete_toolchain_json_can_exceed_the_content_probe_size(self):
        long_record = json.dumps({"candidate": {"commit": self.commit}, "extra": "x" * 40_000}).encode()
        cases = (
            (long_record, 0, None),
            (long_record + b"!", 1, "ARTIFACT_TOOLCHAIN_INVALID"),
            (json.dumps({"candidate": {"commit": "b" * 40}, "extra": "x" * 40_000}).encode(),
             1, "ARTIFACT_TOOLCHAIN_COMMIT"),
        )
        for data, expected_status, expected_problem in cases:
            with self.subTest(expected_problem=expected_problem):
                files = self._reference({**self.members, "toolchain.json": data})
                status, problem = self._audit(self._zip(files))
                self.assertEqual(status, expected_status)
                if expected_problem is not None:
                    self.assertIn(expected_problem, problem)


def _communicate_all(commands: dict[str, list[str]]) -> dict[str, subprocess.CompletedProcess]:
    """Run every command side by side and reap each child, even when a later start fails.

    A child left running holds its pipes and its handles into a scratch directory, so a
    failed start kills and waits for the children already started before it propagates.
    """
    running: dict[str, subprocess.Popen] = {}
    results: dict[str, subprocess.CompletedProcess] = {}
    try:
        for name, argv in commands.items():
            running[name] = subprocess.Popen(
                argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                encoding="utf-8", errors="replace")
        for name, process in running.items():
            out, err = process.communicate()
            results[name] = subprocess.CompletedProcess(process.args, process.returncode, out, err)
    finally:
        for process in running.values():
            if process.returncode is None:
                process.kill()
                process.communicate()
    return results



def hermetic_policy(repo: Path, include_paths, exclude_paths=(), exclude_globs=()) -> tuple[Path, Path]:
    """Write a valid canonical policy + matching export for a hermetic fixture repo.

    The publication gate fails closed: it refuses to run without a policy, and it
    rejects any path the policy does not classify. Hermetic fixtures therefore have
    to declare their own tiny policy, exactly as the real repository does. Returns
    (policy_path, export_path) for passing to audit_entries().
    """
    import publication_policy

    document = {
        "name": "hermetic-test-profile",
        "profile_version": "2.0.0",
        "min_tool_version": "0.4.0",
        "build_mode": "PUBLIC_SAFE=1",
        "default_disposition": "REJECT",
        "exclude_prefixes": [],
        "exclude_globs": list(exclude_globs),
        "exclude_paths": list(exclude_paths),
        "include_paths": sorted(set(include_paths)),
    }
    policy_path = repo / "_hermetic_policy.json"
    policy_path.write_text(json.dumps(document), encoding="utf-8", newline="\n")
    export_path = repo / "_hermetic_export.json"
    export_path.write_text(
        json.dumps({"profile": document["name"],
                    "policy_sha256": publication_policy.canonical_digest(document)}) + "\n",
        encoding="utf-8",
        newline="\n",
    )
    return policy_path, export_path


class TestPublishAudit(unittest.TestCase):
    def test_scratch_git_setup_ignores_inherited_git_dir(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            root = Path(tmp_dir_raw).resolve()
            scratch = root / "scratch"
            sacrificial = root / "sacrificial"
            bootstrap_env = {
                key: value for key, value in os.environ.items() if not key.startswith("GIT_")
            }
            run_git(["init", "-q", str(scratch)], cwd=root, check=True, capture_output=True, env=bootstrap_env)
            run_git(["init", "-q", str(sacrificial)], cwd=root, check=True, capture_output=True, env=bootstrap_env)
            config_path = sacrificial / ".git" / "config"
            before = config_path.read_bytes()

            with mock.patch.dict(os.environ, {"GIT_DIR": str(sacrificial / ".git")}):
                env = isolated_git_env(root=scratch)
                run_git(
                    ["config", "user.name", "Test"],
                    cwd=scratch,
                    check=True,
                    capture_output=True,
                    env=env,
                )
                run_git(
                    ["config", "user.email", "test@example.com"],
                    cwd=scratch,
                    check=True,
                    capture_output=True,
                    env=env,
                )

            after = config_path.read_bytes()
            self.assertEqual(after, before)
            self.assertNotIn(b"[user]", after)

    def test_isolated_git_env_drops_repository_selectors_and_config(self):
        selectors = {
            "GIT_ALTERNATE_OBJECT_DIRECTORIES",
            "GIT_CEILING_DIRECTORIES",
            "GIT_COMMON_DIR",
            "GIT_DIR",
            "GIT_DISCOVERY_ACROSS_FILESYSTEM",
            "GIT_INDEX_FILE",
            "GIT_NAMESPACE",
            "GIT_OBJECT_DIRECTORY",
            "GIT_PREFIX",
            "GIT_QUARANTINE_PATH",
            "GIT_SHALLOW_FILE",
            "GIT_WORK_TREE",
        }
        base = {name: "ambient" for name in selectors}
        base.update({
            "GIT_CONFIG": "ambient",
            "GIT_CONFIG_COUNT": "1",
            "GIT_CONFIG_KEY_0": "user.name",
            "GIT_CONFIG_VALUE_0": "Ambient",
            "GIT_AUTHOR_NAME": "Ambient Author",
        })
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            root = Path(tmp_dir_raw).resolve() / "scratch"
            root.mkdir()
            env = isolated_git_env(base, root=root)
        for name in selectors - {"GIT_CEILING_DIRECTORIES"}:
            self.assertNotIn(name, env)
        self.assertNotIn("GIT_CONFIG", env)
        # The caller's config entries (user.name=Ambient) are gone; the three left are the
        # tool's own, which keep auto gc and auto maintenance off, and any detach foreground,
        # so no detached maintenance outlives a command.
        self.assertEqual(env["GIT_CONFIG_COUNT"], "3")
        self.assertEqual(env["GIT_CONFIG_KEY_0"], "gc.auto")
        self.assertEqual(env["GIT_CONFIG_VALUE_0"], "0")
        self.assertEqual(env["GIT_CONFIG_KEY_1"], "maintenance.auto")
        self.assertEqual(env["GIT_CONFIG_VALUE_1"], "false")
        self.assertEqual(env["GIT_CONFIG_KEY_2"], "gc.autoDetach")
        self.assertEqual(env["GIT_CONFIG_VALUE_2"], "false")
        self.assertNotIn("GIT_CONFIG_KEY_3", env)
        self.assertEqual(env["GIT_CONFIG_NOSYSTEM"], "1")
        self.assertEqual(env["GIT_CONFIG_GLOBAL"], os.devnull)
        self.assertEqual(env["GIT_AUTHOR_NAME"], "Nakagawa Recomp Tests")
        self.assertEqual(env["GIT_COMMITTER_EMAIL"], "tests@nakagawa-recomp.invalid")
        self.assertEqual(Path(env["GIT_CEILING_DIRECTORIES"]).resolve(), root.parent)

    def test_isolated_git_env_keeps_only_the_index_of_the_inspected_repository(self):
        """The caller's GIT_INDEX_FILE is kept for its own repository and dropped for any other."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            tmp_dir = Path(tmp_dir_raw).resolve()
            inspected = tmp_dir / "inspected"
            other = tmp_dir / "other"
            for repo in (inspected, other):
                repo.mkdir()
                run_git(["init", "-q"], repo, check=True)
            staged_index = str(tmp_dir / "staged-index")
            env = isolated_git_env(
                {"GIT_DIR": str(inspected / ".git"), "GIT_INDEX_FILE": staged_index},
                root=inspected,
            )
            self.assertEqual(env["GIT_INDEX_FILE"], staged_index)
            self.assertNotIn("GIT_DIR", env)
            env = isolated_git_env(
                {"GIT_DIR": str(other / ".git"), "GIT_INDEX_FILE": staged_index},
                root=inspected,
            )
            self.assertNotIn("GIT_INDEX_FILE", env)

    def test_forbidden_private_paths_and_formats(self):
        self.assertIsNotNone(publish_audit._forbidden_path("place_game_here/EBOOT.elf"))
        self.assertIsNotNone(publish_audit._forbidden_path("notes/EBOOT.BIN.dec.h"))
        self.assertIsNotNone(publish_audit._forbidden_path("build/hst/hst_recomp_0.c"))
        self.assertIsNotNone(
            publish_audit._forbidden_path("OpenGrip_For_Inspiration/functions.csv")
        )
        self.assertIsNotNone(
            publish_audit._forbidden_path("docs/symbol_ref/functions.csv")
        )
        self.assertIsNotNone(publish_audit._forbidden_path("assets/game.iso"))
        self.assertIsNotNone(publish_audit._forbidden_path("tools/vfpu_words.txt"))
        self.assertIsNotNone(publish_audit._forbidden_path("tools/reference_hashes.json"))
        self.assertIsNone(publish_audit._forbidden_path("assets/vfpu/table.dat"))

    def test_code_capture_is_a_forbidden_extension(self):
        # A .nkcap holds bytes of the user's own game RAM (#1933); it must never be published.
        for path in (
            "code_capture_08800000_0123456789abcdef.nkcap",
            "docs/sample.nkcap",
            "tests/data/UPPER.NKCAP",
        ):
            with self.subTest(path=path):
                self.assertEqual(
                    publish_audit._forbidden_path(path), "prohibited extension " + path[path.rfind("."):]
                )

    def test_zso_is_a_forbidden_extension(self):
        # A .zso is a Zstd-compressed PSP UMD disc image (like .cso/.dax); it must never be published.
        for path in ("game.zso", "docs/sample.zso", "tests/data/UPPER.ZSO"):
            with self.subTest(path=path):
                self.assertEqual(
                    publish_audit._forbidden_path(path), "prohibited extension " + path[path.rfind("."):]
                )

    def test_forbidden_local_symbol_reference(self):
        # functions.csv is a local-only symbol reference and must be rejected anywhere
        for path in (
            "functions.csv",
            "Functions.csv",
            "docs/functions.csv",
            "tools/functions.csv",
            "sub/dir/functions.csv",
            "docs/symbol_ref/functions.csv",
        ):
            with self.subTest(path=path):
                self.assertIsNotNone(publish_audit._forbidden_path(path))
        self.assertEqual(
            publish_audit._forbidden_path("functions.csv"),
            "local-only symbol reference",
        )
        self.assertEqual(
            publish_audit._forbidden_path("sub/dir/functions.csv"),
            "local-only symbol reference",
        )
        self.assertEqual(
            publish_audit._forbidden_path("docs/symbol_ref/functions.csv"),
            "local-only symbol reference",
        )
        # Unrelated public CSV files remain allowed under normal publication policy
        for path in (
            "docs/metrics.csv",
            "tests/fixtures/table.csv",
            "tools/report.csv",
            "assets/symbols_public.csv",
        ):
            with self.subTest(path=path):
                self.assertIsNone(publish_audit._forbidden_path(path))

        # Even when force-staged against .gitignore, functions.csv fails the index audit
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            (repo / ".gitignore").write_text("functions.csv\n", encoding="utf-8", newline="\n")
            (repo / "functions.csv").write_text("nid,name\n0x1234,test_fn\n", encoding="utf-8", newline="\n")
            run_git(["add", "-f", "functions.csv"], cwd=repo, check=True, capture_output=True)
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            self.assertTrue(any(e.path == "functions.csv" for e in entries))
            policy_path, export_path = hermetic_policy(repo, ["functions.csv"])
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, policy_path=policy_path, export_path=export_path
            )
            path_findings = [f for f in findings if f.code == "PATH" and f.path == "functions.csv"]
            self.assertTrue(path_findings)
            self.assertEqual(path_findings[0].detail, "local-only symbol reference")

    def test_index_entries_keep_a_path_with_leading_whitespace(self):
        # ``git ls-files -s`` separates the path with a tab; the path is judged by its
        # exact published name, leading spaces included.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
            sha = run_git(["hash-object", "-w", "--stdin"], cwd=repo, check=True,
                          capture_output=True, input=b"lead\n").stdout.decode("ascii").strip()
            run_git(["update-index", "--add", "--cacheinfo", f"100644,{sha}, lead.md"],
                    cwd=repo, check=True, capture_output=True)
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            self.assertEqual([(e.path, e.sha, e.stage) for e in entries], [(" lead.md", sha, "0")])

    def test_prohibited_extension_passes_only_as_a_pinned_approved_binary(self):
        # Project-authored PSPDEV build output may carry a guest-executable
        # suffix, but only as a reviewed release-manifest binary with matching bytes.
        rel = "tests/fixtures/profile_zero/prebuilt/profile_zero_guest.prx"
        reason = publish_audit._forbidden_path(rel)
        self.assertIsNotNone(reason)
        pinned = "ab" * 32
        comp = {"disposition": "approved_binary", "hashes": {"sha256": pinned}}

        def passes(reason: str, disp: str, component: dict, sha256: str) -> bool:
            return (publish_audit._waives_extension_rule(reason, disp)
                    and publish_audit._binary_waiver_refusal(rel, disp, component, sha256) is None)

        self.assertTrue(passes(reason, "approved_binary", comp, pinned))
        # A different file under the approved name is still a finding.
        self.assertFalse(passes(reason, "approved_binary", comp, "cd" * 32))
        # No manifest approval, or no pinned hash, keeps the finding.
        self.assertFalse(passes(reason, "included", comp, pinned))
        self.assertFalse(passes(reason, "approved_binary", {"disposition": "approved_binary"}, pinned))
        # Only the extension rule can be approved; private-path rules never are.
        self.assertFalse(passes("private/generated path", "approved_binary", comp, pinned))

    def test_local_only_keystore_path_class_fails_closed(self):
        # A key file can never be committed or packaged, under
        # any directory, whatever it is called.
        for path in (
            "assets/psp-keyfile.json",
            "keys/psp-keyfile.json",
            "docs/example_keystore.json",
            "tools/backup.keys",
            "my_key_file",
            "keys.json",
        ):
            with self.subTest(path=path):
                self.assertIsNotNone(publish_audit._forbidden_path(path))
        # Outside the forbidden-prefix class, the key-file class names itself.
        self.assertEqual(
            publish_audit._forbidden_path("assets/psp-keyfile.json"),
            "local-only key file",
        )
        self.assertEqual(
            publish_audit._forbidden_path("docs/example_keystore.json"),
            "local-only key file",
        )
        # Engine sources and docs may carry the vocabulary without being key files.
        for path in (
            "src/core/nk_psp_keystore.c",
            "src/core/nk_psp_keystore.h",
            "tools/nk_core/decrypt_boundary.py",
            "docs/SETUP.md",
        ):
            with self.subTest(path=path):
                self.assertIsNone(publish_audit._forbidden_path(path))

    def test_keystore_content_class_covers_any_data_file(self):
        # A loadable KeyStore always names its format; tracked under any
        # non-source name it would ship key material, so it fails closed.
        keystores = '{\n  "format": "nakagawa-psp-keystore-1",\n  "entries": {}\n}\n'
        self.assertTrue(publish_audit.is_keystore_content("assets/notes.json", keystores))
        self.assertTrue(publish_audit.is_keystore_content("assets/backup.dat", keystores))
        # Source and prose files may name the format without carrying keys.
        self.assertFalse(publish_audit.is_keystore_content("src/core/nk_psp_keystore.c", keystores))
        self.assertFalse(publish_audit.is_keystore_content("tools/test_psp_decrypt.py", keystores))
        self.assertFalse(publish_audit.is_keystore_content("docs/SETUP.md", keystores))
        # Unrelated data without the marker stays allowed.
        self.assertFalse(publish_audit.is_keystore_content("assets/manifest.json", '{"id": "x"}\n'))

    def test_direct_private_key_assignment_is_detected_without_storing_the_value(self):
        source = "VKEY = bytes.fromhex('0123456789abcdef' * 2)\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(source, "test.py"), [])
        literal = "VKEY = bytes.fromhex('" + ("01" * 16) + "')\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(literal, "test.py"), [1])

    def test_unrelated_literal_is_allowed_while_key_named_is_detected(self):
        # Non-key variable name with 16-byte value must NOT trigger
        non_key = "lut_row = bytes.fromhex('" + ("01" * 16) + "')\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(non_key, "test.py"), [])

        # Key vocabulary names must trigger
        for name in ("key", "kirk_key_1", "amctrl_key", "pgd_key", "decrypt_key", "KIRK_IV", "vkey", "seed", "secret", "token"):
            source = f"{name} = bytes.fromhex('" + ("01" * 16) + "')\n"
            self.assertEqual(publish_audit.private_key_assignment_lines(source, "test.py"), [1], f"Failed to match {name}")

    def test_c_key_material_byte_array_and_hex_detection(self):
        # Positive C byte array fixture under kirk-named variable
        c_kirk = (
            "static const uint8_t kirk_key[16] = {\n"
            "    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,\n"
            "    0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10\n"
            "};\n"
        )
        self.assertEqual(publish_audit.private_key_assignment_lines(c_kirk, "src/kirk.c"), [1])

        # Acceptance test: identical byte array under unrelated variable name must NOT fail
        c_lut = (
            "static const uint8_t lut_row[16] = {\n"
            "    0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,\n"
            "    0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10\n"
            "};\n"
        )
        self.assertEqual(publish_audit.private_key_assignment_lines(c_lut, "src/lut.c"), [])

        # Non-16-length array under kirk name must NOT trigger
        c_kirk_table = "static const uint8_t kirk_table[4] = { 0x01, 0x02, 0x03, 0x04 };\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(c_kirk_table, "src/kirk.c"), [])

        # Positive C contiguous hex fixture
        c_hex_pos = 'const char *amctrl_key = "0123456789abcdef0123456789abcdef";\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(c_hex_pos, "src/amctrl.h"), [1])

        # Negative C contiguous hex fixture
        c_hex_neg = 'const char *checksum = "0123456789abcdef0123456789abcdef";\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(c_hex_neg, "src/amctrl.h"), [])

        # Positive C macro #define fixture
        c_macro_pos = '#define PGD_KEY "0123456789abcdef0123456789abcdef"\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(c_macro_pos, "src/pgd.h"), [1])

        # Negative C macro #define fixture
        c_macro_neg = '#define TABLE_DIGEST "0123456789abcdef0123456789abcdef"\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(c_macro_neg, "src/pgd.h"), [])

    def test_c_key_literal_with_integer_suffixes_or_in_a_nested_table_is_detected(self):
        # int("0x00u", 16) raised, so a suffixed byte rejected the whole array, and the
        # initializer was read only up to the first closing brace, so a [N][16] table's
        # first token was "{0x00".
        row = ", ".join("0x%02Xu" % i for i in range(16))
        plain = ", ".join("0x%02X" % i for i in range(16))
        suffixed = "static const unsigned char kirk_key[16] = {%s};\n" % row
        self.assertEqual(publish_audit.private_key_assignment_lines(suffixed, "src/x.c"), [1])
        decimal = "static const u8 pgd_seed[16] = {%s};\n" % ", ".join("%dU" % i for i in range(16))
        self.assertEqual(publish_audit.private_key_assignment_lines(decimal, "src/x.c"), [1])
        nested = ("static const u8 kirk_keys[2][16] = {\n"
                  "    {%s},\n    {%s},\n};\n" % (plain, plain))
        self.assertEqual(publish_audit.private_key_assignment_lines(nested, "src/x.c"), [1])
        struct_table = ('static const struct { const char *name; u8 v[16]; } amctrl_table[] = {\n'
                        '    { "first", { %s } },\n};\n' % plain)
        self.assertEqual(publish_audit.private_key_assignment_lines(struct_table, "src/x.c"), [1])
        # A nested table of another shape, or under an unrelated name, is not a key.
        short = "static const u8 kirk_keys[2][4] = {{1, 2, 3, 4}, {5, 6, 7, 8}};\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(short, "src/x.c"), [])
        lut = "static const u8 lut_rows[2][16] = {{%s}, {%s}};\n" % (plain, plain)
        self.assertEqual(publish_audit.private_key_assignment_lines(lut, "src/x.c"), [])

    def test_c_key_scan_stays_quick_on_a_long_blank_stretch(self):
        # A package's joined licence notices are one file, and their blanked comments leave
        # 458,699 blanks in a row. The scan of that file alone took more than ten minutes.
        row = ", ".join("0x%02X" % i for i in range(16))
        text = "kirk_key" + " " * 200_000 + ";\nstatic const u8 kirk_keys [2] [16] = {{%s}, {%s}};\n" % (row, row)
        started = time.monotonic()
        self.assertEqual(publish_audit.private_key_assignment_lines(text, "src/x.c"), [2])
        self.assertLess(time.monotonic() - started, 10)

    def test_key_literal_in_any_tracked_text_file_fails_the_audit(self):
        # Only .c/.h/.py/.json reached the key-literal scan, so a key array in an .inc,
        # .cpp or any other text file passed the gate.
        c_key = "static const u8 kirk_key[16] = {%s};\n" % ", ".join(
            "0x%02X" % i for i in range(16))
        for rel in ("src/rt/table.inc", "src/rt/x.cpp", "src/rt/x.hpp", "src/rt/x.cc",
                    "docs/notes.txt"):
            with self.subTest(rel=rel):
                self.assertEqual(publish_audit.private_key_literal_lines(rel, c_key), [1])
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            _make_publication_fixture_repo(repo)
            policy_file = repo / "assets" / "public_source_profile.json"
            export_file = repo / "PUBLIC_EXPORT.json"
            target = repo / "src" / "table.inc"
            target.write_text("// SPDX-License-Identifier: GPL-3.0-or-later\n" + c_key,
                              encoding="utf-8", newline="\n")
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
            entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
        self.assertIn(("PRIVATE_KEY", "src/table.inc"), [(f.code, f.path) for f in findings])

    def test_only_the_reviewed_game_key_table_may_hold_key_literals(self):
        # Policy: one exact path carries the public game
        # tables; the same bytes anywhere else still fail.
        c_key = "static const u8 key_D91613F0[] = {%s};" % ", ".join(
            "0x%02X" % i for i in range(16))
        self.assertEqual(publish_audit.PUBLIC_GAME_KEY_TABLE_PATHS,
                         frozenset({"src/core/nk_psp_builtin_keys.c"}))
        self.assertEqual(publish_audit.private_key_literal_lines(
            "src/core/nk_psp_builtin_keys.c", c_key), [])
        for other in ("src/core/nk_psp_builtin_keys.h", "src/core/nk_psp_prx.c",
                      "src/core/copy/nk_psp_builtin_keys.c", "nk_psp_builtin_keys.c"):
            self.assertEqual(publish_audit.private_key_literal_lines(other, c_key), [1], other)

    def test_json_key_material_detection(self):
        # Positive JSON 32-hex string
        json_pos_hex = '{\n  "kirk_key": "0123456789abcdef0123456789abcdef"\n}\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(json_pos_hex, "keys.json"), [2])

        # Negative JSON 32-hex string
        json_neg_hex = '{\n  "checksum": "0123456789abcdef0123456789abcdef"\n}\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(json_neg_hex, "data.json"), [])

        # Positive JSON byte array
        json_pos_arr = '{\n  "amctrl_seed": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]\n}\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(json_pos_arr, "keys.json"), [2])

        # Negative JSON byte array
        json_neg_arr = '{\n  "lut_array": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16]\n}\n'
        self.assertEqual(publish_audit.private_key_assignment_lines(json_neg_arr, "data.json"), [])

    def test_py_key_material_byte_array_detection(self):
        # Positive Python list of 16 ints
        py_list_pos = "kirk_seed = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10]\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(py_list_pos, "test.py"), [1])

        # Negative Python list of 16 ints
        py_list_neg = "lut_row = [0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10]\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(py_list_neg, "test.py"), [])

        # Positive Python bytes([16 ints])
        py_bytes_pos = "token_bytes = bytes([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16])\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(py_bytes_pos, "test.py"), [1])

        # Negative Python bytes([16 ints])
        py_bytes_neg = "normal_bytes = bytes([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16])\n"
        self.assertEqual(publish_audit.private_key_assignment_lines(py_bytes_neg, "test.py"), [])

    def test_action_pin_rule(self):
        self.assertIsNotNone(
            publish_audit.FULL_SHA_ACTION.fullmatch(
                "actions/checkout@de0fac2e4500dabe0009e67214ff5f5447ce83dd"
            )
        )
        self.assertIsNone(publish_audit.FULL_SHA_ACTION.fullmatch("actions/checkout@v6"))

    def test_action_pin_reads_only_uses_keys(self):
        text = (
            "    permissions:\n"
            "      statuses: write\n"
            "    steps:\n"
            "      - uses: actions/checkout@v6\n"
            "        uses: owner/action@de0fac2e4500dabe0009e67214ff5f5447ce83dd\n"
        )
        self.assertEqual(
            [match.group(1) for match in publish_audit.ACTION_USE.finditer(text)],
            ["actions/checkout@v6", "owner/action@de0fac2e4500dabe0009e67214ff5f5447ce83dd"],
        )

    def test_filename_collisions_case_and_unicode(self):
        paths = ["docs/README.md", "docs/readme.md"]
        findings = publish_audit.check_collisions(paths)
        self.assertTrue(any(f.code == "COLLISION_CASE" for f in findings))

    def test_dangerous_unicode_path_characters(self):
        bidi_path = "docs/guide_\u202e_override.md"
        findings = publish_audit.check_collisions([bidi_path])
        self.assertTrue(any(f.code == "PATH_DANGEROUS_UNICODE" for f in findings))

    def test_windows_reserved_device_names_and_trailing_characters(self):
        reserved_path = "docs/CON.txt"
        findings = publish_audit.check_collisions([reserved_path])
        self.assertTrue(any(f.code == "FILENAME_RESERVED" for f in findings))

        trailing_dot_path = "docs/guide.md."
        findings_dot = publish_audit.check_collisions([trailing_dot_path])
        self.assertTrue(any(f.code == "FILENAME_TRAILING" for f in findings_dot))

    def test_windows_reserved_device_name_before_any_extension(self):
        # Windows reads the base name before the FIRST dot (NUL.tar.gz is the NUL device), so a
        # check on the last-suffix stem ("nul.tar") let these through.
        for reserved_path in ("docs/nul.tar.gz", "src/aux.c.orig", "docs/COM1.part.txt", "docs/con .txt"):
            with self.subTest(path=reserved_path):
                findings = publish_audit.check_collisions([reserved_path])
                self.assertTrue(any(f.code == "FILENAME_RESERVED" for f in findings), findings)
        for ordinary_path in ("docs/console.txt", "docs/nul_notes.tar.gz", "docs/.nul", "src/auxiliary.c"):
            with self.subTest(path=ordinary_path):
                findings = publish_audit.check_collisions([ordinary_path])
                self.assertFalse(any(f.code == "FILENAME_RESERVED" for f in findings), findings)

    def test_cross_platform_local_paths(self):
        slash = chr(92)
        windows_text = "path = " + "C:" + slash + "Us" + "ers" + slash + "alice" + slash + "repo\n"
        self.assertTrue(bool(publish_audit.WINDOWS_USER_PATH.search(windows_text)))

        mac_text = "path = '/Us" + "ers/john/secret.txt'\n"
        self.assertTrue(bool(publish_audit.MAC_USER_PATH.search(mac_text)))

        wsl_text = "path = '/mnt/c/Us" + "ers/alice/repo'\n"
        self.assertTrue(bool(publish_audit.WSL_USER_PATH.search(wsl_text)))

        unc_text = "path = '\\\\" + "server\\share\\data'\n"
        self.assertTrue(bool(publish_audit.UNC_PATH.search(unc_text)))

    def test_escaped_windows_user_and_temp_paths_are_local_paths(self):
        # JSON, C and Python literals double every backslash; the single-backslash
        # patterns matched none of these, so an admitted file edited to hold one passed.
        escaped = chr(92) * 2
        user = '{"p": "C:' + escaped + "Us" + "ers" + escaped + "someone" + escaped + 'game.iso"}'
        legacy = '"D:' + escaped + "Documents and Settings" + escaped + 'someone"'
        self.assertIsNotNone(publish_audit.WINDOWS_USER_PATH.search(user))
        self.assertIsNotNone(publish_audit.WINDOWS_USER_PATH.search(legacy))
        temp = '"C:' + escaped + "Windows" + escaped + "Te" + "mp" + escaped + 'build1"'
        self.assertIsNotNone(publish_audit.TEMP_PATH.search(temp))

    def test_onedrive_and_temp_local_paths(self):
        slash = chr(92)
        onedrive_text = "backup_dir = '/Us" + "ers/john/One" + "Drive - Company/data'\n"
        self.assertTrue(bool(publish_audit.ONEDRIVE_PATH.search(onedrive_text)))

        temp_text = "tmp = 'C:" + slash + "Windows" + slash + "Te" + "mp" + slash + "scratch.txt'\n"
        self.assertTrue(bool(publish_audit.TEMP_PATH.search(temp_text)))

    def test_audit_entries_and_manifest_report(self):
        entries = [
            publish_audit.GitEntry("100644", "abc1234", "0", "LICENSE", "file"),
            publish_audit.GitEntry("160000", "def5678", "0", "third_party/submodule", "gitlink"),
        ]
        findings = publish_audit.audit_entries(entries)
        report = publish_audit.generate_manifest_report(entries, findings)
        self.assertIn("status", report)
        self.assertEqual(report["total_files"], 2)
        self.assertIn("meta", report)
        self.assertIn("aggregate_manifest_sha256", report["meta"])
        self.assertTrue(any(f.code == "GITLINK" for f in findings))

    def test_csv_audit_manifest_export(self):
        entries = [
            publish_audit.GitEntry("100644", "abc1234", "0", "LICENSE", "file"),
        ]
        findings = publish_audit.audit_entries(entries)
        with tempfile.NamedTemporaryFile(suffix=".csv", delete=False) as tmp:
            tmp_path = Path(tmp.name)
        try:
            publish_audit.export_csv_manifest_report(entries, findings, tmp_path)
            text = tmp_path.read_text(encoding="utf-8")
            self.assertIn("path,mode,working_mode,index_sha,size,sha256,kind,text_binary,magic", text)
            self.assertIn("LICENSE", text)
        finally:
            tmp_path.unlink(missing_ok=True)

    def test_secret_scan_report_that_is_not_a_list_of_objects_is_a_parse_finding(self):
        # A null, object-shaped (SARIF) or list-of-scalars report is not a clean scan.
        cases = {
            "null": (None, ["SECRET_SCAN_PARSE"]),
            "object": ({}, ["SECRET_SCAN_PARSE"]),
            "sarif": ({"version": "2.1.0", "runs": [{"results": [{"ruleId": "x"}]}]}, ["SECRET_SCAN_PARSE"]),
            "scalar_entry": ([{"RuleID": "r", "File": "a.txt"}, "b.txt"], ["SECRET_SCAN_LEAK", "SECRET_SCAN_PARSE"]),
        }
        for label, (payload, expected) in cases.items():
            with self.subTest(label), tempfile.TemporaryDirectory() as tmp:
                report = Path(tmp) / "report.json"
                report.write_text(json.dumps(payload), encoding="utf-8")
                codes = [finding.code for finding in publish_audit.parse_secret_scan_report(report)]
                self.assertEqual(codes, expected)
        with tempfile.TemporaryDirectory() as tmp:
            report = Path(tmp) / "report.json"
            report.write_text("[]", encoding="utf-8")
            self.assertEqual(publish_audit.parse_secret_scan_report(report), [])

    def test_index_audit_checks_required_files_and_action_pins_in_the_staged_tree(self):
        # Failing-before (audit 2026-11-17 F-6aac8f9d): the index audit checked REQUIRED files,
        # NOTICE links and workflow action pins against the worktree, so `git rm --cached LICENSE`
        # and a staged unpinned workflow with a pinned copy on disk both passed.
        pinned = "uses: actions/checkout@" + "a" * 40 + "\n"
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            for name in ("LICENSE", "README.md", "AGENTS.md"):
                (repo / name).write_text(name + "\n", encoding="utf-8", newline="\n")
            (repo / "docs").mkdir()
            (repo / "docs" / "linked.md").write_text("linked\n", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("[a](docs/linked.md) [b](docs/)\n", encoding="utf-8", newline="\n")
            workflow = repo / ".github" / "workflows" / "ci.yml"
            workflow.parent.mkdir(parents=True)
            workflow.write_text("steps:\n  - uses: actions/checkout@v4\n", encoding="utf-8", newline="\n")
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
            run_git(["rm", "-q", "--cached", "LICENSE", "docs/linked.md"], cwd=repo, check=True, capture_output=True)
            workflow.write_text("steps:\n  - " + pinned, encoding="utf-8", newline="\n")
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            policy_path, export_path = hermetic_policy(
                repo, ["README.md", "AGENTS.md", "NOTICE.md", ".github/workflows/ci.yml"])
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, policy_path=policy_path, export_path=export_path)
            found = {(f.code, f.path, f.detail) for f in findings}
            self.assertIn(("REQUIRED", "LICENSE", "required publication file is missing"), found)
            self.assertIn(("NOTICE_LINK", "NOTICE.md", "missing link target: docs/linked.md"), found)
            self.assertIn(("ACTION_PIN", ".github/workflows/ci.yml",
                           "action is not pinned to a full SHA: actions/checkout@v4"), found)
            # The worktree audit still reads the disk: there the workflow is pinned.
            worktree_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE)
            worktree_findings = publish_audit.audit_entries(
                worktree_entries, repo_root=repo, policy_path=policy_path, export_path=export_path,
                content_source=publish_audit.CONTENT_WORKTREE)
            self.assertFalse([f for f in worktree_findings if f.code == "ACTION_PIN"], worktree_findings)

    def test_leak_scans_read_bytes_classed_as_binary(self):
        # Failing-before (audit 2026-11-17 F-1120060a): LOCAL_PATH ran only on text the binary
        # heuristic accepted, so an ANSI-coloured capture, BOM-less UTF-16LE and a .bin dump that
        # held a user path passed an index audit of an admitted path.
        user_path = "C:" + "\\" + "Us" + "ers" + "\\" + "alice" + "\\" + "data"
        esc = "\x1b[0m"
        payloads = {
            "logs/coloured.txt": (esc * 12 + "run " + user_path + "\n").encode("utf-8"),
            "logs/redirected.txt": ("run " + user_path + "\n").encode("utf-16-le"),
            "fixtures/dump.bin": b"\x00\x01\xfe\xff" + user_path.encode("ascii") + b"\x00\x9c",
        }
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            for rel, data in payloads.items():
                (repo / rel).parent.mkdir(parents=True, exist_ok=True)
                (repo / rel).write_bytes(data)
                self.assertTrue(publish_audit._is_binary_bytes(data) or publish_audit._decode_text_safe(data) is None)
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            policy_path, export_path = hermetic_policy(repo, list(payloads))
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, policy_path=policy_path, export_path=export_path)
            flagged = {f.path for f in findings if f.code == "LOCAL_PATH"}
            self.assertEqual(flagged, set(payloads), findings)

    def test_renamed_profile_that_declares_the_controls_still_checks_them(self):
        # Failing-before (audit 2026-11-17 F-90df5d2e): the control checks ran only for a policy
        # named "public-safe-v1", so a profile with any other name skipped the export and ledger
        # checks entirely and an exhaustive index audit passed with no ledger at all.
        controls = ["PUBLIC_EXPORT.json", "assets/public_source_profile.json", publish_audit.PROVENANCE_LEDGER_REL]
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            for name in ("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"):
                (repo / name).write_text(name + "\n", encoding="utf-8", newline="\n")
            policy_path, export_path = hermetic_policy(
                repo, ["LICENSE", "NOTICE.md", "README.md", "AGENTS.md", *controls])
            (repo / "assets").mkdir()
            (repo / "assets" / "public_source_profile.json").write_bytes(policy_path.read_bytes())
            (repo / "PUBLIC_EXPORT.json").write_bytes(export_path.read_bytes())
            run_git(["add", "LICENSE", "NOTICE.md", "README.md", "AGENTS.md", "PUBLIC_EXPORT.json",
                     "assets/public_source_profile.json"], cwd=repo, check=True, capture_output=True)
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, policy_path=policy_path, export_path=export_path, exhaustive=True)
            control_codes = {f.code for f in findings if f.code.startswith(("POLICY_EXPORT", "PROVENANCE_"))}
            self.assertTrue(control_codes, [f.code for f in findings])

    def test_secret_scan_redaction_fixture(self):
        sentinel_secret = "SUPER_SECRET_SENTINEL_TOKEN_12345"
        leaks_data = [
            {
                "RuleID": "generic-api-key",
                "File": "config/secret.json",
                "StartLine": 4,
                "Secret": sentinel_secret,
            }
        ]
        with tempfile.NamedTemporaryFile(suffix=".json", mode="w", delete=False, encoding="utf-8") as tmp:
            json.dump(leaks_data, tmp)
            tmp_path = Path(tmp.name)
        try:
            findings = publish_audit.parse_secret_scan_report(tmp_path)
            self.assertEqual(len(findings), 1)
            self.assertEqual(findings[0].code, "SECRET_SCAN_LEAK")
            self.assertNotIn(sentinel_secret, findings[0].detail)
            self.assertNotIn(sentinel_secret[:10], findings[0].detail)

            entries = [publish_audit.GitEntry("100644", "abc", "0", "config/secret.json", "file")]
            report = publish_audit.generate_manifest_report(entries, findings, secret_scan_report=tmp_path)
            report_str = json.dumps(report)
            self.assertNotIn(sentinel_secret, report_str)

            with tempfile.NamedTemporaryFile(suffix=".csv", delete=False) as tmp_csv:
                csv_path = Path(tmp_csv.name)
            try:
                publish_audit.export_csv_manifest_report(entries, findings, csv_path)
                csv_text = csv_path.read_text(encoding="utf-8")
                self.assertNotIn(sentinel_secret, csv_text)
            finally:
                csv_path.unlink(missing_ok=True)
        finally:
            tmp_path.unlink(missing_ok=True)

    def test_symlink_containment_path_resolution(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            tmp_dir = Path(tmp_dir_raw).resolve()
            repo = tmp_dir / "repo"
            repo_private = tmp_dir / "repo-private"
            repo.mkdir()
            repo_private.mkdir()

            secret_file = repo_private / "secret.txt"
            secret_file.write_text("secret", encoding="utf-8", newline="\n")

            symlink_file = repo / "link.txt"
            try:
                symlink_file.symlink_to(secret_file)
            except (OSError, NotImplementedError):
                self.skipTest("Symlinks not supported on this platform/privilege level")

            entries = [publish_audit.GitEntry("120000", "sha", "0", "link.txt", "symlink")]
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "SYMLINK_ESCAPE" for f in findings))

    def test_symlink_relative_escape_rejection(self):
        entries = [publish_audit.GitEntry("120000", "sha", "0", "docs/link_escape.txt", "symlink")]
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            docs_dir = repo / "docs"
            docs_dir.mkdir()
            symlink_file = docs_dir / "link_escape.txt"
            try:
                symlink_file.symlink_to(Path("../../outside.txt"))
            except (OSError, NotImplementedError):
                self.skipTest("Symlinks not supported on this platform/privilege level")

            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "SYMLINK_ESCAPE" for f in findings))

    def test_git_lfs_pointer_recognition_and_manifest_classification(self):
        lfs_pointer = (
            "version https://git-lfs.github.com/spec/v1\n"
            "oid sha256:d363cec75fecfafd1511e370e48c748c30199c694b83a4026be34d799b192917\n"
            "size 4316284\n"
        )
        self.assertTrue(publish_audit.is_git_lfs_pointer(lfs_pointer))

        regular_text = (
            "This file references version https://git-lfs.github.com/spec/v1 in documentation.\n"
            "It is not an LFS pointer.\n"
        )
        self.assertFalse(publish_audit.is_git_lfs_pointer(regular_text))

        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")

            lfs_file = repo / "asset.bin"
            lfs_file.write_text(lfs_pointer, encoding="utf-8", newline="\n")

            entries = [
                publish_audit.GitEntry("100644", "", "0", "asset.bin", "lfs_pointer")
            ]
            report = publish_audit.generate_manifest_report(entries, [], repo_root=repo, is_candidate_root=True)
            self.assertEqual(report["summary"]["lfs_pointers"], 1)

    def test_lfs_attribute_mismatch_detection(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / ".gitattributes").write_text("*.dat filter=lfs diff=lfs merge=lfs -text\n", encoding="utf-8", newline="\n")
            (repo / "data.dat").write_text("Not an LFS pointer content\n", encoding="utf-8", newline="\n")

            entries = [publish_audit.GitEntry("100644", "", "0", "data.dat", "file")]
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "LFS_MISMATCH" for f in findings))

    def test_lfs_attribute_policy_follows_selected_content_source(self):
        # .gitattributes decides LFS findings, so it must be read
        # from the SAME content source as the audited bytes. An index-vs-worktree
        # divergence in .gitattributes must change the verdict exactly when the
        # selected source changes, never silently.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)

            for name in ("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"):
                (repo / name).write_text(name + "\n", encoding="utf-8", newline="\n")
            (repo / ".gitattributes").write_text(
                "*.dat filter=lfs diff=lfs merge=lfs -text\n", encoding="utf-8", newline="\n"
            )
            (repo / "data.dat").write_text("Not an LFS pointer content\n", encoding="utf-8", newline="\n")
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)

            # Index declares LFS; an unstaged worktree edit removes the policy.
            (repo / ".gitattributes").write_text(
                "# unstaged policy removal\n", encoding="utf-8", newline="\n"
            )

            entries_index = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            findings_index = publish_audit.audit_entries(
                entries_index, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            self.assertTrue(
                any(f.code == "LFS_MISMATCH" for f in findings_index),
                "index-source audit must use the staged .gitattributes even when the worktree drops it",
            )
            entries_worktree = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            findings_worktree = publish_audit.audit_entries(
                entries_worktree, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            self.assertFalse(
                any(f.code == "LFS_MISMATCH" for f in findings_worktree),
                "worktree-source audit must not inherit the staged LFS policy",
            )

            # Reverse: stage the empty policy and leave the LFS policy only in
            # the (unstaged) worktree.
            run_git(
                ["add", ".gitattributes"], cwd=repo, check=True, capture_output=True
            )
            (repo / ".gitattributes").write_text(
                "*.dat filter=lfs diff=lfs merge=lfs -text\n", encoding="utf-8", newline="\n"
            )

            entries_index = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            findings_index = publish_audit.audit_entries(
                entries_index, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            self.assertFalse(
                any(f.code == "LFS_MISMATCH" for f in findings_index),
                "index-source audit must ignore an unstaged worktree LFS declaration",
            )
            entries_worktree = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            findings_worktree = publish_audit.audit_entries(
                entries_worktree, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            self.assertTrue(
                any(f.code == "LFS_MISMATCH" for f in findings_worktree),
                "worktree-source audit must use the worktree .gitattributes",
            )

    def test_gitattributes_invalid_utf8_fails_closed(self):
        # A declared attribute policy that cannot be parsed must fail closed
        # with an explicit finding, never be skipped as "no LFS policy".
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)

            for name in ("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"):
                (repo / name).write_text(name + "\n", encoding="utf-8", newline="\n")
            (repo / ".gitattributes").write_bytes(b"*.dat filter=lfs \xff\xfe -text\n")
            (repo / "data.dat").write_text("content\n", encoding="utf-8", newline="\n")
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)

            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
            findings = publish_audit.audit_entries(entries, repo_root=repo)
            self.assertTrue(
                any(f.code == "GITATTRIBUTES_UNREADABLE" for f in findings),
                "undeclared-utf8 attribute policy must fail closed, not silently pass",
            )

    def test_lfs_attribute_requires_exact_filter_lfs_token(self):
        # ``subfilter=lfs`` is a different attribute; only an exact
        # ``filter=lfs`` token declares Git LFS. A substring match would create
        # false LFS findings.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / ".gitattributes").write_text(
                "*.dat subfilter=lfs merge=lfs -text\n", encoding="utf-8", newline="\n"
            )
            (repo / "data.dat").write_text("Not an LFS pointer content\n", encoding="utf-8", newline="\n")

            entries = [publish_audit.GitEntry("100644", "", "0", "data.dat", "file")]
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertFalse(
                any(f.code == "LFS_MISMATCH" for f in findings),
                "subfilter=lfs must not be treated as a Git LFS declaration",
            )

    def test_public_scope_unresolved_asset_rejection(self):
        manifest_path = publish_audit.ROOT / "assets" / "release_manifest.json"
        entries = [
            publish_audit.GitEntry("100644", "hash1", "0", "font/jpn0.pgf", "file"),
        ]
        findings = publish_audit.audit_entries(entries, manifest_path=manifest_path, public_scope=True)
        self.assertTrue(any(f.code == "UNRESOLVED_PUBLIC" for f in findings))

    def test_spirv_and_magic_binary_detection(self):
        kind_spirv = publish_audit._magic_kind(b"\x07\x23\x02\x03\x00\x00\x00\x00")
        self.assertEqual(kind_spirv, "SPIR-V shader bytecode")

        kind_elf = publish_audit._magic_kind(b"\x7fELF\x02\x01\x01\x00")
        self.assertEqual(kind_elf, "ELF executable")

        kind_png = publish_audit._magic_kind(b"\x89PNG\r\n\x1a\n\x00\x00")
        self.assertEqual(kind_png, "PNG image")

    def test_renamed_headers_in_the_source_tree(self):
        # src/core/nk_iso.c (SFO and volume descriptor), System V ABI (EI_DATA and e_machine).
        little = b"\x7fELF\x01\x01" + bytes(12)
        big = b"\x7fELF\x01\x02" + bytes(12)
        cases = (
            (b"\0PSF", "PSP PSF"),
            (little + b"\x08\0", "MIPS ELF"),
            (big + b"\0\x08", "MIPS ELF"),
            (little + b"\x3e\0", "ELF executable"),
            (little + b"\x08", "ELF executable"),
            (b"\x7fELF", "ELF executable"),
            (b"\x7fELF\x01\0" + bytes(12) + b"\0\x08", "ELF executable"),
            (bytes(0x8001) + b"CD001", "ISO9660 image"),
            (b"\0PS", None),
            (bytes(0x8001) + b"CD00", None),
            (bytes(0x8000) + b"CD001", None),
        )
        with tempfile.TemporaryDirectory() as tmp:
            repo = Path(tmp)
            entry = publish_audit.GitEntry("100644", "", "0", "note.txt", "file")
            for data, kind in cases:
                with self.subTest(kind=kind, header=data[:20]):
                    (repo / entry.path).write_bytes(data)
                    findings = publish_audit.audit_entries([entry], repo_root=repo, exhaustive=True, is_candidate_root=True)
                    magic = [f.detail for f in findings if f.path == entry.path and f.code == "MAGIC"]
                    self.assertEqual(magic, [kind] if kind else [])
                    if kind is None:
                        self.assertTrue(any(f.path == entry.path and f.code == "MAGIC_UNKNOWN" for f in findings))

    def test_unknown_renamed_binary_fail_closed(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            unknown_bin = repo / "data.unknown"
            unknown_bin.write_bytes(b"\x00\xfe\xdc\xba\x98\x76\x54\x32\x10\xff\xee\xdd")

            entries = [publish_audit.GitEntry("100644", "", "0", "data.unknown", "file")]
            findings = publish_audit.audit_entries(entries, repo_root=repo, exhaustive=True, is_candidate_root=True)
            self.assertTrue(any(f.code == "MAGIC_UNKNOWN" for f in findings))

    def test_manifest_ingestion_malformed_and_duplicate_path(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            malformed_json = repo / "bad_manifest.json"
            malformed_json.write_text("{ invalid json }", encoding="utf-8", newline="\n")

            findings = publish_audit.audit_entries([], manifest_path=malformed_json)
            self.assertTrue(any(f.code == "MANIFEST_ERROR" for f in findings))

            dup_json = repo / "dup_manifest.json"
            dup_data = {
                "components": [
                    {"id": "c1", "source_path": "src/rt/core.c", "license": "MIT"},
                    {"id": "c2", "source_path": "src/rt/core.c", "license": "GPL-2.0-or-later"},
                ]
            }
            dup_json.write_text(json.dumps(dup_data), encoding="utf-8", newline="\n")
            findings_dup = publish_audit.audit_entries([], manifest_path=dup_json)
            self.assertTrue(any(f.code == "MANIFEST_DUPLICATE_PATH" for f in findings_dup))

    def test_manifest_orphan_path_detection(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            orphan_json = repo / "orphan_manifest.json"
            orphan_data = {
                "components": [
                    {"id": "orphan1", "source_path": "non_existent_file.c", "license": "MIT"},
                ]
            }
            orphan_json.write_text(json.dumps(orphan_data), encoding="utf-8", newline="\n")

            entries = [publish_audit.GitEntry("100644", "", "0", "LICENSE", "file")]
            findings = publish_audit.audit_entries(entries, manifest_path=orphan_json, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "MANIFEST_ORPHAN_PATH" for f in findings))

    def test_spdx_required_skips_byte_exact_import_trees(self):
        # Byte-exact FFmpeg n4.4 imports under src/rt/atrac3p/ must not be
        # forced to gain SPDX headers: editing them breaks the recorded
        # upstream blob identity (see PROVENANCE.md). Project-authored wrappers
        # and the rest of src/ still require SPDX.
        self.assertFalse(publish_audit._spdx_required("src/rt/atrac3p/libavcodec/atrac.c"))
        self.assertFalse(publish_audit._spdx_required("src/rt/atrac3p/libavutil/mem.c"))
        self.assertFalse(publish_audit._spdx_required("src/rt/atrac3p/libavcodec/vlc.h"))
        self.assertTrue(publish_audit._spdx_required("src/rt/atrac3p/atrac3p_api.c"))
        self.assertTrue(publish_audit._spdx_required("tests/native/atrac3p_selftest.c"))
        self.assertTrue(publish_audit._spdx_required("src/rt/recomp.c"))
        self.assertTrue(publish_audit._spdx_required("tools/codegen.py"))

    def test_spdx_required_skips_only_the_byte_exact_minimp3_header(self):
        # minimp3 is vendored with a minimal documented LOCAL DELTA (src/rt/minimp3/PROVENANCE.md)
        # and keeps its own CC0 dedication notice instead of an SPDX line. The exemption is that
        # one file: the project's wrapper and anything else added beside the header still need SPDX.
        self.assertFalse(publish_audit._spdx_required("src/rt/minimp3/minimp3.h"))
        self.assertTrue(publish_audit._spdx_required("src/rt/minimp3/minimp3_ex.h"))
        self.assertTrue(publish_audit._spdx_required("src/rt/minimp3/wrapper.c"))
        self.assertTrue(publish_audit._spdx_required("src/rt/mp3_bridge.c"))
        self.assertTrue(publish_audit._spdx_required("src/rt/mp3_bridge.h"))

    def test_spdx_vendored_import_paths_match_provenance_manifests(self):
        # Every path in SPDX_VENDORED_IMPORT_PATHS and every file under SPDX_VENDORED_IMPORT_TREES
        # must match its PROVENANCE.md manifest using the repository's manifest parser:
        # single-file exemptions are imported byte-identical or imported + LOCAL DELTA (with a
        # dated modification note) and have no SPDX identifier in their first eight lines; authored
        # stand-ins under an exempted tree stay in SPDX_VENDORED_IMPORT_HEADER_PATHS.
        import provenance_attest_verify as pav

        root = publish_audit.ROOT
        tracked = run_git(["ls-files"], cwd=root, check=True, capture_output=True, text=True).stdout.splitlines()
        manifests = sorted(
            path for path in tracked
            if PurePath(path).name == pav.VENDOR_MANIFEST_NAME
        )
        rows_by_path: dict[str, tuple[str, str]] = {}
        for manifest in manifests:
            rows = pav._manifest_rows((root / manifest).read_bytes()) or []
            for row in rows:
                resolved = pav._manifest_row_path(manifest, row.get("file", ""))
                if resolved is not None:
                    rows_by_path[resolved] = (manifest, row.get("kind", ""))

        vendored_paths = publish_audit.SPDX_VENDORED_IMPORT_PATHS
        vendored_trees = publish_audit.SPDX_VENDORED_IMPORT_TREES
        header_paths = publish_audit.SPDX_VENDORED_IMPORT_HEADER_PATHS
        self.assertIn("src/rt/minimp3/minimp3.h", vendored_paths)
        self.assertIn("third_party/clay/clay.h", vendored_paths)

        mod_notice = re.compile(r"Modified by Nakagawa Recomp contributors, \d{4}-\d{2}-\d{2}")
        for path in sorted(vendored_paths):
            with self.subTest(path=path):
                full = root / path
                self.assertTrue(full.is_file(), f"exempted path is missing: {path}")
                self.assertIn(path, rows_by_path, f"exempted path has no PROVENANCE.md row: {path}")
                manifest, kind = rows_by_path[path]
                is_byte_identical = pav._is_byte_identical_kind(kind)
                is_local_delta = kind.strip().lower().startswith("imported + local delta")
                self.assertTrue(
                    is_byte_identical or is_local_delta,
                    f"{path} has unexpected manifest kind {kind!r} in {manifest}",
                )
                raw = full.read_bytes()
                self.assertEqual(
                    publish_audit._spdx_identifiers(raw),
                    [],
                    f"{path} already declares an SPDX identifier in its first 8 lines",
                )
                if is_local_delta:
                    self.assertRegex(
                        raw.decode("utf-8", errors="replace"),
                        mod_notice,
                        f"{path} is a LOCAL DELTA without a dated modification notice",
                    )

        authored_in_trees: set[str] = set()
        for tree in vendored_trees:
            for path in tracked:
                if not path.startswith(tree):
                    continue
                with self.subTest(tree=tree, path=path):
                    self.assertIn(path, rows_by_path, f"{path} under {tree} has no PROVENANCE.md row")
                    manifest, kind = rows_by_path[path]
                    lowered = kind.strip().lower()
                    if lowered.startswith("authored"):
                        authored_in_trees.add(path)
                        self.assertIn(
                            path,
                            header_paths,
                            f"authored file {path} under {tree} must be in SPDX_VENDORED_IMPORT_HEADER_PATHS",
                        )
                    else:
                        self.assertTrue(
                            pav._is_byte_identical_kind(kind)
                            or "local delta" in lowered
                            or lowered == "project-authored manifest",
                            f"{path} under {tree} has unexpected manifest kind {kind!r} in {manifest}",
                        )
        self.assertEqual(header_paths, frozenset(authored_in_trees))

    def _spdx_provenance_findings(self, source_path, source_bytes, classification, license_id=None):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            ledger_path = "assets/public_provenance_ledger.json"
            source_file = repo / source_path
            source_file.parent.mkdir(parents=True, exist_ok=True)
            source_file.write_bytes(source_bytes)
            source_record = {
                "path": source_path,
                "classification": classification,
                "evidence": {"license": license_id} if license_id else {"source": "test"},
                "sha256": hashlib.sha256(source_bytes).hexdigest(),
            }
            ledger_record = {
                "path": ledger_path,
                "classification": "reviewed_configuration",
                "evidence": {"source": "test"},
                "sha256": "unused-for-self-record",
            }
            ledger_bytes = json.dumps({"entries": [source_record, ledger_record]}).encode("utf-8")
            ledger_file = repo / ledger_path
            ledger_file.parent.mkdir(parents=True, exist_ok=True)
            ledger_file.write_bytes(ledger_bytes)
            policy_file, _ = hermetic_policy(repo, [source_path, ledger_path])
            policy = publication_policy.load_policy(policy_file)
            entries = [
                publish_audit.GitEntry("100644", "", "0", source_path, "file"),
                publish_audit.GitEntry("100644", "", "0", ledger_path, "file"),
            ]
            return publish_audit._provenance_ledger_findings(
                policy,
                entries,
                {},
                publish_audit.CONTENT_WORKTREE,
                repo,
                None,
                self_consistency=True,
            )

    def test_provenance_audit_requires_project_license_for_project_authored_source(self):
        cases = (
            ("src/project.c", b"/* SPDX-License-Identifier: GPL-2.0-or-later */\nint project;\n"),
            ("src/project.tsx", b"// SPDX-License-Identifier: GPL-2.0-or-later\nint project;\n"),
            ("CMakeLists.txt", b"# SPDX-License-Identifier: GPL-2.0-or-later\nproject(test)\n"),
            ("tests/fixtures/Makefile", b"# SPDX-License-Identifier: GPL-2.0-or-later\ntest:\n\ttrue\n"),
        )
        for source_path, source_bytes in cases:
            with self.subTest(source_path=source_path):
                findings = self._spdx_provenance_findings(
                    source_path,
                    source_bytes,
                    "project_authored_attested",
                )
                self.assertTrue(any(f.code == "SPDX_PROJECT_LICENSE" for f in findings), findings)

    def test_provenance_audit_preserves_inherited_spdx_lineage(self):
        cases = ("src/rt/mpeg.c", "src/ref/interp.cpp")
        for source_path in cases:
            with self.subTest(source_path=source_path):
                valid = b"/* SPDX-License-Identifier: GPL-2.0-or-later */\nint inherited;\n"
                valid_findings = self._spdx_provenance_findings(
                    source_path, valid, "upstream_derived", "GPL-2.0-or-later"
                )
                self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in valid_findings), valid_findings)

                removed = b"int inherited;\n"
                findings = self._spdx_provenance_findings(
                    source_path, removed, "upstream_derived", "GPL-2.0-or-later"
                )
                self.assertTrue(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in findings), findings)

    def test_provenance_audit_preserves_byte_exact_upstream_spdx_lineage(self):
        source_path = "src/rt/atrac3p/libavcodec/avcodec.h"
        valid = b"/* SPDX-License-Identifier: LGPL-2.1-or-later */\nint imported;\n"
        valid_findings = self._spdx_provenance_findings(
            source_path, valid, "upstream_derived", "LGPL-2.1-or-later"
        )
        self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in valid_findings), valid_findings)

        removed = b"int imported;\n"
        findings = self._spdx_provenance_findings(
            source_path, removed, "upstream_derived", "LGPL-2.1-or-later"
        )
        self.assertTrue(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in findings), findings)

    def test_provenance_audit_preserves_clay_header_byte_identity(self):
        upstream_header = b"// VERSION: 0.14\n\n/* upstream header without an SPDX identifier */\n"
        findings = self._spdx_provenance_findings(
            "third_party/clay/clay.h", upstream_header, "upstream_derived", "Zlib"
        )
        self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in findings), findings)

        stb_findings = self._spdx_provenance_findings(
            "third_party/stb/stb_image.h", upstream_header, "upstream_derived", "Unlicense"
        )
        self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in stb_findings), stb_findings)

        # #2207: stb_vorbis.c is byte-identical upstream too; another stb source still needs SPDX.
        vorbis_header = b"// Ogg Vorbis audio decoder - v1.24 - public domain\n"
        vorbis_findings = self._spdx_provenance_findings(
            "third_party/stb/stb_vorbis.c", vorbis_header, "upstream_derived", "MIT OR Unlicense"
        )
        self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in vorbis_findings), vorbis_findings)
        stb_sibling = self._spdx_provenance_findings(
            "third_party/stb/stb_other.c", vorbis_header, "upstream_derived", "MIT OR Unlicense"
        )
        self.assertTrue(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in stb_sibling), stb_sibling)

        sibling_findings = self._spdx_provenance_findings(
            "third_party/clay/other.h", upstream_header, "upstream_derived", "Zlib"
        )
        self.assertTrue(
            any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in sibling_findings),
            sibling_findings,
        )

    def test_provenance_audit_preserves_monocypher_byte_identity(self):
        header = b"// Monocypher version __git__\n//\n" + b"//\n" * 7 + b"// SPDX-License-Identifier: BSD-2-Clause OR CC0-1.0\n"
        findings = self._spdx_provenance_findings(
            "third_party/monocypher/monocypher.c", header, "upstream_derived", "BSD-2-Clause OR CC0-1.0"
        )
        self.assertFalse(any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in findings), findings)

        sibling_findings = self._spdx_provenance_findings(
            "third_party/monocypher/other.c", header, "upstream_derived", "BSD-2-Clause OR CC0-1.0"
        )
        self.assertTrue(
            any(f.code == "SPDX_UPSTREAM_LINEAGE" for f in sibling_findings),
            sibling_findings,
        )

    def _lineage_provenance_findings(
        self,
        source_path: str,
        source_bytes: bytes,
        classification: str,
        exceptions: dict | None = None,
        license_id: str | None = "GPL-3.0-or-later",
    ):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            ledger_path = "assets/public_provenance_ledger.json"
            source_file = repo / source_path
            source_file.parent.mkdir(parents=True, exist_ok=True)
            source_file.write_bytes(source_bytes)
            source_record = {
                "path": source_path,
                "classification": classification,
                "evidence": {"license": license_id} if license_id else {"source": "test"},
                "sha256": hashlib.sha256(source_bytes).hexdigest(),
            }
            ledger_record = {
                "path": ledger_path,
                "classification": "reviewed_configuration",
                "evidence": {"source": "test"},
                "sha256": "unused-for-self-record",
            }
            ledger_bytes = json.dumps({"entries": [source_record, ledger_record]}).encode("utf-8")
            ledger_file = repo / ledger_path
            ledger_file.parent.mkdir(parents=True, exist_ok=True)
            ledger_file.write_bytes(ledger_bytes)
            policy_file, _ = hermetic_policy(repo, [source_path, ledger_path])
            policy = publication_policy.load_policy(policy_file)
            entries = [
                publish_audit.GitEntry("100644", "", "0", source_path, "file"),
                publish_audit.GitEntry("100644", "", "0", ledger_path, "file"),
            ]
            return publish_audit._provenance_ledger_findings(
                policy,
                entries,
                {},
                publish_audit.CONTENT_WORKTREE,
                repo,
                None,
                self_consistency=True,
                lineage_exceptions=exceptions,
            )

    def test_lineage_contradiction_detected_for_synthetic_derived_header(self):
        cases = (
            (
                "src/synthetic.c",
                b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n// Derived from PPSSPP (GPL-2.0-or-later)\nint x;\n",
                "project_authored_attested",
                "GPL-3.0-or-later",
            ),
            (
                "src/synthetic_port.c",
                b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n// Ported from JPCSP\nint x;\n",
                "project_authored_attested",
                "GPL-3.0-or-later",
            ),
            (
                "tools/synthetic_tool.py",
                b"# SPDX-License-Identifier: GPL-3.0-or-later\n# Based on sal063/PSP-recompilation-project\nx = 1\n",
                "project_authored_attested",
                "GPL-3.0-or-later",
            ),
            (
                "src/rt/synthetic_indep.c",
                b"/* SPDX-License-Identifier: GPL-2.0-or-later */\n// Clean-room implementation\nint x;\n",
                "upstream_derived",
                "GPL-2.0-or-later",
            ),
            (
                "src/rt/synthetic_indep2.c",
                b"/* SPDX-License-Identifier: GPL-2.0-or-later */\n// Independently authored implementation\nint x;\n",
                "upstream_derived",
                "GPL-2.0-or-later",
            ),
        )
        for source_path, source_bytes, classification, license_id in cases:
            with self.subTest(source_path=source_path):
                findings = self._lineage_provenance_findings(
                    source_path,
                    source_bytes,
                    classification,
                    exceptions={},
                    license_id=license_id,
                )
                self.assertTrue(
                    any(f.code == "LINEAGE_CONTRADICTION" for f in findings),
                    f"Expected LINEAGE_CONTRADICTION for {source_path}, got: {findings}",
                )

    def test_lineage_contradiction_excepted_passes(self):
        source_path = "src/synthetic.c"
        source_bytes = (
            b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
            b"// Derived from PPSSPP (GPL-2.0-or-later)\nint x;\n"
        )
        exceptions = {
            source_path: {
                "issue": "#342",
                "reason": "synthetic test exception for tracking issue #342",
            }
        }
        findings = self._lineage_provenance_findings(
            source_path,
            source_bytes,
            "project_authored_attested",
            exceptions=exceptions,
        )
        self.assertFalse(
            any(f.code in ("LINEAGE_CONTRADICTION", "LINEAGE_CONTRADICTION_STALE") for f in findings),
            findings,
        )

    def test_lineage_contradiction_stale_exception_fails(self):
        source_path = "src/synthetic_clean.c"
        source_bytes = (
            b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
            b"// Project-authored clean implementation.\nint x;\n"
        )
        exceptions = {
            source_path: {
                "issue": "#342",
                "reason": "stale exception that should fail because header has no contradiction",
            }
        }
        findings = self._lineage_provenance_findings(
            source_path,
            source_bytes,
            "project_authored_attested",
            exceptions=exceptions,
        )
        self.assertTrue(
            any(f.code == "LINEAGE_CONTRADICTION_STALE" for f in findings),
            f"Expected LINEAGE_CONTRADICTION_STALE for {source_path}, got: {findings}",
        )

    def test_lineage_exception_invalid_missing_fields(self):
        source_path = "src/synthetic.c"
        source_bytes = (
            b"/* SPDX-License-Identifier: GPL-3.0-or-later */\n"
            b"// Derived from PPSSPP (GPL-2.0-or-later)\nint x;\n"
        )
        exceptions = {
            source_path: {
                "issue": "",
                "reason": "",
            }
        }
        findings = self._lineage_provenance_findings(
            source_path,
            source_bytes,
            "project_authored_attested",
            exceptions=exceptions,
        )
        self.assertTrue(
            any(f.code == "LINEAGE_EXCEPTION_INVALID" for f in findings),
            f"Expected LINEAGE_EXCEPTION_INVALID, got: {findings}",
        )

    def test_checked_in_lineage_exceptions_structure_and_active_entries(self):
        self.assertIn("src/rt/evf.h", publish_audit.LINEAGE_CONTRADICTION_EXCEPTIONS)
        self.assertIn("tools/gen_nidnames.py", publish_audit.LINEAGE_CONTRADICTION_EXCEPTIONS)
        self.assertNotIn("tools/test_funcdiff_cmp.py", publish_audit.LINEAGE_CONTRADICTION_EXCEPTIONS)
        self.assertNotIn("tools/test_nidseq.py", publish_audit.LINEAGE_CONTRADICTION_EXCEPTIONS)

        for path, info in publish_audit.LINEAGE_CONTRADICTION_EXCEPTIONS.items():
            with self.subTest(path=path):
                self.assertIsInstance(info, dict)
                self.assertIn("issue", info)
                self.assertIn("reason", info)
                self.assertTrue(str(info["issue"]).endswith("342"))
                self.assertTrue(len(str(info["reason"])) > 0)

    def test_retired_lineage_exceptions_have_clean_headers(self):
        root = Path(__file__).resolve().parents[1]
        for retired_path in ("tools/test_funcdiff_cmp.py", "tools/test_nidseq.py"):
            with self.subTest(path=retired_path):
                content = (root / retired_path).read_bytes()
                findings = publish_audit._spdx_provenance_findings(
                    retired_path,
                    {"classification": "project_authored_attested"},
                    content,
                )
                self.assertEqual(findings, [], f"SPDX findings for {retired_path}: {findings}")
                contra_findings, was_contradiction = publish_audit._lineage_contradiction_findings(
                    retired_path,
                    {"classification": "project_authored_attested"},
                    content,
                    exceptions={},
                )
                self.assertFalse(was_contradiction, f"Unexpected contradiction for {retired_path}")
                self.assertEqual(contra_findings, [], f"Contradiction findings for {retired_path}: {contra_findings}")

    def test_deterministic_report_output_and_aggregate_sha(self):
        entries = [
            publish_audit.GitEntry("100644", "abc1234", "0", "LICENSE", "file"),
            publish_audit.GitEntry("100644", "def5678", "0", "README.md", "file"),
        ]
        findings = publish_audit.audit_entries(entries)
        report1 = publish_audit.generate_manifest_report(entries, findings)
        report2 = publish_audit.generate_manifest_report(entries, findings)

        self.assertEqual(
            report1["meta"]["aggregate_manifest_sha256"],
            report2["meta"]["aggregate_manifest_sha256"],
        )
        self.assertGreater(len(report1["meta"]["aggregate_manifest_sha256"]), 0)

    def test_publish_audit_and_test_suite_do_not_self_trigger(self):
        repo_root = publish_audit.ROOT
        entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo_root)
        pub_entries = [e for e in entries if e.path in ("tools/publish_audit.py", "tools/test_publish_audit.py")]
        self.assertEqual(len(pub_entries), 2)
        findings = publish_audit.audit_entries(pub_entries, repo_root=repo_root)
        self.assertEqual(findings, [], f"publish_audit self-triggered findings on its own source: {findings}")

    def test_synthetic_scanner_copy_with_injected_path_fails(self):
        repo_root = publish_audit.ROOT
        pub_code = (repo_root / "tools" / "publish_audit.py").read_text(encoding="utf-8")
        slash = chr(92)
        injected_code = pub_code + "\n# Injected private path literal\nBAD_PATH = 'C:" + slash + "Us" + "ers" + slash + "alice" + slash + "secret'\n"

        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            tmp_dir = Path(tmp_dir_raw).resolve()
            fake_scanner = tmp_dir / "publish_audit_copy.py"
            fake_scanner.write_text(injected_code, encoding="utf-8", newline="\n")

            entries = [publish_audit.GitEntry("100644", "", "0", "publish_audit_copy.py", "file")]
            findings = publish_audit.audit_entries(entries, repo_root=tmp_dir, is_candidate_root=True)
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings))

    def test_candidate_scan_skips_vcs_metadata_dirs(self):
        # A materialized candidate may itself be a fresh Git repository (e.g.
        # build_public_export.py git-inits the export); its .git internals are
        # scaffolding and must not surface as unknown binaries.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "src").mkdir(parents=True)
            (repo / "src" / "core.c").write_text("# SPDX-License-Identifier: GPL-2.0-or-later\nint x;\n", encoding="utf-8", newline="\n")
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            run_git(["add", "."], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-m", "init"], cwd=repo, check=True, capture_output=True)

            entries = publish_audit._get_filesystem_entries(repo)
            paths = [e.path for e in entries]
            self.assertFalse(any(p.startswith(".git/") or p == ".git" for p in paths))
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertFalse(any(f.code == "MAGIC_UNKNOWN" for f in findings))

    @staticmethod
    def _short_name(path: Path) -> str | None:
        """The directory's real 8.3 alias, or None when the volume made none.

        GetShortPathNameW is the authority: it returns the aliased path when one
        exists and the input unchanged when the volume has 8.3 creation
        disabled. Parsing `dir /x` was tried and is wrong -- the `/b` bare
        format omits the short-name column entirely, so every lookup silently
        reported None and the alias case was never exercised.
        """
        if sys.platform != "win32":
            return None
        import ctypes

        get_short = ctypes.windll.kernel32.GetShortPathNameW
        get_short.argtypes = [ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_uint]
        get_short.restype = ctypes.c_uint
        buffer = ctypes.create_unicode_buffer(1024)
        written = get_short(str(path), buffer, len(buffer))
        if written == 0 or written >= len(buffer):
            return None
        alias = PurePath(buffer.value).name
        return alias or None

    def _make_junction(self, link: Path, target: Path) -> bool:
        """Create an NTFS junction; junctions need no elevation on Windows."""
        created = subprocess.run(
            ["cmd.exe", "/d", "/c", "mklink", "/J", str(link), str(target)],
            capture_output=True,
            text=True,
            check=False,
        )
        return created.returncode == 0

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_candidate_scan_prunes_ntfs_junctions(self):
        # A junction is not reported by Path.is_symlink(), so a candidate scan
        # that only prunes symlinks descends through the junction and hashes
        # file content that lives outside the candidate root. Containment is a
        # property of where content physically is, not of what Git recorded.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            repo = temp_root / "repo"
            outside = temp_root / "outside"
            repo.mkdir()
            outside.mkdir()
            (repo / "inside.txt").write_text("inside", encoding="utf-8")
            (outside / "sentinel.txt").write_text("outside", encoding="utf-8")

            junction = repo / "linked"
            if not self._make_junction(junction, outside):
                self.skipTest("cannot create NTFS junction")

            self.assertFalse(junction.is_symlink())
            self.assertTrue(os.path.isjunction(junction))
            self.assertEqual(publish_audit._filesystem_link_on_path(junction), junction)

            entries = publish_audit._get_filesystem_entries(repo)
            paths = [entry.path for entry in entries]
            self.assertIn("inside.txt", paths)
            self.assertIn("linked", paths)
            self.assertNotIn("linked/sentinel.txt", paths, f"scan crossed junction: {paths}")

            run_git(["init"], cwd=repo, capture_output=True, check=True)
            git_entries = publish_audit._get_git_entries(
                tracked_only=False,
                repo_root=repo,
                content_source=publish_audit.CONTENT_WORKTREE,
            )
            git_paths = [entry.path for entry in git_entries]
            self.assertIn("inside.txt", git_paths)
            self.assertIn("linked", git_paths)
            self.assertNotIn("linked/sentinel.txt", git_paths, f"git scan crossed junction: {git_paths}")

            root_junction = temp_root / "root-linked"
            if self._make_junction(root_junction, repo):
                with self.assertRaisesRegex(RuntimeError, "candidate root must not be a filesystem link"):
                    publish_audit._get_filesystem_entries(root_junction)

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_tracked_file_below_junction_is_flagged_not_read(self):
        # Git for Windows happily tracks a regular file below a junction. The
        # entry therefore stays enumerated (Git owns that truth), but the audit
        # must never read its bytes through the junction: the working-tree blob
        # is the link target, which flags the entry instead of smuggling
        # out-of-root content into the candidate blob set.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            repo = temp_root / "repo"
            outside = temp_root / "outside"
            repo.mkdir()
            outside.mkdir()
            (repo / "inside.txt").write_text("inside", encoding="utf-8")
            (outside / "sentinel.txt").write_text("outside", encoding="utf-8")

            junction = repo / "linked"
            if not self._make_junction(junction, outside):
                self.skipTest("cannot create NTFS junction")

            run_git(["init"], cwd=repo, capture_output=True, check=True)
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)

            entries = publish_audit._get_git_entries(
                tracked_only=True,
                repo_root=repo,
                content_source=publish_audit.CONTENT_WORKTREE,
            )
            by_path = {entry.path: entry for entry in entries}
            self.assertIn("linked/sentinel.txt", by_path)
            smuggled = by_path["linked/sentinel.txt"]
            self.assertEqual(smuggled.working_mode, "120000", "tracked junction descendant must be flagged as a link")

            # A worktree audit must not follow the junction off the volume: the
            # bytes out there are not tracked content. It must also not fall
            # back to the junction's own target, which is an absolute host path
            # Git never stores -- returning that recorded its length and
            # SHA-256 as the entry's audited bytes. The refusal is generic.
            content, worktree_error = publish_audit.read_worktree_blobs(
                [smuggled], repo_root=repo)["linked/sentinel.txt"]
            self.assertNotEqual(content, b"outside",
                                "audit read out-of-root bytes through a junction")
            self.assertIsNone(content, "a junction target must not become audited bytes")
            self.assertIsNotNone(worktree_error)
            self.assertNotIn(str(outside), worktree_error)

            # An index audit is the opposite case, and refusing to read here
            # would be the more dangerous behaviour. `git add -A` walked the
            # junction and hashed the out-of-root file *into the index*, so
            # those bytes are staged for publication. The audit must therefore
            # read exactly the indexed blob, so every content scanner inspects
            # what would actually be published, and flag the junction
            # separately -- rather than substitute a refusal and leave the
            # staged bytes unscanned.
            staged = run_git(
                ["cat-file", "-p", ":linked/sentinel.txt"],
                cwd=repo, capture_output=True, check=True,
            ).stdout
            self.assertEqual(staged, b"outside", "precondition: git staged the smuggled bytes")

            index_blob, index_err = publish_audit.read_indexed_blob(smuggled, repo_root=repo)
            self.assertIsNone(index_err)
            self.assertEqual(index_blob, staged, "index mode must read the indexed blob")
            batch_blobs = publish_audit.read_indexed_blobs_batch([smuggled], repo_root=repo)
            self.assertEqual(batch_blobs["linked/sentinel.txt"][0], staged,
                             "batch index mode must read the indexed blob")

            index_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo,
                content_source=publish_audit.CONTENT_INDEX,
            )
            findings = publish_audit.audit_entries(index_entries, repo_root=repo)
            smuggled_findings = {f.code for f in findings if f.path == "linked/sentinel.txt"}
            self.assertIn("WORKTREE_LINK", smuggled_findings,
                          "the junction descendant must be reported, not silently read")
            # Proof the scanners actually saw the staged bytes: this finding can
            # only come from inspecting the newline-less content itself.
            self.assertIn("TEXT_FINAL_NEWLINE", smuggled_findings)
            for finding in findings:
                self.assertNotIn(str(outside), finding.detail,
                                 "no finding may render the junction's host target")

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_junction_target_is_never_rendered_or_returned_as_content(self):
        """A junction's absolute host target must not reach bytes or findings.

        A candidate containing a junction into a private directory would
        otherwise print that local path into audit and CI logs: the target was
        returned as the entry's bytes and interpolated into the SYMLINK_ESCAPE
        detail, which both non-JSON CLIs render verbatim.
        """
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            candidate = temp_root / "candidate"
            private = temp_root / "private-inputs"
            candidate.mkdir()
            private.mkdir()
            (private / "secret.txt").write_text("secret", encoding="utf-8")

            junction = candidate / "linked"
            if not self._make_junction(junction, private):
                self.skipTest("cannot create NTFS junction")

            entry = publish_audit.GitEntry("120000", "", "0", "linked", "symlink")
            content, error = publish_audit.read_candidate_file(entry, candidate)
            self.assertIsNone(content, "a junction target must not become entry content")
            self.assertIsNotNone(error)
            self.assertNotIn(str(private), error)
            self.assertNotIn("private-inputs", error)

            # The worktree reader is a separate path to the same leak: it takes
            # the ancestor junction's readlink() and records that host path's
            # length and SHA-256 as the entry's audited bytes. Redacting only
            # the candidate reader left this one open.
            descendant = publish_audit.GitEntry(
                "100644", "", "0", "linked/secret.txt", "file", working_mode="120000")
            blobs = publish_audit.read_worktree_blobs([descendant], repo_root=candidate)
            worktree_content, worktree_error = blobs["linked/secret.txt"]
            self.assertIsNone(worktree_content,
                              "a junction target must not become worktree content")
            self.assertIsNotNone(worktree_error)
            self.assertNotIn(str(private), worktree_error)
            self.assertNotIn("private-inputs", worktree_error)

            findings = publish_audit.audit_entries(
                [entry], repo_root=candidate, is_candidate_root=True
            )
            self.assertTrue(findings, "the junction must still produce findings")
            for finding in findings:
                self.assertNotIn(str(private), finding.detail)
                self.assertNotIn("private-inputs", finding.detail)

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_escaping_symlink_stays_readable_and_its_target_is_not_rendered(self):
        """The contrast to the junction case: a real symlink's target text is its Git blob.

        It stays readable and analysed, and the SYMLINK_ESCAPE finding still does not
        render the host target. Without symlink privilege this is a SKIP, not a pass.
        """
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            candidate = temp_root / "candidate"
            private = temp_root / "private-inputs"
            candidate.mkdir()
            private.mkdir()
            (private / "secret.txt").write_text("secret", encoding="utf-8")
            link = candidate / "plain.txt"
            try:
                link.symlink_to(private / "secret.txt")
            except (OSError, NotImplementedError):
                self.skipTest("Symlinks not supported on this platform/privilege level")
            plain = publish_audit.GitEntry("120000", "", "0", "plain.txt", "symlink")
            text, text_error = publish_audit.read_candidate_file(plain, candidate)
            self.assertIsNone(text_error)
            self.assertIsNotNone(text)
            escapes = publish_audit.audit_entries(
                [plain], repo_root=candidate, is_candidate_root=True
            )
            self.assertTrue(any(f.code == "SYMLINK_ESCAPE" for f in escapes),
                            "an escaping symlink must still be reported")
            for finding in escapes:
                self.assertNotIn(str(private), finding.detail,
                                 "the escape finding must not render the host target")

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_8_3_alias_junction_is_flagged_and_refused(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            repo = temp_root / "repo"
            outside = temp_root / "outside"
            repo.mkdir()
            outside.mkdir()
            (outside / "secret.txt").write_text("secret", encoding="utf-8")

            junction = repo / "long_junction_dir"
            if not self._make_junction(junction, outside):
                self.skipTest("cannot create NTFS junction")

            self.assertIsNotNone(publish_audit._filesystem_link_on_path(junction / "secret.txt", repo))
            self.assertFalse(publish_audit._is_contained_in_root(junction / "secret.txt", repo))

            # 8.3 alias creation is a per-volume setting and is commonly
            # disabled. Assuming the alias is "LONG_J~1" tests a path that does
            # not exist, which realpath then leaves lexically inside the root --
            # so the assertion failed on exactly the volumes that have no alias
            # capable of escaping. Ask the filesystem for the real short name
            # and skip the alias case when the volume created none.
            short_name = self._short_name(junction)
            if short_name is None or short_name.casefold() == junction.name.casefold():
                self.skipTest("volume did not create an 8.3 alias for the junction")
            short_alias = repo / short_name
            self.assertTrue(short_alias.exists(), f"expected alias {short_name} to exist")
            self.assertFalse(publish_audit._is_contained_in_root(short_alias / "secret.txt", repo))

    @unittest.skipUnless(
        os.name == "nt" and hasattr(os.path, "isjunction"),
        "NTFS junction regression requires Windows junction support",
    )
    def test_ancestor_junction_containment(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            temp_root = Path(tmp_dir_raw).resolve()
            real_repo = temp_root / "real_repo"
            real_repo.mkdir()
            (real_repo / "inside.txt").write_text("inside", encoding="utf-8")
            outside = temp_root / "outside"
            outside.mkdir()
            (outside / "secret.txt").write_text("outside", encoding="utf-8")

            ancestor_junc = temp_root / "ancestor_junc"
            if not self._make_junction(ancestor_junc, real_repo):
                self.skipTest("cannot create NTFS junction")

            out_junc = real_repo / "out_junc"
            if not self._make_junction(out_junc, outside):
                self.skipTest("cannot create NTFS junction")

            self.assertTrue(publish_audit._is_contained_in_root(ancestor_junc / "inside.txt", ancestor_junc))
            self.assertFalse(publish_audit._is_contained_in_root(ancestor_junc / "out_junc" / "secret.txt", ancestor_junc))

    def test_link_boundary_rejects_lexical_escape(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            root = Path(tmp_dir_raw).resolve()
            with self.assertRaisesRegex(RuntimeError, "audit path escapes root"):
                publish_audit._filesystem_link_on_path(root.parent / "outside.txt", root)

    def test_candidate_scan_skips_gitignored_untracked_scaffolding(self):
        # Contributor tooling leaves gitignored scaffolding in a materialized
        # candidate (e.g. .ruff_cache/ after running pre-commit). The candidate
        # walk must honor the tree's own .gitignore for untracked files instead
        # of reporting their binary internals as unknown.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "src").mkdir(parents=True)
            (repo / "src" / "core.c").write_text("# SPDX-License-Identifier: GPL-2.0-or-later\nint x;\n", encoding="utf-8", newline="\n")
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")
            (repo / ".gitignore").write_text(".ruff_cache/\n", encoding="utf-8", newline="\n")
            (repo / ".ruff_cache").mkdir()
            (repo / ".ruff_cache" / "bin.dat").write_bytes(b"\x00\x01\x02\x03binary-cache-data")
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            run_git(["add", "."], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-m", "init"], cwd=repo, check=True, capture_output=True)
            # .ruff_cache is untracked; a fresh run of the scan must prune it.
            self.assertNotIn(".gitignore", run_git(["status", "--porcelain"], cwd=repo, capture_output=True, text=True).stdout)

            entries = publish_audit._get_filesystem_entries(repo)
            paths = [e.path for e in entries]
            self.assertIn("src/core.c", paths)
            self.assertFalse(any(p.startswith(".ruff_cache/") for p in paths), f"gitignored cache leaked: {paths}")
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertFalse(any(f.code == "MAGIC_UNKNOWN" for f in findings))

    def test_candidate_scan_keeps_gitignored_tracked_files(self):
        # A tracked file that happens to match a .gitignore pattern must never
        # be pruned from the candidate walk.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")
            (repo / ".gitignore").write_text("*.tmp\n", encoding="utf-8", newline="\n")
            (repo / "note.tmp").write_text("tracked despite pattern", encoding="utf-8", newline="\n")
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            # git add . would skip note.tmp (matches *.tmp); a force-add is how
            # a tracked file that matches an ignore pattern legitimately exists.
            run_git(["add", "."], cwd=repo, check=True, capture_output=True)
            run_git(["add", "-f", "note.tmp"], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-m", "init"], cwd=repo, check=True, capture_output=True)

            entries = publish_audit._get_filesystem_entries(repo)
            paths = [e.path for e in entries]
            self.assertIn("note.tmp", paths)

    def test_candidate_scan_audits_exported_files_its_own_gitignore_matches(self):
        # Failing-before (audit 2026-11-17 F-562551e6): build_public_export stages with `git add .`,
        # so an exported file the candidate's own .gitignore matches stays untracked there, and the
        # walk pruned it: the candidate audit never saw a PBP the export still published.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            for name in ("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"):
                (repo / name).write_text(name, encoding="utf-8", newline="\n")
            (repo / ".gitignore").write_text("/EBOOT.PBP\n.ruff_cache/\n", encoding="utf-8", newline="\n")
            (repo / "EBOOT.PBP").write_bytes(b"\x00PBP\x00\x00\x01\x00" + b"\x00" * 32)
            (repo / ".ruff_cache").mkdir()
            (repo / ".ruff_cache" / "bin.dat").write_bytes(b"\x00\x01\x02\x03binary-cache-data")
            run_git(["init"], cwd=repo, check=True, capture_output=True)
            run_git(["add", "."], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-m", "init"], cwd=repo, check=True, capture_output=True)

            entries = publish_audit._get_filesystem_entries(repo)
            paths = [e.path for e in entries]
            self.assertIn("EBOOT.PBP", paths)
            self.assertFalse(any(p.startswith(".ruff_cache/") for p in paths), paths)
            findings = publish_audit.audit_entries(entries, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "MAGIC" and f.path == "EBOOT.PBP" for f in findings), findings)

    def test_manifest_orphan_skips_public_scope_excluded_components(self):
        # A manifest component declared public_scope_included: False is
        # legitimately absent from a public-scope candidate; absence must not
        # be reported as an orphan. Outside public-scope auditing it still is.
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")
            manifest = repo / "m.json"
            manifest.write_text(
                json.dumps(
                    {
                        "components": [
                            {
                                "id": "font",
                                "source_path": "font/jpn0.pgf",
                                "type": "asset",
                                "presence": "tracked_file",
                                "public_scope_included": False,
                            }
                        ]
                    }
                ),
                encoding="utf-8",
                newline="\n",
            )
            entries = [publish_audit.GitEntry("100644", "", "0", "LICENSE", "file")]
            # The manifest component is declared public_scope_included: False but the
            # policy here does NOT exclude it, so its absence is still an orphan
            # outside public-scope auditing. (A policy-excluded path is exempt in
            # every mode -- that case is covered by
            # test_manifest_orphan_skips_policy_excluded_components below.)
            policy_path, export_path = hermetic_policy(repo, ["LICENSE"])
            findings_public = publish_audit.audit_entries(
                entries, manifest_path=manifest, public_scope=True, repo_root=repo, is_candidate_root=True,
                policy_path=policy_path, export_path=export_path,
            )
            self.assertFalse(any(f.code == "MANIFEST_ORPHAN_PATH" for f in findings_public))
            findings_private = publish_audit.audit_entries(
                entries, manifest_path=manifest, public_scope=False, repo_root=repo, is_candidate_root=True,
                policy_path=policy_path, export_path=export_path,
            )
            self.assertTrue(any(f.code == "MANIFEST_ORPHAN_PATH" for f in findings_private))

            # A path the canonical policy excludes is expected to be absent in every
            # mode; its absence is compliance, not an orphan.
            excl_policy, excl_export = hermetic_policy(
                repo, ["LICENSE"], exclude_paths=["font/jpn0.pgf"]
            )
            findings_excluded = publish_audit.audit_entries(
                entries, manifest_path=manifest, public_scope=False, repo_root=repo, is_candidate_root=True,
                policy_path=excl_policy, export_path=excl_export,
            )
            self.assertFalse(any(f.code == "MANIFEST_ORPHAN_PATH" for f in findings_excluded))

    def test_hermetic_git_index_vs_working_tree_contract(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            run_git(["init"], cwd=repo, check=True, capture_output=True)

            slash = chr(92)
            safe_content = "# SPDX-License-Identifier: GPL-2.0-or-later\n# Safe tracked file\n"
            unsafe_content = "# SPDX-License-Identifier: GPL-2.0-or-later\nSECRET_DIR = 'C:" + slash + "Us" + "ers" + slash + "alice" + slash + "data'\n"

            target_file = repo / "src" / "core.py"
            (repo / "src").mkdir(parents=True)
            (repo / "LICENSE").write_text("LICENSE", encoding="utf-8", newline="\n")
            (repo / "NOTICE.md").write_text("NOTICE", encoding="utf-8", newline="\n")
            (repo / "README.md").write_text("README", encoding="utf-8", newline="\n")
            (repo / "AGENTS.md").write_text("AGENTS", encoding="utf-8", newline="\n")
            # An index audit checks the required files in the staged tree, not on disk; only the
            # source under test is audited below.
            run_git(["add", "LICENSE", "NOTICE.md", "README.md", "AGENTS.md"], cwd=repo, check=True)

            def core_entries() -> list[publish_audit.GitEntry]:
                entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)
                return [entry for entry in entries if entry.path == "src/core.py"]

            # --- Case 1: Index is SAFE, Working tree on disk is UNSAFE (unstaged edit) ---
            target_file.write_text(safe_content, encoding="utf-8", newline="\n")
            run_git(["add", "src/core.py"], cwd=repo, check=True)
            safe_sha = run_git(["ls-files", "-s", "src/core.py"], cwd=repo, capture_output=True, text=True, check=True).stdout.split()[1]

            # Modify working tree to be UNSAFE without staging
            target_file.write_text(unsafe_content, encoding="utf-8", newline="\n")

            entries_git = core_entries()
            self.assertEqual(len(entries_git), 1)
            self.assertEqual(entries_git[0].sha, safe_sha)

            policy_path, export_path = hermetic_policy(repo, ["src/core.py"])
            findings_index = publish_audit.audit_entries(
                entries_git, repo_root=repo, policy_path=policy_path, export_path=export_path
            )
            self.assertEqual(findings_index, [], "Index audit must pass when indexed blob is safe, ignoring unstaged unsafe working tree edits")

            # --- Case 2: Index is UNSAFE, Working tree on disk is SAFE ---
            target_file.write_text(unsafe_content, encoding="utf-8", newline="\n")
            run_git(["add", "src/core.py"], cwd=repo, check=True)
            unsafe_sha = run_git(["ls-files", "-s", "src/core.py"], cwd=repo, capture_output=True, text=True, check=True).stdout.split()[1]

            # Revert working tree on disk to be SAFE (unstaged)
            target_file.write_text(safe_content, encoding="utf-8", newline="\n")

            entries_unsafe_index = core_entries()
            self.assertEqual(entries_unsafe_index[0].sha, unsafe_sha)

            findings_unsafe_index = publish_audit.audit_entries(entries_unsafe_index, repo_root=repo)
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_unsafe_index), "Index audit must fail when indexed blob is unsafe, even if working tree file was edited back to safe")

            # --- Case 3: Staged UNSAFE vs Unstaged SAFE ---
            # Verified above: staged object is unsafe_sha, working tree is safe, audit_entries catches unsafe_sha.

            # --- Case 4: Index-only / deleted working-tree file ---
            target_file.unlink()
            entries_deleted_disk = core_entries()
            self.assertEqual(entries_deleted_disk[0].sha, unsafe_sha)
            findings_deleted_disk = publish_audit.audit_entries(entries_deleted_disk, repo_root=repo)
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_deleted_disk), "Index audit reads deleted file blob cleanly via git cat-file")

            # --- Case 5: Materialized Candidate-Root Disk Semantics ---
            target_file.write_text(unsafe_content, encoding="utf-8", newline="\n")
            entries_candidate = publish_audit._get_filesystem_entries(repo)
            findings_candidate = publish_audit.audit_entries(entries_candidate, repo_root=repo, is_candidate_root=True)
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_candidate), "Candidate-root mode audits disk content directly")


# A tracked file whose *working-tree* bytes carry a publication finding while its staged
# blob stays clean. This is the exact shape that let `tools/nk_manager.ps1 -Action Verify`
# report every gate PASS while the publication audit read different bytes: the audit
# enumerated paths from the Git index and then read each path's staged blob, so an
# unstaged edit was invisible to it.
SAFE_SOURCE = "# SPDX-License-Identifier: GPL-2.0-or-later\n# Safe tracked file\n"
UNSAFE_SOURCE = (
    "# SPDX-License-Identifier: GPL-2.0-or-later\n"
    "SECRET_DIR = 'C:" + chr(92) + "Us" + "ers" + chr(92) + "alice" + chr(92) + "data'\n"
)


def _make_publication_fixture_repo(repo: Path) -> Path:
    """Build a minimal hermetic repo that a clean publication audit passes."""
    run_git(["init"], cwd=repo, check=True, capture_output=True)

    for name, body in (
        ("LICENSE", "LICENSE"),
        ("NOTICE.md", "NOTICE"),
        ("README.md", "README"),
        ("AGENTS.md", "AGENTS"),
    ):
        # Final newline and explicit LF: the fixture claims to be a tree a clean
        # audit passes, and the text-hygiene check is part of "clean".
        (repo / name).write_text(body + "\n", encoding="utf-8", newline="\n")

    # main() defaults --manifest to <root>/assets/release_manifest.json and reports a
    # MANIFEST_ERROR when it is absent, so the fixture needs an empty but valid one.
    (repo / "assets").mkdir()
    (repo / "assets" / "release_manifest.json").write_text('{"components": []}\n', encoding="utf-8", newline="\n")

    target = repo / "src" / "core.py"
    (repo / "src").mkdir()
    target.write_text(SAFE_SOURCE, encoding="utf-8", newline="\n")

    # The gate fails closed without a canonical policy, and rejects any path the
    # policy does not classify, so a fixture that is meant to pass has to declare
    # its own policy and a matching generated export -- exactly as the real
    # repository does.
    import publication_policy

    tracked = ["LICENSE", "NOTICE.md", "README.md", "AGENTS.md",
               "assets/release_manifest.json", "src/core.py",
               "assets/public_source_profile.json", "PUBLIC_EXPORT.json"]
    document = {
        "name": "hermetic-test-profile",
        "profile_version": "2.0.0",
        "min_tool_version": "0.4.0",
        "build_mode": "PUBLIC_SAFE=1",
        "default_disposition": "REJECT",
        "exclude_prefixes": [],
        "exclude_globs": [],
        "exclude_paths": [],
        "include_paths": sorted(tracked),
    }
    (repo / "assets" / "public_source_profile.json").write_text(
        json.dumps(document) + "\n", encoding="utf-8", newline="\n")
    (repo / "PUBLIC_EXPORT.json").write_text(
        json.dumps({"profile": document["name"],
                    "policy_sha256": publication_policy.canonical_digest(document)}) + "\n",
        encoding="utf-8",
        newline="\n",
    )

    run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
    return target


def _verify_suite_audit_invocations() -> list[list[str]]:
    """Extract the publish_audit argument lists that -Action Verify actually runs.

    Parsed out of tools/nk_manager.ps1 rather than restated here, so that dropping or
    weakening a content source in the manager fails this test instead of leaving the
    regression asserting a command line the canonical gate no longer uses.
    """
    manager = (publish_audit.ROOT / "tools" / "nk_manager.ps1").read_text(encoding="utf-8")
    start = manager.index("function Invoke-VerifySuite")
    rest = manager.find("\n    function ", start)
    body = manager[start : rest if rest != -1 else len(manager)]

    invocations = []
    for raw_args in re.findall(r"python\s+tools/publish_audit\.py([^\r\n|]*)", body):
        invocations.append(raw_args.split())
    return invocations


class TestVerifyWorktreeTruth(unittest.TestCase):
    def test_committed_tree_source_reads_materialized_commit_bytes(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            _make_publication_fixture_repo(repo)
            run_git(["commit", "-qm", "fixture"], cwd=repo, check=True)

            materialized, tree = publish_audit._materialize_committed_tree("HEAD", repo)
            try:
                entries = publish_audit._get_filesystem_entries(materialized)
                findings = publish_audit.audit_entries(
                    entries,
                    manifest_path=materialized / "assets" / "release_manifest.json",
                    repo_root=materialized,
                    content_source=publish_audit.CONTENT_COMMITTED,
                    policy_path=materialized / "assets" / "public_source_profile.json",
                    export_path=materialized / "PUBLIC_EXPORT.json",
                    expected_tree_sha=tree,
                    committed_tree_ref="HEAD",
                    tree_repo_root=repo,
                )
                self.assertFalse(
                    [f for f in findings if f.code == "UNREADABLE"],
                    "committed-tree audits must read the materialized commit bytes",
                )
                self.assertFalse(
                    [f for f in findings if f.code.startswith("POLICY_TREE_")],
                    "committed-tree audit must bind to the exact commit tree",
                )
            finally:
                import shutil
                shutil.rmtree(materialized, ignore_errors=True)

    def test_worktree_source_sees_unstaged_edit_that_index_source_ignores(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)

            # Staged blob stays clean; only the bytes on disk carry the finding.
            target.write_text(UNSAFE_SOURCE, encoding="utf-8", newline="\n")

            index_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            index_findings = publish_audit.audit_entries(
                index_entries, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            self.assertEqual(
                [f for f in index_findings if f.code == "LOCAL_PATH"],
                [],
                "index content source must keep ignoring unstaged edits (pre-commit contract)",
            )

            worktree_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            worktree_findings = publish_audit.audit_entries(
                worktree_entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            self.assertTrue(
                any(f.code == "LOCAL_PATH" and f.path == "src/core.py" for f in worktree_findings),
                "worktree content source must read the bytes currently on disk",
            )

    def test_worktree_source_falls_back_to_index_blob_for_deleted_file(self):
        """Deleting a tracked file must not clear a finding its staged blob still carries."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)

            target.write_text(UNSAFE_SOURCE, encoding="utf-8", newline="\n")
            run_git(["add", "src/core.py"], cwd=repo, check=True, capture_output=True)
            target.unlink()

            entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            self.assertTrue(
                any(f.code == "LOCAL_PATH" for f in findings),
                "worktree mode must fall back to the staged blob when the path is gone from disk",
            )

    def test_report_meta_records_which_bytes_were_audited(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            _make_publication_fixture_repo(repo)
            entries = publish_audit._get_git_entries(tracked_only=True, repo_root=repo)

            for source in (publish_audit.CONTENT_INDEX, publish_audit.CONTENT_WORKTREE):
                report = publish_audit.generate_manifest_report(
                    entries, [], repo_root=repo, content_source=source
                )
                self.assertEqual(report["meta"]["content_source"], source)

            candidate = publish_audit.generate_manifest_report(
                entries, [], repo_root=repo, is_candidate_root=True
            )
            self.assertEqual(candidate["meta"]["content_source"], publish_audit.CONTENT_CANDIDATE)

    def test_verify_suite_audit_invocations_cover_both_content_sources(self):
        invocations = _verify_suite_audit_invocations()
        self.assertTrue(invocations, "Invoke-VerifySuite must still run tools/publish_audit.py")
        self.assertTrue(
            any("--worktree" in args for args in invocations),
            "Verify must audit working-tree bytes, not only staged blobs",
        )
        self.assertTrue(
            any("--worktree" not in args for args in invocations),
            "Verify must still audit the staged blobs a commit would publish",
        )

    def test_canonical_verify_audit_fails_on_unstaged_publication_finding(self):
        """Run the manager's own audit command lines against a tree with an unstaged finding.

        Executes tools/publish_audit.py's main() the way -Action Verify invokes it, so a
        regression that drops --worktree from tools/nk_manager.ps1 makes this fail rather than
        leaving a green Verify describing bytes nobody checked.
        """
        invocations = _verify_suite_audit_invocations()
        self.assertTrue(invocations)

        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)

            with mock.patch.object(publish_audit, "ROOT", repo):
                # A clean tree stays green on every content source Verify uses.
                clean_codes = [publish_audit.main(list(args)) for args in invocations]
                self.assertEqual(
                    clean_codes,
                    [0] * len(invocations),
                    f"clean fixture tree must pass every Verify audit invocation: {clean_codes}",
                )

                # Unstaged tracked edit carrying a publication finding.
                target.write_text(UNSAFE_SOURCE, encoding="utf-8", newline="\n")
                unstaged_codes = [publish_audit.main(list(args)) for args in invocations]
                self.assertTrue(
                    any(code != 0 for code in unstaged_codes),
                    "an unstaged publication finding must break the canonical Verify audit",
                )

                # Staging it keeps it caught: the normal commit-bound workflow is unchanged.
                run_git(["add", "src/core.py"], cwd=repo, check=True, capture_output=True)
                staged_codes = [publish_audit.main(list(args)) for args in invocations]
                self.assertTrue(
                    any(code != 0 for code in staged_codes),
                    "a staged publication finding must still break the canonical Verify audit",
                )

                # Reverting on disk *and* in the index returns the gate to green.
                target.write_text(SAFE_SOURCE, encoding="utf-8", newline="\n")
                run_git(["add", "src/core.py"], cwd=repo, check=True, capture_output=True)
                restored_codes = [publish_audit.main(list(args)) for args in invocations]
                self.assertEqual(
                    restored_codes,
                    [0] * len(invocations),
                    f"reverted tree must return to green: {restored_codes}",
                )

    def test_worktree_and_candidate_root_are_mutually_exclusive(self):
        self.assertEqual(publish_audit.main(["--worktree", "--candidate-root", str(publish_audit.ROOT)]), 2)


class AdmissionPendingTests(unittest.TestCase):
    """The local hooks let a branch with an unadmitted new path be pushed; nothing else gets through.

    Owner decision 2026-12-01 (rules relief, change 1). Failing-before: the commit and push hooks refused
    a tree whose only findings were ``POLICY_UNCLASSIFIED`` and ``UNRESOLVED_PUBLIC`` for a file the
    branch adds, so a pull request could not be opened before the maintainer's admission.
    """

    HOOK = ["--tracked-only", "--public-scope", "--provenance-self-consistency"]

    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.repo = Path(tmp.name).resolve()
        # A hosted runner switches the option off; these tests choose the environment themselves.
        environ = mock.patch.dict(os.environ)
        environ.start()
        self.addCleanup(environ.stop)
        os.environ.pop("GITHUB_ACTIONS", None)
        os.environ.pop(publish_audit.TRUSTED_LEDGER_ENV, None)
        _make_publication_fixture_repo(self.repo)
        run_git(["commit", "-qm", "base"], cwd=self.repo, check=True, capture_output=True)
        self.base = run_git(["rev-parse", "HEAD"], cwd=self.repo, check=True, capture_output=True,
                            text=True).stdout.strip()

    def add(self, path: str, data: bytes) -> None:
        target = self.repo / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
        run_git(["add", "-f", "--", path], cwd=self.repo, check=True, capture_output=True)

    def audit(self, *extra: str) -> tuple[int, str]:
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(publish_audit, "ROOT", self.repo), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = publish_audit.main([*self.HOOK, *extra])
        return code, out.getvalue() + err.getvalue()

    def pending(self, *extra: str) -> tuple[int, str]:
        return self.audit("--admission-pending-base", self.base, *extra)

    def test_a_new_path_the_branch_adds_warns_and_the_push_passes(self) -> None:
        self.add("docs/new_page.md", b"# New page\n\nPlain text.\n")
        self.add("src/new_helper.py", SAFE_SOURCE.encode("utf-8"))
        code, text = self.audit()
        self.assertEqual(code, 1, text)
        self.assertIn("POLICY_UNCLASSIFIED: docs/new_page.md", text)
        code, text = self.pending()
        self.assertEqual(code, 0, text)
        for path in ("docs/new_page.md", "src/new_helper.py"):
            self.assertIn(f"ADMISSION_PENDING (warning): {path}: POLICY_UNCLASSIFIED, UNRESOLVED_PUBLIC", text)
        self.assertIn("not admitted it yet", text)
        self.assertIn("2 new path(s) awaiting admission", text)
        code, text = self.pending("--json")
        self.assertEqual(code, 0, text)
        report, _ = json.JSONDecoder().raw_decode(text, text.index("{"))
        self.assertEqual(report["findings"], [])
        self.assertEqual({item["path"] for item in report["admission_pending"]},
                         {"docs/new_page.md", "src/new_helper.py"})

    def test_a_hosted_runner_ignores_the_option_and_fails_the_new_path(self) -> None:
        """The hosted hygiene job runs ``pre-commit run --all-files`` with ``origin/main`` fetched, so it runs
        this hook entry, ``--admission-pending-base origin/main`` included. Failing-before: with
        ``GITHUB_ACTIONS=true`` the new path was only a warning there and the required check passed."""
        self.add("docs/new_page.md", b"# New page\n\nPlain text.\n")
        for value, expected in (("true", 1), ("TRUE", 1), ("false", 0)):
            with self.subTest(GITHUB_ACTIONS=value), mock.patch.dict(os.environ, {"GITHUB_ACTIONS": value}):
                code, text = self.pending()
                self.assertEqual(code, expected, text)
                if expected:
                    self.assertIn("ignored on a hosted runner (GITHUB_ACTIONS=true); every finding stays fatal", text)
                    self.assertIn("POLICY_UNCLASSIFIED: docs/new_page.md", text)
                    self.assertNotIn("ADMISSION_PENDING", text)
                else:
                    self.assertIn("ADMISSION_PENDING (warning): docs/new_page.md", text)

    def test_game_data_and_private_paths_still_fail(self) -> None:
        cases = {
            "EBOOT.PBP": b"\x00PBP\x00\x00\x01\x00" + bytes(64),   # game-data shaped: name, magic, extension
            "assets/disc.iso": b"CD001" + bytes(64),
            "keys/console.txt": b"not a key\n",                   # a private input directory
            "src/leak.py": UNSAFE_SOURCE.encode("utf-8"),         # a private local path in the bytes
            "tools/token_cache.py": SAFE_SOURCE.encode("utf-8"),  # a high-risk name, nothing else wrong
        }
        for path, data in cases.items():
            with self.subTest(path=path):
                self.add(path, data)
                code, text = self.pending()
                self.assertEqual(code, 1, text)
                self.assertIn(f"POLICY_UNCLASSIFIED: {path}:", text)
                self.assertNotIn(f"ADMISSION_PENDING (warning): {path}:", text)
                run_git(["rm", "-q", "--cached", "--", path], cwd=self.repo, check=True, capture_output=True)
                (self.repo / path).unlink()

    def test_new_vfpu_binary_is_not_just_pending(self) -> None:
        path = "assets/vfpu/new.raw"
        self.add(path, bytes(range(128)) * 64)
        code, text = self.pending()
        self.assertEqual(code, 1, text)
        self.assertIn(f"MAGIC_UNKNOWN: {path}:", text)
        self.assertNotIn(f"ADMISSION_PENDING (warning): {path}:", text)

    def test_an_unclassified_path_the_base_already_carries_stays_fatal(self) -> None:
        self.add("docs/old_page.md", b"# Old page\n")
        run_git(["commit", "-qm", "an unclassified path on main"], cwd=self.repo, check=True, capture_output=True)
        self.base = run_git(["rev-parse", "HEAD"], cwd=self.repo, check=True, capture_output=True,
                            text=True).stdout.strip()
        code, text = self.pending()
        self.assertEqual(code, 1, text)
        self.assertIn("POLICY_UNCLASSIFIED: docs/old_page.md", text)

    def test_a_base_that_cannot_be_read_fails_closed(self) -> None:
        self.add("docs/new_page.md", b"# New page\n")
        for ref in ("refs/heads/no-such-branch", "-x", ""):
            with self.subTest(ref=ref):
                code, text = self.audit(f"--admission-pending-base={ref}")
                self.assertEqual(code, 1, text)
                self.assertIn("every finding stays fatal", text)
                self.assertIn("POLICY_UNCLASSIFIED: docs/new_page.md", text)

    def test_the_hosted_audit_refuses_the_option_and_still_fails_the_same_tree(self) -> None:
        """The attest job's command (provenance-attestation.yml, "Audit the candidate tree with the trusted
        publication audit") fails the head that the hooks let through, and refuses the option outright."""
        self.add("docs/new_page.md", b"# New page\n\nPlain text.\n")
        run_git(["commit", "-qm", "head"], cwd=self.repo, check=True, capture_output=True)
        self.assertEqual(self.pending()[0], 0)
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        profile = Path(scratch.name) / "candidate.profile.json"
        profile.write_bytes((self.repo / "assets" / "public_source_profile.json").read_bytes())
        hosted = ["--repo-root", str(self.repo), "--committed-tree", "HEAD", "--trusted-base", self.base,
                  "--policy", str(profile), "--public-scope", "--provenance-self-consistency"]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            self.assertEqual(publish_audit.main(hosted), 1)
            self.assertEqual(publish_audit.main([*hosted, "--admission-pending-base", self.base]), 2)
            self.assertEqual(publish_audit.main(["--candidate-root", str(self.repo),
                                                 "--admission-pending-base", self.base]), 2)
        self.assertIn("POLICY_UNCLASSIFIED: docs/new_page.md", err.getvalue())
        self.assertIn("for the local hooks only", err.getvalue())

    def test_only_the_admission_findings_of_a_new_path_are_pending(self) -> None:
        """Every other finding code the audit can raise stays fatal, and takes the path's admission findings
        with it; ``UNRESOLVED_PUBLIC`` is pending only beside the ``POLICY_UNCLASSIFIED`` that causes it."""
        source = Path(publish_audit.__file__).read_text(encoding="utf-8")
        codes = set(re.findall(r'Finding\(\s*"([A-Z_]+)"', source))
        self.assertLessEqual(publish_audit.ADMISSION_PENDING_CODES, codes)
        self.assertGreater(len(codes - publish_audit.ADMISSION_PENDING_CODES), 40)
        new = "docs/new_page.md"
        F = publish_audit.Finding
        for code in sorted(codes - publish_audit.ADMISSION_PENDING_CODES):
            with self.subTest(code=code):
                findings = [F("POLICY_UNCLASSIFIED", new, "x"), F("UNRESOLVED_PUBLIC", new, "x"), F(code, new, "x")]
                self.assertEqual(publish_audit.split_admission_pending(findings, frozenset()), (findings, []))
        for found, pending in (
            ({"POLICY_UNCLASSIFIED", "UNRESOLVED_PUBLIC"}, True),
            ({"POLICY_UNCLASSIFIED"}, True),
            ({"PROVENANCE_MISSING"}, True),   # the profile lists the path, the ledger does not yet
            ({"UNRESOLVED_PUBLIC"}, False),   # unresolved for a reason other than the missing classification
            ({"UNRESOLVED_PUBLIC", "PROVENANCE_MISSING"}, False),
        ):
            with self.subTest(found=sorted(found)):
                findings = [F(code, new, "x") for code in sorted(found)]
                fatal, waiting = publish_audit.split_admission_pending(findings, frozenset())
                self.assertEqual((fatal, waiting), ([], findings) if pending else (findings, []))
                # The same findings on a path the base carries are never pending.
                self.assertEqual(publish_audit.split_admission_pending(findings, frozenset({new})), (findings, []))
        # A font is a high-risk name: an admission clears its bytes (#6157), never these findings.
        for font in ("assets/fonts/ui/new.ttf", "assets/fonts/ui/new.otf"):
            with self.subTest(font=font):
                findings = [F("POLICY_UNCLASSIFIED", font, "x"), F("UNRESOLVED_PUBLIC", font, "x")]
                self.assertEqual(publish_audit.split_admission_pending(findings, frozenset()), (findings, []))


class TextHygieneTests(unittest.TestCase):
    """Encoding and line-ending drift must be named, not discovered as hash noise.

    `.gitattributes` normalises on commit, so the index is clean by construction
    and these findings fire almost entirely in worktree audits. That is the case
    that matters: a CRLF-polluted checkout makes every touched file's content
    hash disagree with the provenance ledger, and the resulting wall of
    PROVENANCE_CONTENT_MISMATCH says nothing about the actual cause. This
    happened, and cost real time, which is why the diagnosis is now a check.
    """

    def _codes(self, data: bytes, path: str = "sample.txt"):
        return [f.code for f in publish_audit.check_text_hygiene({path: (data, None)})]

    def test_clean_lf_text_is_silent(self):
        self.assertEqual(self._codes(b"line one" + LF + b"line two" + LF), [])

    def test_crlf_is_reported(self):
        self.assertEqual(self._codes(b"a" + CRLF + b"b" + CRLF), ["TEXT_LINE_ENDING_CRLF"])

    def test_utf8_bom_is_reported(self):
        self.assertEqual(self._codes(BOM + b"line" + LF), ["TEXT_ENCODING_BOM"])

    def test_utf16_both_endiannesses_are_reported(self):
        self.assertEqual(self._codes(UTF16LE + b"l" + NUL), ["TEXT_ENCODING_UTF16"])
        self.assertEqual(self._codes(UTF16BE + NUL + b"l"), ["TEXT_ENCODING_UTF16"])

    def test_missing_final_newline_is_reported(self):
        self.assertEqual(self._codes(b"one" + LF + b"two"), ["TEXT_FINAL_NEWLINE"])

    def test_spdx_final_newline_exceptions_bind_exact_bytes_at_exact_paths(self):
        # spdx/spdx-spec v2.3 ends LICENSE and schemas/spdx-schema.json without a final newline;
        # third_party/spdx/ keeps them byte-identical, so each path is excused for one SHA-256 only.
        entries = {
            "third_party/spdx/LICENSE": "017e38491cccbd2bdb6da0a32a33db9ec245b5dab30fdcd09f2c742c975e5b35",
            "third_party/spdx/spdx-schema-2.3.json":
                "239208b7ac287b3cf5d9a9af23f9d69863971102a5e1587a27a398b43490b89b",
        }
        exceptions = publish_audit.TEXT_HYGIENE_FINAL_NEWLINE_EXCEPTIONS
        for path, digest in entries.items():
            with self.subTest(path):
                self.assertEqual(exceptions[path], digest)
                # Other bytes at the excused path are still refused.
                self.assertEqual(self._codes(b"{" + LF + b"}", path=path), ["TEXT_FINAL_NEWLINE"])
                # The excused bytes (stood in for by synthetic bytes bound to the same entry) pass
                # only at that path: a copy elsewhere is refused.
                synthetic = b"synthetic upstream text without a final newline " + path.encode()
                with mock.patch.dict(exceptions, {path: hashlib.sha256(synthetic).hexdigest()}):
                    self.assertEqual(self._codes(synthetic, path=path), [])
                    self.assertEqual(self._codes(synthetic, path=path + ".copy"), ["TEXT_FINAL_NEWLINE"])
                    self.assertEqual(self._codes(synthetic, path="third_party/other/LICENSE"),
                                     ["TEXT_FINAL_NEWLINE"])

    def test_exact_clay_upstream_license_keeps_its_byte_identity(self):
        path = "third_party/clay/LICENSE.md"
        data = (publish_audit.ROOT / path).read_bytes()
        self.assertEqual(
            hashlib.sha256(data).hexdigest(),
            "5dd30f9f52093076b7574458f5efb8242fe6cbbd4669d4a2914e7616810d0df8",
        )
        self.assertNotIn("TEXT_FINAL_NEWLINE", self._codes(data, path=path))
        self.assertIn("TEXT_FINAL_NEWLINE", self._codes(data + b" ", path=path))

    def test_exact_fidelityfx_upstream_license_keeps_its_byte_identity(self):
        # AMD's docs/license.md at the pinned SDK commit has no final newline.
        path = "third_party/fidelityfx_sdk/LICENSE-AMD.md"
        data = (publish_audit.ROOT / path).read_bytes()
        self.assertEqual(
            hashlib.sha256(data).hexdigest(),
            "410f9c138e766e846acf2dc93db768198def0293a017d7e3296815b451688dbe",
        )
        self.assertNotIn("TEXT_FINAL_NEWLINE", self._codes(data, path=path))
        self.assertIn("TEXT_FINAL_NEWLINE", self._codes(data + b" ", path=path))

    def test_exact_spdx_upstream_files_keep_their_byte_identity(self):
        # spdx/spdx-spec v2.3 ends LICENSE and schemas/spdx-schema.json without a final newline.
        for path, digest in (
            ("third_party/spdx/LICENSE", "017e38491cccbd2bdb6da0a32a33db9ec245b5dab30fdcd09f2c742c975e5b35"),
            ("third_party/spdx/spdx-schema-2.3.json",
             "239208b7ac287b3cf5d9a9af23f9d69863971102a5e1587a27a398b43490b89b"),
        ):
            with self.subTest(path):
                data = (publish_audit.ROOT / path).read_bytes()
                self.assertEqual(hashlib.sha256(data).hexdigest(), digest)
                self.assertNotIn("TEXT_FINAL_NEWLINE", self._codes(data, path=path))
                self.assertIn("TEXT_FINAL_NEWLINE", self._codes(data + b" ", path=path))

    def test_binary_content_is_never_reported(self):
        # NUL-bearing data is binary; CRLF inside it is not a line-ending defect.
        self.assertEqual(self._codes(NUL + b"payload" + CRLF), [])

    def test_exempt_binary_suffix_is_skipped(self):
        self.assertEqual(self._codes(b"a" + CRLF + b"b", path="assets/x.dat"), [])

    def test_presentation_clip_is_binary_but_its_text_neighbours_are_not(self):
        # Bytes that are neither UTF-8 nor NUL-bearing: governed text would report them, an .mp4 clip does not.
        clip = b"ftypisom" + bytes(range(0x80, 0x100))
        self.assertEqual(self._codes(clip, path="docs/media/clip.mp4"), [])
        self.assertEqual(self._codes(clip, path="docs/media/clip.mp4.txt"), ["TEXT_ENCODING_UNDECODABLE"])
        self.assertEqual(self._codes(b"a" + CRLF + b"b" + CRLF, path="docs/media/clip.md"), ["TEXT_LINE_ENDING_CRLF"])

    def test_launcher_music_track_is_binary_but_its_text_neighbours_are_not(self):
        # #2207: an Ogg Vorbis track is binary audio like a .wav sound; its manifest stays governed text.
        track = b"OggS\x00\x02" + bytes(range(0x80, 0x100))
        self.assertEqual(self._codes(track, path="assets/music/launcher/track.ogg"), [])
        self.assertEqual(self._codes(track, path="assets/music/launcher/track.ogg.txt"),
                         ["TEXT_ENCODING_UNDECODABLE"])

    def test_empty_file_is_silent(self):
        self.assertEqual(self._codes(b""), [])

    def test_utf16_candidate_fails_with_and_without_exhaustive_candidate_tree(self):
        """Candidate text hygiene must run whether the manifest gate is requested or not."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)
            user_path = "C:" + chr(92) + "Users" + chr(92) + "alice" + chr(92) + "candidate" + chr(92) + "secret.txt"
            target.write_bytes(("# UTF-16 candidate path\\npath = " + user_path + "\\n").encode("utf-16-le"))
            target.write_bytes(UTF16LE + target.read_bytes())

            with mock.patch.object(publish_audit, "ROOT", repo):
                normal_result = publish_audit.main(["--candidate-root", str(repo)])
                exhaustive_result = publish_audit.main(["--candidate-root", str(repo), "--candidate-tree"])

            self.assertEqual(normal_result, 1, "candidate mode must inspect text hygiene without --candidate-tree")
            self.assertEqual(exhaustive_result, 1, "candidate mode must inspect text hygiene with --candidate-tree")

    def test_crlf_is_reported_in_index_worktree_candidate_and_committed_modes(self):
        """The same CRLF fixture must fail every content-source route."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)
            user_path = "C:" + chr(92) + "Users" + chr(92) + "alice" + chr(92) + "candidate" + chr(92) + "secret.txt"
            crlf_source = (
                "# SPDX-License-Identifier: GPL-2.0-or-later\r\n"
                "path = '" + user_path + "'\r\n"
            ).encode("utf-8")
            target.write_bytes(crlf_source)
            run_git(
                ["-c", "core.autocrlf=false", "add", "src/core.py"],
                cwd=repo,
                check=True,
                capture_output=True,
            )
            policy_path = repo / "assets" / "public_source_profile.json"
            export_path = repo / "PUBLIC_EXPORT.json"

            index_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            index_findings = publish_audit.audit_entries(
                index_entries,
                repo_root=repo,
                content_source=publish_audit.CONTENT_INDEX,
                policy_path=policy_path,
                export_path=export_path,
            )
            self.assertTrue(any(
                f.code == "TEXT_LINE_ENDING_CRLF" and f.path == "src/core.py"
                for f in index_findings
            ))

            worktree_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            worktree_findings = publish_audit.audit_entries(
                worktree_entries,
                repo_root=repo,
                content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_path,
                export_path=export_path,
            )
            self.assertTrue(any(
                f.code == "TEXT_LINE_ENDING_CRLF" and f.path == "src/core.py"
                for f in worktree_findings
            ))

            candidate_entries = publish_audit._get_filesystem_entries(repo)
            candidate_findings = publish_audit.audit_entries(
                candidate_entries,
                repo_root=repo,
                is_candidate_root=True,
                policy_path=policy_path,
                export_path=export_path,
            )
            self.assertTrue(any(
                f.code == "TEXT_LINE_ENDING_CRLF" and f.path == "src/core.py"
                for f in candidate_findings
            ))

            run_git(
                ["-c", "core.autocrlf=false", "commit", "-qm", "crlf fixture"],
                cwd=repo,
                check=True,
            )
            materialized, tree = publish_audit._materialize_committed_tree("HEAD", repo)
            try:
                committed_entries = publish_audit._get_filesystem_entries(materialized)
                committed_findings = publish_audit.audit_entries(
                    committed_entries,
                    manifest_path=materialized / "assets" / "release_manifest.json",
                    repo_root=materialized,
                    content_source=publish_audit.CONTENT_COMMITTED,
                    policy_path=policy_path,
                    export_path=materialized / "PUBLIC_EXPORT.json",
                    expected_tree_sha=tree,
                    committed_tree_ref="HEAD",
                    tree_repo_root=repo,
                )
                self.assertTrue(any(
                    f.code == "TEXT_LINE_ENDING_CRLF" and f.path == "src/core.py"
                    for f in committed_findings
                ))
            finally:
                import shutil
                shutil.rmtree(materialized, ignore_errors=True)

    def test_undecodable_text_suffix_is_a_finding(self):
        """Invalid UTF-8 in a text-suffixed path must not fall through as binary."""
        self.assertEqual(
            self._codes(b"valid prefix" + bytes([0xFF]) + b"\\n", path="src/invalid.txt"),
            ["TEXT_ENCODING_UNDECODABLE"],
        )

    def test_real_tracked_binary_asset_is_not_flagged(self):
        raw = subprocess.run(
            ["git", "show", ":assets/vfpu/vfpu_log2_lut.dat"],
            cwd=publish_audit.ROOT, capture_output=True,
        ).stdout
        if not raw:
            self.skipTest("binary LUT unavailable in this checkout")
        self.assertEqual(self._codes(raw, path="assets/vfpu/vfpu_log2_lut.dat"), [])


class CanonicalWriterTests(unittest.TestCase):
    """Canonical generated text must be byte-identical on every host.

    Windows Python translates "
" to CRLF in text mode unless newline is given
    explicitly, so a writer without it produces different bytes -- and a
    different SHA-256 -- depending on which host an agent happens to run from.
    Every writer that emits canonical or hash-participating text therefore pins
    the newline.
    """

    CANONICAL_WRITERS = (
        "tools/public_export.py",
        "tools/provenance_attest_verify.py",
        "tools/shader_embed.py",
        "tools/generate_sbom.py",
        "tools/build_public_export.py",
        "tools/publish_audit.py",
    )

    def test_canonical_writers_pin_the_newline(self):
        pattern = re.compile(r'\.write_text\(((?:[^()]|\([^()]*\))*)\)', re.S)
        for rel in self.CANONICAL_WRITERS:
            source = (publish_audit.ROOT / rel).read_text(encoding="utf-8")
            for match in pattern.finditer(source):
                args = match.group(1)
                if "encoding=" not in args:
                    continue
                with self.subTest(path=rel, call=args[:60]):
                    self.assertIn("newline=", args,
                                  "%s writes canonical text without pinning newline; on Windows "
                                  "this silently emits CRLF and changes the SHA-256" % rel)

    def test_same_logical_text_yields_the_same_bytes_and_digest(self):
        # The host-independence invariant, exercised directly: an explicit LF
        # writer must produce identical bytes to an explicit binary writer, on
        # any platform this test runs on.
        text = "alpha" + chr(10) + "beta" + chr(10)
        with tempfile.TemporaryDirectory() as tmp:
            explicit = Path(tmp) / "explicit.txt"
            binary = Path(tmp) / "binary.txt"
            explicit.write_text(text, encoding="utf-8", newline=chr(10))
            binary.write_bytes(text.encode("utf-8"))
            self.assertEqual(explicit.read_bytes(), binary.read_bytes())
            self.assertEqual(
                hashlib.sha256(explicit.read_bytes()).hexdigest(),
                hashlib.sha256(binary.read_bytes()).hexdigest(),
            )
            self.assertNotIn(CRLF, explicit.read_bytes())

    def test_host_default_writer_would_differ_on_windows(self):
        # Pins *why* the rule exists rather than only that it is followed: on a
        # host whose linesep is CRLF, an unpinned writer diverges. Asserted
        # conditionally so the test states the same fact on every platform.
        with tempfile.TemporaryDirectory() as tmp:
            unpinned = Path(tmp) / "unpinned.txt"
            unpinned.write_text("a" + chr(10), encoding="utf-8")  # deliberately unpinned:
            # this call is the defect under test and must NOT be "fixed"
            produced = unpinned.read_bytes()
            if os.linesep == chr(13) + chr(10):
                self.assertIn(CRLF, produced,
                              "expected host newline translation to be observable here")
            else:
                self.assertEqual(produced, b"a" + LF)


class TestPrivateRootDetection(unittest.TestCase):
    def test_configured_private_root_triggers_local_path(self):
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            target = _make_publication_fixture_repo(repo)

            # Update fixture policy to declare private_roots
            policy_file = repo / "assets" / "public_source_profile.json"
            policy_doc = json.loads(policy_file.read_text(encoding="utf-8"))
            policy_doc["private_roots"] = ["C:" + "/nk", "C:" + "\\nk"]
            policy_file.write_text(json.dumps(policy_doc) + "\n", encoding="utf-8", newline="\n")

            export_file = repo / "PUBLIC_EXPORT.json"
            export_file.write_text(
                json.dumps({
                    "profile": policy_doc["name"],
                    "policy_sha256": publication_policy.canonical_digest(policy_doc),
                }) + "\n",
                encoding="utf-8",
                newline="\n",
            )
            run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)

            # 1. Clean file: passes
            entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE
            )
            findings = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertFalse(any(f.code == "LOCAL_PATH" for f in findings))

            # 2. Add private root to target in worktree
            target.write_text(
                "# SPDX-License-Identifier: GPL-2.0-or-later\n"
                "# path: " + "C:" + "/nk/main/tools\n",
                encoding="utf-8", newline="\n",
            )
            findings_worktree = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_worktree))
            self.assertTrue(any(("contains configured private root '" + "C:" + "/nk'") in f.detail for f in findings_worktree))

            # 3. Add to index (staged)
            run_git(["add", "src/core.py"], cwd=repo, check=True, capture_output=True)
            index_entries = publish_audit._get_git_entries(
                tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX
            )
            findings_index = publish_audit.audit_entries(
                index_entries, repo_root=repo, content_source=publish_audit.CONTENT_INDEX,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_index))

            # 4. Candidate root mode
            candidate_entries = publish_audit._get_filesystem_entries(repo)
            findings_candidate = publish_audit.audit_entries(
                candidate_entries, repo_root=repo, is_candidate_root=True,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_candidate))

            # 5. Backslash form
            target.write_text(
                "# SPDX-License-Identifier: GPL-2.0-or-later\n"
                "# path: " + "C:" + "\\" + "nk\\" + "worktrees\n",
                encoding="utf-8", newline="\n",
            )
            findings_bs = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertTrue(any(f.code == "LOCAL_PATH" for f in findings_bs))
            self.assertTrue(any(("contains configured private root '" + "C:" + "\\" + "\\nk'") in f.detail for f in findings_bs))

            # 6. Escaped backslash form (a JSON, C or Python literal doubles each one)
            target.write_text(
                "# SPDX-License-Identifier: GPL-2.0-or-later\n"
                '# path = "' + "C:" + "\\\\" + "nk" + "\\\\" + 'private"\n',
                encoding="utf-8", newline="\n",
            )
            findings_escaped = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertTrue(any(("contains configured private root '" + "C:" + "\\" + "\\nk'") in f.detail
                                for f in findings_escaped))

    def test_clean_repo_contains_no_configured_private_roots(self):
        policy = publication_policy.load_policy(publish_audit.ROOT / "assets" / "public_source_profile.json")
        self.assertTrue(len(policy.private_roots) > 0)
        entries = publish_audit._get_git_entries(
            tracked_only=True, repo_root=publish_audit.ROOT, content_source=publish_audit.CONTENT_WORKTREE
        )
        content_map = publish_audit.read_worktree_blobs(entries, publish_audit.ROOT)
        violations = []
        for entry in entries:
            if entry.path == "assets/public_source_profile.json":
                continue
            raw_bytes, _ = content_map.get(entry.path, (None, None))
            if not raw_bytes:
                continue
            text = publish_audit._decode_text_safe(raw_bytes)
            if not text:
                continue
            text_lower = text.lower()
            for root in policy.private_roots:
                if root.lower() in text_lower:
                    violations.append((entry.path, root))
        self.assertEqual(violations, [], f"Tracked files contain configured private roots: {violations}")

    def test_out_of_band_private_root_boundary_matching(self):
        """Finding 1 (O-01): out-of-band private root boundary lookahead."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            policy_file, export_file = hermetic_policy(repo, ["src/doc.md"])
            doc = repo / "src" / "doc.md"
            doc.parent.mkdir(parents=True, exist_ok=True)
            entries = [publish_audit.GitEntry("100644", "", "0", "src/doc.md", "file")]

            test_root = "C:/secret_workspace"

            # 1. Matching shapes: `<root>`, `<root>/sub`, `<root>\sub`, `` `<root>` ``
            matching_texts = [
                f"# Reference: {test_root}\n",
                f"# Reference: {test_root}/sub/file.txt\n",
                f"# Reference: {test_root.replace('/', chr(92))}" + chr(92) + "sub" + chr(92) + "file.txt\n",
                f"# Reference: `{test_root}`\n",
                # The escaped spelling a JSON, C or Python literal stores.
                '{"p": "' + test_root.replace("/", chr(92) * 2) + chr(92) * 2 + 'sub"}\n',
            ]
            for text in matching_texts:
                with self.subTest(text=text):
                    doc.write_text(text, encoding="utf-8", newline="\n")
                    findings = publish_audit.audit_entries(
                        entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                        policy_path=policy_file, export_path=export_file,
                        extra_private_roots=[test_root],
                    )
                    self.assertTrue(
                        any(f.code == "LOCAL_PATH" and "out-of-band private root" in f.detail for f in findings),
                        f"Expected violation for {text!r}, got: {findings}",
                    )

            # 2. Non-matching shapes: `<root>epler`, `<root>-old`
            non_matching_texts = [
                f"# Word beginning with root: {test_root}epler\n",
                f"# Word beginning with root: {test_root}-old\n",
            ]
            for text in non_matching_texts:
                with self.subTest(text=text):
                    doc.write_text(text, encoding="utf-8", newline="\n")
                    findings = publish_audit.audit_entries(
                        entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                        policy_path=policy_file, export_path=export_file,
                        extra_private_roots=[test_root],
                    )
                    self.assertFalse(
                        any(f.code == "LOCAL_PATH" and "out-of-band private root" in f.detail for f in findings),
                        f"Expected no violation for {text!r}, got: {findings}",
                    )

    def test_out_of_band_private_root_env_and_mode_support(self):
        """Finding 1 (O-01): environment variable and index/worktree mode verification."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            policy_file, export_file = hermetic_policy(repo, ["src/app.py"])
            app = repo / "src" / "app.py"
            app.parent.mkdir(parents=True, exist_ok=True)
            app.write_text("# SPDX-License-Identifier: GPL-2.0-or-later\n# C:/my_private_dir/main\n", encoding="utf-8", newline="\n")
            entries = [publish_audit.GitEntry("100644", "", "0", "src/app.py", "file")]

            # When env is unset, audit reports zero out-of-band findings
            findings_unset = publish_audit.audit_entries(
                entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                policy_path=policy_file, export_path=export_file,
            )
            self.assertFalse(any("out-of-band private root" in f.detail for f in findings_unset))

            # When env is set, audit reports LOCAL_PATH in both index and worktree modes
            with mock.patch.dict(os.environ, {"PUBLISH_AUDIT_PRIVATE_ROOTS": "C:/my_private_dir"}):
                # Worktree mode
                findings_wt = publish_audit.audit_entries(
                    entries, repo_root=repo, content_source=publish_audit.CONTENT_WORKTREE,
                    policy_path=policy_file, export_path=export_file,
                )
                self.assertTrue(any(f.code == "LOCAL_PATH" and "out-of-band private root" in f.detail for f in findings_wt))

                # Index mode (the pre-commit and --tracked-only route): the staged blob
                # names the root, the working copy no longer does, so the finding can
                # only come from the indexed bytes.
                run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
                run_git(["-c", "core.autocrlf=false", "add", "src/app.py"],
                        cwd=repo, check=True, capture_output=True)
                app.write_text("# SPDX-License-Identifier: GPL-2.0-or-later\n", encoding="utf-8", newline="\n")
                index_entries = [
                    entry for entry in publish_audit._get_git_entries(
                        tracked_only=True, repo_root=repo, content_source=publish_audit.CONTENT_INDEX)
                    if entry.path == "src/app.py"
                ]
                self.assertEqual(len(index_entries), 1)
                findings_index = publish_audit.audit_entries(
                    index_entries, repo_root=repo, content_source=publish_audit.CONTENT_INDEX,
                    policy_path=policy_file, export_path=export_file,
                )
                self.assertTrue(any(
                    f.code == "LOCAL_PATH" and "out-of-band private root" in f.detail
                    for f in findings_index), findings_index)

    def test_debt_budgets_pass_on_current_repo(self):
        """Finding 11 (O-11): all current debt surfaces meet non-increasing budgets."""
        findings = publish_audit._debt_budget_findings(publish_audit.ROOT)
        self.assertEqual(findings, [], f"Debt budget findings on current repo: {findings}")

    def test_debt_markers_skip_only_the_byte_exact_minimp3_header(self):
        # Upstream's own markers in the vendored header are not project debt; a marker in the
        # project's wrapper beside it still counts.
        marker = "TO" + "DO"
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw)
            (repo / "src/rt/minimp3").mkdir(parents=True)
            line = f"/* {marker} */" + chr(10)
            (repo / "src/rt/minimp3/minimp3.h").write_text(line * 50, encoding="utf-8")
            (repo / "src/rt/mp3_bridge.c").write_text(line * 50, encoding="utf-8")
            only_header = publish_audit._debt_budget_findings(repo, paths=["src/rt/minimp3/minimp3.h"])
            self.assertFalse([f for f in only_header if "debt marker" in f.detail])
            with_wrapper = publish_audit._debt_budget_findings(
                repo, paths=["src/rt/minimp3/minimp3.h", "src/rt/mp3_bridge.c"])
            self.assertTrue([f for f in with_wrapper if "debt marker" in f.detail])

    def test_debt_budgets_fail_on_ruff_increase(self):
        """Finding 11 (O-11): Ruff rule-family growth fails the debt gate."""
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            repo = Path(tmp_dir_raw).resolve()
            (repo / "pyproject.toml").write_text("[tool.ruff.lint]\nselect = ['E9', 'F63', 'F7', 'F82', 'F811']\n", encoding="utf-8")

            findings = publish_audit._debt_budget_findings(repo, paths=[])
            debt_codes = {f.code for f in findings}
            self.assertIn("DEBT_BUDGET", debt_codes)
            details = " ".join(f.detail for f in findings)
            self.assertIn("Ruff select rule families count 5 exceeds debt ceiling 4", details)

    def test_workspace_topology_conformance(self):
        """Finding 9 (O-04): workspace topology conforms to CANONICAL_TREES.md."""
        ws_root = publish_audit.ROOT.parent
        if not (ws_root / "CANONICAL_TREES.md").is_file():
            self.skipTest("Parent directory is not Nakagawa workspace (running in isolated CI)")

        allowed_prefixes = ("archive/", "reports/", "artifacts/", "audit-mutants/", "private/campaign-builds/")

        proc = subprocess.run(["git", "worktree", "list", "--porcelain"], cwd=publish_audit.ROOT, capture_output=True, text=True)
        registered_worktrees = {publish_audit.ROOT.resolve(), (ws_root / "private" / "nakagawa-recomp-history-private").resolve()}
        for line in proc.stdout.splitlines():
            if line.startswith("worktree "):
                registered_worktrees.add(Path(line.split(" ", 1)[1].strip()).resolve())

        stray_audits = []
        for pat in ("*/tools/publish_audit.py", "*/*/tools/publish_audit.py"):
            for p in ws_root.glob(pat):
                rel = p.relative_to(ws_root).as_posix()
                if any(wt in p.parents or wt == p.parent for wt in registered_worktrees):
                    continue
                if any(rel.startswith(prefix) for prefix in allowed_prefixes):
                    continue
                stray_audits.append(rel)

        self.assertEqual(stray_audits, [], f"Found non-canonical policy engine(s) under workspace root: {stray_audits}")


class GeneratedEmbeddingSpdxTests(unittest.TestCase):
    def test_exempt_embeddings_match_the_shader_contract_and_their_sources_carry_lineage(self) -> None:
        import shader_embed
        gpu = Path(publish_audit.ROOT) / "src" / "rt" / "gpu_sdl3vk"
        contract = {
            (gpu / embedded).relative_to(publish_audit.ROOT).as_posix():
                (gpu / source).relative_to(publish_audit.ROOT).as_posix()
            for _stage, source, embedded in shader_embed.SHADERS
        }
        self.assertEqual(publish_audit.SPDX_GENERATED_EMBEDDING_SOURCES, contract)
        for source in contract.values():
            head = (Path(publish_audit.ROOT) / source).read_text(encoding="utf-8").splitlines()[:8]
            self.assertTrue(any("SPDX-License-Identifier:" in line for line in head), source)

    def test_dxc_embeddings_match_the_fsr3_shader_table_and_their_sources_are_byte_exact_imports(self) -> None:
        import shader_embed
        contract = {embedded.as_posix(): source.as_posix()
                    for _stage, source, embedded in shader_embed.FSR3_SHADERS + shader_embed.FSR3FG_SHADERS}
        self.assertEqual(publish_audit.SPDX_DXC_EMBEDDING_SOURCES, contract)
        for embedded, source in contract.items():
            self.assertNotIn(embedded, publish_audit.SPDX_GENERATED_EMBEDDING_SOURCES)
            self.assertTrue(source.startswith(publish_audit.SPDX_VENDORED_IMPORT_TREES), source)
            head = (Path(publish_audit.ROOT) / source).read_text(encoding="utf-8").splitlines()[:8]
            self.assertTrue(any("Advanced Micro Devices" in line for line in head), source)


class RetailDiscIdTests(unittest.TestCase):
    """A game's disc id is not game data: the audit leaves it alone.

    Titles and retail disc ids may appear in documentation, comments, tests and
    tools (AGENTS.md, Hard limits), so the audit has no finding for them.
    """

    UMD = "UL" + "US" + "55555"
    PSN = "NP" + "UH" + "54321"

    def test_synthetic_id_registries_are_well_formed(self) -> None:
        from nk_core import synthetic_disc_ids as ids

        catalog = set(ids.SYNTHETIC_DISC_IDS.values())
        self.assertFalse(catalog & ids.SYNTHETIC_TEST_DISC_IDS)
        for disc_id in sorted(catalog | ids.SYNTHETIC_TEST_DISC_IDS):
            with self.subTest(disc_id=disc_id):
                self.assertIsNone(ids.RETAIL_DISC_ID.search(disc_id))
                self.assertRegex(disc_id, r"^TEST[0-9]{5}$")

    def test_retail_disc_id_pattern_matches_every_written_form(self) -> None:
        from nk_core.synthetic_disc_ids import RETAIL_DISC_ID

        for text in (self.UMD, f"{self.UMD[:4]}-{self.UMD[4:]}", f"build_{self.UMD.lower()}.log",
                     f"{self.UMD[:4]} {self.UMD[4:]}", f"{self.PSN[:4]}_{self.PSN[4:]}"):
            with self.subTest(text=text):
                self.assertIsNotNone(RETAIL_DISC_ID.search(text))
        for text in ("X" + self.UMD, self.UMD + "0", "TEST80001", "ABCD12345"):
            with self.subTest(text=text):
                self.assertIsNone(RETAIL_DISC_ID.search(text))

    def test_audit_does_not_report_a_disc_id_in_a_tracked_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp_dir_raw:
            tmp_dir = Path(tmp_dir_raw).resolve()
            (tmp_dir / "doc.md").write_text(
                f"Tested with {self.UMD} and {self.PSN}.\n", encoding="utf-8", newline="\n")
            entries = [publish_audit.GitEntry("100644", "", "0", "doc.md", "file")]
            findings = publish_audit.audit_entries(entries, repo_root=tmp_dir, is_candidate_root=True)
        self.assertEqual([f for f in findings if f.code == "RETAIL_DISC_ID"], [])


class IndexEntryProbeTests(unittest.TestCase):
    """The LFS-pointer probe reads staged blobs in one batch and keeps per-entry verdicts."""

    POINTER = (
        "version https://git-lfs.github.com/spec/v1\n"
        "oid sha256:d363cec75fecfafd1511e370e48c748c30199c694b83a4026be34d799b192917\n"
        "size 4316284\n"
    )

    def repository(self) -> Path:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        repo = Path(tmp.name).resolve()
        run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
        run_git(["config", "user.name", "Test"], cwd=repo, check=True, capture_output=True)
        run_git(["config", "user.email", "test@example.com"], cwd=repo, check=True, capture_output=True)
        return repo

    def kinds(self, repo: Path, content_source: str) -> dict[tuple[str, str], str]:
        entries = publish_audit._get_git_entries(
            tracked_only=True, repo_root=repo, content_source=content_source)
        return {(entry.path, entry.stage): entry.kind for entry in entries}

    def test_index_probe_reads_staged_blobs_without_a_git_process_per_file(self):
        repo = self.repository()
        (repo / "pointer.bin").write_text(self.POINTER, encoding="utf-8", newline="\n")
        (repo / "plain.txt").write_text("plain\n", encoding="utf-8", newline="\n")
        run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
        # Unstaged edits swap the two, so each source must read its own bytes.
        (repo / "pointer.bin").write_text("no longer a pointer\n", encoding="utf-8", newline="\n")
        (repo / "plain.txt").write_text(self.POINTER, encoding="utf-8", newline="\n")

        per_file = mock.Mock(side_effect=AssertionError("one git process per indexed file"))
        with mock.patch.object(publish_audit, "read_indexed_blob", per_file):
            index = self.kinds(repo, publish_audit.CONTENT_INDEX)
        self.assertEqual(index, {("plain.txt", "0"): "file", ("pointer.bin", "0"): "lfs_pointer"})
        per_file.assert_not_called()
        self.assertEqual(self.kinds(repo, publish_audit.CONTENT_WORKTREE),
                         {("plain.txt", "0"): "lfs_pointer", ("pointer.bin", "0"): "file"})

    def test_unmerged_index_judges_each_stage_by_its_own_blob(self):
        repo = self.repository()
        (repo / "asset.dat").write_text("base\n", encoding="utf-8", newline="\n")
        run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
        run_git(["commit", "-qm", "base"], cwd=repo, check=True, capture_output=True)
        run_git(["checkout", "-qb", "side"], cwd=repo, check=True, capture_output=True)
        (repo / "asset.dat").write_text("side\n", encoding="utf-8", newline="\n")
        run_git(["commit", "-qam", "side"], cwd=repo, check=True, capture_output=True)
        run_git(["checkout", "-q", "-"], cwd=repo, check=True, capture_output=True)
        (repo / "asset.dat").write_text(self.POINTER, encoding="utf-8", newline="\n")
        run_git(["commit", "-qam", "pointer"], cwd=repo, check=True, capture_output=True)
        merge = run_git(["merge", "-q", "side"], cwd=repo, capture_output=True)
        self.assertNotEqual(merge.returncode, 0, "the fixture needs a conflicted index")

        self.assertEqual(self.kinds(repo, publish_audit.CONTENT_INDEX), {
            ("asset.dat", "1"): "file",
            ("asset.dat", "2"): "lfs_pointer",
            ("asset.dat", "3"): "file",
        })


class BinaryHeuristicTests(unittest.TestCase):
    """The control-byte count must equal the per-character rule it replaced."""

    @staticmethod
    def character_rule(data: bytes) -> bool:
        if b"\x00" in data:
            return True
        try:
            decoded = data.decode("utf-8")
            if not decoded:
                return False
            non_printable = sum(1 for ch in decoded if ord(ch) < 32 and ch not in "\t\n\r")
            return (non_printable / len(decoded)) > 0.05
        except UnicodeDecodeError:
            return True

    def test_matches_the_character_rule(self):
        rng = random.Random(1291)
        alphabet = ["a", "Z", " ", "\t", "\n", "\r", "\x01", "\x1b", "\x1f", "\x7f",
                    "é", "日", "\U0001f600", " "]
        samples = [b"", b"\x00", b"plain text\n", "\x1b[0m\n".encode()]
        for _ in range(3000):
            length = rng.randrange(1, 120)
            if rng.random() < 0.25:
                samples.append(bytes(rng.randrange(256) for _ in range(length)))
            else:
                samples.append("".join(rng.choice(alphabet) for _ in range(length)).encode("utf-8"))
        # Ratios on both sides of the 5% threshold, counted in characters, not bytes.
        for controls in range(0, 8):
            for wide in (0, 40):
                samples.append(("\x01" * controls + "日" * wide + "x" * (100 - controls - wide))
                               .encode("utf-8"))
        flagged = 0
        for data in samples:
            expected = self.character_rule(data)
            flagged += expected
            self.assertEqual(publish_audit._is_binary_bytes(data), expected, repr(data[:40]))
        self.assertTrue(0 < flagged < len(samples), "the samples must exercise both verdicts")


class AndroidTreeMetadataTests(unittest.TestCase):
    """#360: the Android host target's Gradle, Java, XML and properties files are
    project sources, so their notice metadata is project-authored rather than
    "unclassified". Publication itself is still the policy's decision: the
    metadata never makes a path public."""

    PATHS = (
        "android/app/build.gradle.kts",
        "android/app/deps.cmake",
        "android/app/src/main/AndroidManifest.xml",
        "android/app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java",
        "android/app/src/main/res/values/strings.xml",
        "android/gradle.properties",
        "android/gradle/wrapper/gradle-wrapper.properties",
    )

    def test_android_sources_are_project_authored(self):
        for path in self.PATHS:
            with self.subTest(path=path):
                prov, _lic, _notice, _gen, disp, public = publish_audit._default_provenance(path, None)
                self.assertEqual(prov, "project_authored")
                self.assertEqual(disp, "included")
                self.assertFalse(public, "metadata alone must never make a path public")

    def test_ios_sources_are_project_authored(self):
        # The iOS host target (ios/, the iPod touch route) is project source like android/. Its
        # app template is a .plist.in file, an extension no other rule knows, so before ios/ had
        # its own rule that file was "unclassified" and the audit reported UNCLASSIFIED_PATH.
        for path in ("ios/Info.plist.in", "ios/CMakeLists.txt", "ios/nk_ios_app.c",
                     "ios/include/stdio.h"):
            with self.subTest(path=path):
                prov, _lic, _notice, _gen, disp, public = publish_audit._default_provenance(path, None)
                self.assertEqual(prov, "project_authored")
                self.assertEqual(disp, "included")
                self.assertFalse(public, "metadata alone must never make a path public")
        prov, *_rest = publish_audit._default_provenance("iosx/Info.plist.in", None)
        self.assertEqual(prov, "unclassified", "only the ios/ folder itself is covered")

    def test_a_vendored_glsl_shader_is_classified_like_other_third_party_source(self):
        # Anime4K's upstream shader is a .glsl file under third_party/ (#1273); a path with no
        # classification is an UNCLASSIFIED_PATH finding, so the path must be classified. It is an
        # upstream import (audit 2026-11-17 F-51e6682c), so its metadata is never project-authored
        # under the project's licence: it names the component's PROVENANCE.md instead.
        prov, lic, notice, *_rest = publish_audit._default_provenance(
            "third_party/anime4k/Anime4K_Upscale_CNN_x2_M.glsl", None)
        self.assertEqual(
            (prov, lic, notice),
            ("third_party_vendored", "NOASSERTION", "third_party/anime4k/PROVENANCE.md"))

    def test_unlisted_vendored_files_are_never_project_authored(self):
        # Failing-before (audit 2026-11-17 F-51e6682c): every third_party/ file with a known
        # extension and no manifest component was reported project_authored / GPL-2.0-or-later.
        for path in ("third_party/clay/clay.h", "third_party/dr_libs/dr_wav.h",
                     "third_party/fidelityfx_sdk/include/ffx_api.h", "third_party/stb/stb_vorbis.c"):
            with self.subTest(path=path):
                prov, lic, notice, _gen, disp, public = publish_audit._default_provenance(path, None)
                component = path.split("/")[1]
                self.assertEqual(prov, "third_party_vendored")
                self.assertEqual(lic, "NOASSERTION")
                self.assertEqual(notice, f"third_party/{component}/PROVENANCE.md")
                self.assertEqual(disp, "included")
                self.assertFalse(public, "metadata alone must never make a path public")

    def test_unknown_top_level_files_stay_unclassified(self):
        prov, *_rest = publish_audit._default_provenance("elsewhere/app/build.gradle.kts", None)
        self.assertEqual(prov, "unclassified")


class PathRuleMetadataTests(unittest.TestCase):
    """The folder rules of ``_default_provenance``: which folders give a file its notice
    metadata whatever its extension, and where each rule stops."""

    def test_fixtures_under_tests_are_project_authored_whatever_their_extension(self):
        # The fixture tree holds files no extension rule names (a Makefile, assembly import
        # stubs, golden text, a digest list); under tests/fixtures/ they take the project
        # metadata instead of becoming UNCLASSIFIED_PATH findings. The root fixtures/ folder,
        # where the tree used to live, has no rule of its own any more.
        for name in ("psp_oracle/Makefile", "psp_oracle/mutex_imports.S", "nk_ui/library.golden",
                     "profile_zero/prebuilt/SHA256SUMS", "fonts/gudea/Gudea-Regular.ttf"):
            with self.subTest(path="tests/fixtures/" + name):
                prov, _lic, _notice, _gen, disp, public = publish_audit._default_provenance(
                    "tests/fixtures/" + name, None)
                self.assertEqual(prov, "project_authored")
                self.assertEqual(disp, "included")
                self.assertFalse(public, "metadata alone must never make a path public")
            with self.subTest(path="fixtures/" + name):
                prov, *_rest = publish_audit._default_provenance("fixtures/" + name, None)
                self.assertEqual(prov, "unclassified")
        prov, *_rest = publish_audit._default_provenance("nk_manager.ps1", None)
        self.assertEqual(prov, "project_authored", "a root script is still classed by its extension")
        # The rule is the fixture tree, not all of tests/: a file elsewhere under tests/ that no
        # extension rule names is still an UNCLASSIFIED_PATH finding.
        for path in ("tests/native/vectors.golden", "tests/native/Makefile", "tests/SHA256SUMS",
                     "tests/fixtures.golden"):
            with self.subTest(path=path):
                prov, *_rest = publish_audit._default_provenance(path, None)
                self.assertEqual(prov, "unclassified")

    def test_only_the_licence_texts_directly_under_third_party_licenses_are_notice_documents(self):
        prov, _lic, notice, *_rest = publish_audit._default_provenance(
            "third_party/licenses/zlib.txt", None)
        self.assertEqual((prov, notice), ("notice_doc", "third_party/licenses/zlib.txt"))
        # A text in a subfolder (the DLL licence texts) keeps the general rule's class, and so
        # does a file outside third_party/ that only shares the folder's path.
        for path in ("third_party/licenses/sdl3/LICENSE.txt", "docs/third_party/licenses/zlib.txt"):
            with self.subTest(path=path):
                prov, _lic, notice, *_rest = publish_audit._default_provenance(path, None)
                self.assertEqual((prov, notice), ("project_authored", "NOTICE.md"))
        # A folder that only shares the name as a prefix is a vendored component folder.
        prov, _lic, notice, *_rest = publish_audit._default_provenance("third_party/licenses-old/zlib.txt", None)
        self.assertEqual((prov, notice), ("third_party_vendored", "third_party/licenses-old/PROVENANCE.md"))


class ExportPolicyDigestTests(unittest.TestCase):
    """A committed export control may declare ``policy_sha256`` or omit it.

    Without it, the publication audit holds the control to the policy through
    the fields the policy decides; with it, the digest is compared as before.
    """

    def setUp(self) -> None:
        self.policy = publication_policy.load_policy(
            Path(__file__).resolve().parent.parent / "assets" / "public_source_profile.json"
        )
        self.control = {
            "profile": self.policy.name,
            "policy_version": self.policy.profile_version,
            "excluded_paths": sorted(self.policy.exclude_paths),
            "excluded_globs": sorted(self.policy.exclude_globs),
            "tree_derived_fields": list(public_export.EXPORT_TREE_DERIVED_FIELDS_WITH_POLICY_DIGEST),
        }

    def _codes(self, document: dict) -> list[str]:
        findings = publish_audit._export_staleness_findings(
            self.policy, Path("PUBLIC_EXPORT.json"), Path("."), document=document,
        )
        return [finding.code for finding in findings]

    def test_the_committed_control_is_current(self) -> None:
        committed = json.loads(
            (Path(__file__).resolve().parent.parent / "PUBLIC_EXPORT.json").read_text(encoding="utf-8")
        )
        self.assertNotIn("policy_sha256", committed)
        self.assertEqual(self._codes(committed), [])

    def test_a_control_without_a_digest_is_current_when_its_policy_fields_match(self) -> None:
        self.assertEqual(self._codes(self.control), [])

    def test_a_policy_decided_field_from_another_policy_is_stale(self) -> None:
        for field, value in (
            ("profile", "another-profile"),
            ("policy_version", "1.0.0"),
            ("excluded_globs", sorted(self.policy.exclude_globs) + ["smuggled/**"]),
        ):
            self.assertEqual(self._codes(dict(self.control, **{field: value})), ["POLICY_EXPORT_STALE"], field)

    def test_a_control_with_neither_a_digest_nor_the_policy_fields_is_stale(self) -> None:
        for field in ("profile", "policy_version", "excluded_globs"):
            control = dict(self.control)
            del control[field]
            self.assertEqual(self._codes(control), ["POLICY_EXPORT_STALE"], field)
        self.assertEqual(self._codes({}), ["POLICY_EXPORT_STALE"] * 4)

    def test_a_control_that_declares_the_current_digest_verifies(self) -> None:
        self.assertEqual(self._codes(dict(self.control, policy_sha256=self.policy.digest)), [])

    def test_a_control_that_declares_a_stale_digest_is_stale(self) -> None:
        codes = self._codes(dict(self.control, policy_sha256="0" * 64))
        self.assertEqual(codes, ["POLICY_EXPORT_STALE"])
        self.assertIn("POLICY_EXPORT_STALE", publish_audit.STALE_CONTROL_CODES)

    def test_a_falsy_declared_digest_is_stale(self) -> None:
        # Shape is decided by key presence: an empty, null or numeric digest is a
        # declared digest that does not match, not an omitted one.
        for value in ("", None, 0):
            for key in ("policy_sha256", "profile_sha256"):
                self.assertEqual(self._codes(dict(self.control, **{key: value})), ["POLICY_EXPORT_STALE"],
                                 f"{key}={value!r}")

    def test_an_omitted_digest_needs_tree_derived_fields_to_name_it(self) -> None:
        for derived in (None, list(public_export.EXPORT_TREE_DERIVED_FIELDS_WITHOUT_POLICY_DIGEST), "policy_sha256"):
            control = dict(self.control)
            if derived is None:
                del control["tree_derived_fields"]
            else:
                control["tree_derived_fields"] = derived
            self.assertEqual(self._codes(control), ["POLICY_EXPORT_STALE"], repr(derived))

    def test_unorderable_excluded_globs_are_stale_not_a_crash(self) -> None:
        self.assertEqual(self._codes(dict(self.control, excluded_globs=[1, "a"])), ["POLICY_EXPORT_STALE"])


class ArchiveAttributeTests(unittest.TestCase):
    """A ``.gitattributes`` line cannot hide a file from the gates that judge a pull request.

    ``git archive`` leaves out a path marked ``export-ignore`` and rewrites one marked ``export-subst``.
    The hygiene audit, the public-export job and the trusted attestation read the index or the tree's
    objects instead, so the file is audited with its exact bytes whatever the attributes say.
    """

    PBP = b"\x00PBP\x00\x00\x01\x00" + bytes(32)

    def _repo(self, tmp: str) -> Path:
        repo = Path(tmp)
        (repo / "EBOOT.PBP").write_bytes(self.PBP)
        (repo / "stamp.txt").write_bytes(b"$Format:%H$\n")
        (repo / ".gitattributes").write_bytes(b"EBOOT.PBP export-ignore\nstamp.txt export-subst\n")
        run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
        run_git(["add", "."], cwd=repo, check=True, capture_output=True)
        run_git(["commit", "-q", "-m", "init"], cwd=repo, check=True, capture_output=True)
        return repo

    def test_the_premise_git_archive_hides_and_rewrites(self) -> None:
        import io  # noqa: PLC0415
        import tarfile  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            archive = run_git(["archive", "--format=tar", "HEAD"], cwd=repo, check=True, capture_output=True).stdout
            with tarfile.open(fileobj=io.BytesIO(archive), mode="r:") as tar:
                names = sorted(member.name for member in tar.getmembers())
                stamp = tar.extractfile("stamp.txt")
                assert stamp is not None
                self.assertNotEqual(stamp.read(), b"$Format:%H$\n")
            self.assertEqual(names, [".gitattributes", "stamp.txt"])

    def test_the_hygiene_audit_lists_and_reads_the_hidden_file(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            entries = publish_audit._get_git_entries(True, repo_root=repo)
            self.assertEqual(sorted(entry.path for entry in entries), [".gitattributes", "EBOOT.PBP", "stamp.txt"])
            findings = publish_audit.audit_entries(entries, repo_root=repo)
            self.assertIn(("MAGIC", "EBOOT.PBP"), {(finding.code, finding.path) for finding in findings})

    def test_the_public_export_job_reads_the_index_blobs(self) -> None:
        import build_public_export  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            _tree, snapshot = build_public_export._index_snapshot(repo)
            blobs = {path: data for path, _mode, data in snapshot}
            self.assertEqual(blobs["EBOOT.PBP"], self.PBP)
            self.assertEqual(blobs["stamp.txt"], b"$Format:%H$\n")

    def test_the_trusted_attestation_lists_the_tree(self) -> None:
        import provenance_attest_verify  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            tree = run_git(["rev-parse", "HEAD^{tree}"], cwd=repo, check=True, capture_output=True,
                           text=True).stdout.strip()
            listed = sorted(path for path, _object_id in provenance_attest_verify._stream_tree_entries(repo, tree))
            self.assertEqual(listed, [".gitattributes", "EBOOT.PBP", "stamp.txt"])


class CommittedTreeMaterializationTests(unittest.TestCase):
    """``--committed-tree`` audits the tree's own objects, so no attribute of that tree can hide a file.

    Failing-before: the tree was materialized with ``git archive``, which leaves out a path marked
    ``export-ignore`` and rewrites one marked ``export-subst``. One ``.gitattributes`` line in the commit
    under audit removed a file from the audit.
    """

    PBP = b"\x00PBP\x00\x00\x01\x00" + bytes(32)

    def _repo(self, tmp: str) -> Path:
        repo = Path(tmp).resolve()
        (repo / "sub").mkdir()
        (repo / "EBOOT.PBP").write_bytes(self.PBP)
        (repo / "sub" / "stamp.txt").write_bytes(b"$Format:%H$\r\n")
        (repo / "run.sh").write_bytes(b"#!/bin/sh\n")
        (repo / ".gitattributes").write_bytes(
            b"EBOOT.PBP export-ignore\nsub/stamp.txt export-subst -text\nsub export-ignore\n")
        run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
        run_git(["add", "."], cwd=repo, check=True, capture_output=True)
        run_git(["update-index", "--chmod=+x", "run.sh"], cwd=repo, check=True, capture_output=True)
        run_git(["commit", "-q", "-m", "init"], cwd=repo, check=True, capture_output=True)
        return repo

    def _commit_index(self, repo: Path, *cacheinfo: str) -> str:
        """Commit the current index plus ``mode,blob,path`` entries no checkout could hold, and return it."""
        for item in cacheinfo:
            run_git(["update-index", "--add", "--cacheinfo", item], cwd=repo, check=True, capture_output=True)
        tree = run_git(["write-tree"], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()
        return str(run_git(["commit-tree", tree, "-p", "HEAD", "-m", "probe"], cwd=repo, check=True,
                           capture_output=True, text=True).stdout.strip())

    def test_every_file_of_the_tree_is_written_with_its_exact_bytes(self) -> None:
        import shutil  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            listed = run_git(["ls-tree", "-r", "--name-only", "HEAD"], cwd=repo, check=True, capture_output=True,
                             text=True).stdout.split()
            materialized, tree = publish_audit._materialize_committed_tree("HEAD", repo)
            try:
                written = sorted(path.relative_to(materialized).as_posix()
                                 for path in materialized.rglob("*") if path.is_file())
                self.assertEqual(written, sorted(listed))
                self.assertEqual((materialized / "EBOOT.PBP").read_bytes(), self.PBP)
                self.assertEqual((materialized / "sub" / "stamp.txt").read_bytes(), b"$Format:%H$\r\n")
                self.assertEqual(tree, run_git(["rev-parse", "HEAD^{tree}"], cwd=repo, check=True,
                                               capture_output=True, text=True).stdout.strip())
                modes = {entry.path: entry.mode for entry in publish_audit._get_filesystem_entries(materialized)}
                if os.name != "nt":
                    self.assertEqual(modes["run.sh"], "100755")
                self.assertEqual(modes["EBOOT.PBP"], "100644")
            finally:
                shutil.rmtree(materialized, ignore_errors=True)

    def test_the_command_line_audit_finds_a_file_the_attributes_hide(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            result = subprocess.run(
                [sys.executable, str(Path(publish_audit.__file__)), "--repo-root", str(repo),
                 "--committed-tree", "HEAD", "--public-scope"],
                capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
            )
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("MAGIC: EBOOT.PBP: PSP PBP", result.stdout + result.stderr)

    def test_a_symlink_or_submodule_entry_is_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            blob = run_git(["hash-object", "-w", "run.sh"], cwd=repo, check=True, capture_output=True,
                           text=True).stdout.strip()
            head = run_git(["rev-parse", "HEAD"], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()
            for item, word in ((f"120000,{blob},link", "mode 120000"), (f"160000,{head},module", "mode 160000")):
                with self.subTest(entry=item):
                    commit = self._commit_index(repo, item)
                    with self.assertRaisesRegex(RuntimeError, f"not a regular file: .*{word}"):
                        publish_audit._materialize_committed_tree(commit, repo)
                    run_git(["read-tree", "HEAD"], cwd=repo, check=True, capture_output=True)

    def test_paths_that_differ_only_in_case_are_refused(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            blob = run_git(["hash-object", "-w", "run.sh"], cwd=repo, check=True, capture_output=True,
                           text=True).stdout.strip()
            commit = self._commit_index(repo, f"100644,{blob},eboot.pbp")
            with self.assertRaisesRegex(RuntimeError, "differ only in letter case: EBOOT.PBP and eboot.pbp"):
                publish_audit._materialize_committed_tree(commit, repo)

    def test_a_refused_tree_fails_the_command_line_audit(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            blob = run_git(["hash-object", "-w", "run.sh"], cwd=repo, check=True, capture_output=True,
                           text=True).stdout.strip()
            commit = self._commit_index(repo, f"120000,{blob},link")
            result = subprocess.run(
                [sys.executable, str(Path(publish_audit.__file__)), "--repo-root", str(repo),
                 "--committed-tree", commit, "--public-scope"],
                capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
            )
            self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
            self.assertIn("cannot materialize committed tree", result.stderr)

    def _audit(self, repo: Path) -> subprocess.CompletedProcess:
        return subprocess.run(
            [sys.executable, str(Path(publish_audit.__file__)), "--repo-root", str(repo),
             "--committed-tree", "HEAD", "--public-scope"],
            capture_output=True, text=True, encoding="utf-8", errors="replace", check=False,
        )

    def test_a_root_shaped_like_a_bare_repository_hides_nothing_and_runs_nothing(self) -> None:
        # Failing-before (review 2387-22495ab5fee4 B1): with HEAD, objects/, refs/ and config at its
        # root, the written tree was discovered as a bare repository; its config pointed core.worktree
        # at itself, so its .gitignore removed EBOOT.PBP from the audit (exit 0), and its fsmonitor
        # command ran.
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            marker = Path(tmp).resolve().parent / f"fsmonitor-ran-{os.getpid()}"
            self.addCleanup(lambda: marker.unlink(missing_ok=True))
            (repo / "HEAD").write_bytes(b"ref: refs/heads/main\n")
            (repo / "objects" / "info").mkdir(parents=True)
            (repo / "objects" / "info" / "keep").write_bytes(b"")
            (repo / "refs" / "heads").mkdir(parents=True)
            (repo / "refs" / "heads" / "keep").write_bytes(b"")
            (repo / "config").write_bytes(
                b"[core]\n\trepositoryformatversion = 0\n\tbare = false\n\tworktree = .\n"
                b"\tfsmonitor = \"echo ran > '" + marker.as_posix().encode("utf-8") + b"'; false\"\n")
            (repo / ".gitignore").write_bytes(b"/EBOOT.PBP\n/HEAD\n/config\n/objects/\n/refs/\n/.gitignore\n")
            (repo / ".gitattributes").write_bytes(b"")
            run_git(["add", "-f", "."], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-q", "-m", "bare-shaped root"], cwd=repo, check=True, capture_output=True)
            result = self._audit(repo)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("MAGIC: EBOOT.PBP: PSP PBP", result.stdout + result.stderr)
            self.assertFalse(marker.exists(), "the candidate's core.fsmonitor command ran")

    def test_vcs_metadata_directory_names_hide_nothing(self) -> None:
        # Failing-before (review 2387-22495ab5fee4 B2): the walk pruned every directory named .hg or
        # .svn, so files under them were never audited (exit 0).
        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            (repo / ".gitattributes").write_bytes(b"")
            (repo / ".hg").mkdir()
            (repo / ".hg" / "GAME.PBP").write_bytes(self.PBP)
            (repo / "docs" / ".svn").mkdir(parents=True)
            (repo / "docs" / ".svn" / "KEY.PBP").write_bytes(self.PBP)
            run_git(["add", "-A", "."], cwd=repo, check=True, capture_output=True)
            run_git(["commit", "-q", "-m", "vcs names"], cwd=repo, check=True, capture_output=True)
            result = self._audit(repo)
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("MAGIC: .hg/GAME.PBP: PSP PBP", result.stdout + result.stderr)
            self.assertIn("MAGIC: docs/.svn/KEY.PBP: PSP PBP", result.stdout + result.stderr)

    def test_the_audit_lists_exactly_the_trees_files(self) -> None:
        import shutil  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            materialized, tree = publish_audit._materialize_committed_tree("HEAD", repo)
            self.addCleanup(shutil.rmtree, materialized, True)
            listed = publish_audit._committed_tree_entries(tree, repo)
            entries = publish_audit._committed_entries(materialized, listed)
            self.assertEqual(sorted(entry.path for entry in entries), sorted(path for path, _m, _o in listed))
            self.assertEqual({entry.path: entry.mode for entry in entries}["run.sh"], "100755")
            (materialized / "extra.txt").write_bytes(b"x")
            with self.assertRaisesRegex(RuntimeError, "differs from git ls-tree: extra \\['extra.txt'\\]"):
                publish_audit._committed_entries(materialized, listed)

    def test_git_never_discovers_a_bare_repository_implicitly(self) -> None:
        env = publish_audit.isolated_git_env()
        count = int(env["GIT_CONFIG_COUNT"])
        settings = {env[f"GIT_CONFIG_KEY_{i}"]: env[f"GIT_CONFIG_VALUE_{i}"] for i in range(count)}
        self.assertEqual(settings.get("safe.bareRepository"), "explicit")
        # Review 2387-0087347807fa N-D: the setting's effect, not only its presence. Git, run inside a
        # directory shaped like a bare repository, finds it as one without the setting and refuses it with.
        with tempfile.TemporaryDirectory() as tmp:
            bare = Path(tmp).resolve() / "candidate"
            for folder in ("objects/info", "refs/heads"):
                (bare / folder).mkdir(parents=True)
            (bare / "HEAD").write_bytes(b"ref: refs/heads/main\n")
            (bare / "config").write_bytes(b"[core]\n\trepositoryformatversion = 0\n\tbare = true\n")
            found = subprocess.run(
                ["git", "-c", "safe.bareRepository=all", "rev-parse", "--absolute-git-dir"], cwd=bare,
                env=isolated_git_env(), capture_output=True, text=True, check=False)
            self.assertEqual(found.returncode, 0, found.stderr)
            self.assertEqual(Path(found.stdout.strip()).resolve(), bare)
            refused = subprocess.run(["git", "rev-parse", "--absolute-git-dir"], cwd=bare,
                                     env=publish_audit.isolated_git_env(), capture_output=True, text=True,
                                     check=False)
            self.assertEqual(refused.returncode, 128, refused.stdout)
            self.assertIn("bare repository", refused.stderr)

    def test_the_written_tree_is_removed_after_the_audit(self) -> None:
        # Review 2387-0087347807fa N-F: main() removed the written tree only when writing it failed, so
        # every audit left a copy of the candidate in the temporary directory.
        import contextlib  # noqa: PLC0415
        import io  # noqa: PLC0415

        with tempfile.TemporaryDirectory() as tmp:
            repo = self._repo(tmp)
            written: list[Path] = []
            materialize = publish_audit._materialize_committed_tree

            def spy(*args: object, **kwargs: object) -> tuple[Path, str]:
                root, tree = materialize(*args, **kwargs)  # type: ignore[arg-type]
                written.append(root)
                return root, tree

            with mock.patch.object(publish_audit, "_materialize_committed_tree", side_effect=spy), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                code = publish_audit.main(["--repo-root", str(repo), "--committed-tree", "HEAD", "--public-scope"])
            self.assertEqual(code, 1)
            self.assertEqual(len(written), 1)
            self.assertFalse(written[0].exists(), written[0])


def _commit_pinned_tree(repo: Path, manifest: str, profile_path: str, files: dict[str, bytes],
                        components: list[dict] | None, declared: tuple[str, ...] = (),
                        profile: bool = True) -> str:
    """Commit exactly ``files`` plus a manifest of ``components`` (none when ``None``).

    With ``profile`` the commit carries a publication profile whose ``include_paths`` are the
    commit's own paths plus ``declared``.
    """
    for path in sorted(repo.rglob("*"), reverse=True):
        if ".git" in path.relative_to(repo).parts:
            continue
        if path.is_file():
            path.unlink()
        else:
            path.rmdir()
    tree = dict(files)
    if components is not None:
        tree[manifest] = (json.dumps({"components": components}, indent=2) + "\n").encode("utf-8")
    if profile:
        include = sorted({*tree, profile_path, *declared})
        tree[profile_path] = (json.dumps({"include_paths": include}, indent=2) + "\n").encode("utf-8")
    for rel, data in tree.items():
        target = repo.joinpath(*rel.split("/"))
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(data)
    run_git(["add", "-A"], cwd=repo, check=True, capture_output=True)
    run_git(["commit", "-q", "--allow-empty", "-m", "tree"], cwd=repo, check=True, capture_output=True)
    head: str = run_git(["rev-parse", "HEAD"], cwd=repo, check=True, capture_output=True,
                        text=True).stdout.strip()
    return head


class BinaryWaiverPinTests(unittest.TestCase):
    """A binary waiver approves bytes, not a path.

    Each test commits a small tree and audits it with ``--committed-tree``, as the attest job does.
    ``base`` is the trusted commit: an ``approved_binary`` screenshot whose pin is its SHA-256.

    What the audit requires:

    * a release-manifest waiver covers only the SHA-256 it pins, and only a waiver that holds drops a
      binary finding (MAGIC, MAGIC_UNKNOWN, PATH for a prohibited extension);
    * with ``--trusted-base``, a path the base holds is held to the base: the same waiver, and bytes the
      base vouches for, whatever the audited manifest says;
    * with ``--trusted-base``, every refused waiver is reported, binary finding or not;
    * with ``--trusted-base``, the ``assets/vfpu/`` exemption covers only the file the base carries;
    * with ``--trusted-base``, a path the base's profile declares is held to the base like one it carries.

    Every commit declares its own files in ``assets/public_source_profile.json`` unless a test says
    otherwise.
    """

    SHOT = "docs/shot.png"
    PNG = b"\x89PNG\r\n\x1a\n" + bytes(range(32))
    OTHER_PNG = b"\x89PNG\r\n\x1a\n" + bytes(range(1, 33))
    PBP = b"\x00PBP\x00\x00\x01\x00" + bytes(32)
    OPAQUE = bytes([0x13, 0x37, 0x00, 0x01]) * 10  # binary, with no magic the audit knows
    OTHER_OPAQUE = bytes([0x01, 0x00, 0x02, 0x00]) * 10
    MARK = "docs/mark.svg"  # a waived file the audit reads as text
    SVG = b'<svg xmlns="http://www.w3.org/2000/svg" width="1" height="1"/>\n'
    OTHER_SVG = b'<svg xmlns="http://www.w3.org/2000/svg" width="2" height="2"/>\n'
    TABLE = "assets/vfpu/table.dat"
    MANIFEST = "assets/release_manifest.json"
    PROFILE = "assets/public_source_profile.json"

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="nk-waiver-pin-")
        self.addCleanup(scratch.cleanup)
        self.repo = Path(scratch.name) / "repo"
        self.outside = Path(scratch.name) / "outside"
        self.repo.mkdir()
        self.outside.mkdir()
        run_git(["init", "-q"], cwd=self.repo, check=True, capture_output=True)
        self.base = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG)])

    @staticmethod
    def _component(path: str, data: bytes, disposition: str = "approved_binary",
                   pin: str | None = None, pinned: bool = True) -> dict:
        component: dict = {
            "id": path, "type": "asset", "presence": "required", "source_path": path,
            "license": "NOASSERTION", "disposition": disposition, "public_scope_included": True,
        }
        if pinned:
            component["hashes"] = {"sha256": pin or hashlib.sha256(data).hexdigest()}
        return component

    def _commit(self, files: dict[str, bytes], components: list[dict] | None,
                declared: tuple[str, ...] = (), profile: bool = True) -> str:
        """Commit exactly ``files`` plus a manifest of ``components`` (see _commit_pinned_tree)."""
        return _commit_pinned_tree(self.repo, self.MANIFEST, self.PROFILE, files, components, declared, profile)
    def _run(self, candidate: str, base: str | None, public_scope: bool = True) -> tuple[int, str]:
        import contextlib  # noqa: PLC0415
        import io  # noqa: PLC0415

        listing = run_git(["ls-tree", "-r", "--name-only", candidate], cwd=self.repo, check=True,
                          capture_output=True, text=True).stdout.split()
        policy, _export = hermetic_policy(self.outside, listing)
        argv = ["--repo-root", str(self.repo), "--committed-tree", candidate, "--policy", str(policy)]
        if public_scope:
            argv.append("--public-scope")
        if base is not None:
            argv += ["--trusted-base", base]
        err = io.StringIO()
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(err):
            code = publish_audit.main(argv)
        return code, err.getvalue()

    def _codes(self, candidate: str, base: str | None, path: str | None = None,
               public_scope: bool = True) -> set[str]:
        """The finding codes the audit reports for ``path``."""
        code, output = self._run(candidate, base, public_scope)
        self.assertIn(code, (0, 1), output)
        marker = f": {path or self.SHOT}: "
        return {line.split(":", 1)[0] for line in output.splitlines() if marker in line}

    def test_the_pinned_bytes_keep_the_waiver(self) -> None:
        candidate = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG)])
        self.assertEqual(self._codes(candidate, None), set())
        self.assertEqual(self._codes(candidate, self.base), set())

    def test_an_executable_under_an_approved_path_loses_the_waiver(self) -> None:
        # The waiver covers the pinned screenshot, not other bytes at its path.
        candidate = self._commit({self.SHOT: self.PBP}, [self._component(self.SHOT, self.PNG)])
        for base in (None, self.base):
            with self.subTest(trusted_base=base is not None):
                self.assertEqual(self._codes(candidate, base), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_a_pull_request_cannot_repin_a_binary_the_base_carries(self) -> None:
        # With a base, the base's record decides; the audited manifest's pin is not an approval.
        candidate = self._commit({self.SHOT: self.PBP}, [self._component(self.SHOT, self.PBP)])
        self.assertEqual(self._codes(candidate, self.base), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        # Without a base the audit has only the tree's own pin to compare.
        self.assertEqual(self._codes(candidate, None), set())

    def test_a_replacement_screenshot_is_refused_until_the_base_pins_it(self) -> None:
        # Fail closed: the audit cannot tell a wanted replacement from an unwanted one.
        candidate = self._commit({self.SHOT: self.OTHER_PNG}, [self._component(self.SHOT, self.OTHER_PNG)])
        self.assertEqual(self._codes(candidate, self.base), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_bytes_with_no_known_magic_lose_the_waiver_too(self) -> None:
        for name, component in (("pin kept", self._component(self.SHOT, self.PNG)),
                                ("pin rewritten", self._component(self.SHOT, self.OPAQUE))):
            with self.subTest(name):
                candidate = self._commit({self.SHOT: self.OPAQUE}, [component])
                self.assertEqual(self._codes(candidate, self.base), {"MAGIC_UNKNOWN", "APPROVED_BINARY_CHANGED"})
        candidate = self._commit({self.SHOT: self.OPAQUE}, [self._component(self.SHOT, self.PNG)])
        self.assertEqual(self._codes(candidate, None), {"MAGIC_UNKNOWN", "APPROVED_BINARY_CHANGED"})

    def test_a_changed_pin_alone_is_reported(self) -> None:
        candidate = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG, pin="ab" * 32)])
        for base in (None, self.base):
            with self.subTest(trusted_base=base is not None):
                self.assertEqual(self._codes(candidate, base), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_a_waiver_without_a_pin_approves_nothing(self) -> None:
        candidate = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG, pinned=False)])
        for base in (None, self.base):
            with self.subTest(trusted_base=base is not None):
                self.assertEqual(self._codes(candidate, base), {"MAGIC", "APPROVED_BINARY_UNPINNED"})

    def test_a_pin_is_compared_without_regard_to_letter_case(self) -> None:
        upper = hashlib.sha256(self.PNG).hexdigest().upper()
        candidate = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG, pin=upper)])
        self.assertEqual(self._codes(candidate, None), set())
        self.assertEqual(self._codes(candidate, self.base), set())
        self.assertEqual(self._codes(self.base, candidate), set())
        # The comparison is still a comparison: other bytes under an upper-case pin are refused.
        other = self._commit({self.SHOT: self.OTHER_PNG}, [self._component(self.SHOT, self.PNG, pin=upper)])
        self.assertEqual(self._codes(other, None), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        self.assertEqual(self._codes(other, candidate), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_only_a_waiver_drops_a_binary_finding(self) -> None:
        # A component of any other disposition approves no bytes, at a path the base holds or a new one.
        included = dict(self._component(self.SHOT, self.OPAQUE), disposition="included")
        kept_pin = dict(self._component(self.SHOT, self.PNG), disposition="included")
        for name, components in (("another disposition", [included]), ("another disposition, base pin", [kept_pin]),
                                 ("no component", [])):
            with self.subTest(name):
                candidate = self._commit({self.SHOT: self.OPAQUE}, components)
                self.assertEqual(self._codes(candidate, self.base), {"MAGIC_UNKNOWN"})
                self.assertEqual(self._codes(candidate, None), {"MAGIC_UNKNOWN"})
        candidate = self._commit({self.SHOT: self.PBP}, [included])
        self.assertEqual(self._codes(candidate, self.base), {"MAGIC"})
        new = "docs/new.png"
        components = [self._component(self.SHOT, self.PNG), dict(self._component(new, self.OPAQUE), disposition="included")]
        candidate = self._commit({self.SHOT: self.PNG, new: self.OPAQUE}, components)
        self.assertEqual(self._codes(candidate, self.base, new), {"MAGIC_UNKNOWN"})
        self.assertEqual(self._codes(candidate, self.base), set())

    def test_a_trusted_base_checks_unknown_binaries_in_every_scope(self) -> None:
        included = dict(self._component(self.SHOT, self.OPAQUE), disposition="included")
        candidate = self._commit({self.SHOT: self.OPAQUE}, [included])
        self.assertEqual(self._codes(candidate, self.base, public_scope=False), {"MAGIC_UNKNOWN"})

    def test_a_refused_waiver_is_reported_for_a_file_the_audit_reads_as_text(self) -> None:
        notes = "docs/notes.md"
        mark = self._component(self.MARK, self.SVG)
        base = self._commit({self.MARK: self.SVG, notes: b"notes\n"}, [mark])
        self.assertEqual(self._codes(base, base, self.MARK), set())
        cases = {
            "pin changed, file kept": ({self.MARK: self.SVG}, self._component(self.MARK, self.OTHER_SVG)),
            "file changed, pin kept": ({self.MARK: self.OTHER_SVG}, mark),
            "file and pin changed": ({self.MARK: self.OTHER_SVG}, self._component(self.MARK, self.OTHER_SVG)),
        }
        for name, (files, component) in cases.items():
            with self.subTest(name):
                candidate = self._commit({**files, notes: b"notes\n"}, [component])
                self.assertEqual(self._codes(candidate, base, self.MARK), {"APPROVED_BINARY_CHANGED"})
        # A waiver the base does not record is refused before any file depends on it.
        gained = self._commit({self.MARK: self.SVG, notes: b"notes\n"}, [mark, self._component(notes, self.OPAQUE)])
        self.assertEqual(self._codes(gained, base, notes), {"APPROVED_BINARY_UNPINNED"})
        self.assertEqual(self._codes(gained, base, self.MARK), set())
        # A pin the base holds for a file it carries approves no other bytes.
        other_pin = self._component(self.MARK, self.OTHER_SVG)
        pinned_base = self._commit({self.MARK: self.SVG, notes: b"notes\n"}, [other_pin])
        self.assertEqual(self._codes(pinned_base, pinned_base, self.MARK), set())
        follows_pin = self._commit({self.MARK: self.OTHER_SVG, notes: b"notes\n"}, [other_pin])
        self.assertEqual(self._codes(follows_pin, pinned_base, self.MARK), {"APPROVED_BINARY_CHANGED"})
        # A file whose waiver is dropped is audited as the text it is.
        plain = dict(mark, disposition="included")
        dropped = self._commit({self.MARK: self.OTHER_SVG, notes: b"notes\n"}, [plain])
        self.assertEqual(self._codes(dropped, base, self.MARK), set())
        # Without a base a refusal is reported with the binary finding it restores, and text raises none.
        stale = self._commit({self.MARK: self.OTHER_SVG, notes: b"notes\n"}, [mark])
        self.assertEqual(self._codes(stale, None, self.MARK), set())

    def test_a_vfpu_table_the_base_carries_is_exempt_only_as_the_bases_bytes(self) -> None:
        shot = self._component(self.SHOT, self.PNG)
        base = self._commit({self.SHOT: self.PNG, self.TABLE: self.OPAQUE}, [shot])
        self.assertEqual(self._codes(base, base, self.TABLE), set())
        changed = self._commit({self.SHOT: self.PNG, self.TABLE: self.OTHER_OPAQUE}, [shot])
        self.assertEqual(self._codes(changed, base, self.TABLE), {"MAGIC_UNKNOWN"})
        self.assertEqual(self._codes(changed, base, self.TABLE, public_scope=False), {"MAGIC_UNKNOWN"})
        # A table new to the base is the admission's decision, and without a base the exemption is by path.
        new = "assets/vfpu/new_table.dat"
        added = self._commit({self.SHOT: self.PNG, self.TABLE: self.OPAQUE, new: self.OTHER_OPAQUE}, [shot])
        self.assertEqual(self._codes(added, base, new), set())
        self.assertEqual(self._codes(added, base, self.TABLE), set())
        self.assertEqual(self._codes(changed, None, self.TABLE), set())

    def test_an_optional_binary_is_held_to_its_pin_as_well(self) -> None:
        disposition = "optional_excluded_if_unverified"
        base = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG, disposition)])
        self.assertEqual(self._codes(base, base), set())
        swapped = self._commit({self.SHOT: self.PBP}, [self._component(self.SHOT, self.PBP, disposition)])
        self.assertEqual(self._codes(swapped, base), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        kept_pin = self._commit({self.SHOT: self.PBP}, [self._component(self.SHOT, self.PNG, disposition)])
        self.assertEqual(self._codes(kept_pin, None), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        # The base records a different waiver for the path than the one the pull request claims.
        self.assertEqual(self._codes(base, self.base), {"MAGIC", "APPROVED_BINARY_UNPINNED"})

    def test_a_newly_admitted_binary_passes_on_its_own_pin(self) -> None:
        # The base does not carry the path, so there is nothing of the base's to hold it to. Whether
        # the path may be published at all is the admission's decision, which the verifier checks.
        new = "docs/new-shot.png"
        components = [self._component(self.SHOT, self.PNG), self._component(new, self.OTHER_PNG)]
        candidate = self._commit({self.SHOT: self.PNG, new: self.OTHER_PNG}, components)
        self.assertEqual(self._codes(candidate, self.base, new), set())
        self.assertEqual(self._codes(candidate, self.base), set())
        # Its own pin still has to be its bytes.
        components = [self._component(self.SHOT, self.PNG), self._component(new, self.PNG)]
        candidate = self._commit({self.SHOT: self.PNG, new: self.PBP}, components)
        self.assertEqual(self._codes(candidate, self.base, new), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_a_path_the_base_carries_cannot_gain_a_waiver(self) -> None:
        # A waiver for a path the base holds comes from the base, never from the audited manifest.
        notes = "docs/notes.md"
        base = self._commit({self.SHOT: self.PNG, notes: b"notes\n"}, [self._component(self.SHOT, self.PNG)])
        components = [self._component(self.SHOT, self.PNG), self._component(notes, self.PBP)]
        candidate = self._commit({self.SHOT: self.PNG, notes: self.PBP}, components)
        self.assertEqual(self._codes(candidate, base, notes), {"MAGIC", "APPROVED_BINARY_UNPINNED"})
        self.assertEqual(self._codes(candidate, base), set())

    def test_a_waiver_the_base_records_for_an_absent_file_still_binds_the_path(self) -> None:
        # The base's manifest pins a binary its tree does not carry, as it does for the optional fonts.
        absent = "docs/later.png"
        recorded = [self._component(self.SHOT, self.PNG), self._component(absent, self.OTHER_PNG)]
        base = self._commit({self.SHOT: self.PNG}, recorded)
        pinned = self._commit({self.SHOT: self.PNG, absent: self.OTHER_PNG}, recorded)
        self.assertEqual(self._codes(pinned, base, absent), set())
        repinned = [self._component(self.SHOT, self.PNG), self._component(absent, self.PBP)]
        candidate = self._commit({self.SHOT: self.PNG, absent: self.PBP}, repinned)
        self.assertEqual(self._codes(candidate, base, absent), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        # A waiver the base records without a pin approves no bytes there, whatever the audited
        # manifest pins.
        unpinned = [self._component(self.SHOT, self.PNG), self._component(absent, self.OTHER_PNG, pinned=False)]
        unpinned_base = self._commit({self.SHOT: self.PNG}, unpinned)
        for name, files, components in (
            ("pinned to its bytes", {absent: self.OTHER_PNG}, recorded),
            ("an executable pinned to its bytes", {absent: self.PBP}, repinned),
        ):
            with self.subTest(name):
                candidate = self._commit({self.SHOT: self.PNG, **files}, components)
                self.assertEqual(self._codes(candidate, unpinned_base, absent), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        candidate = self._commit({self.SHOT: self.PNG, absent: self.OTHER_PNG}, unpinned)
        self.assertEqual(self._codes(candidate, unpinned_base, absent), {"MAGIC", "APPROVED_BINARY_UNPINNED"})

    def test_a_path_the_base_profile_declares_is_held_to_the_base(self) -> None:
        # The base declares the path for publication but neither carries the file nor waives it, so
        # it vouches for no bytes there: a waiver held only by the audited manifest's pin is refused.
        declared = "docs/declared.png"
        shot = self._component(self.SHOT, self.PNG)
        before = self._commit({self.SHOT: self.PNG, declared: self.PNG}, [shot, self._component(declared, self.PNG)])
        emptied = self._commit({self.SHOT: self.PNG}, [shot], declared=(declared,))
        self.assertEqual(self._codes(emptied, before, declared), set())
        self.assertEqual(self._codes(emptied, before), set())
        for name, data in (("an executable", self.PBP), ("an image", self.OTHER_PNG)):
            with self.subTest(name):
                added = self._commit({self.SHOT: self.PNG, declared: data},
                                     [shot, self._component(declared, data)], declared=(declared,))
                self.assertEqual(self._codes(added, emptied, declared), {"MAGIC", "APPROVED_BINARY_UNPINNED"})
                self.assertEqual(self._codes(added, emptied), set())
        # The same holds for a VFPU table the base declares without carrying it.
        table = self._commit({self.SHOT: self.PNG, self.TABLE: self.OPAQUE}, [shot], declared=(self.TABLE,))
        emptied_table = self._commit({self.SHOT: self.PNG}, [shot], declared=(self.TABLE,))
        self.assertEqual(self._codes(table, emptied_table, self.TABLE), {"MAGIC_UNKNOWN"})
        # A path the base neither carries nor declares is new, and its own pin applies.
        undeclared = self._commit({self.SHOT: self.PNG}, [shot])
        self.assertEqual(self._codes(table, undeclared, self.TABLE), set())

    def test_a_default_waiver_is_not_reported_as_a_manifest_waiver(self) -> None:
        # A file under font/ with no component takes a waiver as its default disposition; a refusal
        # says so instead of naming a release-manifest waiver that does not exist.
        font = "font/extra.pgf"
        shot = self._component(self.SHOT, self.PNG)
        base = self._commit({self.SHOT: self.PNG, font: self.OPAQUE}, [shot])
        candidate = self._commit({self.SHOT: self.PNG, font: self.OTHER_OPAQUE}, [shot])
        code, output = self._run(candidate, base)
        self.assertEqual(code, 1, output)
        refusals = [line for line in output.splitlines()
                    if line.startswith("APPROVED_BINARY_UNPINNED") and f": {font}: " in line]
        self.assertEqual(len(refusals), 1, output)
        self.assertIn("has no release-manifest component", refusals[0])
        self.assertNotIn("release manifest waives", refusals[0])

    def test_a_prohibited_extension_is_held_to_the_base_as_well(self) -> None:
        guest = "tests/fixtures/guest.prx"
        built = b"\x7fELF" + bytes(36)
        base = self._commit({guest: built}, [self._component(guest, built)])
        self.assertEqual(self._codes(base, base, guest), set())
        candidate = self._commit({guest: self.PBP}, [self._component(guest, self.PBP)])
        self.assertEqual(self._codes(candidate, base, guest), {"PATH", "MAGIC", "APPROVED_BINARY_CHANGED"})
        # Without a base the audited manifest's pin decides, as it did before.
        self.assertEqual(self._codes(candidate, None, guest), set())

    def test_a_stale_pin_on_the_base_is_not_charged_to_a_pull_request_that_left_it_alone(self) -> None:
        # The base itself carries bytes its manifest does not pin. A pull request that touches neither
        # still passes, and so does the one that corrects the pin. The base vouches for the file it
        # carries, not for its pin: other bytes are refused, the pinned ones included.
        stale = [self._component(self.SHOT, self.OTHER_PNG)]
        base = self._commit({self.SHOT: self.PNG}, stale)
        untouched = self._commit({self.SHOT: self.PNG, "docs/readme.md": b"text\n"}, stale)
        self.assertEqual(self._codes(untouched, base), set())
        self.assertEqual(self._codes(untouched, None), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        corrected = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG)])
        self.assertEqual(self._codes(corrected, base), set())
        pinned = self._commit({self.SHOT: self.OTHER_PNG}, stale)
        self.assertEqual(self._codes(pinned, base), {"MAGIC", "APPROVED_BINARY_CHANGED"})
        swapped = self._commit({self.SHOT: self.PBP}, [self._component(self.SHOT, self.PBP)])
        self.assertEqual(self._codes(swapped, base), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_a_base_that_cannot_be_read_stops_the_audit(self) -> None:
        candidate = self._commit({self.SHOT: self.PNG}, [self._component(self.SHOT, self.PNG)])
        code, output = self._run(candidate, "0" * 40)
        self.assertEqual(code, 2, output)
        self.assertIn("cannot read the trusted base", output)
        no_manifest = self._commit({self.SHOT: self.PNG}, None)
        code, output = self._run(candidate, no_manifest)
        self.assertEqual(code, 2, output)
        self.assertIn("the trusted base has no assets/release_manifest.json", output)
        broken = self._commit({self.SHOT: self.PNG, self.MANIFEST: b"{"}, None)
        code, output = self._run(candidate, broken)
        self.assertEqual(code, 2, output)
        self.assertIn("is unusable", output)
        shot = self._component(self.SHOT, self.PNG)
        duplicated = self._commit({self.SHOT: self.PNG}, [shot, dict(shot, id="docs/shot-again")])
        code, output = self._run(candidate, duplicated)
        self.assertEqual(code, 2, output)
        self.assertIn("is unusable: MANIFEST_DUPLICATE_PATH", output)
        no_profile = self._commit({self.SHOT: self.PNG}, [shot], profile=False)
        code, output = self._run(candidate, no_profile)
        self.assertEqual(code, 2, output)
        self.assertIn("the trusted base has no assets/public_source_profile.json", output)
        for name, profile in (("not JSON", b"{"), ("no include list", b"{}\n"),
                              ("not a list of paths", b'{"include_paths": [1]}\n')):
            with self.subTest(name):
                bad_profile = self._commit({self.SHOT: self.PNG, self.PROFILE: profile}, [shot], profile=False)
                code, output = self._run(candidate, bad_profile)
                self.assertEqual(code, 2, output)
                self.assertIn("assets/public_source_profile.json is unusable", output)
        # A base that is named must be a commit: an empty value is not "no base".
        for empty in ("", "  "):
            code, output = self._run(candidate, empty)
            self.assertEqual(code, 2, output)
            self.assertIn("--trusted-base names no commit", output)


def _png(width: int = 2, height: int = 2, *, before_iend: bytes = b"", after_iend: bytes = b"",
         interlace: int = 0, idat_tail: bytes = b"", before_idat: bytes = b"", colour: int = 2,
         idat: bytes | None = None) -> bytes:
    """A real 8-bit PNG of zero samples (RGB unless ``colour`` says otherwise), with optional extra
    chunks and bytes; ``idat`` replaces the image data's compressed stream."""
    import struct  # noqa: PLC0415
    import zlib  # noqa: PLC0415

    def chunk(kind: bytes, body: bytes) -> bytes:
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

    samples = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    rows = b"".join(b"\0" + bytes(width * samples) for _ in range(height))
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, colour, 0, 0, interlace))
            + before_idat
            + chunk(b"IDAT", (zlib.compress(rows) if idat is None else idat) + idat_tail)
            + before_iend + chunk(b"IEND", b"") + after_iend)


def _png_chunk(kind: bytes, body: bytes) -> bytes:
    import struct  # noqa: PLC0415
    import zlib  # noqa: PLC0415

    return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))


class _LocalHookFixture(unittest.TestCase):
    """A repository with one approved binary, and the local hook's audit of it."""

    SHOT = BinaryWaiverPinTests.SHOT
    PNG = BinaryWaiverPinTests.PNG
    OTHER_PNG = BinaryWaiverPinTests.OTHER_PNG
    MANIFEST = BinaryWaiverPinTests.MANIFEST
    PROFILE = BinaryWaiverPinTests.PROFILE
    _component = staticmethod(BinaryWaiverPinTests._component)

    def _commit(self, files: dict[str, bytes], components: list[dict] | None,
                declared: tuple[str, ...] = (), profile: bool = True) -> str:
        return _commit_pinned_tree(self.repo, self.MANIFEST, self.PROFILE, files, components, declared, profile)

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="nk-pending-binary-")
        self.addCleanup(scratch.cleanup)
        self.repo = Path(scratch.name) / "repo"
        self.outside = Path(scratch.name) / "outside"
        self.repo.mkdir()
        self.outside.mkdir()
        environ = mock.patch.dict(os.environ)
        environ.start()
        self.addCleanup(environ.stop)
        os.environ.pop("GITHUB_ACTIONS", None)
        os.environ.pop(publish_audit.TRUSTED_LEDGER_ENV, None)
        run_git(["init", "-q"], cwd=self.repo, check=True, capture_output=True)
        self.base_files = {self.SHOT: self.PNG}
        self.base_components = [self._component(self.SHOT, self.PNG)]
        self.base = self._commit(self.base_files, self.base_components)

    def _local(self, files: dict[str, bytes], components: list[dict]) -> tuple[int, dict[str, set[str]]]:
        """Commit the branch's tree and run the local hook's audit on it: the codes per path."""
        self._commit(files, components)
        return self._audit_index()

    def _audit_index(self, *extra: str) -> tuple[int, dict[str, set[str]]]:
        listing = run_git(["ls-files"], cwd=self.repo, check=True, capture_output=True, text=True).stdout.split()
        policy, export = hermetic_policy(self.outside, listing)
        argv = ["--repo-root", str(self.repo), "--tracked-only", "--policy", str(policy), "--export",
                str(export), "--admission-pending-base", self.base, *extra]
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            code = publish_audit.main(argv)
        self.output = out.getvalue() + err.getvalue()
        codes: dict[str, set[str]] = {}
        for line in self.output.splitlines():
            parts = line.split(": ", 2)
            if len(parts) == 3 and re.fullmatch(r"[A-Z_]+", parts[0]):
                codes.setdefault(parts[1], set()).add(parts[0])
        return code, codes

    def _with(self, path: str, data: bytes) -> tuple[int, dict[str, set[str]]]:
        return self._local({**self.base_files, path: data},
                           [*self.base_components, self._component(path, data)])


class PendingBinaryTests(_LocalHookFixture):
    """#5111: before admission, the local hooks accepted any binary the branch pinned itself.

    Failing before: the local hook (``--admission-pending-base``, no ``--trusted-base``) held a waiver
    only to the audited manifest's own pin, so a re-pinned replacement of an approved PNG, a pinned
    ``.zip`` and a PNG with data after its end all passed it. Now the hook holds waivers to the merge
    base, and a binary new to the base passes only as a clean PNG under ``docs/media/`` or
    ``docs/images/``. ``MAGIC`` stays out of the admission-pending codes.
    """

    def test_open_merge_trusts_only_the_binary_main_supplied(self) -> None:
        font, data = "assets/incoming.otf", BinaryWaiverPinTests.OPAQUE
        other = "assets/extra.otf"

        def pin(*files: tuple[str, bytes]) -> None:
            components = [*self.base_components, *(self._component(path, raw) for path, raw in files)]
            (self.repo / self.MANIFEST).write_bytes((json.dumps({"components": components}) + "\n").encode())
            for path, raw in files:
                (self.repo / path).write_bytes(raw)

        def git(*args: str) -> str:
            return str(run_git(args, cwd=self.repo, check=True, capture_output=True, text=True).stdout.strip())

        def refused(reason: str, *extra: str) -> None:
            code, codes = self._audit_index(*extra)
            self.assertEqual(code, 1, codes)
            self.assertIn(reason, codes.get(font, set()), codes)

        for name in ("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"):
            (self.repo / name).write_bytes(b"fixture\n")
        pin((font, data))
        own = {"components": [*self.base_components, self._component(other, data)]}
        merge_from_main(self, self.repo, topic={self.MANIFEST: (json.dumps(own) + "\n").encode()})
        git("checkout", "origin/main", "--", self.MANIFEST)
        with self.subTest("off main"):
            refused("BINARY_NOT_ADMITTED")
        self.base = "origin/main"
        with self.subTest("main"):
            self.assertEqual(self._audit_index(), (0, {}))
            self.assertEqual(self._audit_index("--worktree"), (0, {}))
        later = git("commit-tree", "HEAD^{tree}", "-p", "origin/main", "-m", "later")
        git("update-ref", "refs/remotes/origin/main", later)
        with self.subTest("older main"):
            self.assertEqual(self._audit_index(), (0, {}))
        head = self.repo / ".git/MERGE_HEAD"
        incoming = head.read_bytes()
        for invalid in (incoming + later.encode() + b"\n", b"broken\n", b""):
            with self.subTest(merge_head=invalid):
                head.write_bytes(invalid)
                refused("BINARY_NOT_ADMITTED")
        with self.subTest("unreadable merge head"):
            head.unlink()
            head.mkdir()
            refused("BINARY_NOT_ADMITTED")
            head.rmdir()
        head.write_bytes(incoming)

        pin((font, data), (other, data))
        git("add", "-A")
        with self.subTest("the resolution keeps the topic's waiver too"):
            code, codes = self._audit_index()
            self.assertEqual(code, 1)
            self.assertIn("BINARY_NOT_ADMITTED", codes[other])
            self.assertNotIn(font, codes)

        git("rm", "-q", "-f", other)
        git("checkout", "MERGE_HEAD", "--", self.MANIFEST)
        changed = data[:-1] + b"x"
        pin((font, changed))
        with self.subTest("re-pinned on disk"):
            refused("APPROVED_BINARY_CHANGED", "--worktree")
        git("add", "-A")
        with self.subTest("re-pinned in the index"):
            refused("APPROVED_BINARY_CHANGED")
        pin((font, data))
        with self.subTest("only the disk copy matches"):
            refused("APPROVED_BINARY_CHANGED", "--worktree")

    def test_the_staged_bytes_are_compared_only_when_the_audit_reads_the_disk(self) -> None:
        """#6178: the commit hook reads the staged bytes and judges them as they are, so an approved
        binary may become a file that needs no waiver. An audit that reads the disk copy did not see
        what is staged, so there the two must be the same bytes."""
        _, codes = self._local({self.SHOT: b"The picture is gone.\n"}, [])
        self.assertNotIn(self.SHOT, codes)
        code, codes = self._audit_index("--worktree")
        self.assertEqual((code, codes.get(self.SHOT)), (1, {"APPROVED_BINARY_CHANGED"}))

    def test_a_re_pinned_replacement_of_an_approved_png_is_refused_locally(self) -> None:
        code, codes = self._local({self.SHOT: self.OTHER_PNG},
                                  [self._component(self.SHOT, self.OTHER_PNG)])
        self.assertEqual(code, 1)
        self.assertIn("APPROVED_BINARY_CHANGED", codes.get(self.SHOT, set()))

    def test_a_pinned_binary_that_is_not_a_screenshot_is_refused(self) -> None:
        cases = {
            "docs/media/pack.zip": b"PK\x03\x04" + bytes(40),
            "docs/media/shot.png": _png(after_iend=b"PK\x03\x04hidden"),
            "docs/shot2.png": _png(),             # a clean PNG outside the two folders
            "assets/tool.bin": b"\x7fELF" + bytes(40),
        }
        for path, data in cases.items():
            with self.subTest(path=path):
                code, codes = self._with(path, data)
                self.assertEqual(code, 1, codes)
                self.assertIn("BINARY_NOT_ADMITTED", codes.get(path, set()), codes)
                self.assertIn("MAGIC", codes.get(path, set()), codes)

    def test_a_clean_screenshot_passes_before_admission(self) -> None:
        for folder in ("docs/media", "docs/images"):
            with self.subTest(folder=folder):
                path = f"{folder}/new-shot.png"
                code, codes = self._with(path, _png(64, 32))
                self.assertEqual(codes.get(path, set()), set(), codes)

    def test_magic_never_joins_the_admission_pending_codes(self) -> None:
        self.assertNotIn("MAGIC", publish_audit.ADMISSION_PENDING_CODES)
        self.assertNotIn("BINARY_NOT_ADMITTED", publish_audit.ADMISSION_PENDING_CODES)

    def test_what_a_clean_png_is(self) -> None:
        refusal = publish_audit.pending_binary_refusal
        good = "docs/media/a.png"
        self.assertIsNone(refusal(good, _png()))
        self.assertIsNone(refusal(good, _png(before_idat=_png_chunk(b"pHYs", bytes(9)))))
        bad = {
            "text chunk": _png(before_iend=_png_chunk(b"tEXt", b"Comment\0hello")),
            "private chunk": _png(before_iend=_png_chunk(b"prVt", b"x")),
            "bytes after IEND": _png(after_iend=b"\0"),
            "data after the stream": _png(idat_tail=b"more"),
            "interlaced": _png(interlace=1),
            "too wide": _png(width=publish_audit.PENDING_PNG_MAX_SIDE + 1, height=1),
            "no signature": _png()[8:],
            "cut short": _png()[:-6],
        }
        for name, data in bad.items():
            with self.subTest(name=name):
                self.assertIsNotNone(refusal(good, data))
        wrong_crc = bytearray(_png())
        wrong_crc[30] ^= 1  # inside IHDR's CRC
        self.assertIsNotNone(refusal(good, bytes(wrong_crc)))
        self.assertIsNotNone(refusal("docs/media/a.gif", _png()))

    # A payload the picture does not show, hidden in an allowed chunk (review of 1a35cf39).
    HIDDEN = b"PK\x03\x04" + bytes(range(256)) * 16

    def _assert_refused(self, data: bytes) -> None:
        """The local hook refuses ``data`` as a new screenshot, with a finding and no traceback."""
        path = "docs/media/hidden.png"
        self.assertIsNotNone(publish_audit.pending_binary_refusal(path, data))
        code, codes = self._with(path, data)
        self.assertEqual(code, 1, codes)
        self.assertIn("BINARY_NOT_ADMITTED", codes.get(path, set()), codes)

    def _assert_clean(self, data: bytes) -> None:
        self.assertIsNone(publish_audit.pending_binary_refusal("docs/media/a.png", data))

    def test_every_allowed_chunk_at_its_own_size_passes_the_hook(self) -> None:
        chunks = b"".join(_png_chunk(kind, body) for kind, body in (
            (b"gAMA", (45455).to_bytes(4, "big")), (b"cHRM", bytes(32)), (b"sRGB", b"\0"),
            (b"sBIT", b"\x08\x08\x08"), (b"pHYs", bytes(8) + b"\x01"), (b"PLTE", bytes(6)),
            (b"tRNS", bytes(6)), (b"bKGD", bytes(6))))
        path = "docs/media/full.png"
        code, codes = self._with(path, _png(64, 32, before_idat=chunks))
        self.assertEqual(codes.get(path, set()), set(), codes)

    def test_a_payload_in_gama_is_refused(self) -> None:
        self._assert_clean(_png(before_idat=_png_chunk(b"gAMA", bytes(4))))
        self._assert_refused(_png(before_idat=_png_chunk(b"gAMA", bytes(4) + self.HIDDEN)))

    def test_a_payload_in_chrm_is_refused(self) -> None:
        self._assert_clean(_png(before_idat=_png_chunk(b"cHRM", bytes(32))))
        self._assert_refused(_png(before_idat=_png_chunk(b"cHRM", bytes(32) + self.HIDDEN)))

    def test_a_payload_in_srgb_is_refused(self) -> None:
        self._assert_clean(_png(before_idat=_png_chunk(b"sRGB", b"\3")))
        self._assert_refused(_png(before_idat=_png_chunk(b"sRGB", b"\0" + self.HIDDEN)))
        self._assert_refused(_png(before_idat=_png_chunk(b"sRGB", b"\x04")))

    def test_a_payload_in_phys_is_refused(self) -> None:
        self._assert_refused(_png(before_idat=_png_chunk(b"pHYs", bytes(9) + self.HIDDEN)))
        self._assert_refused(_png(before_idat=_png_chunk(b"pHYs", bytes(8) + b"\x02")))

    def test_a_payload_in_sbit_is_refused(self) -> None:
        # Its size is the colour type's sample count: 3 for RGB, 1 for grey, 4 for RGBA.
        self._assert_clean(_png(before_idat=_png_chunk(b"sBIT", b"\x05\x06\x05")))
        self._assert_clean(_png(colour=0, before_idat=_png_chunk(b"sBIT", b"\x08")))
        self._assert_clean(_png(colour=6, before_idat=_png_chunk(b"sBIT", b"\x08" * 4)))
        self._assert_refused(_png(colour=0, before_idat=_png_chunk(b"sBIT", b"\x08\x08\x08")))
        self._assert_refused(_png(before_idat=_png_chunk(b"sBIT", b"\x08\x08\x08" + self.HIDDEN)))
        self._assert_refused(_png(before_idat=_png_chunk(b"sBIT", b"\x08\x09\x08")))

    def test_a_payload_in_bkgd_is_refused(self) -> None:
        palette = _png_chunk(b"PLTE", bytes(6))
        self._assert_clean(_png(colour=0, before_idat=_png_chunk(b"bKGD", bytes(2))))
        self._assert_clean(_png(colour=3, before_idat=palette + _png_chunk(b"bKGD", b"\1")))
        self._assert_refused(_png(colour=0, before_idat=_png_chunk(b"bKGD", bytes(6))))
        self._assert_refused(_png(before_idat=_png_chunk(b"bKGD", bytes(6) + self.HIDDEN)))
        self._assert_refused(_png(colour=3, before_idat=palette + _png_chunk(b"bKGD", b"\2")))

    def test_a_payload_in_trns_is_refused(self) -> None:
        palette = _png_chunk(b"PLTE", bytes(12))  # four entries
        self._assert_clean(_png(before_idat=_png_chunk(b"tRNS", bytes(6))))
        self._assert_clean(_png(colour=0, before_idat=_png_chunk(b"tRNS", bytes(2))))
        self._assert_clean(_png(colour=3, before_idat=palette + _png_chunk(b"tRNS", bytes(4))))
        self._assert_refused(_png(before_idat=_png_chunk(b"tRNS", bytes(6) + self.HIDDEN)))
        self._assert_refused(_png(colour=3, before_idat=palette + _png_chunk(b"tRNS", bytes(5))))
        self._assert_refused(_png(colour=6, before_idat=_png_chunk(b"tRNS", bytes(6))))

    def test_a_payload_in_plte_is_refused(self) -> None:
        self._assert_clean(_png(before_idat=_png_chunk(b"PLTE", bytes(768))))
        self._assert_clean(_png(colour=3, before_idat=_png_chunk(b"PLTE", bytes(768))))
        # The reviewer's case: a payload as a colour-type-2 image's suggested palette.
        self._assert_refused(_png(before_idat=_png_chunk(b"PLTE", self.HIDDEN[:4095])))
        self._assert_refused(_png(before_idat=_png_chunk(b"PLTE", bytes(769 * 3))))
        self._assert_refused(_png(before_idat=_png_chunk(b"PLTE", bytes(7))))
        self._assert_refused(_png(colour=0, before_idat=_png_chunk(b"PLTE", bytes(6))))
        self._assert_refused(_png(colour=3))  # a palette image needs its PLTE

    def test_an_icc_profile_is_refused(self) -> None:
        """``iCCP`` is refused outright: no PNG in the repository carries one (checked 2026-12-20)."""
        import zlib  # noqa: PLC0415

        self._assert_refused(_png(before_idat=_png_chunk(b"iCCP", b"icc\0\0" + zlib.compress(self.HIDDEN))))

    def test_chunks_come_in_the_specification_order(self) -> None:
        pixels = _png_chunk(b"pHYs", bytes(9))
        self._assert_clean(_png(before_idat=pixels))
        self._assert_refused(_png(before_iend=pixels))                       # after the image data
        self._assert_refused(_png(before_iend=_png_chunk(b"PLTE", bytes(6))))
        # The image data is one run: nothing between two IDAT chunks.
        import zlib  # noqa: PLC0415

        rows = zlib.compress(b"\0" + bytes(6) + b"\0" + bytes(6))
        split = _png_chunk(b"IDAT", rows[:4]) + _png_chunk(b"gAMA", bytes(4)) + _png_chunk(b"IDAT", rows[4:])
        self._assert_clean(_png(idat=b"", before_iend=_png_chunk(b"IDAT", rows[:4]) + _png_chunk(b"IDAT", rows[4:])))
        self._assert_refused(_png(idat=b"", before_iend=split))
        # gAMA, cHRM, sRGB and sBIT come before PLTE; tRNS and bKGD after it.
        self._assert_refused(_png(before_idat=_png_chunk(b"PLTE", bytes(6)) + _png_chunk(b"gAMA", bytes(4))))
        self._assert_refused(_png(before_idat=_png_chunk(b"tRNS", bytes(6)) + _png_chunk(b"PLTE", bytes(6))))

    def test_image_data_that_is_not_deflate_is_a_finding_not_a_traceback(self) -> None:
        self._assert_refused(_png(idat=b"\x78\x9c" + b"\xff" * 32))

    def test_with_no_merge_base_the_local_hook_holds_no_binary_waiver(self) -> None:
        """No ``origin/main`` to take a merge base from: the hook cannot tell an approved binary from a
        re-pinned replacement, so it refuses every waived binary. Failing before: the re-pinned
        replacement passed, held only to the branch's own pin. A hosted run is unchanged."""
        self.base = "refs/heads/no-such-branch"
        # A clean screenshot under docs/media/ too: with no base it may be a re-pinned replacement.
        media = "docs/media/approved.png"
        for path, data in ((self.SHOT, self.OTHER_PNG), (self.SHOT, self.PNG), (media, _png(4, 4)), (media, _png())):
            with self.subTest(path=path, size=len(data)):
                code, codes = self._local({path: data}, [self._component(path, data)])
                self.assertEqual(code, 1, codes)
                self.assertIn("BINARY_NOT_ADMITTED", codes.get(path, set()), codes)
        # The assets/vfpu/ exemption holds a table to the base's bytes, so with no base it holds none.
        table = "assets/vfpu/table.dat"
        files = {self.SHOT: self.PNG, table: bytes([0x13, 0x37, 0x00, 0x01]) * 64}
        code, codes = self._local(files, [self._component(self.SHOT, self.PNG)])
        self.assertIn("MAGIC_UNKNOWN", codes.get(table, set()), codes)
        with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}):
            code, codes = self._local(files, [self._component(self.SHOT, self.PNG)])
        self.assertNotIn("BINARY_NOT_ADMITTED", codes.get(self.SHOT, set()), codes)
        self.assertNotIn("MAGIC_UNKNOWN", codes.get(table, set()), codes)


class AdmittedBinaryTests(_LocalHookFixture):
    """#6157: the local hook refused a new binary that the maintainer had already admitted.

    The ledger, its record and its admission here are made up, and so are the bytes.
    """

    ICON = "android/res/banner.png"
    DATA = _png(8, 4)
    RECORD = {"id": "made-up-banner", "paths": [ICON], "classification": "project-authored-independent",
              "upstream": None, "upstream_revision": None, "upstream_license": None}

    def setUp(self) -> None:
        super().setUp()
        # With the required files the fixture audits clean, so an exit code speaks for the binary alone.
        self.base_files |= dict.fromkeys(("LICENSE", "NOTICE.md", "README.md", "AGENTS.md"), b"fixture\n")
        self.base = self._commit(self.base_files, self.base_components)
        self.authority = self.outside / "authority"
        self.deltas = self.authority / "policy-deltas-v4"
        self.deltas.mkdir(parents=True)
        self.ledger = self.authority / "ledger.json"
        self._write_ledger({"records": [self.RECORD]})
        os.environ[publish_audit.TRUSTED_LEDGER_ENV] = str(self.ledger)

    def _write_ledger(self, document: object) -> None:
        self.ledger.write_text(json.dumps(document), encoding="utf-8")

    def _admit(self, path: str, data: bytes, record: dict | None = None, binding: str = "bytes") -> Path:
        """Write the admission of ``path`` as the authority stores it, and return its file."""
        return self._admit_all({path: data if binding == "bytes" else None}, record)

    def _admit_all(self, files: dict[str, bytes | None], record: dict | None = None) -> Path:
        """Write one admission of every path of ``files``; ``None`` binds the claim alone."""
        entries = []
        for path, data in sorted(files.items()):
            entry = {"path": path, "binding": "claim" if data is None else "bytes",
                     "claim": provenance_ledger.admission_claim(path, record or self.RECORD)}
            if data is not None:
                entry["sha256"] = hashlib.sha256(data).hexdigest()
            entries.append(entry)
        document = {
            "exclude_added": [], "exclude_removed": [], "include_added": sorted(files), "include_removed": [],
            "kind": "policy-delta-authority", "rule_changes": [], "schema_version": 4,
        }
        name = hashlib.sha256(provenance_ledger.policy_delta_v3_bytes(document)).hexdigest()
        target = self.deltas / f"{name}.json"
        target.write_bytes(provenance_ledger.policy_delta_v3_bytes({**document, "include_added": entries}))
        return target

    def _assert_not_admitted(self, path: str, result: tuple[int, dict[str, set[str]]]) -> None:
        code, codes = result
        self.assertEqual(code, 1, codes)
        self.assertLessEqual({"BINARY_NOT_ADMITTED", "MAGIC"}, codes.get(path, set()), codes)
        self.assertNotIn("BINARY_ADMITTED", codes.get(path, set()), codes)

    def test_exactly_the_admitted_bytes_pass_and_the_file_is_named(self) -> None:
        self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA))
        self._admit(self.ICON, self.DATA)
        code, codes = self._with(self.ICON, self.DATA)
        self.assertEqual(codes.get(self.ICON), {"BINARY_ADMITTED"}, codes)
        self.assertEqual(code, 0, codes)

    def test_branch_files_cannot_admit_a_vfpu_binary(self) -> None:
        path, data = "assets/vfpu/new.ogg", bytes(range(128)) * 64
        for pinned in (False, True):
            with self.subTest(pinned=pinned):
                components = self.base_components.copy()
                if pinned:
                    components.append(self._component(path, data))
                code, codes = self._local({**self.base_files, path: data}, components)
                self.assertIn("MAGIC_UNKNOWN", codes.get(path, set()), codes)
                self.assertEqual(code, 1)
        record = {**self.RECORD, "paths": [path]}
        self._write_ledger({"records": [record]})
        self._admit(path, data, record)
        self.assertEqual(self._with(path, data), (0, {path: {"BINARY_ADMITTED"}}))
        self.assertIn("MAGIC_UNKNOWN", self._with(path, data + b"x")[1][path])

    def test_opaque_bytes_pass_when_admitted(self) -> None:
        path = "android/res/table.raw"
        record = {**self.RECORD, "paths": [path]}
        self._write_ledger({"records": [record]})
        self._admit(path, BinaryWaiverPinTests.OPAQUE, record)
        self.assertEqual(self._with(path, BinaryWaiverPinTests.OPAQUE), (0, {path: {"BINARY_ADMITTED"}}))

    def test_one_changed_byte_is_refused(self) -> None:
        self._admit(self.ICON, self.DATA)
        self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA[:-1] + b"x"))

    def test_the_admitted_bytes_at_another_path_are_refused(self) -> None:
        self._admit(self.ICON, self.DATA)
        for other in ("android/res/other.png", "android/res/Banner.png"):
            with self.subTest(path=other):
                self._assert_not_admitted(other, self._with(other, self.DATA))

    def test_without_the_ledger_nothing_changes(self) -> None:
        self._admit(self.ICON, self.DATA)
        for value in (None, "", "  "):
            with self.subTest(value=value), mock.patch.dict(os.environ):
                os.environ.pop(publish_audit.TRUSTED_LEDGER_ENV)
                if value is not None:
                    os.environ[publish_audit.TRUSTED_LEDGER_ENV] = value
                self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA))

    def _admit_alone(self, path: str) -> None:
        record = {**self.RECORD, "paths": [path]}
        self._write_ledger({"records": [record]})
        self._admit(path, self.DATA, record)

    def test_an_admitted_font_passes_with_exactly_its_bytes(self) -> None:
        for path in ("assets/fonts/ui/new.otf", "assets/fonts/ui/new.ttf"):
            with self.subTest(path=path):
                self._admit_alone(path)
                self.assertEqual(self._with(path, self.DATA), (0, {path: {"BINARY_ADMITTED"}}))
                self._assert_not_admitted(path, self._with(path, self.DATA[:-1] + b"x"))

    def test_a_high_risk_name_is_refused_although_admitted(self) -> None:
        for path in (
            "assets/new.pgf", "assets/new.bin", "assets/new.dat", "assets/new.prx", "assets/new.elf",
            "assets/new.iso", "assets/token.png", "assets/new.OTF",
            # A font that is high-risk by more than its ending.
            "x/font/a.ttf", "assets/token.ttf", "assets/keys/a.otf", "oracle/a.ttf", "assets/a.pgf.ttf",
            "assets/a.otf.ttf",
        ):
            with self.subTest(path=path):
                self._admit_alone(path)
                self._assert_not_admitted(path, self._with(path, self.DATA))

    def test_a_path_the_base_has_is_held_to_the_base(self) -> None:
        record = {**self.RECORD, "paths": [self.SHOT]}
        self._write_ledger({"records": [record]})
        self._admit(self.SHOT, self.OTHER_PNG, record)
        code, codes = self._local({self.SHOT: self.OTHER_PNG}, [self._component(self.SHOT, self.OTHER_PNG)])
        self.assertEqual(code, 1, codes)
        self.assertIn("APPROVED_BINARY_CHANGED", codes.get(self.SHOT, set()), codes)

    def test_with_no_base_the_ledger_admits_nothing(self) -> None:
        self._admit(self.ICON, self.DATA)
        self.base = "refs/heads/no-such-branch"
        self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA))

    def test_the_release_manifest_must_still_waive_the_file(self) -> None:
        self._admit(self.ICON, self.DATA)
        code, codes = self._local({**self.base_files, self.ICON: self.DATA}, self.base_components)
        self.assertEqual(code, 1, codes)
        self.assertIn("MAGIC", codes.get(self.ICON, set()), codes)

    def test_a_wrong_or_missing_manifest_pin_is_not_overruled(self) -> None:
        self._admit(self.ICON, self.DATA)
        for code, component in {
            "APPROVED_BINARY_CHANGED": self._component(self.ICON, self.OTHER_PNG),
            "APPROVED_BINARY_UNPINNED": self._component(self.ICON, self.DATA, pinned=False),
        }.items():
            with self.subTest(code):
                result, codes = self._local({**self.base_files, self.ICON: self.DATA},
                                            [*self.base_components, component])
                self.assertEqual((result, codes.get(self.ICON)), (1, {code, "MAGIC"}), codes)

    def test_only_a_regular_file_counts_as_admitted(self) -> None:
        self._admit(self.ICON, self.DATA)
        self._with(self.ICON, self.DATA)
        run_git(["update-index", "--chmod=+x", self.ICON], cwd=self.repo, check=True, capture_output=True)
        self.assertEqual(self._audit_index(), (0, {self.ICON: {"BINARY_ADMITTED"}}))
        blob = run_git(["rev-parse", f":{self.ICON}"], cwd=self.repo, check=True, capture_output=True,
                       text=True).stdout.strip()
        run_git(["update-index", "--cacheinfo", f"120000,{blob},{self.ICON}"], cwd=self.repo, check=True,
                capture_output=True)
        self._assert_not_admitted(self.ICON, self._audit_index())

    def test_every_byte_binding_of_every_admission_counts(self) -> None:
        first, second, page = "android/res/a.png", "android/res/c.png", "android/res/0-claim.xml"
        record = {**self.RECORD, "id": "made-up-set", "paths": [page, first, second]}
        self._write_ledger({"records": [self.RECORD, record]})
        self._admit(self.ICON, self.DATA)
        # The claim-bound path sorts first, so it comes before both byte bindings.
        self._admit_all({page: None, first: self.DATA, second: self.OTHER_PNG}, record)
        self.assertEqual(len(list(self.deltas.iterdir())), 2)
        binaries = {self.ICON: self.DATA, first: self.DATA, second: self.OTHER_PNG}
        self.assertEqual(
            self._local({**self.base_files, **binaries},
                        [*self.base_components, *(self._component(path, data) for path, data in binaries.items())]),
            (0, {path: {"BINARY_ADMITTED"} for path in binaries}))

    def test_only_a_byte_binding_whose_claim_the_ledger_still_makes_counts(self) -> None:
        self._admit(self.ICON, self.DATA, binding="claim")
        self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA))
        self._admit(self.ICON, self.DATA)
        for name, records in {
            "record gone": [],
            "record of another path": [{**self.RECORD, "paths": ["android/res/other.png"]}],
            "wildcard record": [{**self.RECORD, "paths": ["android/res/*"]}],
            "other record": [{**self.RECORD, "id": "made-up-other"}],
            "other licence": [{**self.RECORD, "upstream_license": "MIT"}],
            "other class": [{**self.RECORD, "classification": "generated-project-owned"}],
        }.items():
            with self.subTest(name):
                self._write_ledger({"records": records})
                self._assert_not_admitted(self.ICON, self._with(self.ICON, self.DATA))

    def test_the_staged_bytes_decide_not_the_working_file(self) -> None:
        self._admit(self.ICON, self.DATA)
        changed = self.DATA[:-1] + b"x"
        components = [*self.base_components, self._component(self.ICON, self.DATA)]
        self._commit({**self.base_files, self.ICON: self.DATA}, components)
        (self.repo / self.ICON).write_bytes(changed)
        self.assertEqual(self._audit_index()[0], 0)
        # Admitted bytes on disk vouch for nothing: other bytes are staged.
        self._commit({**self.base_files, self.ICON: changed}, components)
        (self.repo / self.ICON).write_bytes(self.DATA)
        self.assertEqual(self._audit_index()[0], 1)
        self._assert_not_admitted(self.ICON, self._audit_index("--worktree"))

    def test_a_ledger_that_cannot_be_used_stops_the_check(self) -> None:
        good = self._admit(self.ICON, self.DATA)
        self._commit(self.base_files, self.base_components)  # no new binary: the error does not wait for one
        self.assertEqual(self._audit_index(), (0, {}))
        variable = publish_audit.TRUSTED_LEDGER_ENV

        def stopped(name: str = "") -> None:
            """The check stops with an error that has ``name`` in it and no private location."""
            self.assertEqual(self._audit_index()[0], 2, self.output)
            self.assertIn(name, self.output)
            self.assertNotIn("Traceback", self.output)
            self.assertNotIn(self.outside.parent.name, self.output)

        elsewhere = self.outside / "alone.json"
        elsewhere.write_bytes(self.ledger.read_bytes())
        inside = self.repo / "authority" / self.ledger.name
        shutil.copytree(self.authority, inside.parent)
        for name, target, text in (
            ("missing", self.outside / "absent.json", "unavailable"),
            ("a folder", self.authority, "unavailable"),
            ("no admissions beside it", elsewhere, "policy-deltas-v4 cannot be read"),
            ("inside the audited tree", inside, "outside the repository"),
        ):
            with self.subTest(name), mock.patch.dict(os.environ, {variable: str(target)}):
                stopped(text)
        ledger, read_bytes = self.ledger.read_bytes(), Path.read_bytes
        for name, raw in {
            "empty": b"", "not JSON": b"{", "not UTF-8": b"\xff", "not an object": b"[]", "no records": b"{}",
            "records no list": b'{"records": {}}', "malformed record": b'{"records": [1]}',
            "repeated key": b'{"records": [], "records": []}',
        }.items():
            with self.subTest(name):
                self.ledger.write_bytes(raw)
                stopped("the ledger: ")
        self.ledger.write_bytes(ledger)
        for denied in (self.ledger, good):
            def refuse(path: Path, denied: Path = denied) -> bytes:
                if path.name == denied.name:
                    raise PermissionError(13, "denied", str(path))
                return read_bytes(path)

            with self.subTest("unreadable", file=denied.name), mock.patch.object(Path, "read_bytes", refuse):
                stopped(f"{denied.name} cannot be read")
        admission = good.read_bytes()
        for name, raw in {
            "malformed": b"{}", "a number too long to read": b'{"schema_version": ' + b"9" * 6000 + b"}",
            "a lone surrogate": admission.replace(b"banner.png", b"\\ud800.png"),
        }.items():
            with self.subTest("admission", name=name):
                good.write_bytes(raw)
                stopped(f"the admission {good.name}: ")
        with self.subTest("admission under another name"):
            good.write_bytes(admission)
            good.rename(self.deltas / f"{'0' * 64}.json")
            stopped(f"the admission {'0' * 64}.json is not stored")

    def test_admissions_that_lead_into_the_audited_tree_stop_the_check(self) -> None:
        self._admit(self.ICON, self.DATA)
        inside = self.repo / "deltas"
        self.deltas.rename(inside)
        if os.name == "nt":  # a junction needs no elevation
            made = subprocess.run(["cmd.exe", "/d", "/c", "mklink", "/J", str(self.deltas), str(inside)],
                                  capture_output=True, check=False).returncode == 0
        else:
            self.deltas.symlink_to(inside, target_is_directory=True)
            made = True
        if not made:
            self.skipTest("no junction can be made here")
        self.assertEqual(self._audit_index()[0], 2)
        self.assertIn("policy-deltas-v4 leads into the repository", self.output)

    def test_a_hosted_run_ignores_the_variable(self) -> None:
        self._admit(self.ICON, self.DATA)
        self._commit(self.base_files, self.base_components)
        with mock.patch.dict(os.environ, {"GITHUB_ACTIONS": "true"}), \
                mock.patch.object(publish_audit, "load_admitted_binaries") as load:
            hosted = self._audit_index()
            os.environ[publish_audit.TRUSTED_LEDGER_ENV] = str(self.outside / "absent.json")
            self.assertEqual(self._audit_index(), hosted)
            self.assertNotEqual(hosted[0], 2)
            load.assert_not_called()

    def test_the_variable_does_nothing_without_the_option(self) -> None:
        self._commit({**self.base_files, self.ICON: self.DATA},
                     [*self.base_components, self._component(self.ICON, self.DATA)])
        listing = run_git(["ls-files"], cwd=self.repo, check=True, capture_output=True, text=True).stdout.split()
        policy, export = hermetic_policy(self.outside, listing)
        argv = ["--repo-root", str(self.repo), "--tracked-only", "--policy", str(policy), "--export", str(export)]
        os.environ[publish_audit.TRUSTED_LEDGER_ENV] = str(self.outside / "absent.json")
        for extra, expected in (([], 0), (["--trusted-base", self.base], 0)):
            with self.subTest(extra=extra), contextlib.redirect_stdout(io.StringIO()), \
                    contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(publish_audit.main([*argv, *extra]), expected, err.getvalue())
                self.assertNotIn("BINARY_ADMITTED", err.getvalue())


class ByteBindingTests(unittest.TestCase):
    """Which new paths an admission must bind to their bytes rather than to their origin claim."""

    def test_waived_vfpu_and_binary_paths_need_their_bytes_bound(self) -> None:
        waived = {"docs/mark.svg": {"disposition": "approved_binary"},
                  "font/extra.pgf": {"disposition": "optional_excluded_if_unverified"},
                  "docs/page.md": {"disposition": "included"}}
        needs = publish_audit.requires_byte_binding
        self.assertTrue(needs("docs/mark.svg", b"<svg/>\n", waived))
        self.assertTrue(needs("font/extra.pgf", None, waived))
        self.assertTrue(needs("assets/vfpu/table.dat", b"text\n", {}))
        self.assertTrue(needs("docs/shot.png", b"\x89PNG\r\n\x1a\n", {}))
        self.assertTrue(needs("docs/data.bin", bytes([0x13, 0x37, 0x00, 0x01]) * 10, {}))
        # Known binary magic counts even when the rest of the file reads as text.
        self.assertTrue(needs("docs/readme.txt", b"MZ this file otherwise reads as plain text\n", {}))
        self.assertFalse(needs("docs/page.md", b"# Page\n", waived))
        self.assertFalse(needs("docs/other.md", None, {}))


class TrustedTreeAuditTests(unittest.TestCase):
    """The attest job's publication audit of a candidate's whole tree, run for real.

    The candidate is this checkout's committed tree, read from its objects through a scratch repository
    that borrows them; nothing is checked out. Seven candidates are audited with the command the workflow
    step runs (``--committed-tree``, the committed tree as ``--trusted-base``, the candidate's own profile
    as ``--policy``):

    * the tree as committed passes;
    * the tree plus an ``EBOOT.PBP`` fails;
    * the same plus an ``export-ignore`` line for that file fails with the same findings;
    * other bytes at the path of a binary the release manifest approves fail, whatever the candidate's
      manifest then says of that path: the pin kept, the pin moved, or the component no longer a waiver;
    * other bytes at the path of a VFPU table the base carries fail.

    Failing-before: no trusted job ran this audit, and ``--committed-tree`` read a ``git archive``, which
    the third candidate's ``.gitattributes`` line empties of the file. The binary waivers were applied by
    path, and the manifest is the candidate's own.

    The seven audits run side by side, each over every tracked file.
    """

    FORBIDDEN = b"\x00PBP\x00\x00\x01\x00" + bytes(64)
    OPAQUE = bytes([0x13, 0x37, 0x00, 0x01]) * 16  # binary, with no magic the audit knows
    # Reports the tools/ modules the audit loaded, so the protected list can be held to what really runs.
    WRAPPER = (
        "import atexit, json, os, runpy, sys\n"
        "tool = os.path.abspath(sys.argv[1])\n"
        "tools = os.path.dirname(tool)\n"
        "def report():\n"
        "    files = {os.path.abspath(module.__file__) for module in list(sys.modules.values())\n"
        "             if getattr(module, '__file__', None)}\n"
        "    local = sorted(os.path.relpath(path, os.path.dirname(tools)).replace(os.sep, '/')\n"
        "                   for path in files | {tool} if path.startswith(tools + os.sep))\n"
        "    sys.stderr.write('LOADED ' + json.dumps(local) + '\\n')\n"
        "atexit.register(report)\n"
        "sys.argv = sys.argv[1:]\n"
        "runpy.run_path(tool, run_name='__main__')\n"
    )
    results: dict[str, subprocess.CompletedProcess]
    approved: str
    table: str

    @classmethod
    def setUpClass(cls) -> None:
        root = Path(publish_audit.__file__).resolve().parents[1]
        try:
            head = run_git(["rev-parse", "--verify", "--quiet", "HEAD^{commit}"], cwd=root, check=True,
                           capture_output=True, text=True).stdout.strip()
            objects = run_git(["rev-parse", "--path-format=absolute", "--git-path", "objects"], cwd=root,
                              check=True, capture_output=True, text=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError) as error:
            raise unittest.SkipTest("needs this checkout's Git objects") from error
        scratch = tempfile.TemporaryDirectory(prefix="nk-tree-audit-")
        cls.addClassCleanup(scratch.cleanup)
        repo = Path(scratch.name) / "repo"
        repo.mkdir()
        run_git(["init", "-q"], cwd=repo, check=True, capture_output=True)
        (repo / ".git" / "objects" / "info" / "alternates").write_bytes(
            (Path(objects).as_posix() + "\n").encode("utf-8"))

        def git(*args: str, data: bytes | None = None, index: str = "probe-index") -> str:
            env = isolated_git_env(root=repo) | {
                "GIT_INDEX_FILE": str(repo / ".git" / index),
                "GIT_AUTHOR_NAME": "t", "GIT_AUTHOR_EMAIL": "t@example.invalid",
                "GIT_COMMITTER_NAME": "t", "GIT_COMMITTER_EMAIL": "t@example.invalid",
            }
            return subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True, input=data,
                                  env=env).stdout.decode("utf-8").strip()

        def commit(files: dict[str, bytes]) -> str:
            git("read-tree", f"{head}^{{tree}}")
            for path, data in files.items():
                blob = git("hash-object", "-w", "--stdin", data=data)
                git("update-index", "--add", "--cacheinfo", f"100644,{blob},{path}")
            return git("commit-tree", git("write-tree"), "-m", "probe")

        attributes = git("cat-file", "blob", f"{head}:.gitattributes").encode("utf-8")
        # A binary the committed release manifest approves, and the manifest with its pin moved.
        manifest = git("cat-file", "blob", f"{head}:assets/release_manifest.json")
        cls.approved, pin = min(
            (component["source_path"], component["hashes"]["sha256"])
            for component in json.loads(manifest)["components"]
            if component.get("disposition") == "approved_binary" and component["source_path"].endswith(".png")
        )
        repinned = manifest.replace(pin, hashlib.sha256(cls.FORBIDDEN).hexdigest())
        assert repinned != manifest
        document = json.loads(manifest)
        for component in document["components"]:
            if component.get("source_path") == cls.approved:
                component["disposition"] = "included"
        relabelled = (json.dumps(document, indent=2) + "\n").encode("utf-8")
        cls.table = min(path for path in git("ls-tree", "-r", "--name-only", head).splitlines()
                        if path.startswith("assets/vfpu/") and path.endswith(".dat"))
        candidates = {
            "clean": commit({}),
            "control": commit({"EBOOT.PBP": cls.FORBIDDEN}),
            "hidden": commit({"EBOOT.PBP": cls.FORBIDDEN,
                              ".gitattributes": attributes + b"\nEBOOT.PBP export-ignore\n"}),
            "swapped": commit({cls.approved: cls.FORBIDDEN}),
            "repinned": commit({cls.approved: cls.FORBIDDEN,
                                "assets/release_manifest.json": (repinned + "\n").encode("utf-8")}),
            "relabelled": commit({cls.approved: cls.OPAQUE, "assets/release_manifest.json": relabelled}),
            "table": commit({cls.table: cls.OPAQUE}),
        }
        # Every policy is written before any audit starts, so nothing in this loop can
        # raise once a child is running; _communicate_all reaps the children it starts.
        commands = {}
        for name, sha in candidates.items():
            policy = Path(scratch.name) / f"{name}.profile.json"
            policy.write_bytes(subprocess.run(
                ["git", "cat-file", "blob", f"{sha}:assets/public_source_profile.json"], cwd=repo, check=True,
                capture_output=True, env=isolated_git_env(root=repo)).stdout)
            # The command of the workflow step "Audit the candidate tree with the trusted publication audit".
            commands[name] = [
                sys.executable, "-c", cls.WRAPPER, str(Path(publish_audit.__file__)),
                "--repo-root", str(repo), "--committed-tree", sha, "--trusted-base", head,
                "--policy", str(policy), "--public-scope", "--provenance-self-consistency"]
        cls.results = _communicate_all(commands)

    def _findings(self, name: str, path: str = "EBOOT.PBP") -> set[str]:
        result = self.results[name]
        return {line.split(":", 2)[0] for line in (result.stdout + result.stderr).splitlines()
                if f": {path}: " in line}

    def test_the_committed_tree_passes(self) -> None:
        result = self.results["clean"]
        self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-2000:])
        self.assertIn("publication audit: OK", result.stdout + result.stderr)

    def test_a_forbidden_file_fails_the_trusted_audit(self) -> None:
        result = self.results["control"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertLessEqual({"MAGIC", "PATH", "POLICY_UNCLASSIFIED"}, self._findings("control"))

    def test_an_export_ignore_line_changes_nothing(self) -> None:
        result = self.results["hidden"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertEqual(self._findings("hidden"), self._findings("control"))
        self.assertLessEqual({"MAGIC", "PATH", "POLICY_UNCLASSIFIED"}, self._findings("hidden"))

    def test_an_executable_over_an_approved_binary_fails_the_trusted_audit(self) -> None:
        result = self.results["swapped"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertEqual(self._findings("swapped", self.approved), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_rewriting_the_pin_with_the_bytes_changes_nothing(self) -> None:
        result = self.results["repinned"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertEqual(self._findings("repinned", self.approved), self._findings("swapped", self.approved))
        self.assertEqual(self._findings("repinned", self.approved), {"MAGIC", "APPROVED_BINARY_CHANGED"})

    def test_only_a_waiver_the_base_records_covers_an_approved_binary(self) -> None:
        result = self.results["relabelled"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertEqual(self._findings("relabelled", self.approved), {"MAGIC_UNKNOWN"})

    def test_a_vfpu_table_is_exempt_only_as_the_file_the_base_carries(self) -> None:
        result = self.results["table"]
        self.assertEqual(result.returncode, 1, (result.stdout + result.stderr)[-2000:])
        self.assertEqual(self._findings("table", self.table), {"MAGIC_UNKNOWN"})

    def test_every_module_the_audit_really_loaded_is_a_protected_path(self) -> None:
        import ci_trust_verdict  # noqa: PLC0415

        root = Path(publish_audit.__file__).resolve().parents[1]
        loaded: set[str] = set()
        for result in self.results.values():
            (line,) = [line for line in result.stderr.splitlines() if line.startswith("LOADED ")]
            loaded |= set(json.loads(line[len("LOADED "):]))
        self.assertIn("tools/publish_audit.py", loaded)
        self.assertIn("tools/publication_policy.py", loaded)
        texts = [path.read_text(encoding="utf-8") for path in sorted((root / ".github" / "workflows").glob("*.y*ml"))]
        tree = {path: "x" for path in loaded}
        protected = ci_trust_verdict.protected_paths(tree, tree, texts)
        self.assertEqual(sorted(loaded - protected), [])


class CommunicateAllTests(unittest.TestCase):
    def test_a_failed_start_reaps_the_children_already_running(self):
        """The trusted-tree setup starts seven audits and reads them afterwards.

        Failing-before: a start that raised partway left the earlier children running,
        blocked on a full stdout pipe nobody drained, holding the scratch directory.
        """
        started: list[subprocess.Popen] = []
        real_popen = subprocess.Popen

        def popen(*args, **kwargs):
            if started:
                raise OSError("injected start failure")
            process = real_popen(*args, **kwargs)
            started.append(process)
            return process

        # The first child writes more than a pipe buffer holds, so it cannot exit
        # on its own until something reads its output.
        filler = [sys.executable, "-c", "import sys; sys.stdout.write('x' * (1 << 22))"]
        with mock.patch.object(subprocess, "Popen", popen):
            with self.assertRaisesRegex(OSError, "injected start failure"):
                _communicate_all({"first": filler, "second": filler})
        self.assertEqual(len(started), 1)
        self.assertIsNotNone(started[0].returncode, "the started child was left running")
        self.assertTrue(started[0].stdout.closed)


if __name__ == "__main__":
    unittest.main()
