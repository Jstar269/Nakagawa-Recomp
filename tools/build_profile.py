#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Hash and record the build identities the native build depends on.

Two kinds of identity live here, both answering "has an input to this
target changed?": compiler/flag profiles, and the operator-supplied guest
input pathnames described below.

A third is the application's own identity (#3395, "Application identity" below):
the display name and application ID of a renamed build, validated once here for
the Makefile, CMake and the release tools (the ``app-identity`` subcommand).

Fail-closed transport and resolution of operator-supplied build input paths.

Guest-image pathnames (GAME_ELF, GAME_PSP_HEADER, GAME_EXTRA_ELFS) come from
operator/build configuration.  They are legal filenames, and on Windows a legal
filename may contain characters that a command interpreter treats as syntax:
`&` and `^` and `|` split or escape under cmd.exe, `%VAR%` expands under
cmd.exe, and `$VAR`, backtick, `'`, `"` expand under sh.  Interpolating such a
pathname into Make recipe command text therefore both truncates the path the
tool receives and hands the interpreter tokens taken from pathname data.

The build transports these values through the *process environment* instead, so
no pathname byte ever reaches a command interpreter as syntax.  This module is
the single resolution contract shared by every tool that consumes them, so the
five consumers do not drift into five slightly different argument contracts.

Two Make-level caveats this module cannot repair, and which callers must not
paper over (see tools/test_build_truth.py::GuestInputTransportTests):

* GNU Make expands `$` in a command-line variable value before this module
  ever sees it: `GAME_ELF=a$b.elf` reaches the environment as `a.elf`.
* mingw32 GNU Make transports its command line through the ANSI code page, so
  a pathname outside that code page arrives transliterated (CJK becomes `?`).

Both corrupt the value inside Make, upstream of the environment.  The
resolution below fails closed on the resulting nonexistent path rather than
silently opening a different file.

The `stamp` subcommand exists so Make can keep a real dependency edge on an
input whose *name* it cannot safely parse.  Make's prerequisite list is
whitespace-delimited and glob-expanded, so a pathname containing a space, or
one containing `[`/`]`/`*`/`?`, cannot be carried there faithfully.  The stamp
is a fixed, metacharacter-free path under the build directory whose *contents*
record the input's identity, so freshness is preserved for every pathname shape
instead of the dependency being dropped.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Mapping
import uuid


def _command_words(command: str) -> list[str]:
    """Split a compiler command into words without eating a Windows path's backslashes.

    POSIX splitting reads ``\\`` as an escape, so a Windows path such as
    ``Python313\\python.exe`` under a drive root would lose every separator. A command that
    names an existing file is one word; on Windows the rest splits the way cmd.exe quotes (a
    quoted compiler path with a space in it, then ``-m64``, is two words).
    """
    if Path(command).is_file():
        return [command]
    if os.name != "nt":
        return shlex.split(command, posix=True)
    words = shlex.split(command, posix=False)
    return [word[1:-1] if len(word) >= 2 and word[0] == word[-1] == '"' else word for word in words]


def compiler_identity(command: str) -> dict[str, str]:
    """Return stable identity data for a compiler command."""
    words = _command_words(command)
    if not words:
        raise ValueError("compiler command is empty")
    executable = shutil.which(words[0]) or words[0]
    try:
        proc = subprocess.run(
            [executable, *words[1:], "--version"],
            check=False,
            capture_output=True,
            text=True,
            timeout=15,
        )
        version = (proc.stdout + proc.stderr).strip()
    except (OSError, subprocess.TimeoutExpired) as exc:
        version = f"unavailable: {type(exc).__name__}: {exc}"
    return {
        "command": command,
        "executable": str(Path(executable).resolve()) if Path(executable).exists() else executable,
        "version": version,
    }


def file_content_identity(path: str) -> dict[str, str]:
    """Return a stable, content-based identity for a profile source file."""
    source = Path(path)
    return {
        "path": source.as_posix(),
        "sha256": hashlib.sha256(source.read_bytes()).hexdigest(),
    }


def profile_payload(
    compiler: str, entries: list[str], files: list[str] | None = None
) -> dict:
    # The serialized profile mixes compiler metadata, entry strings and file rows.
    payload: dict[str, object] = {
        "compiler": compiler_identity(compiler),
        "entries": entries,
    }
    if files:
        payload["files"] = [file_content_identity(path) for path in files]
    return payload


