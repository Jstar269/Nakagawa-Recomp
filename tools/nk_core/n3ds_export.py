# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Build for 3DS (Experimental, #4000): from a game's generated C to a folder for the SD card.

``nk_cli.py build-package --target n3ds`` checks the disc and generates the game's C as it does
for a PC build, then hands over to this module, which

1. finds the user's own devkitPro and a built SDL3 for the 3DS (``find_toolchain``). Nothing is
   downloaded or installed, and the computer's search path is neither needed nor changed: the
   tools are found by folder, and only the build's child processes get them on their path;
2. runs ``mk/lite_3ds.mk`` in a work folder that is kept, so a build that was stopped goes on
   where it was and a second build compiles only what changed (``build_application``);
3. writes ``<user data>/exports/n3ds/<DISC_ID>/sd/``, whose ``3ds`` folder the user copies to the
   SD card (``write_sd_folder``). The folder is swapped in whole: a build that is refused, a game
   too big for a 3DS program included, leaves the last export as it was. A file the user put in
   it, such as a save copied back from the console, goes along to the new one.

Everything here comes from the user's own disc and stays in their data folder (AGENTS.md
Section 5).
"""

from __future__ import annotations

from collections.abc import Callable, Collection, Iterator, Mapping
import contextlib
from dataclasses import dataclass
import errno
import filecmp
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import time

from . import iso_inspect, package_cache

#: The 3DS maps a program from 0x00100000, and its heap starts at 0x04000000.
CODE_WINDOW_BYTES = 0x04000000 - 0x00100000
#: Where the devkitPro installer puts its folder on Windows, and its packages on other systems.
WINDOWS_DEVKITPRO = Path("C:/devkitPro")
POSIX_DEVKITPRO = Path("/opt/devkitpro")
DEVKITPRO_ENV = "DEVKITPRO"
SDL3_ENV = "NK_N3DS_SDL3"

_ARM_PREFIX = "devkitARM/bin/arm-none-eabi-"
_ARM_TOOLS = ("gcc", "nm", "size", "readelf")
_HOST_TOOLS = ("tools/bin/3dsxtool", "tools/bin/smdhtool")
_LIBRARY_FILES = ("libctru/include/3ds.h", "libctru/lib/libctru.a", "libctru/default_icon.png")
_SDL3_FILES = ("include/SDL3/SDL.h", "lib/libSDL3.a")
#: The programs mk/lite_3ds.mk's recipes run besides the compiler.
_SHELL_TOOLS = ("sh", "awk", "cp", "cut", "grep", "mkdir", "mktemp", "rm", "rmdir", "sha256sum", "wc")
#: What make reads from the environment, and a host compiler's flags: none is for this build.
_OUTER_BUILD = ("MAKEFLAGS", "GNUMAKEFLAGS", "MFLAGS", "MAKEFILES", "MAKELEVEL",
                "CC", "CFLAGS", "LDFLAGS")
#: The list of the files an export wrote, beside its ``sd`` folder.
EXPORT_LIST = "nakagawa-export.json"
_COMPILED = re.compile(r' -c "([^"]+)" -o ')


class N3dsExportError(ValueError):
    """A build for 3DS that was refused, with its code (docs/FAILURE_CODES.md)."""

    def __init__(self, code: str, message: str):
        self.code = code
        super().__init__(f"{code}: {message}")


@dataclass(frozen=True)
class Toolchain:
    """The user's devkitPro folder, the SDL3 built for the 3DS, and what the child path needs."""

    devkitpro: Path
    sdl3: Path
    #: devkitPro's own POSIX tools on Windows; None where the system has them.
    shell_dir: Path | None


def export_root(user_root: Path, disc_id: str) -> Path:
    """The folder a disc's 3DS export is written to; ``sd`` inside it is the SD card's content."""
    return user_root / "exports" / "n3ds" / disc_id


def work_root(user_root: Path, disc_id: str) -> Path:
    """The build folder a disc's 3DS builds share."""
    return user_root / "cache" / "n3ds" / disc_id


def _program(folder: Path, name: str, windows: bool) -> Path:
    return folder / (name + (".exe" if windows else ""))


