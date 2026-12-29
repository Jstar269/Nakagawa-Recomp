# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Build helper for the ``nk_decrypt`` command-line boundary (issue #295).

Compiles the portable C99 decryption engine under ``src/core`` into a
cached helper binary (``package_cache.find_or_build_helper_tool``) that the Python tooling and the
test suite invoke. Game decryption refuses firmware before any key lookup.
Tests may replace the built-in game tables with a synthetic key file.
The separate Experimental psar-fonts command needs the native font reader
and the platform's private storage routines. It accepts no key file.
"""

from __future__ import annotations

import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from typing import IO, Callable, Optional, Union

from . import package_cache, plain_names

SOURCES = (
    "src/core/nk_shared_helpers.c",
    "src/core/nk_json.c",
    "src/core/nk_psp_crypto.c",
    "src/core/nk_psp_keystore.c",
    "src/core/nk_psp_builtin_keys.c",
    "src/core/nk_psp_aes.c",
    "src/core/nk_psp_sha1.c",
    "src/core/nk_psp_ec.c",
    "src/core/nk_psp_kirk.c",
    "src/core/nk_psp_prx.c",
    "src/core/nk_psp_kle.c",
    "src/core/nk_psp_inflate.c",
    "src/core/nk_psp_container.c",
    "src/core/nk_psp_amctrl.c",
    "src/core/nk_psp_lzrc.c",
    "src/core/nk_psp_npumdimg.c",
    "src/core/nk_decrypt_main.c",
)

CLI_SOURCES = SOURCES + (
    "src/core/nk_psp_psar_fonts.c",
    "src/core/nk_font.c",
    "src/rt/pgf_public.c",
    "src/core/nk_pgf_host.c",
    "src/core/nk_platform_win32.c" if os.name == "nt" else "src/core/nk_platform_posix.c",
)

HOST_LIBS = (
    ("-lshell32", "-lole32", "-luuid", "-lwinhttp", "-lbcrypt") if os.name == "nt" else ("-lm", "-pthread")
)


def _compiler() -> Optional[str]:
    return os.environ.get("CC") or shutil.which("gcc") or shutil.which("cc")


def find_or_build_tool(root: Union[Path, str],
                       user_data_root: Union[Path, str, None] = None, *, failed: Path | None = None) -> Path:
    """Return the built ``nk_decrypt`` binary, building it when its sources change.

    It is built below ``user_data_root``, or in ``root``'s ``build`` folder without one.
    """
    # The assembler and the linker it calls can't read every folder name on Windows (#5618).
    plain_names.use_for_tools()
    root = plain_names.NAMES.name(Path(root))
    cc = _compiler()
    if not cc:
        raise RuntimeError("no C compiler found (set CC or put gcc on PATH)")

    digest = hashlib.sha256()
    digest.update(plain_names.real_names(cc).encode("utf-8"))
    digest.update(repr(HOST_LIBS).encode("utf-8"))
    for rel in CLI_SOURCES:
        source = root / rel
        digest.update(rel.encode("utf-8"))
        digest.update(source.read_bytes())
    headers = list((root / "src" / "core").rglob("*.h"))
    headers.extend((root / "src" / "rt").glob("*.h"))
    for header in sorted(headers):
        rel = header.relative_to(root).as_posix()
        digest.update(rel.encode("utf-8"))
        digest.update(header.read_bytes())

    def build(_work: Path, out: Path) -> None:
        cmd = [cc, "-std=c99", "-O2", "-Wall", "-Wextra", "-I", str(root / "src" / "core")]
        cmd.extend(str(root / rel) for rel in CLI_SOURCES)
        cmd.extend(HOST_LIBS)
        cmd.extend(["-o", str(out)])
        proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
        if proc.returncode != 0:
            raise RuntimeError(
                "failed to build nk_decrypt (built-in decryption boundary):\n" + proc.stdout + proc.stderr
            )

    return package_cache.find_or_build_helper_tool(
        "nk_decrypt", digest.hexdigest(), root, user_data_root, build, failed=failed)


#: nk_decrypt's exit codes and the status word each one prints (print_diagnostic in
#: src/core/nk_decrypt_main.c): the decrypt codes docs/FAILURE_CODES.md documents.
EXIT_STATUS_CODES = {
    1: "IO_FAILURE",
    3: "KEY_REQUIRED",
    4: "MALFORMED_INPUT",
    5: "INTEGRITY_FAILURE",
    6: "KEY_FILE_INVALID",
    7: "UNSUPPORTED_SCHEME",
    8: "DECOMPRESS_FAILURE",
    9: "INTERNAL_ERROR",
    10: "FIRMWARE_OUT_OF_SCOPE",
    11: "CONTEXT_REQUIRED",
    12: "PSONE_CLASSIC_UNSUPPORTED",
    13: "CANCELLED",
}


def status_code(status: int) -> str | None:
    """The decrypt code for an nk_decrypt exit status; None for success.

    A status the engine does not define (its usage error, 2) is a defect in the caller and
    reads as INTERNAL_ERROR.
    """
    if status == 0:
        return None
    return EXIT_STATUS_CODES.get(status, "INTERNAL_ERROR")


def _run_tool_member(tool: Path, iso: Path, member: str, destination: Path,
                     user_data_root: Path | str) -> tuple[int, str]:
    """Decrypt one file of a disc image, which ``nk_decrypt`` reads out of the image itself.

    The engine, not this caller, establishes where the bytes came from: that is what lets it
    open the library modules a game ships on its own disc and still refuse the same bytes as a
    loose file (``nk_container_decrypt_disc_member``, src/core/nk_psp_container.h).
    """
    args = ["disc-member", "--iso", str(iso), "--member", member, "--out", str(destination)]
    # An Android disc image is an open file the helper takes over (iso_inspect).
    disc = (iso.fd,) if hasattr(iso, "fd") else ()
    if tool.stem == "nk_decrypt" and tool.parent.name.startswith("nk_decrypt-"):
        proc = package_cache.run_helper_tool(
            tool, args, lambda: find_or_build_tool(Path(__file__).resolve().parents[2],
                                                    user_data_root, failed=tool), errors="replace",
            pass_fds=disc)
    else:
        proc = subprocess.run([str(tool), *args], capture_output=True, text=True, errors="replace",
                              pass_fds=disc)
    lines = (proc.stdout + proc.stderr).strip().splitlines()
    return proc.returncode, lines[-1][-300:] if lines else ""


def _move_without_replacing(staged: Path, destination: Path) -> bool:
    """Put a finished file at ``destination`` unless something is there; whether it was put there.

    ``staged`` can still exist afterwards, for the caller to remove.
    """
    try:
        if os.name == "nt":
            os.rename(staged, destination)  # refuses a name that is taken, on Windows only
        else:
            os.link(staged, destination)
        return True
    except FileExistsError:
        return False
    except OSError:
        if os.name == "nt":
            raise
    # A drive without hard links: look right before the move, as the player does.
    if os.path.lexists(destination):
        return False
    os.replace(staged, destination)
    return True


def _write_whole(path: Path, data: bytes) -> None:
    """Put ``data`` at ``path`` as a new file that takes the name in one step.

    The name is never opened for writing, so nothing is written through a link there or into
    a file that has a second name, and a stopped write leaves the old file whole. A link under
    the name goes as the link it is; the file it names stays as it was.
    """
    handle, name = tempfile.mkstemp(prefix=f".{path.name}.", suffix=".tmp", dir=path.parent)
    try:
        with os.fdopen(handle, "wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    except BaseException:
        try:
            os.unlink(name)
        except OSError:
            pass
        raise


class StaleDecryptedCopyError(ValueError):
    """A copy decrypted from another disc's file could not be removed, so it must not be used."""

    boundary_code = "IO_FAILURE"