def profile_hashes(
    profiles: list[tuple[str, list[str]]], files: list[str] | None = None
) -> list[str]:
    """Hash several profiles while reusing their common compiler and file identities."""
    compiler_identities: dict[str, dict[str, str]] = {}
    file_identities: dict[str, dict[str, str]] = {}
    digests: list[str] = []
    for compiler, entries in profiles:
        if compiler not in compiler_identities:
            compiler_identities[compiler] = compiler_identity(compiler)
        payload: dict[str, object] = {
            "compiler": compiler_identities[compiler],
            "entries": entries,
        }
        if files:
            identities: list[dict[str, str]] = []
            for path in files:
                if path not in file_identities:
                    file_identities[path] = file_content_identity(path)
                identities.append(file_identities[path])
            payload["files"] = identities
        digests.append(profile_hash(payload))
    return digests


def profile_hash(payload: dict) -> str:
    encoded = json.dumps(payload, sort_keys=True, separators=(",", ":")).encode("utf-8")
    return hashlib.sha256(encoded).hexdigest()[:20]


def put_in_place(path: Path | str, data: bytes) -> None:
    """Write a file that several builds share: under a name of its own, then renamed in one step.

    A reader finds the old file or the whole new one, never a part of it. Windows refuses to
    replace a file another process has open. Where that file already holds these bytes, as when
    two builds make the same font, only its time is renewed, which is what Make looks at;
    otherwise, or while it can't be read either, the rename is tried again for about two seconds.
    """
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(f"{path.name}.{uuid.uuid4().hex}.tmp")
    try:
        with temporary.open("wb") as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        for attempts_left in range(20, -1, -1):
            try:
                os.replace(temporary, path)
                return
            except PermissionError:
                try:
                    if path.read_bytes() == data:
                        os.utime(path)
                        return
                except OSError:
                    pass
                if not attempts_left:
                    raise
                time.sleep(0.1)
    finally:
        temporary.unlink(missing_ok=True)


def record_profile(path: Path, section: str, payload: dict) -> None:
    document: dict = {"schema_version": 1, "sections": {}}
    if path.is_file():
        document = json.loads(path.read_text(encoding="utf-8"))
        if document.get("schema_version") != 1 or not isinstance(document.get("sections"), dict):
            raise ValueError(f"unsupported build-profile manifest: {path}")
    document["sections"][section] = {
        "profile_hash": profile_hash(payload),
        **payload,
    }
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(
        "w", encoding="utf-8", newline="\n", dir=path.parent, delete=False
    ) as handle:
        json.dump(document, handle, indent=2, sort_keys=True)
        handle.write("\n")
        temporary = Path(handle.name)
    os.replace(temporary, path)


def activate_stamp(
    path: Path,
    stale_glob: str,
    digest: str,
    invalidate: list[Path] | None = None,
    invalidate_globs: list[str] | None = None,
) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    expected_line = f"# build profile {digest}\n"
    if path.is_file() and path.read_text(encoding="ascii") == expected_line:
        # GNU Make executes recipes that remake included makefiles even under -n,
        # and the manager uses -Bnwk to refresh compile_commands.json. A forced
        # same-profile recipe must therefore be a true no-op, not an invalidation.
        for stale in path.parent.glob(stale_glob):
            if stale != path:
                stale.unlink(missing_ok=True)
        return
    for target in invalidate or []:
        target.unlink(missing_ok=True)
    for pattern in invalidate_globs or []:
        pattern_path = Path(pattern)
        for target in pattern_path.parent.glob(pattern_path.name):
            target.unlink(missing_ok=True)
    for stale in path.parent.glob(stale_glob):
        if stale != path:
            stale.unlink(missing_ok=True)
    # A comment-only file is safe to use as a GNU Make included makefile. When a
    # profile changes, Make creates it, restarts parsing, and sees invalidated
    # objects as absent before deciding which targets are current.
    path.write_text(expected_line, encoding="ascii")


# GAME_EXTRA_ELFS is a list.  Make joins list elements with spaces, which is
# also a legal filename character, so the environment form uses newline as the
# separator: a newline cannot occur in a Windows or POSIX path component.
LIST_SEPARATOR = "\n"