def _find_devkitpro(environ: Mapping[str, str], windows: bool, default: Path) -> Path:
    looked: list[Path] = []
    named = environ.get(DEVKITPRO_ENV, "").strip()
    # devkitPro's Windows installer sets DEVKITPRO to /opt/devkitpro, a name only its own shell
    # knows. Windows would read it as a folder on the current drive.
    if named and not (windows and named.startswith("/")):
        looked.append(Path(named))
    if default not in looked:
        looked.append(default)
    for folder in looked:
        if folder.is_dir():
            return folder
    raise N3dsExportError(
        "N3DS_DEVKITPRO_MISSING",
        "devkitPro was not found in " + " or ".join(str(folder) for folder in looked) +
        ". Install devkitPro with its 3DS Development package, then build again.",
    )


def find_toolchain(sdl3: Path | None, environ: Mapping[str, str], *, windows: bool,
                   default: Path | None = None) -> Toolchain:
    """The tools a 3DS build uses, or a refusal that names what is missing.

    ``default`` is the folder looked at after ``DEVKITPRO`` (the installer's own by default).
    """
    if default is None:
        default = WINDOWS_DEVKITPRO if windows else POSIX_DEVKITPRO
    devkitpro = _find_devkitpro(environ, windows, default)
    shell_dir = devkitpro / "msys2" / "usr" / "bin" if windows else None
    missing = [
        str(path.relative_to(devkitpro).as_posix()) for path in (
            *(_program(devkitpro, _ARM_PREFIX + name, windows) for name in _ARM_TOOLS),
            *(_program(devkitpro, name, windows) for name in _HOST_TOOLS),
            *(devkitpro / name for name in _LIBRARY_FILES),
            *(_program(shell_dir, name, windows) for name in _SHELL_TOOLS if shell_dir),
        ) if not path.is_file()
    ]
    if missing:
        raise N3dsExportError(
            "N3DS_DEVKITPRO_INCOMPLETE",
            f"devkitPro in {devkitpro} lacks {', '.join(missing)}. "
            "Install its 3DS Development package, then build again.",
        )
    if shell_dir is None:
        absent = [name for name in _SHELL_TOOLS if not shutil.which(name, path=environ.get("PATH"))]
        if absent:
            raise N3dsExportError(
                "PACKAGE_TOOLCHAIN_MISSING",
                f"{', '.join(absent)} not found on PATH. Install it from your system's packages, "
                "then build again.",
            )
    named = sdl3 or (Path(environ[SDL3_ENV]) if environ.get(SDL3_ENV) else None)
    if named is None:
        raise N3dsExportError(
            "N3DS_SDL3_MISSING",
            f"no SDL3 for the 3DS was named. Pass its folder with --n3ds-sdl3 or {SDL3_ENV}.",
        )
    absent = [name for name in _SDL3_FILES if not (named / name).is_file()]
    if absent:
        raise N3dsExportError(
            "N3DS_SDL3_MISSING",
            f"the SDL3 folder {named} lacks {', '.join(absent)}. Name an SDL3 built for the 3DS.",
        )
    return Toolchain(devkitpro.resolve(), named.resolve(), shell_dir)


def child_environment(toolchain: Toolchain, environ: Mapping[str, str]) -> dict[str, str]:
    """The environment of the build's own processes; the caller's is not changed."""
    environment = dict(environ)
    for name in _OUTER_BUILD:
        environment.pop(name, None)
    environment[DEVKITPRO_ENV] = toolchain.devkitpro.as_posix()
    if toolchain.shell_dir is not None:
        # First, so that make takes devkitPro's sh and the recipes its tools, whatever else is there.
        environment["PATH"] = os.pathsep.join(
            part for part in (str(toolchain.shell_dir), environ.get("PATH", "")) if part)
    return environment