class OtherDiscCopyError(StaleDecryptedCopyError):
    """A look without changing anything (``check_only``) found a copy decrypted from another disc.

    ``name`` is the copy's: ``EBOOT.elf`` is the title's program, any other one a module.
    """

    def __init__(self, name: str, message: str) -> None:
        super().__init__(message)
        self.name = name


def _member_sha256(stream: IO[bytes], file_size: int, extent: tuple[int, int]) -> str:
    from . import iso_inspect as ii

    digest = hashlib.sha256()
    lba, count = extent
    for offset in range(0, count, 1 << 20):
        digest.update(ii._read_iso_extent(stream, file_size, lba, count, offset,
                                          min(1 << 20, count - offset)))
    return digest.hexdigest()


def _file_sha256(path: Path) -> str:
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def _may_hold_notes(out_dir: Path) -> bool:
    """False only when the folder is not there, or was listed and holds no note.

    A folder that can't be listed says nothing about what is in it, so the copies are then
    asked for by name: not seeing a note must never pass for there being none.
    """
    try:
        with os.scandir(out_dir) as entries:
            return any(entry.name.endswith(".source") for entry in entries)
    except (FileNotFoundError, NotADirectoryError):
        return False
    except OSError:
        return True


def renew_decrypted_copies(iso_path: Union[Path, str], user_data_root: Union[Path, str],
                           disc_id: str, *, check_only: bool = False) -> None:
    """Remove the copies decrypted from another disc with the same ID (#5583).

    For the start of a build only: ``decrypt_disc`` then makes them again from this disc.
    ``<copy>.source`` records the SHA-256 of the disc's file and of the copy as it was written
    (player_state.c writes the same line). What is the user's own stays: a copy without that
    record or changed since, and one whose file this disc does not hold. A copy that has a
    record and can't be compared with this disc (its record, the copy or the disc's file can't
    be read) raises ``StaleDecryptedCopyError`` like one that can't be removed: the build
    stops and never takes it for this disc's. With ``check_only`` nothing is removed, for a run
    that may not decrypt: a copy from another disc raises ``OtherDiscCopyError``, one of those.
    """
    from . import iso_inspect as ii

    out_dir = ii.decrypted_module_dir(user_data_root, disc_id)
    if out_dir is None or not _may_hold_notes(out_dir):
        return
    members: dict[str, tuple[str, ...]] = {"EBOOT.elf": ("PSP_GAME", "SYSDIR", "EBOOT.BIN")}
    iso = ii._plain_iso_path(Path(iso_path), user_data_root)
    try:
        # Plain ones too: the copy in the folder is preferred to the module on the disc.
        members.update((candidate["name"], tuple(candidate["members"][0]))
                       for candidate in ii.list_disc_module_candidates(iso))
    except ii.IsoInspectionError:
        pass  # the build stops at that boundary by itself
    size = iso.stat().st_size
    with iso.open("rb") as stream:
        for name, member in members.items():
            copy = out_dir / name
            record = copy.with_name(name + ".source")
            try:
                try:
                    match = re.fullmatch(rb"sha256:([0-9a-f]{64}) sha256:([0-9a-f]{64})\s*",
                                         record.read_bytes())
                    if match is None:
                        raise StaleDecryptedCopyError(
                            f"{name} may have been decrypted from another disc image with this disc ID "
                            f"and could not be checked: its record {record.name} is damaged. Remove both "
                            "files, then try again.")
                    if match[2].decode("ascii") != _file_sha256(copy):
                        continue
                except (FileNotFoundError, NotADirectoryError):
                    continue  # no record, or no copy: nothing here was decrypted by Nakagawa
                extent = ii._lookup_iso_file(stream, size, member)
                if extent is None or \
                        match[1].decode("ascii") == _member_sha256(stream, size, extent):
                    continue
                if check_only:
                    raise OtherDiscCopyError(
                        name, f"{name} was decrypted from another disc image with this disc ID. Run this "
                        "again without --no-decrypt to make it from this one.")
                copy.unlink()
            except (OSError, ii.IsoInspectionError) as exc:
                raise StaleDecryptedCopyError(
                    f"{name} may have been decrypted from another disc image with this disc ID "
                    f"and could not be checked or replaced: "
                    f"{getattr(exc, 'strerror', None) or exc}. Close the "
                    "program that uses it, then try again.") from exc