# ---------------------------------------------------------------------------
# Application identity (#3395).
#
# A build is Nakagawa Recomp unless it sets a display name (APP_NAME) and an application ID
# (APP_ID). The defaults live in one place, the block of src/core/nk_platform.h between
# APP-IDENTITY-DEFAULTS-BEGIN and -END, which the C sources compile and this module reads; the
# Makefile, CMakeLists.txt and the release tools get every value from here.
# ---------------------------------------------------------------------------
APP_IDENTITY_HEADER = Path(__file__).resolve().parent.parent / "src" / "core" / "nk_platform.h"
#: What the release tools and a renamed player's own builds read the two settings from.
APP_NAME_ENV = "NK_APP_NAME"
APP_ID_ENV = "NK_APP_ID"
APP_NAME_MAX = 64
#: A Windows AppUserModelID holds at most 128 characters; the ID is also a folder name and
#: part of a .desktop file name, so it is kept well under that.
APP_ID_MAX = 64
#: The engine every build is built on. Never a setting: NK_UPSTREAM_NAME in the header.
UPSTREAM_NAME = "Nakagawa Recomp"
#: What a default build's messages call the program ("another copy of Nakagawa"); a renamed
#: build's say its display name (app_prose_name).
UPSTREAM_PROSE_NAME = "Nakagawa"
#: The Windows installer's AppId of a renamed build is the UUIDv5 of its APP_ID in this
#: namespace, so one fork's installers upgrade each other and never another program's.
INSTALLER_GUID_NAMESPACE = uuid.UUID("dbd41494-7f26-44cc-a6d8-b0ed2e374376")
#: Names Windows gives to devices in every folder, whatever follows a dot.
_WINDOWS_DEVICE_NAMES = frozenset(
    ["CON", "PRN", "AUX", "NUL"] + [f"COM{n}" for n in range(1, 10)] + [f"LPT{n}" for n in range(1, 10)]
)
_APP_NAME_CHARACTERS = re.compile(r"[A-Za-z0-9 ._+-]")
_APP_ID_CHARACTERS = re.compile(r"[A-Za-z0-9.]")
_APP_ID_SHAPE = re.compile(r"[A-Za-z][A-Za-z0-9]*(\.[A-Za-z][A-Za-z0-9]*)+")
_APP_IDENTITY_DEFAULTS = re.compile(
    r"/\* APP-IDENTITY-DEFAULTS-BEGIN \*/\n(?P<body>.*?)/\* APP-IDENTITY-DEFAULTS-END \*/", re.DOTALL
)
_APP_IDENTITY_DEFINE = re.compile(r'#define (NK_APP_[A-Z_]+) "([^"\\]*)"\n')
#: The macros a renamed build defines, in the order the build passes them. NK_APP_INSTALLER_GUID
#: is not one: only the installer tools use it.
APP_IDENTITY_MACROS = (
    "NK_APP_NAME", "NK_APP_USER_MODEL_ID", "NK_APP_DESKTOP_ID", "NK_APP_COMPACT_ID",
    "NK_APP_DATA_FOLDER", "NK_APP_VULKAN_NAME",
)


class AppIdentityError(ValueError):
    """A display name or application ID the build refuses. ``code`` names the refusal."""

    def __init__(self, code: str, message: str) -> None:
        super().__init__(f"{code}: {message}")
        self.code = code


@dataclass(frozen=True)
class AppIdentity:
    """Every name and ID one build goes by (the macros of src/core/nk_platform.h)."""

    name: str             # NK_APP_NAME: captions, the shortcut, the installer
    user_model_id: str    # NK_APP_USER_MODEL_ID: APP_ID itself, the Windows AppUserModelID
    desktop_id: str       # NK_APP_DESKTOP_ID: the .desktop entry and SDL's app identifier
    compact_id: str       # NK_APP_COMPACT_ID
    data_folder: str      # NK_APP_DATA_FOLDER: the per-user data folder's name
    vulkan_name: str      # NK_APP_VULKAN_NAME
    installer_guid: str   # NK_APP_INSTALLER_GUID: the Windows installer's AppId, upper case
    renamed: bool         # False for a default build, which passes no define at all

    def macros(self) -> list[tuple[str, str]]:
        """(macro, value) for each macro a renamed build defines; none for a default build."""
        if not self.renamed:
            return []
        values = (self.name, self.user_model_id, self.desktop_id, self.compact_id,
                  self.data_folder, self.vulkan_name)
        return list(zip(APP_IDENTITY_MACROS, values, strict=True))