def _toolchain_inputs(toolchain: Toolchain) -> Iterator[tuple[Path, str]]:
    """Every file outside our sources that decides what the program is, as its folder and name."""
    for folder, parts in (
        (toolchain.sdl3, ("include", "lib")),
        (toolchain.devkitpro / "libctru", ("include", "lib")),
        # The C library, GCC's own, the compiler's programs, and the assembler and the linker.
        (toolchain.devkitpro / "devkitARM",
         ("arm-none-eabi/include", "arm-none-eabi/lib", "arm-none-eabi/bin", "lib/gcc", "libexec")),
    ):
        for part in parts:
            for path in sorted((folder / part).rglob("*")):
                name = path.relative_to(folder).as_posix()
                # The build compiles C only. The C++ headers are most of devkitARM's files.
                if path.is_file() and not name.startswith("arm-none-eabi/include/c++/"):
                    yield folder, name
    for name in (*(_ARM_PREFIX + name for name in _ARM_TOOLS), *_HOST_TOOLS):
        for program in (name, f"{name}.exe"):
            if (toolchain.devkitpro / program).is_file():
                yield toolchain.devkitpro, program


def input_digest(root: Path, toolchain: Toolchain) -> str:
    """One name for our sources, the libraries in the program and the tools that build it.

    File dates cannot tell what changed: a release dates its files at the source commit. Nor can
    the compiler's version, which a new devkitARM can share with the last one.
    """
    digest = hashlib.sha256()
    digest.update(package_cache.source_tree_digest(root, ("src", "third_party")).encode("ascii"))
    for folder, name in _toolchain_inputs(toolchain):
        digest.update(name.encode("utf-8") + b"\0")
        with (folder / name).open("rb") as stream:
            digest.update(hashlib.file_digest(stream, "sha256").digest())
    return digest.hexdigest()


def require_psp_ram(iso_path: Path) -> None:
    """Refuse a game that asks for the PSP's extended memory, which a 3DS program cannot give.

    The console refuses such a game when it starts (src/rt/driver.c lite_check_sfo_result); this
    says so before the long build.
    """
    with Path(iso_path).open("rb") as stream:
        size = os.fstat(stream.fileno()).st_size
        extent = iso_inspect._lookup_param_sfo(stream, size)
        if extent is None:
            raise N3dsExportError("N3DS_DISC_UNREADABLE", "the disc image has no PARAM.SFO.")
        iso_inspect._check_param_sfo_size(extent[1])
        stream.seek(extent[0] * iso_inspect.SECTOR_SIZE)
        facts = iso_inspect.parse_param_sfo(stream.read(extent[1]))
    if facts.get("MEMSIZE", "0") not in ("", "0"):
        raise N3dsExportError(
            "N3DS_PSP_64M_RAM_REQUIRED",
            "this game asks for the 64 MB of memory of a later PSP. "
            "A 3DS build has room for 32 MB only.",
        )


def title_for_disc(manifest: Mapping[str, object], disc_id: str) -> dict[str, object]:
    """The manifest of this one disc: a 3DS build accepts one disc ID, that of the user's disc."""
    disc = manifest.get("disc")
    if not isinstance(disc, Mapping):
        raise N3dsExportError("N3DS_DISC_UNREADABLE", "the game's title file names no disc.")
    own = {key: value for key, value in disc.items() if key != "compatible_revisions"}
    own["id"] = disc_id
    return {**manifest, "disc": own}


def display_title(title: str, disc_id: str) -> str:
    """The game's name for the Homebrew Launcher, in characters that make and sh pass unchanged."""
    plain = re.sub(r"[^A-Za-z0-9 .,:!+&()'_-]+", " ", title).replace("'", "")
    plain = " ".join(plain.split())[:63].strip()
    return plain or disc_id


def take_generated_code(stage: Path, build_dir: Path) -> None:
    """Bring the generated C in ``build_dir`` up to ``stage``, leaving equal files untouched.

    An unchanged file keeps its time, so make compiles only what changed. Units the game no
    longer has are removed, because the makefile compiles every unit it finds.
    """
    build_dir.mkdir(parents=True, exist_ok=True)
    wanted = {path.relative_to(stage) for path in stage.rglob("*") if path.is_file()}
    for relative in sorted(wanted):
        source, target = stage / relative, build_dir / relative
        if target.is_file() and filecmp.cmp(source, target, shallow=False):
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        partial = target.with_name(target.name + ".partial")
        shutil.copyfile(source, partial)
        os.replace(partial, target)
    for pattern in ("*_recomp*.c", "nk_lib_*.c"):
        for path in build_dir.glob(pattern):
            if path.relative_to(build_dir) not in wanted:
                path.unlink()