def decrypt_disc(iso_path: Union[Path, str], user_data_root: Union[Path, str], disc_id: str,
                 tool: Union[Path, str, Callable[[], Path], None] = None, *,
                 runner: Optional[Callable[[Path, Path], tuple[int, str]]] = None) -> list[dict]:
    """Decrypt a disc's encrypted executable and guest modules into its per-title folder.

    This is the player's disc check run from the tools, with the same engine: an encrypted
    ``EBOOT.BIN`` becomes ``titles/<disc>/decrypted/EBOOT.elf`` and each encrypted guest module
    keeps its own name there, where ``inspect_compatibility_preflight`` and the bring-up look
    for them. A file already there is kept, the person's own and one that came while the engine
    ran included: a usable one serves, and one that isn't usable is a row with status -1, code
    ``OUTPUT_EXISTS`` and the reason (#5957).
    Before a build, renew_decrypted_copies removes a project-made copy from another
    disc image with this ID. A decrypted file that fails the same check is not saved: status -1 and code
    ``VALIDATION_FAILURE``. Returns one row per encrypted file: the
    disc member, the name written, the engine's exit status (0 for a kept copy), its decrypt
    code (``status_code``; None on success) and its last message line. A kept copy's row also
    has ``kept`` set to True, so a caller can tell it from a file decrypted now. A file the engine
    refuses (a firmware refusal included) stays encrypted and the bring-up names that
    boundary. A member gone from the image after discovery is a row with status -1 and code
    ``DISC_DECRYPT_MEMBER_MISSING``; the other members are still decrypted.

    With ``tool``, the engine reads each member out of the image itself (``nk_decrypt
    disc-member``), so no encrypted copy is written anywhere. ``tool`` may be a function that
    returns the tool's path (``find_or_build_tool``): it is called only when a file has to be
    decrypted, so a plain disc, or one whose decrypted copies are all there, needs no compiler.
    A ``runner`` (the tests' seam) is instead handed a staged copy of the member under the
    per-title folder.
    """
    from . import iso_inspect as ii

    iso = Path(iso_path)
    out_dir = ii.decrypted_module_dir(user_data_root, disc_id)
    if out_dir is None:
        raise ValueError(f"{disc_id!r} is not a disc ID")
    iso = ii._plain_iso_path(iso, user_data_root)
    # member, its bytes (None when the engine reads them itself), staged input, output
    decrypt_member: Callable[[str, Optional[bytes], Path, Path], tuple[int, str]]
    if runner is None:
        if tool is None:
            raise ValueError("decrypt_disc needs the nk_decrypt tool or a runner")
        resolved: list[Path] = []
        engine = tool

        def decrypt_member(member: str, _blob: Optional[bytes], _encrypted: Path,
                           destination: Path) -> tuple[int, str]:
            if not resolved:
                resolved.append(Path(engine() if callable(engine) else engine))
            return _run_tool_member(resolved[0], iso, member, destination, user_data_root)
    else:
        staged_runner = runner

        def decrypt_member(_member: str, blob: Optional[bytes], encrypted: Path,
                           destination: Path) -> tuple[int, str]:
            assert blob is not None
            encrypted.write_bytes(blob)
            try:
                return staged_runner(encrypted, destination)
            finally:
                encrypted.unlink(missing_ok=True)

    size = iso.stat().st_size
    items: list[tuple[tuple[str, ...], str]] = []
    with iso.open("rb") as stream:
        extent = ii._lookup_iso_file(stream, size, ("PSP_GAME", "SYSDIR", "EBOOT.BIN"))
        if extent and extent[1] >= 4 and \
                ii._read_iso_extent(stream, size, extent[0], extent[1], 0, 4) in (b"~PSP", b"~SCE"):
            items.append((("PSP_GAME", "SYSDIR", "EBOOT.BIN"), "EBOOT.elf"))
    rows: list[dict] = []
    try:
        items += [(tuple(candidate["members"][0]), candidate["name"])
                  for candidate in ii.list_disc_module_candidates(iso)
                  if candidate["kind"] == "encrypted"]
    except ii.IsoInspectionError as exc:
        # A module set the intake refuses (two modules of one name, say) keeps its own named
        # boundary; the executable is still decrypted, so the bring-up reaches that boundary.
        rows.append({"member": None, "name": "(guest modules)", "status": -1,
                     "code": exc.boundary_code or "GUEST_MODULE_DISCOVERY_FAILED",
                     "message": str(exc)[:300]})
    if not items:
        return rows

    def existing(destination: Path, kind: str) -> dict:
        """The result for a name that is taken: the file there serves, or is named with why not."""
        found = ii._classify_decrypted_elf_file(destination, module=kind == "module")
        if found == "PLAIN_MIPS_ELF32":
            return {"status": 0, "code": None, "kept": True,
                    "message": "kept the decrypted copy already there"}
        reason = ("it is empty" if found == "EMPTY_OR_ZERO_FILLED"
                  else f"it isn't a working PSP {kind}")
        return {"status": -1, "code": "OUTPUT_EXISTS",
                "message": f"the file already at {destination} was kept, but it can't be used: "
                           f"{reason}. Replace or remove it, then try again"}

    out_dir.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="nk-decrypt-", dir=out_dir) as staging:
        for members, name in items:
            destination = out_dir / name
            module = name != "EBOOT.elf"
            kind = "module" if module else "program"
            row = {"member": "/".join(members), "name": name}
            source = destination.with_name(name + ".source")
            if os.path.lexists(destination):
                rows.append({**row, **existing(destination, kind)})
                continue
            with iso.open("rb") as stream:
                extent = ii._lookup_iso_file(stream, size, members)
                if extent is None:
                    # The image changed after discovery: this member keeps its own named
                    # refusal and the rest of the disc is still decrypted.
                    rows.append({**row, "status": -1, "code": "DISC_DECRYPT_MEMBER_MISSING",
                                 "message": "encrypted disc member disappeared after discovery"})
                    continue
                # The engine reads the member out of the image itself; only a runner is
                # handed the bytes.
                blob = None
                if runner is not None:
                    lba, count = extent
                    blob = ii._read_iso_extent(stream, size, lba, count, 0, count)
                member_sha256 = _member_sha256(stream, size, extent)
            staged_file = tempfile.NamedTemporaryFile(
                prefix=f".{destination.name}.", suffix=".tmp", dir=out_dir, delete=False
            )
            staged_output = Path(staged_file.name)
            staged_file.close()
            try:
                status, message = decrypt_member(row["member"], blob,
                                                 Path(staging) / (name + ".enc"), staged_output)
                code = status_code(status)
                if status == 0 and ii._classify_decrypted_elf_file(
                        staged_output, module=module) != "PLAIN_MIPS_ELF32":
                    status, code = -1, "VALIDATION_FAILURE"
                    message = f"the decrypted file isn't a working PSP {kind}, so it wasn't saved"
                result = {"status": status, "code": code, "message": message}
                if status == 0:
                    # Put the provenance note in place before the copy, but never replace a
                    # copy that appeared while the engine ran (#5957).
                    old_source = source.read_bytes() if source.is_file() else None
                    _write_whole(source, f"sha256:{member_sha256} "
                                         f"sha256:{_file_sha256(staged_output)}\n".encode("ascii"))
                    try:
                        moved = _move_without_replacing(staged_output, destination)
                    except BaseException:
                        if old_source is None:
                            source.unlink(missing_ok=True)
                        else:
                            _write_whole(source, old_source)
                        raise
                    if not moved:
                        if old_source is None:
                            source.unlink(missing_ok=True)
                        else:
                            _write_whole(source, old_source)
                        result = existing(destination, kind)
            finally:
                staged_output.unlink(missing_ok=True)
            rows.append({**row, **result})
    return rows