def default_app_identity(header: Path = APP_IDENTITY_HEADER) -> AppIdentity:
    """The identity of a build with neither setting, read from the header's defaults block."""
    try:
        text = header.read_text(encoding="utf-8")
    except OSError as exc:
        raise AppIdentityError("APP_IDENTITY_DEFAULTS_MISSING", f"cannot read {header}: {exc}") from exc
    block = _APP_IDENTITY_DEFAULTS.search(text)
    if block is None:
        raise AppIdentityError("APP_IDENTITY_DEFAULTS_MISSING", f"{header} has no defaults block")
    body = block.group("body")
    values = dict(_APP_IDENTITY_DEFINE.findall(body))
    expected = set(APP_IDENTITY_MACROS) | {"NK_APP_INSTALLER_GUID"}
    if set(values) != expected or _APP_IDENTITY_DEFINE.sub("", body).strip():
        raise AppIdentityError(
            "APP_IDENTITY_DEFAULTS_MISSING",
            f"{header}: the defaults block must define exactly {', '.join(sorted(expected))}",
        )
    return AppIdentity(
        name=values["NK_APP_NAME"], user_model_id=values["NK_APP_USER_MODEL_ID"],
        desktop_id=values["NK_APP_DESKTOP_ID"], compact_id=values["NK_APP_COMPACT_ID"],
        data_folder=values["NK_APP_DATA_FOLDER"], vulkan_name=values["NK_APP_VULKAN_NAME"],
        installer_guid=values["NK_APP_INSTALLER_GUID"], renamed=False,
    )


def app_desktop_id(app_id: str) -> str:
    """APP_ID as a desktop ID: lower case, a hyphen for each dot ("Example.Port": "example-port")."""
    return app_id.lower().replace(".", "-")


def _check_app_name(name: str) -> None:
    if not name:
        raise AppIdentityError("APP_NAME_EMPTY", "the display name is empty")
    if len(name) > APP_NAME_MAX:
        raise AppIdentityError(
            "APP_NAME_TOO_LONG", f"the display name has {len(name)} characters; the most is {APP_NAME_MAX}")
    for ch in name:
        if not _APP_NAME_CHARACTERS.fullmatch(ch):
            raise AppIdentityError(
                "APP_NAME_INVALID_CHARACTER",
                f"the display name holds {ch!r}; it may hold ASCII letters, digits, single spaces "
                "and . _ + - only (it becomes a file name, a registry value and a compiler define)")
    if not (name[0].isalnum() and name[-1].isalnum()) or "  " in name:
        raise AppIdentityError(
            "APP_NAME_INVALID_SHAPE",
            "the display name must start and end with a letter or a digit and hold no two spaces in a row")
    if name.split(".")[0].strip().upper() in _WINDOWS_DEVICE_NAMES:
        raise AppIdentityError("APP_NAME_RESERVED", f"{name!r} is a Windows device name")


def _check_app_id(app_id: str) -> None:
    if not app_id:
        raise AppIdentityError("APP_ID_EMPTY", "the application ID is empty")
    if len(app_id) > APP_ID_MAX:
        raise AppIdentityError(
            "APP_ID_TOO_LONG", f"the application ID has {len(app_id)} characters; the most is {APP_ID_MAX}")
    for ch in app_id:
        if not _APP_ID_CHARACTERS.fullmatch(ch):
            raise AppIdentityError(
                "APP_ID_INVALID_CHARACTER",
                f"the application ID holds {ch!r}; it may hold ASCII letters, digits and dots only "
                "(it becomes an AppUserModelID, a registry key, a folder name and a desktop ID)")
    if not _APP_ID_SHAPE.fullmatch(app_id):
        raise AppIdentityError(
            "APP_ID_INVALID_SHAPE",
            f"{app_id!r} is not two or more parts joined by dots, each starting with a letter "
            "(for example Example.Port or io.github.example.Port)")
    for part in app_id.split("."):
        if part.upper() in _WINDOWS_DEVICE_NAMES:
            raise AppIdentityError("APP_ID_RESERVED", f"the part {part!r} is a Windows device name")