def make_command(make: str, toolchain: Toolchain, *, game: str, work: Path, manifest: Path,
                 python: str, jobs: int, title: str, inputs: str) -> list[str]:
    """The one make call that builds the application and the project's fonts."""
    return [
        make, "--no-print-directory", f"-j{jobs}", "-f", "mk/lite_3ds.mk",
        "LITE_TITLE=1",
        f"GAME_NAME={game}",
        f"BUILD_ROOT={work.as_posix()}",
        f"BUILD_DIR={(work / 'generated').as_posix()}",
        f"TITLE_MANIFEST={manifest.as_posix()}",
        f"DEVKITPRO={toolchain.devkitpro.as_posix()}",
        f"LITE_CTRU={(toolchain.devkitpro / 'libctru').as_posix()}",
        f"LITE_SDL_PREFIX={toolchain.sdl3.as_posix()}",
        f"LITE_SMDH_TITLE={title}",
        f"LITE_INPUT_DIGEST={inputs}",
        f"PYTHON={python}",
        "lite-3ds", "project-fonts",
    ]


def refusal_from_output(output: str) -> N3dsExportError | None:
    """The build's own size refusals, which are about the game and not a compile error."""
    window = re.search(r"LITE_CODE_WINDOW_EXCEEDED: (\d+) of (\d+) bytes", output)
    if window:
        # Rounded apart, so that a game one page too big does not read "needs 66.1, room for 66.1".
        needed = math.ceil(int(window.group(1)) / 100_000) / 10
        room = math.floor(int(window.group(2)) / 100_000) / 10
        return N3dsExportError(
            "N3DS_CODE_WINDOW_EXCEEDED",
            f"this game is too big for a 3DS program: its code needs {needed:.1f} MB and a 3DS "
            f"program has room for {room:.1f} MB. No files were written for the SD card.",
        )
    if "LITE_MEMORY_BUDGET_EXCEEDED" in output:
        return N3dsExportError(
            "N3DS_MEMORY_BUDGET_EXCEEDED",
            "this game needs more memory than a New 3DS gives a program. "
            "No files were written for the SD card.",
        )
    return None


def build_application(command: list[str], *, root: Path, environment: Mapping[str, str],
                      log: Callable[[str], None],
                      compiled: Callable[[int, str], None]) -> tuple[int, str]:
    """Run make; returns its exit status and output. ``compiled`` is told of each file it starts."""
    lines: list[str] = []
    count = 0
    with subprocess.Popen(command, cwd=root, env=dict(environment), stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          errors="replace") as process:
        assert process.stdout is not None
        for line in process.stdout:
            log(line)
            lines.append(line)
            unit = _COMPILED.search(line)
            if unit:
                count += 1
                compiled(count, Path(unit.group(1)).name)
    return process.returncode, "".join(lines)


@dataclass(frozen=True)
class SdContent:
    """What one export puts on the SD card."""

    disc_id: str
    application: Path
    disc_image: Path
    program: Path
    fonts: Path
    modules: Path | None

    def files(self) -> list[tuple[Path, str]]:
        """Each source file and its place on the card (docs/PLATFORM_PORTABILITY.md)."""
        game = f"3ds/nakagawa-lite/{self.disc_id}"
        rows = [
            (self.application, f"3ds/{self.disc_id}/{self.disc_id}.3dsx"),
            (self.disc_image, f"{game}/disc.iso"),
            (self.program, f"{game}/program.bin"),
        ]
        if self.modules is not None:
            rows += [(path, f"{game}/modules/{path.name}")
                     for path in sorted(self.modules.iterdir()) if path.is_file()]
        # Each font goes with its licence text and its manifest.
        rows += [(path, f"3ds/nakagawa-lite/fonts/{path.name}")
                 for path in sorted(self.fonts.iterdir())
                 if path.is_file() and path.suffix in (".pgf", ".json", ".txt")]
        return rows

    def export_files(self) -> list[tuple[Path, str]]:
        """The same files, each with its place in the export folder."""
        return [(source, f"sd/{place}") for source, place in self.files()]

    def size(self) -> int:
        return sum(source.stat().st_size for source, _place in self.files())


def _is_link(path: Path) -> bool:
    return path.is_symlink() or path.is_junction()