def app_identity(name: str | None, app_id: str | None, *,
                 header: Path = APP_IDENTITY_HEADER) -> AppIdentity:
    """The identity of a build with these two settings; ``None`` or "" means "not set".

    Neither set, or both set to the upstream's own values, is the default build. Anything else
    must be a complete, valid pair that shares no name, ID or folder with the upstream, or it
    is refused with an ``AppIdentityError`` whose code names the reason.
    """
    default = default_app_identity(header)
    name = name or ""
    app_id = app_id or ""
    if not name and not app_id:
        return default
    if not name or not app_id:
        missing, given = ("APP_NAME", "APP_ID") if not name else ("APP_ID", "APP_NAME")
        raise AppIdentityError(
            "APP_IDENTITY_INCOMPLETE",
            f"{given} is set and {missing} is not; a renamed build sets both, so it shares neither a "
            f"shortcut name nor an application ID with {UPSTREAM_NAME}")
    _check_app_name(name)
    _check_app_id(app_id)
    if name == default.name and app_id == default.user_model_id:
        return default
    if name.lower() == default.name.lower():
        raise AppIdentityError(
            "APP_NAME_IS_UPSTREAM",
            f"a build with its own application ID cannot be called {default.name!r}: its shortcut "
            "would replace a real install's")
    desktop_id = app_desktop_id(app_id)
    compact_id = app_id.replace(".", "")
    taken = {default.user_model_id.lower(), default.desktop_id.lower(), default.compact_id.lower(),
             default.data_folder.lower()}
    for form in (app_id, desktop_id, compact_id):
        if form.lower() in taken:
            raise AppIdentityError(
                "APP_ID_IS_UPSTREAM",
                f"the application ID {app_id!r} gives {form!r}, which {UPSTREAM_NAME} itself uses; "
                "a renamed build would share its taskbar group, folders or stored login")
    return AppIdentity(
        name=name, user_model_id=app_id, desktop_id=desktop_id, compact_id=compact_id,
        data_folder=app_id, vulkan_name=name,
        installer_guid=str(uuid.uuid5(INSTALLER_GUID_NAMESPACE, app_id)).upper(), renamed=True,
    )


def app_identity_from_env(env: Mapping[str, str] | None = None, *,
                          header: Path = APP_IDENTITY_HEADER) -> AppIdentity:
    """The identity NK_APP_NAME and NK_APP_ID name (the Makefile exports them to its recipes)."""
    env = os.environ if env is None else env
    return app_identity(env.get(APP_NAME_ENV), env.get(APP_ID_ENV), header=header)


def app_identity_key(identity: AppIdentity) -> str:
    """A short lower-case key for exactly this validated pair, "" for a default build.

    The application identity's stamps (mk/pipeline.mk) hold it, so two display names that
    differ only by a space and an underscore, or by letter case, never leave a stamp unchanged,
    and the player and the version resources are rebuilt for each.
    """
    if not identity.renamed:
        return ""
    pair = f"{identity.name}\n{identity.user_model_id}".encode("utf-8")
    return hashlib.sha256(pair).hexdigest()[:16]


def app_prose_name(identity: AppIdentity) -> str:
    """What a message calls the program: "Nakagawa" in a default build, as its messages always
    did, and the display name in a renamed build."""
    return identity.name if identity.renamed else UPSTREAM_PROSE_NAME


def app_identity_make_flags(identity: AppIdentity) -> str:
    r"""The compiler defines of a renamed build as Makefile text; "" for a default build.

    Each value is written \"...\" as the Makefile's other string defines are. A display name's
    spaces are written "NK_APP_SP" (a macro for " " in the header), so no define holds a space
    for sh or cmd.exe to split on.
    """
    words = []
    for macro, value in identity.macros():
        literal = '\\"NK_APP_SP\\"'.join(value.split(" "))
        words.append(f'-D{macro}=\\"{literal}\\"')
    return " ".join(words)


class BuildInputError(Exception):
    """An operator-supplied build input is missing, ambiguous, or unusable."""


def _flag(env_var: str, flag: str | None) -> str:
    """The command-line switch that requests ``env_var`` from the environment."""
    if flag:
        return flag
    return "--env-" + env_var.lower().replace("_", "-")


def resolve_path(
    env_var: str,
    *,
    cli_value: str | None = None,
    cli_label: str = "positional argument",
    use_env: bool = False,
    must_exist: bool = True,
    flag: str | None = None,
) -> str:
    """Return the single agreed value for ``env_var``, or raise.

    ``use_env`` is the caller's explicit request to read the environment (the
    ``--env-elf`` flag).  Supplying both an environment request and a
    command-line value is a configuration conflict: this raises rather than
    picking a winner, because the two sources disagreeing means the caller does
    not know which file it is building from.
    """
    env_value = os.environ.get(env_var)

    if use_env and cli_value is not None:
        raise BuildInputError(
            f"conflicting sources for {env_var}: both {_flag(env_var, flag)}"
            f" and a {cli_label} were supplied. Pass exactly one."
        )

    if use_env:
        if env_value is None:
            # `make` without a game arrives here, so the message says what make wants.
            advice = (" To build a game, name its decrypted program: GAME_ELF=<file> (docs/PORTING.md)."
                      " `make player` builds the launcher, which needs none.") if env_var == "GAME_ELF" else ""
            raise BuildInputError(
                f"{_flag(env_var, flag)} was requested but {env_var}"
                f" is not set in the environment.{advice}"
            )
        value = env_value
    elif cli_value is not None:
        value = cli_value
    else:
        raise BuildInputError(
            f"no {env_var} supplied: pass it as a {cli_label} or request the"
            f" environment with {_flag(env_var, flag)}."
        )

    if not value or not value.strip():
        raise BuildInputError(f"{env_var} is empty or whitespace-only.")

    # A leading/trailing space is legal in neither of the shapes this build
    # supports and is far more likely to be a quoting accident than intent.
    value = value.strip()

    if must_exist:
        path = Path(value)
        if not path.exists():
            raise BuildInputError(f"{env_var} does not exist: {value}")
        if path.is_dir():
            raise BuildInputError(f"{env_var} is a directory, not a file: {value}")
        if not path.is_file():
            raise BuildInputError(f"{env_var} is not a regular file: {value}")

    return value


def resolve_list(env_var: str, *, use_env: bool = False, cli_values: list[str] | None = None,
                 flag: str | None = None) -> list[str]:
    """Return the list form of ``env_var`` (newline-separated), or raise on conflict."""
    if use_env and cli_values:
        raise BuildInputError(
            f"conflicting sources for {env_var}: both {_flag(env_var, flag)}"
            f" and explicit command-line entries were supplied. Pass exactly one."
        )
    if not use_env:
        return list(cli_values or [])
    raw = os.environ.get(env_var)
    if raw is None:
        raise BuildInputError(
            f"{_flag(env_var, flag)} was requested but {env_var}"
            f" is not set in the environment."
        )
    return [item for item in (line.strip() for line in raw.split(LIST_SEPARATOR)) if item]


def read_entries_file(path: Path) -> list[str]:
    """The entries of an --entries-file: the same newline-separated KEY=VALUE text an
    --entries-env variable carries, split and stripped the same way."""
    try:
        raw = path.read_text(encoding="utf-8")
    except OSError as exc:
        raise BuildInputError(f"--entries-file {path} could not be read: {exc}") from exc
    return [item for item in (line.strip() for line in raw.split(LIST_SEPARATOR)) if item]


def identity_of(path: str) -> str:
    """Return a stable identity line for one input file.

    Both mtime and content hash are recorded.  mtime keeps Make's own
    "touch rebuilds" semantics, which the raw-prerequisite form had and which
    the dependency edge must not lose; the hash additionally distinguishes two
    different files that happen to share a timestamp.
    """
    p = Path(path)
    stat = p.stat()
    digest = hashlib.sha256(p.read_bytes()).hexdigest()
    return f"{stat.st_size} {stat.st_mtime_ns} {digest}"