def users_own(destination: Path, places: Collection[str] = ()) -> list[Path]:
    """What an export folder holds that no export wrote: files, links and empty folders.

    A save copied back from the console is the usual case. An export lists the files it wrote.
    Without that list, a file in one of ``places``, those of the new export, counts as an old
    export's, and everything else as the user's.
    """
    try:
        written = {str(place) for place in
                   json.loads((destination / EXPORT_LIST).read_text(encoding="utf-8"))}
    except (OSError, ValueError, TypeError):
        written = set(places)
    own: list[Path] = []

    def visit(folder: Path) -> None:
        for path in sorted(folder.iterdir()):
            relative = path.relative_to(destination)
            if path.is_dir() and not _is_link(path) and any(path.iterdir()):
                visit(path)
            # An export writes files only: a link or a folder in the place of one is the user's.
            elif _is_link(path) or path.is_dir() or (
                    relative.as_posix() not in written and relative != Path(EXPORT_LIST)):
                own.append(relative)

    if destination.is_dir():
        visit(destination)
    return own


def users_own_size(destination: Path, places: Collection[str] = ()) -> int:
    """The bytes a new export needs for the files it takes along from the last one."""
    return sum(path.stat().st_size
               for path in map(destination.joinpath, users_own(destination, places))
               if path.is_file())


def _take_users_own(destination: Path, partial: Path, places: Collection[str]) -> list[Path]:
    """Copy the user's own files from the last export into the new one, each to the same place.

    Returns their places. Each copy is on the drive before its read-only mark comes along.
    """
    taken: list[Path] = []
    for relative in users_own(destination, places):
        source, target = destination / relative, partial / relative
        folder = source.is_dir()
        in_the_way = _is_link(source) or (target.exists() and not folder)
        if not in_the_way:
            try:
                (target if folder else target.parent).mkdir(parents=True, exist_ok=True)
            except (FileExistsError, NotADirectoryError):  # a folder in the place of a new file
                in_the_way = True
        if in_the_way:
            raise N3dsExportError(
                "N3DS_EXPORT_FILE_IN_THE_WAY",
                f"{source} isn't from Nakagawa. "
                "Move it out of the export folder, then build again.",
            )
        if not folder:
            shutil.copyfile(source, target)
            _flush_file(target)
            shutil.copystat(source, target)
        taken.append(relative)
    return taken


def _replaced_mark(previous: Path) -> Path:
    """The empty file that says a folder moved aside is no longer needed.

    It is written once the new export is in place with the user's files, before the old one is
    deleted, and goes after it. A folder without one can hold the only copy of a save, because a
    build was stopped in its swap. No build deletes such a folder.
    """
    return previous.with_name(previous.name.replace(".previous-", ".replaced-"))


def _make_deletable(folder: Path) -> None:
    """Clear the read-only flag that came along with a user's file; Windows would keep the file.

    A link, a folder junction included, is left as it is and not gone below: what it points to is
    outside the folder (#6084).
    """
    if _is_link(folder):
        return
    folder.chmod(folder.stat().st_mode | (stat.S_IRWXU if folder.is_dir() else stat.S_IWUSR))
    if folder.is_dir():
        for path in folder.iterdir():
            _make_deletable(path)


def _flush_file(path: Path) -> None:
    """Have the drive hold ``path``'s bytes, not only its cache (#6084)."""
    with path.open("r+b") as opened:
        os.fsync(opened.fileno())


def _flush_folder(path: Path) -> None:
    """Have the drive hold the names in ``path``. Windows has no handle on a folder for this."""
    if os.name == "nt":
        return
    descriptor = None
    try:
        descriptor = os.open(path, os.O_RDONLY)
        os.fsync(descriptor)
    except OSError as error:
        # Some drives can flush files but cannot confirm a folder's names (#6199).
        if error.errno not in (errno.EINVAL, errno.ENOTSUP, errno.EOPNOTSUPP):
            raise
    finally:
        if descriptor is not None:
            os.close(descriptor)


def _size_text(size: int) -> str:
    for unit, factor in (("GiB", 1024 ** 3), ("MiB", 1024 ** 2), ("KiB", 1024)):
        if size >= factor:
            return f"{size / factor:.1f} {unit}"
    return f"{size} B"