def stamp_inputs(args: argparse.Namespace) -> int:
    lines: list[str] = []
    for env_var in args.env:
        optional = env_var in args.optional_env
        try:
            if env_var in args.list_env:
                if optional and not os.environ.get(env_var, "").strip():
                    lines.append(f"{env_var} <unset>")
                    continue
                entries = resolve_list(env_var, use_env=True)
                for entry in entries:
                    # Extra-ELF entries are "path@base"; the identity covers the
                    # file, and the base belongs to the codegen profile hash.
                    file_part = entry.rsplit("@", 1)[0] if "@" in entry else entry
                    if not Path(file_part).is_file():
                        raise BuildInputError(f"{env_var} entry does not exist: {file_part}")
                    lines.append(f"{env_var} {entry} {identity_of(file_part)}")
                if not entries:
                    lines.append(f"{env_var} <empty>")
            else:
                if optional and not os.environ.get(env_var, "").strip():
                    lines.append(f"{env_var} <unset>")
                    continue
                value = resolve_path(env_var, use_env=True)
                lines.append(f"{env_var} {value} {identity_of(value)}")
        except (BuildInputError, OSError) as exc:
            sys.stderr.write(f"build_profile: {exc}\n")
            return 2

    payload = "\n".join(lines) + "\n"
    out = Path(args.out)
    # Rewrite only on change: an unchanged stamp must not bump its mtime, or
    # every dependent would rebuild on every invocation.
    try:
        if out.exists() and out.read_text(encoding="utf-8") == payload:
            return 0
    except OSError:
        pass
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(payload, encoding="utf-8", newline="\n")
    return 0


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__)
    subparsers = parser.add_subparsers(dest="action", required=True)
    for action in ("hash", "record"):
        command = subparsers.add_parser(action)
        command.add_argument("--compiler", required=True)
        command.add_argument("--entry", action="append", default=[])
        command.add_argument(
            "--entries-env",
            metavar="VAR",
            help="read newline-separated KEY=VALUE entries from environment "
                 "variable VAR instead of --entry; flag lists whose text may "
                 "contain quotes or spaces travel this way so no byte of the "
                 "value reaches a command interpreter as syntax",
        )
        command.add_argument(
            "--entries-file",
            metavar="PATH",
            type=Path,
            help="read the same newline-separated entries from a file (as Make's "
                 "$(file ...) writes them); GNU Make before 4.4 does not hand "
                 "exported variables to $(shell ...), so a parse-time hash reads "
                 "its entries this way",
        )
        command.add_argument("--file", action="append", default=[], metavar="PATH")
        if action == "record":
            command.add_argument("--output", type=Path, required=True)
            command.add_argument("--section", required=True)
            command.add_argument("--stamp", type=Path)
            command.add_argument("--stale-glob")
            command.add_argument("--invalidate", type=Path, action="append", default=[])
            command.add_argument("--invalidate-file", type=Path, metavar="PATH",
                                 help="whitespace-separated paths, merged with --invalidate; "
                                      "make writes them with $(file ...) so a long BUILD_ROOT "
                                      "cannot push the command past the shell's line limit")
            command.add_argument("--invalidate-glob", action="append", default=[])
    profiles = subparsers.add_parser(
        "hash-profiles",
        help="hash the Makefile's codegen, runtime, and recomp profiles together",
    )
    profiles.add_argument("--codegen-compiler", required=True)
    profiles.add_argument("--codegen-entries-file", type=Path, required=True)
    profiles.add_argument("--runtime-compiler", required=True)
    profiles.add_argument("--runtime-entries-file", type=Path, required=True)
    profiles.add_argument("--recomp-compiler", required=True)
    profiles.add_argument("--recomp-entry", action="append", required=True)
    profiles.add_argument("--file", action="append", default=[], metavar="PATH")
    identity = subparsers.add_parser(
        "app-identity",
        help="validate APP_NAME and APP_ID and print what a renamed build defines (#3395)",
    )
    identity.add_argument("--name", default="", help="APP_NAME; empty when not set")
    identity.add_argument("--id", default="", dest="app_id", help="APP_ID; empty when not set")
    identity.add_argument(
        "--from-env", action="store_true",
        help=f"read the two from {APP_NAME_ENV} and {APP_ID_ENV} where --name and --id are empty")
    identity.add_argument(
        "--format", choices=("make", "cmake", "json"), default="json",
        help="make: 'OK' and the compiler defines, or 'ERROR <reason>' (exit 0, for $(shell)); "
             "cmake: a ;-list of NAME=\"value\" definitions; json: every value")
    stamp = subparsers.add_parser("stamp")
    stamp.add_argument("--output", type=Path, required=True)
    stamp.add_argument("--stale-glob", required=True)
    stamp.add_argument("--value", required=True)
    # Same contract as `record --invalidate`: a stamp whose flavour changed must be able
    # to DELETE what that flavour produced. Deletion, not a newer mtime, is what makes a
    # dependent target unambiguously out of date -- see the note on the -include of the
    # profile stamps in the Makefile.
    stamp.add_argument("--invalidate", type=Path, action="append", default=[])
    stamp.add_argument("--invalidate-file", type=Path, metavar="PATH",
                       help="whitespace-separated paths, merged with --invalidate")

    # Guest-input identity. Kept separate from `stamp` because it derives its value
    # from the environment rather than being handed one.
    inputs = subparsers.add_parser("stamp-inputs")
    inputs.add_argument("--env", action="append", default=[], metavar="VAR",
                        help="environment variable naming a REQUIRED input path (repeatable)")
    inputs.add_argument("--optional-env", action="append", default=[], metavar="VAR",
                        help="like --env, but an unset or empty VAR is recorded instead of failing")
    inputs.add_argument("--list-env", action="append", default=[], metavar="VAR",
                        help="treat VAR as a newline-separated list of path@base entries")
    inputs.add_argument("--out", required=True)
    return parser.parse_args()