def _folder_size(folder: Path) -> int:
    """The bytes of the files in ``folder``, not counting what a link points to."""
    total = 0
    for path in folder.iterdir():
        if _is_link(path):
            continue
        total += _folder_size(path) if path.is_dir() else path.stat().st_size
    return total


#: The note for an export no build deletes (#6084, the owner's wording of 2026-12-28).
EARLIER_EXPORT_KEPT = ("An earlier export was kept in {folder} ({size}). "
                       "Check it for saves or other files you want before deleting it.")


def _restore_stopped_swap(destination: Path, move: Callable[[Path, Path], None]) -> None:
    """Put the last export back when a build was stopped between the two renames of its swap."""
    whole = [folder for folder in destination.parent.glob(f".{destination.name}.previous-*")
             if not _replaced_mark(folder).exists()]
    if whole and not destination.exists():
        move(max(whole, key=lambda folder: folder.name), destination)


def write_sd_folder(content: SdContent, destination: Path,
                    move: Callable[[Path, Path], None] = os.replace,
                    log: Callable[[str], None] = lambda _line: None) -> int:
    """Write the export beside the last one and swap it in whole; returns its size in bytes.

    ``move`` renames a folder, and may try again while a virus scanner has a file in it open.
    """
    parent = destination.parent
    parent.mkdir(parents=True, exist_ok=True, mode=0o700)

    def name_kept(folder: Path) -> None:
        try:
            kept = _size_text(_folder_size(folder))
        except OSError:
            kept = "size not read"
        log("N3DS_EARLIER_EXPORT_KEPT: " + EARLIER_EXPORT_KEPT.format(folder=folder, size=kept))

    _restore_stopped_swap(destination, move)
    for leftover in parent.glob(f".{destination.name}.p*-*"):
        if ".previous-" in leftover.name and not _replaced_mark(leftover).exists():
            # The user made the folder again after a stopped swap, or a build was stopped after its
            # swap and before its mark.
            name_kept(leftover)
            continue
        # One that a program still has open waits for the next build.
        with contextlib.suppress(OSError):
            if _is_link(leftover):  # the export folder the user made a link: only the link goes
                leftover.unlink()
                continue
            _make_deletable(leftover)
            shutil.rmtree(leftover)
    for mark in parent.glob(f".{destination.name}.replaced-*"):
        if not mark.with_name(mark.name.replace(".replaced-", ".previous-")).exists():
            with contextlib.suppress(OSError):
                mark.unlink()
    stamp = f"{time.time_ns():020}"
    partial = parent / f".{destination.name}.partial-{stamp}"
    previous = parent / f".{destination.name}.previous-{stamp}"
    mark = _replaced_mark(previous)
    try:
        rows = content.export_files()
        places = [place for _source, place in rows]
        for source, place in rows:
            target = partial / place
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(source, target)
        (partial / EXPORT_LIST).write_text(json.dumps(places, indent=1) + "\n", encoding="utf-8")
        _flush_file(partial / EXPORT_LIST)
        taken = _take_users_own(destination, partial, places)
        size = sum(path.stat().st_size for path in (partial / "sd").rglob("*") if path.is_file())
        if destination.exists():
            move(destination, previous)
        try:
            move(partial, destination)
        except BaseException:
            if previous.exists():
                move(previous, destination)
            raise
        if previous.exists():
            # The user's files and the swap reach the drive before the mark lets the old export go.
            # Each folder on the way to a file holds the name of the next one.
            try:
                for folder in sorted({destination / above for relative in taken for above in relative.parents}
                                     | {destination, parent}):
                    _flush_folder(folder)
                mark.touch()
            except OSError:
                if not mark.exists():   # with its mark there, the next build deletes it
                    name_kept(previous)
                return size
            # The new export is whole on the drive from here. Without its mark there, an old one
            # that a power cut left half deleted would be named as whole: the next build takes it.
            try:
                _flush_folder(parent)
            except OSError:
                return size
    finally:
        shutil.rmtree(partial, ignore_errors=True)
    if not mark.exists():
        return size
    with contextlib.suppress(OSError):
        if _is_link(previous):
            previous.unlink()
        else:
            _make_deletable(previous)
    shutil.rmtree(previous, ignore_errors=True)
    if not previous.exists():
        with contextlib.suppress(OSError):
            mark.unlink()
    return size