def _invalidate_paths(args: argparse.Namespace) -> list[Path]:
    """The --invalidate paths plus any listed, whitespace-separated, in --invalidate-file."""
    paths = list(args.invalidate)
    if getattr(args, "invalidate_file", None) is not None:
        paths.extend(Path(word) for word in args.invalidate_file.read_text(encoding="utf-8").split())
    return paths


def _app_identity_command(args: argparse.Namespace) -> int:
    name, app_id = args.name, args.app_id
    if args.from_env:
        name = name or os.environ.get(APP_NAME_ENV, "")
        app_id = app_id or os.environ.get(APP_ID_ENV, "")
    try:
        identity = app_identity(name, app_id)
    except AppIdentityError as exc:
        if args.format == "make":
            # $(shell) cannot see stderr, and the Makefile stops with this text as its error.
            print(f"ERROR {exc}")
            return 0
        sys.stderr.write(f"build_profile: {exc}\n")
        return 2
    if args.format == "make":
        # "OK" first, so the Makefile can tell "a default build" from "no answer at all"; a renamed
        # build's answer then carries its key (app_identity_key) and its defines.
        print(f"OK {app_identity_key(identity)} {app_identity_make_flags(identity)}".rstrip())
    elif args.format == "cmake":
        print(";".join(f'{macro}="{value}"' for macro, value in identity.macros()))
    else:
        document = {
            "name": identity.name, "user_model_id": identity.user_model_id,
            "desktop_id": identity.desktop_id, "compact_id": identity.compact_id,
            "data_folder": identity.data_folder, "vulkan_name": identity.vulkan_name,
            "installer_guid": identity.installer_guid, "renamed": identity.renamed,
            "upstream_name": UPSTREAM_NAME,
        }
        print(json.dumps(document, indent=2, sort_keys=True))
    return 0


def main() -> int:
    args = parse_args()
    if args.action == "app-identity":
        return _app_identity_command(args)
    if args.action == "hash-profiles":
        try:
            codegen_entries = read_entries_file(args.codegen_entries_file)
            runtime_entries = read_entries_file(args.runtime_entries_file)
        except BuildInputError as exc:
            sys.stderr.write(f"build_profile: {exc}\n")
            return 2
        for digest in profile_hashes(
            [
                (args.codegen_compiler, codegen_entries),
                (args.runtime_compiler, runtime_entries),
                (args.recomp_compiler, args.recomp_entry),
            ],
            args.file,
        ):
            print(digest)
        return 0
    if args.action == "stamp-inputs":
        for var in args.optional_env + args.list_env:
            if var not in args.env:
                args.env.append(var)
        return stamp_inputs(args)
    if args.action == "stamp":
        activate_stamp(args.output, args.stale_glob, args.value, invalidate=_invalidate_paths(args))
        return 0
    try:
        if args.entries_file is not None:
            if args.entries_env or args.entry:
                raise BuildInputError(
                    "conflicting sources for the profile entries: --entries-file was "
                    "supplied with --entries-env or --entry. Pass exactly one."
                )
            entries = read_entries_file(args.entries_file)
        else:
            entries = (
                resolve_list(
                    args.entries_env,
                    use_env=True,
                    cli_values=args.entry,
                    flag="--entries-env",
                )
                if args.entries_env
                else list(args.entry)
            )
    except BuildInputError as exc:
        sys.stderr.write(f"build_profile: {exc}\n")
        return 2
    payload = profile_payload(args.compiler, entries, args.file)
    digest = profile_hash(payload)
    if args.action == "hash":
        print(digest)
    else:
        record_profile(args.output, args.section, payload)
        if bool(args.stamp) != bool(args.stale_glob):
            raise ValueError("--stamp and --stale-glob must be supplied together")
        if args.stamp:
            activate_stamp(
                args.stamp,
                args.stale_glob,
                digest,
                invalidate=_invalidate_paths(args),
                invalidate_globs=args.invalidate_glob,
            )
        print(f"{args.section} profile: {digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
