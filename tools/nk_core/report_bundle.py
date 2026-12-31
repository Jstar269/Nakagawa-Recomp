# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""One-click local problem report bundle (#1849).

A user who hits a problem gets one ZIP they can attach to an issue themselves. The bundle holds
the player's own logs and settings, a summary of the flight recorder and the ``nk_doctor``
results, and ``about.txt`` with the moments the player marked in the game (#3404), the versions and
the machine. It is built from an **allow-list**:
only files this module names are ever opened, so nothing is "everything but a few exclusions".
Each file is then checked against the exclusion rules (game files, decrypted modules, saves, frame
or memory dumps, traces, keys and console-bound values) and must be plain text, and every line is
redacted: the user's home folder becomes ``~``, the account name ``<user>``, the machine name
``<host>``, and a path on another drive or a UNC share ``<path>`` (#4327).

Nothing here touches the network (AGENTS.md section 5): the module uses only the standard
library, the bundle is written under the user's data folder, and the caller opens that folder.
The preview (``BundlePlan.preview``) lists exactly the files that ``write_bundle`` will write,
because both read the same already-redacted bytes.
"""

from __future__ import annotations

import contextlib
import datetime as _dt
import getpass
import json
import os
from pathlib import Path
import platform
import re
import stat
import subprocess
import sys
import time
from collections.abc import Callable, Iterable, Sequence
from dataclasses import dataclass, field
from typing import Any, Literal
import zipfile

try:
    from ..nk_powershell import powershell_env, powershell_exe
except ImportError:
    from nk_powershell import powershell_env, powershell_exe  # type: ignore[no-redef]

SCHEMA_VERSION = 1

#: The tail of a log kept when the log is longer, from its first whole line.
MAX_LOG_BYTES = 2 * 1024 * 1024
# Extra bytes before the retained tail allow _tail to align it to a whole line.
_LOG_TAIL_MARGIN = 64 * 1024
#: The largest settings or summary file taken.
MAX_SMALL_BYTES = 1024 * 1024
#: How many of a title's runtime logs the bundle keeps (the last run and the one before).
RUNTIME_LOG_COUNT = 2

#: The problem marks (#3404) ``about.txt`` lists for one log; the rest are counted.
MAX_MARKS_LISTED = 20

#: Folder names whose contents are never taken, at any depth.
EXCLUDED_DIR_NAMES = frozenset({
    "saves", "savedata", "memstick", "ms0", "keys", "key", "decrypted", "discs", "oracle", "fs",
    "captures", "frames", "dumps", "traces", "flash0", "idstorage", "psp", "titles", "packages",
    "input_profiles",
})
#: File suffixes that are game data, dumps, traces or key material.
EXCLUDED_SUFFIXES = frozenset({
    ".iso", ".cso", ".zso", ".chd", ".cue", ".bin", ".img", ".pbp", ".prx", ".elf", ".self",
    ".bmp", ".png", ".jpg", ".jpeg", ".ppm", ".tga", ".dds", ".raw", ".pmem", ".mem", ".dmp",
    ".mdmp", ".dump", ".trace", ".tr", ".etl", ".key", ".keys", ".pem", ".pfx", ".p12", ".der",
    ".sav", ".dat", ".sfo", ".pgf", ".at3", ".atrac", ".pmf", ".mp4", ".wav", ".zip", ".7z",
    ".rar", ".gz", ".exe", ".dll", ".o", ".obj", ".so", ".psarc", ".db", ".sqlite", ".ghidra",
    ".gzf", ".rep", ".nkrec",
})
#: Words in a file name that mark console-bound or key material.
EXCLUDED_NAME_WORDS = ("fuseid", "fuse_id", "secure_install", "secureinstall", "idstorage",
                       "licence", "license.rif", ".rif", "keyfile", "private_key", "secret",
                       "dump", "trace", "savedata", "memdump", "framedump", "keys.", "keystore")
#: Names a user account can have that are not a person.
GENERIC_PROFILE_NAMES = frozenset({"public", "default", "default user", "all users", "shared",
                                   "defaultuser0", "guest"})


class ReportError(Exception):
    """A named refusal; the message is for the person who asked for the report."""


# --------------------------------------------------------------------------------------------
# Redaction
# --------------------------------------------------------------------------------------------

_SEP = r"[\\/]+"
_WORD_AFTER = r"(?![A-Za-z0-9_\-])"
# A log line can quote JSON. There an escape ("\\n", "\\u00fc") ends in a letter or a digit, which is no
# part of the word after it, and a letter outside ASCII in a name can be an escape itself.
_AFTER_ESCAPE = r"(?<=\\[nrtbfNRTBF])|(?<=\\[uU][0-9a-fA-F]{4})"
_ESCAPED_CHAR = r"\\[uU][0-9a-fA-F]{4}"
# In "O'Neil" it belongs to the name; as a quote it has no letter on one of its sides.
_APOSTROPHE = r"(?<=[A-Za-z0-9\x80-\U0010ffff])'(?=[A-Za-z\x80-\U0010ffff])"
# ``\\?\`` or ``\\.\``, also JSON-escaped.
_DEVICE_PREFIX = r"\\{2,4}[?.]\\{1,2}"
# In "a user folder to another drive" the name takes the words, but not the drive: without its letter
# the rest is no path any more. Nor the prefix, which a POSIX name could take for its own letters.
_NEXT_PATH = r"(?:(?<![A-Za-z0-9])|" + _AFTER_ESCAPE + r")[A-Za-z]:[\\/]|" + _DEVICE_PREFIX


def _profile_name(separators: str, escaped_char: str) -> str:
    """A profile folder's name. Spaces belong to it; line breaks and tabs end it. So does a bracket, unless
    it opens in the name and the folder goes on to its next slash: "Taylor (Morgan)\\Desktop". One right
    before that slash opens another path: "Taylor (\\\\NAS\\Backups)"."""
    def char(brackets: str) -> str:
        return (r"(?:(?!" + _NEXT_PATH + r")(?:[^" + separators + brackets + r"\"'<>|:*?,;\r\n\t]|" +
                escaped_char + _APOSTROPHE + r"))")
    plain = char(r"(){}\[\]")
    return (r"(?P<name>(?![" + separators + r"])" + plain + r"++(?:[({\[]" + char("") + r"*+(?<![({\[]))?+(?=[" +
            separators + r"])|" + plain + r"+)")


_USERS_DIR = re.compile(
    r"(?:" + _DEVICE_PREFIX + r"|file:/+)?"
    r"(?:(?:/mnt/[A-Za-z]|[A-Za-z]:))?"
    r"[\\/]+(?:Users|Documents and Settings)[\\/]+"
    + _profile_name(r"\\/", _ESCAPED_CHAR + "|"),
    re.IGNORECASE)
_POSIX_HOME = re.compile(
    r"(?:(?<![A-Za-z0-9_.\-])|" + _AFTER_ESCAPE + r")(?:/var)?/(?:home|Users)/"
    + _profile_name("/", ""))
# A path outside the profile folder (#4327): a drive (with a ``\\?\``, ``\\.\`` or ``file:///``
# prefix, or a WSL ``/mnt/x`` mount) or a UNC share (also ``\\?\UNC\``), JSON-escaped or not.
# _outside_path_end says where it ends.
_UNC_HOST = r"(?:\\\\){1,2}(?:[A-Za-z0-9_$]|[^\x00-\x7f]|" + _ESCAPED_CHAR + r")" \
            r"(?:[A-Za-z0-9._$-]|[^\x00-\x7f]|" + _ESCAPED_CHAR + r")*"
# What a path can follow. In JSON quoted by a log that is also an escaped line break ("\\n"), whose last
# character is a letter, or an escaped character outside ASCII ("\\u00a0").
_PATH_BOUNDARY = r"(?:(?<![A-Za-z0-9_.\\\-])|(?<=\\[nrt])|(?<=\\[uU][0-9a-fA-F]{4}))"
# Where a path on Android's shared storage starts. This app's own folder there, by the two
# application IDs of android/app/build.gradle.kts, stays readable.
_SHARED_STORAGE = re.compile(
    _PATH_BOUNDARY +
    r'/(?:sdcard|storage/(?:emulated/[0-9]+|(?!emulated/)[^/:"\r\n\t]+))/'
    r"(?!Android/data/io\.github\.jstar269\.nakagawa(?:\.nightly)?(?:/|\Z))")
_LINE_OR_QUOTED = re.compile(r'[^"\r\n]+')
_OUTSIDE_PATH_START = re.compile(
    r"/nk-disc/|"
    # A folder below the profile folder, JSON-escaped ("~\\AppData\\Local"): its double backslashes
    # are no UNC share (#5960). No folder name ends in a space, so after one a share can start.
    r"(?P<below>~(?:\\\\(?!\\)(?:(?:[^\\/\r\n\t\"'<>|:*?,;]|" + _ESCAPED_CHAR + r")*"
    r"(?:[^\\/\r\n\t\"'<>|:*?,; ]|" + _ESCAPED_CHAR + r")(?=\\\\(?!\\)))?)+)|"
    + _PATH_BOUNDARY + r"(?:"
    r"(?:(?:" + _DEVICE_PREFIX + r"|file:/+)?[A-Za-z]:|" + _DEVICE_PREFIX + r"[Uu][Nn][Cc]|"
    r"/mnt/[A-Za-z]|" + _UNC_HOST + r")[\\/]+"
    # A user folder directly on the server is "\\NAS~" by now.
    r"|" + _UNC_HOST + r"(?=~))"
)
# A colon after a lone letter and before a slash is the next drive in "one drive to another" (the letter
# can follow a JSON escape), and a question mark between backslashes the next "\\?\".
_OUTSIDE_PATH_END = re.compile(r"(?!" + _APOSTROPHE + r")[\r\n\t\"'<>|*,;]|(?<!\\)\?|\?(?!\\)|"
                               r"(?<![^A-Za-z0-9][A-Za-z])(?<!\\[nrt][A-Za-z])"
                               r"(?<!\\[uU][0-9a-fA-F]{4}[A-Za-z]):|:(?![\\/])")
_BACKSLASHES = re.compile(r"\\+")
_JSON_CHAR = re.compile(_ESCAPED_CHAR)
# What a doubled separator follows; after a space, two backslashes start a share.
_FOLDER_END = re.compile(r"[A-Za-z0-9_:)\]\x80-\U0010ffff]")
_FILE_SUFFIX = r"\.(?:iso|cso|chd|zip|7z|pbp|prx|elf|bin|exe|dll|jsonl?|txt|log|py)"
_FILE_THEN_TEXT = re.compile(_FILE_SUFFIX + r"(?= )", re.IGNORECASE | re.ASCII)
_FILE_END = re.compile(_FILE_SUFFIX + r"(?![A-Za-z0-9])", re.IGNORECASE | re.ASCII)
# What comes first after a file: the end of its line or quoted text, or more of a path.
_LINE_END_OR_PATH = re.compile(
    r"(?P<line_end>[\r\n\"])|[\\/]|" + _FILE_SUFFIX + r"(?![A-Za-z0-9])", re.IGNORECASE | re.ASCII)
# The company in One Drive's folder name, after " - " (after "-" on macOS). In pieces, as the
# publication audit refuses the folder's name in source.
_ONEDRIVE_COMPANY = re.compile(
    r"((?<=[\\/])One" + r"Drive ?+- ?+)(?:[^\\/\r\n\t\"<>|:*?]|" + _ESCAPED_CHAR + r")+", re.IGNORECASE)


@dataclass(frozen=True)
class Identity:
    """Who the report is about: the strings that must not survive in the bundle."""

    home_dirs: tuple[str, ...] = ()
    user_names: tuple[str, ...] = ()
    host_names: tuple[str, ...] = ()

    @classmethod
    def from_environment(cls) -> "Identity":
        homes: list[str] = []
        names: list[str] = []
        hosts: list[str] = []
        try:
            homes.append(str(Path.home()))
        except (RuntimeError, KeyError):
            pass
        for var in ("USERPROFILE", "HOME"):
            if os.environ.get(var):
                homes.append(os.environ[var])
        if os.environ.get("HOMEDRIVE") and os.environ.get("HOMEPATH"):
            homes.append(os.environ["HOMEDRIVE"] + os.environ["HOMEPATH"])
        # A home behind a link (/home is one on some Linux systems), or one given by a short 8.3
        # name on Windows: a resolved path in a log starts with the other spelling.
        for home in tuple(homes):
            try:
                if os.path.isabs(home):
                    homes.append(os.path.realpath(home, strict=True))
            except OSError:
                pass  # it does not exist, so no path in a log was resolved through it
        try:
            names.append(getpass.getuser())
        except (KeyError, OSError, ImportError):
            pass
        for var in ("USERNAME", "USER", "LOGNAME"):
            if os.environ.get(var):
                names.append(os.environ[var])
        for var in ("COMPUTERNAME", "HOSTNAME"):
            if os.environ.get(var):
                hosts.append(os.environ[var])
        hosts.append(platform.node())
        return cls(tuple(dict.fromkeys(h for h in homes if h)),
                   tuple(dict.fromkeys(n for n in names if n)),
                   tuple(dict.fromkeys(h for h in hosts if h)))


def _literal(text: str) -> str:
    """A pattern for the text. A letter outside ASCII matches in either case, as it is or as JSON
    escapes it."""
    def one(char: str) -> str:
        if char < "\x80":
            return re.escape(char)
        cases = [case for case in (char, char.lower(), char.upper()) if len(case) == 1]
        return "(?:" + "|".join(re.escape(form) for case in dict.fromkeys(cases)
                                for form in (case, json.dumps(case)[1:-1])) + ")"
    return "".join(map(one, text))


def _path_regex(path: str) -> re.Pattern[str] | None:
    """A pattern for a folder in any spelling a log might hold: either slash, doubled slashes
    (JSON escapes), the ``\\\\?\\`` and ``file:///`` prefixes, a ``/mnt/c`` mount."""
    text = path.strip().rstrip("\\/")
    if len(text) < 3:
        return None
    flags = re.NOFLAG
    drive = re.match(r"^([A-Za-z]):[\\/]*", text)
    if drive:
        parts = [p for p in re.split(r"[\\/]+", text[drive.end():]) if p]
        head = (r"(?:" + _DEVICE_PREFIX + r"|file:/+|/mnt/|/)?" +
                re.escape(drive.group(1)) + r":" + (_SEP if parts else ""))
        flags = re.IGNORECASE
    else:
        parts = [p for p in re.split(r"[\\/]+", text) if p]
        head = r"(?:(?<![A-Za-z0-9_.\-])|" + _AFTER_ESCAPE + r")" + (_SEP if text[0] in "\\/" else "")
    if not parts:
        return None
    body = _SEP.join(map(_literal, parts))
    return re.compile(head + body + _WORD_AFTER, flags)


def _name_regex(name: str) -> re.Pattern[str] | None:
    """A name of two UTF-8 bytes or more as a whole word in any case, as Copy details masks it
    (#5038): a single ASCII letter is left, so the words "a" and "I" stay. The player's
    player_dev_log_redact counts bytes too, so a name of one Chinese character is masked."""
    name = name.strip()
    size = len(name.encode("utf-8", "surrogatepass"))
    if size < 2:
        return None
    if size < 3:
        word = "[A-Za-z0-9]"
    else:
        word = "[A-Za-z0-9_]"
    return re.compile(rf"(?:(?<!{word})|{_AFTER_ESCAPE}){_literal(name)}(?!{word})", re.IGNORECASE)


def _outside_path_end(text: str, start: int, body: int) -> int:
    """Where the outside path at ``start`` ends; ``body`` is past its drive or server. It runs to
    the end of its line or to a character no Windows file name has, so a folder name with spaces
    or brackets is hidden whole. It ends sooner only where the text shows it (#5960):

    - at a JSON escape for a line break, when every backslash before it is doubled. Two of them must
      be there: one can come from joining a drive's root to a folder, and the escape can then be the
      start of the next folder's name;
    - before the backslash of an escaped quote, so that JSON stays JSON;
    - after a file's suffix and a space, when nothing after it on the line is part of a path."""
    found = _OUTSIDE_PATH_END.search(text, body)
    while found is not None and text.startswith(("<user>", "<host>"), found.start()):
        # The log may already have replaced a folder's name with an identity marker.
        found = _OUTSIDE_PATH_END.search(text, found.start() + len("<user>"))
    end = found.start() if found is not None else len(text)
    line_end = len(text)
    doubled = 0
    for run in _BACKSLASHES.finditer(text, start, end):
        size = run.end() - run.start()
        if size == 2 and (run.start() == start or not _FOLDER_END.match(text, run.start() - 1)):
            break  # a share or a device path as it is, not JSON-escaped
        if size % 2 == 0:
            doubled += 1
            continue
        if _JSON_CHAR.match(text, run.end() - 1):
            continue  # "\\u00fc" in a folder's name
        if text[run.end():run.end() + 1] in ("n", "r", "t") and doubled > 1:
            end = line_end = run.end() - 1
        break
    if text.startswith('"', end):
        size = end - len(text[start:end].rstrip("\\")) - start
        # After a drive alone the backslash is the drive's, unless the quote before it is escaped too. Then
        # this is a drive without a folder, which is no path, and the end is before ``body``.
        if size % 2 and (doubled or size > 1 or text[end - 2] != ":" or text.endswith('\\"', 0, start)):
            end = line_end = end - 1
    files = list(_FILE_THEN_TEXT.finditer(text, body, end))
    if files:
        found = _LINE_END_OR_PATH.search(text, files[-1].end(), line_end)
        if found is None or found.group("line_end") is not None:
            return files[-1].end()
    return end


def _shared_storage(match: re.Match[str]) -> str:
    """A line or quoted text, hidden from a path on shared storage on: a folder's name can hold nearly
    any character, so nothing tells where the path ends. It starts at a drive or share before it,
    which can have a folder of that name. A reason after a file ("x.iso: no space") stays."""
    text = match.group()
    shared = _SHARED_STORAGE.search(text)
    if shared is None:
        return text
    start = shared.start()
    outside = _OUTSIDE_PATH_START.search(text)
    while outside is not None and outside.group("below") is not None:
        outside = _OUTSIDE_PATH_START.search(text, outside.end())
    if outside is not None:
        start = min(start, outside.start())
    path = text[start:]
    files = list(_FILE_END.finditer(path))
    rest = path[files[-1].end():] if files else ""
    if not re.fullmatch(r": [^\\/]*", rest):
        rest = path[len(path.rstrip("\\")):]  # they belong to an escaped quote
    return text[:start] + "<path>" + rest


def _redact_outside_paths(text: str) -> str:
    """Replace outside paths with ``<path>`` and keep generic profile folders readable."""
    parts: list[str] = []
    copied = 0
    search_from = 0
    while (start := _OUTSIDE_PATH_START.search(text, search_from)) is not None:
        if start.group("below") is not None:
            search_from = start.end()
            continue
        shape = _USERS_DIR.match(text, start.start())
        if shape is not None and shape.group("name").lower() in GENERIC_PROFILE_NAMES:
            # Resume inside the diagnostic so another path on this line can still be redacted.
            search_from = shape.end()
            continue
        end = _outside_path_end(text, start.start(), start.end())
        # A drive, or a server in JSON, with no slash after it is no path in a plain line either. After a
        # server that isn't JSON-escaped, the backslash was the slash.
        if (end < start.end() and text[end - 1] not in "\\/" and
                (text[start.start()] != "\\" or text.startswith("\\" * 4, start.start()))):
            search_from = start.end()
            continue
        parts.extend((text[copied:start.start()], "<path>"))
        copied = search_from = end
    parts.append(text[copied:])
    return "".join(parts)


_MARKERS = frozenset({"<path>", "<user>", "<host>", "<device>"})

# The quoted names on an "audio:" log line (src/rt/audio_sdl3.c, audio_device_line), up to the
# line's last quote since a name can hold quotes itself, or to its end when none closes it.
_AUDIO_DEVICE = re.compile(r'((?:(?<![A-Za-z0-9_])|' + _AFTER_ESCAPE + r')audio: [^"\r\n]*)'
                           r'"(?:([^\r\n]*)"|[^\r\n]*)')


def _mask_audio_device(match: re.Match[str]) -> str:
    was = '" (was "' in (match.group(2) or "")
    return match.group(1) + ('"<device>" (was "<device>"' if was else '"<device>"')


def _marker_or(replacement: str) -> Callable[[re.Match[str]], str]:
    """The replacement for a name, except where the match is the word inside one of the
    redaction's own markers, which stays whatever the account or machine is called (#4648)."""
    def replace(match: re.Match[str]) -> str:
        start, end = match.start(), match.end()
        if start > 0 and match.string[start - 1:end + 1] in _MARKERS:
            return match.group(0)
        return replacement
    return replace


def _spellings(values: Iterable[str]) -> list[str]:
    """Each value as it is and as JSON escapes it (``\\u00fc`` for u-umlaut), longest first, so a
    JSON line quoted in a log hides a name like any other line."""
    found = [spelling for value in values for spelling in (value, json.dumps(value)[1:-1])]
    return sorted(dict.fromkeys(found), key=len, reverse=True)


def redact_text(text: str, identity: Identity) -> str:
    """The text with the home folder as ``~``, the account name as ``<user>`` and the machine
    name as ``<host>``. The home folder is found both as the known value and by shape
    (a Windows profile folder with or without a drive or ``/mnt/c`` mount, a Linux ``home`` or
    macOS ``Users`` folder), so a report from another account on the same machine is covered
    too. A path on another drive or a UNC share is ``<path>`` (#4327), as is the company in a
    One Drive folder's name; the folders below ``~`` and the text after a path stay (#5960).
    The sound device an ``audio:`` line names is ``<device>``."""
    text = _AUDIO_DEVICE.sub(_mask_audio_device, text)
    for home in _spellings(identity.home_dirs):
        pattern = _path_regex(home)
        if pattern is not None:
            text = pattern.sub("~", text)

    def users_dir(match: re.Match[str]) -> str:
        name = match.group("name")
        if name.lower() in GENERIC_PROFILE_NAMES:
            return match.group(0)
        # No folder name ends in these: they part it from the next path. Without one, a share there
        # would touch the "~" and look like a JSON-escaped folder below it.
        if name[-1] in " =":
            return "~" + name[-1]
        return "~" + name[len(name.rstrip("\\")):]  # a backslash at the end belongs to an escaped quote

    text = _LINE_OR_QUOTED.sub(_shared_storage, text)
    text = _USERS_DIR.sub(users_dir, text)
    text = _POSIX_HOME.sub(users_dir, text)
    # Again, as "~" ends the word that a profile folder's name was.
    text = _LINE_OR_QUOTED.sub(_shared_storage, text)
    text = _redact_outside_paths(text)
    text = _ONEDRIVE_COMPANY.sub(r"\1<path>", text)
    for name in _spellings(identity.user_names):
        pattern = _name_regex(name)
        if pattern is not None:
            text = pattern.sub(_marker_or("<user>"), text)
    for host in _spellings(identity.host_names):
        pattern = _name_regex(host)
        if pattern is not None:
            text = pattern.sub(_marker_or("<host>"), text)
    return text


def _redact_json(value: object, identity: Identity) -> object:
    """Parsed JSON with every string redacted, keys included. The values are redacted, never the
    serialized text: its escapes split a name that is not plain ASCII, so only part of it matched.
    Keys that become equal are numbered, so none is lost."""
    if isinstance(value, str):
        return redact_text(value, identity)
    if isinstance(value, list):
        return [_redact_json(item, identity) for item in value]
    if isinstance(value, dict):
        out: dict[str, object] = {}
        for key, item in value.items():
            shown = base = redact_text(str(key), identity)
            count = 1
            while shown in out:
                count += 1
                shown = f"{base} ({count})"
            out[shown] = _redact_json(item, identity)
        return out
    return value


# --------------------------------------------------------------------------------------------
# The exclusion rules
# --------------------------------------------------------------------------------------------

def exclusion_reason(path: Path | str) -> str | None:
    """Why a file is never put in a bundle, or None. Applied to every candidate."""
    parts = [p.lower() for p in re.split(r"[\\/]+", str(path)) if p]
    if not parts:
        return "empty path"
    for part in parts[:-1]:
        if part in EXCLUDED_DIR_NAMES:
            return f"inside a '{part}' folder"
    name = parts[-1]
    suffix = Path(name).suffix
    if suffix in EXCLUDED_SUFFIXES:
        return f"'{suffix}' files are game data, dumps, traces or keys"
    for word in EXCLUDED_NAME_WORDS:
        if word in name:
            return f"the name marks a dump, trace or key ('{word}')"
    return None


def looks_like_text(data: bytes) -> bool:
    """Plain text: no NUL byte and under 1% control characters. A planted binary renamed to
    ``.txt`` or ``.log`` is refused here."""
    if b"\x00" in data:
        return False
    if not data:
        return True
    control = sum(1 for b in data if b < 32 and b not in (9, 10, 13, 12))
    return control * 100 <= len(data)


def _decode(data: bytes) -> str:
    if data.startswith(b"\xef\xbb\xbf"):
        data = data[3:]
    if data[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return data.decode("utf-16", errors="replace")
    return data.decode("utf-8", errors="replace")


def _tail(data: bytes, limit: int, newline: bytes = b"\n") -> tuple[bytes, int]:
    """The last ``limit`` bytes from the first whole line, and how many bytes were cut."""
    if len(data) <= limit:
        return data, 0
    cut = len(data) - limit
    # A UTF-16 newline occupies one two-byte code unit; neither a cut nor a match
    # may split a code unit or mistake a neighbouring character's byte for LF.
    width = len(newline)
    cut += -cut % width
    end = data.find(newline, cut)
    while end != -1 and end % width:
        end = data.find(newline, end + 1)
    if end != -1:
        return data[end + width:], end + width
    if width == 2:
        # A complete UTF-16 character can span two code units at the cutoff.
        byteorder: Literal["little", "big"] = "little" if newline == b"\n\x00" else "big"
        before = int.from_bytes(data[cut - 2:cut], byteorder)
        after = int.from_bytes(data[cut:cut + 2], byteorder)
        if 0xD800 <= before <= 0xDBFF and 0xDC00 <= after <= 0xDFFF:
            cut += 2
    return data[cut:], cut


# --------------------------------------------------------------------------------------------
# The plan: what goes in, with the bytes already redacted
# --------------------------------------------------------------------------------------------

@dataclass(frozen=True)
class BundleEntry:
    arcname: str
    data: bytes
    note: str = ""
    log_mtime_ns: int | None = None


@dataclass
class BundlePlan:
    archive_name: str
    entries: list[BundleEntry] = field(default_factory=list)
    skipped: list[tuple[str, str]] = field(default_factory=list)

    def preview(self) -> list[dict[str, object]]:
        """Every file the bundle will hold, with its size, as the launcher shows before writing."""
        return [{"name": e.arcname, "bytes": len(e.data), "note": e.note} for e in self.entries]


@dataclass(frozen=True)
class ReportInputs:
    user_data_root: Path
    logs_dir: Path
    config_dir: Path
    title_id: str = ""
    title_name: str = ""
    region: str = ""
    flight_recorder: Path | None = None
    #: The source commit the player was built from (its About page shows it); "" when unknown.
    build_commit: str = ""
    include_power_and_refresh: bool = False


def resolve_layout(user_data_root: Path, logs_dir: Path | None = None,
                   config_dir: Path | None = None) -> tuple[Path, Path]:
    """The logs and config folders. The player passes both; without them, the layout an
    ``--user-data-root`` gives (``<root>/logs``) or the Windows default (siblings of ``data``)."""
    def pick(given: Path | None, leaf: str) -> Path:
        if given is not None:
            return given
        inside = user_data_root / leaf
        return inside if inside.is_dir() else user_data_root.parent / leaf

    return pick(logs_dir, "logs"), pick(config_dir, "config")


_ID_OK = re.compile(r"^[A-Za-z0-9_\-]{1,32}$")
_UNFINISHED = re.compile(r"\d{8}T\d{6}Z-[a-z0-9-]+\.zip\.partial")   # build_plan's archive_name
#: The build commit the player's About page shows: a short or full hex object id.
_COMMIT_OK = re.compile(r"^[0-9a-f]{4,64}$")


def _slug(text: str, fallback: str) -> str:
    slug = re.sub(r"[^a-z0-9]+", "-", text.lower()).strip("-")[:48]
    return slug or fallback


def _read_allowed(path: Path, limit: int, plan: BundlePlan, label: str,
                  identity: Identity | None) -> BundleEntry | None:
    """Read one allow-listed file: refuse it by rule, require plain text, keep a tail, redact.
    With no ``identity`` the text comes back as read, for a caller that redacts it as JSON."""
    # The rules judge the name inside the bundle, not the folders above the source file.
    reason = exclusion_reason(label)
    if reason:
        plan.skipped.append((label, reason))
        return None
    try:
        with path.open("rb") as stream:
            # A log may rotate. Take the size and time from the file we actually read.
            info = os.fstat(stream.fileno())
            start = max(0, info.st_size - limit - _LOG_TAIL_MARGIN)
            # Remember the byte order even when the retained window omits the BOM.
            encoding = {b"\xff\xfe": "utf-16-le", b"\xfe\xff": "utf-16-be"}.get(stream.read(2))
            if encoding:
                start += start % 2
            stream.seek(start)
            raw = stream.read(limit + _LOG_TAIL_MARGIN)
    except OSError as exc:
        plan.skipped.append((label, f"could not be read ({exc.strerror or exc})"))
        return None
    newline = "\n".encode(encoding) if encoding else b"\n"
    raw, window_cut = _tail(raw, limit, newline)
    cut = start + window_cut
    text = raw.decode(encoding, errors="replace") if encoding and cut else _decode(raw)
    if not looks_like_text(text.encode("utf-8") if encoding else raw):
        plan.skipped.append((label, "is not plain text"))
        return None
    # A replay is text. Refuse it even under a log name or with its header outside the tail.
    if re.search(r"^(?:NKREC|NKPAD|NKANSW|NKDLG|NKCLK|NKCKPT|NKREC_END) ", text, re.MULTILINE):
        plan.skipped.append((label, "contains replay data"))
        return None
    if identity is not None:
        text = redact_text(text, identity)
    note = f"first {cut} bytes left out" if cut else ""
    if cut:
        text = f"[{cut} earlier bytes left out]\n" + text
    return BundleEntry(label, text.encode("utf-8"), note, info.st_mtime_ns if label.startswith("logs/") else None)


# A key naming a secret, or the console nickname the user chose (#2197), which can be a real
# name or handle. "nickname$" leaves "nickname_asked", a plain flag, as it is.
_SENSITIVE_KEY = re.compile(
    r"(token|secret|password|passwd|credential|api[_-]?key|private|nickname$)", re.I)


def _scrub_json(value: object) -> object:
    if isinstance(value, dict):
        return {k: ("<removed>" if _SENSITIVE_KEY.search(str(k)) else _scrub_json(v))
                for k, v in value.items()}
    if isinstance(value, list):
        return [_scrub_json(v) for v in value]
    return value


def flight_recorder_summary(path: Path, identity: Identity) -> str:
    """A summary of a flight-recorder bundle: its scalar fields and the size of each list or
    table, never the memory, register or event contents."""
    data = json.loads(path.read_bytes().decode("utf-8", errors="replace"))
    summary: dict[str, object] = {"file": path.name, "bytes": path.stat().st_size}
    if isinstance(data, dict):
        for key, value in data.items():
            if isinstance(value, (str, int, float, bool)) or value is None:
                summary[key] = value
            elif isinstance(value, (list, dict)):
                summary[f"{key}_count"] = len(value)
    else:
        summary["note"] = "the file is not a JSON object"
    return json.dumps(_redact_json(_scrub_json(summary), identity), indent=2, sort_keys=True)


def _newest(paths: Iterable[Path]) -> list[Path]:
    stamped: list[tuple[float, str, Path]] = []
    for path in paths:
        try:
            stamped.append((path.stat().st_mtime, path.name, path))
        except OSError:
            continue
    return [path for _modified, _name, path in sorted(stamped, reverse=True)]


def runtime_logs(logs_dir: Path, title_id: str) -> list[Path]:
    """The last two runtime logs for the title (``game-<id>-last.txt`` and ``-prev.txt``), or,
    with no title, the two newest runtime logs of any title."""
    if title_id:
        names = [f"game-{title_id}-last.txt", f"game-{title_id}-prev.txt"]
        return [logs_dir / n for n in names if (logs_dir / n).is_file()]
    found = [p for p in logs_dir.glob("game-*-last.txt") if p.is_file()]
    return _newest(found)[:RUNTIME_LOG_COUNT]


#: The line "Mark a problem here" on the pause menu writes (PAUSE_MARK_FORMAT in src/rt/gui.c).
_MARK = re.compile(
    r"SR_MARK: problem=(?P<kind>audio|video|input|other) "
    r"utc=(?P<date>\d{4}-\d{2}-\d{2})T(?P<time>\d{2}:\d{2}:\d{2})Z "
    r"run_ms=(?P<ms>\d{1,20}) vblank=(?P<vblank>\d{1,10}) mode=(?P<mode>authentic|enhanced|ace)")
#: What went wrong, in the words of the mark page's buttons.
_MARK_WORDS = {"audio": "Sound", "video": "Picture", "input": "Controls", "other": "Something else"}


def problem_marks(path: Path) -> list[str]:
    """The moments the player marked in a runtime log, oldest first, one line each. The whole log is
    read, a piece of a line at a time: a mark from early in a long run stays listed although the
    bundle keeps only the log's tail. A log the launcher cut has the earlier marks at its top
    (nk_launch_keep_run_log_in). Only the fields the game writes are used, never other text."""
    marks: list[str] = []
    try:
        with path.open("rb") as stream:
            encoding = "utf-16" if stream.read(2) in (b"\xff\xfe", b"\xfe\xff") else "utf-8-sig"
        with path.open("r", encoding=encoding, errors="replace") as log:
            for line in iter(lambda: log.readline(4096), ""):
                found = _MARK.fullmatch(line.rstrip("\r\n")) if line.startswith("SR_MARK: ") else None
                if found is None:
                    continue
                seconds = int(found["ms"]) // 1000
                marks.append(f"{found['date']} {found['time']}Z  {_MARK_WORDS[found['kind']]}  "
                             f"{seconds // 3600}:{seconds // 60 % 60:02d}:{seconds % 60:02d} into the run, "
                             f"VBLANK {int(found['vblank'])}, {found['mode'].capitalize()}")
    except OSError:
        return marks
    return marks


def settings_files(config_dir: Path) -> list[Path]:
    """The settings files: the ``.json`` files directly in the config folder."""
    if not config_dir.is_dir():
        return []
    return sorted(p for p in config_dir.glob("*.json") if p.is_file())


def run_doctor(project_root: Path, timeout: float = 90.0, *, include_failure_detail: bool = False) -> str:
    """Run ``tools/nk_doctor.py --json``. Raw failure details are for local diagnostics only."""
    script = project_root / "tools" / "nk_doctor.py"
    if not script.is_file():
        return "nk_doctor is not installed beside this player; no results."
    # The player runs this Python as an embeddable distribution, which does not put the script's
    # folder on sys.path, so nk_doctor could not import its own modules (#4316). The folder is
    # added here.
    launcher = ("import runpy, sys; sys.path.insert(0, sys.argv[1]); sys.argv = sys.argv[2:]; "
                "runpy.run_path(sys.argv[0], run_name='__main__')")
    try:
        done = subprocess.run([sys.executable, "-c", launcher, str(script.parent), str(script), "--json"],
                              capture_output=True, encoding="utf-8", errors="replace",
                              timeout=timeout, cwd=str(project_root), check=False)
    except (OSError, subprocess.SubprocessError) as exc:
        if include_failure_detail:
            return f"nk_doctor could not run: {exc}"
        if isinstance(exc, subprocess.TimeoutExpired):
            return "nk_doctor timed out."
        return "nk_doctor could not run."
    text = done.stdout.strip()
    if text:
        return text
    status = f"nk_doctor printed nothing (exit {done.returncode})"
    if include_failure_detail:
        reason = next((line.strip() for line in reversed(done.stderr.splitlines()) if line.strip()), "")
        if reason:
            status += f": {reason}"
    return status + "."


#: The region a disc id states, named as the player's disc check names it (tools/nk_core/iso_inspect.py).
_REGION_BY_PREFIX = (("UCUS", "NA"), ("ULUS", "NA"), ("UCES", "EU"), ("ULES", "EU"),
                     ("UCJS", "JP"), ("ULJS", "JP"), ("UCAS", "ASIA"), ("ULAS", "ASIA"))


def disc_region(title_id: str) -> str:
    """The region a PSP disc id states, or "" when it states none."""
    upper = title_id.upper()
    for prefix, region in _REGION_BY_PREFIX:
        if upper.startswith(prefix):
            return region
    return ""


def _memory_bytes() -> int | None:
    try:
        if sys.platform == "win32":
            import ctypes

            class Status(ctypes.Structure):
                _fields_ = [("length", ctypes.c_ulong), ("load", ctypes.c_ulong),
                            ("total", ctypes.c_ulonglong), ("avail", ctypes.c_ulonglong),
                            ("tpage", ctypes.c_ulonglong), ("apage", ctypes.c_ulonglong),
                            ("tvirt", ctypes.c_ulonglong), ("avirt", ctypes.c_ulonglong),
                            ("ext", ctypes.c_ulonglong)]

            status = Status()
            status.length = ctypes.sizeof(Status)
            if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status)):  # type: ignore[attr-defined]
                return int(status.total)
            return None
        if sys.platform.startswith("linux"):
            for line in Path("/proc/meminfo").read_text(encoding="ascii", errors="replace").splitlines():
                if line.startswith("MemTotal:"):
                    return int(line.split()[1]) * 1024
        elif hasattr(os, "sysconf"):
            return int(os.sysconf("SC_PAGE_SIZE")) * int(os.sysconf("SC_PHYS_PAGES"))
    except (OSError, ValueError, AttributeError, KeyError):
        return None
    return None


def _gpu_lines() -> list[str]:
    """The video adapters and drivers the OS reports, best effort and read-only."""
    try:
        env: dict[str, str] | None = None
        if sys.platform == "win32":
            command = [powershell_exe(), "-NoProfile", "-NonInteractive", "-Command",
                       # Without this the names come in the console's code page (#5714).
                       "[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "
                       "Get-CimInstance Win32_VideoController | ForEach-Object "
                       "{ $_.Name + ' | driver ' + $_.DriverVersion }"]
            env = powershell_env()
        elif sys.platform.startswith("linux"):
            command = ["lspci"]
        else:
            return []
        done = subprocess.run(command, capture_output=True, timeout=20, env=env, check=False)
    except (OSError, subprocess.SubprocessError):
        return []
    # Decoded here: with text=True a byte that is not UTF-8 leaves stdout None on Windows.
    text = (done.stdout or b"").decode("utf-8", errors="replace")
    # A control character in a name becomes a space, never part of the report.
    shown = ("".join(ch if ch.isprintable() else " " for ch in ln) for ln in text.split("\n"))
    lines = [ln.strip() for ln in shown if ln.strip()]
    if sys.platform.startswith("linux"):
        lines = [ln for ln in lines if re.search(r"VGA|3D|Display", ln)]
    return lines[:4]


def _power_text(plugged_in: bool | None, percent: int | None) -> str:
    if plugged_in is None:
        return "unknown"
    text = "plugged in" if plugged_in else "on battery"
    return text if percent is None else f"{text}, {percent}% charged"


def _windows_power(kernel32: Any) -> str:
    """GetSystemPowerStatus: 255 is unknown for each field, battery flag 128 is no battery."""
    import ctypes

    class PowerStatus(ctypes.Structure):
        _fields_ = [("ac_line", ctypes.c_uint8), ("battery_flag", ctypes.c_uint8),
                    ("percent", ctypes.c_uint8), ("system_flag", ctypes.c_uint8),
                    ("life", ctypes.c_uint32), ("full_life", ctypes.c_uint32)]

    status = PowerStatus()
    if not kernel32.GetSystemPowerStatus(ctypes.byref(status)):
        return "unknown"
    battery = status.battery_flag == 255 or not status.battery_flag & 128
    return _power_text({0: False, 1: True}.get(status.ac_line),
                       status.percent if battery and status.percent <= 100 else None)


def _linux_power(supplies: Path) -> str:
    """The PC's own supplies under sysfs; a mouse's or a controller's battery has scope Device."""
    def value(supply: Path, name: str) -> str:
        try:
            return (supply / name).read_text(encoding="ascii", errors="replace").strip()
        except OSError:
            return ""

    online: list[bool] = []
    batteries: set[str] = set()
    percent: int | None = None
    for supply in sorted(supplies.iterdir()):
        if value(supply, "scope") == "Device":
            continue
        kind = value(supply, "type")
        if kind == "Battery":
            batteries.add(value(supply, "status"))
            capacity = value(supply, "capacity")
            if percent is None and capacity.isdecimal() and int(capacity) <= 100:
                percent = int(capacity)
        elif kind in ("Mains", "USB") and value(supply, "online") in ("0", "1"):
            online.append(value(supply, "online") != "0")
    # A supply that is offline proves no battery: a desktop's empty USB-C port is one too.
    if any(online):
        return _power_text(True, percent)
    if "Discharging" in batteries:
        return _power_text(False, percent)
    charged = {"Charging"} if online else {"Charging", "Full", "Not charging"}
    return _power_text(True if batteries & charged else None, percent)


def _power_state() -> str:
    """Whether the PC runs on its battery, which slows many laptops; best effort and read-only."""
    try:
        if sys.platform == "win32":
            import ctypes
            return _windows_power(ctypes.windll.kernel32)
        if sys.platform.startswith("linux"):
            return _linux_power(Path("/sys/class/power_supply"))
    except (OSError, AttributeError):
        pass
    return "unknown"


def _windows_refresh_rates(user32: Any) -> list[str]:
    """The current rate of each display on the desktop, the main one first. A driver answers 0
    or 1 for its default rate, which names no number."""
    import ctypes

    class DisplayDevice(ctypes.Structure):
        _fields_ = [("size", ctypes.c_uint32), ("name", ctypes.c_uint16 * 32),
                    ("description", ctypes.c_uint16 * 128), ("state", ctypes.c_uint32),
                    ("id", ctypes.c_uint16 * 128), ("key", ctypes.c_uint16 * 128)]

    class DisplayMode(ctypes.Structure):  # DEVMODEW, 220 bytes
        _fields_ = [("name", ctypes.c_uint16 * 32), ("versions", ctypes.c_uint16 * 2),
                    ("size", ctypes.c_uint16), ("extra", ctypes.c_uint16),
                    ("fields", ctypes.c_uint32), ("position", ctypes.c_uint32 * 4),
                    ("printer", ctypes.c_uint16 * 5), ("form", ctypes.c_uint16 * 32),
                    ("log_pixels", ctypes.c_uint16), ("bits", ctypes.c_uint32),
                    ("width", ctypes.c_uint32), ("height", ctypes.c_uint32),
                    ("flags", ctypes.c_uint32), ("frequency", ctypes.c_uint32),
                    ("rest", ctypes.c_uint32 * 8)]

    attached, primary, current_settings = 1, 4, 0xFFFFFFFF
    rates: list[tuple[bool, str]] = []
    for index in range(16):
        device = DisplayDevice(size=ctypes.sizeof(DisplayDevice))
        if not user32.EnumDisplayDevicesW(None, index, ctypes.byref(device), 0):
            break
        mode = DisplayMode(size=ctypes.sizeof(DisplayMode))
        if (device.state & attached
                and user32.EnumDisplaySettingsW(device.name, current_settings, ctypes.byref(mode))
                and mode.frequency > 1):
            rates.append((not device.state & primary, f"{mode.frequency} Hz"))
    return [rate for _secondary, rate in sorted(rates, key=lambda item: item[0])]


def _xrandr_refresh_rates(text: str) -> list[str]:
    """The rate ``xrandr --current`` marks with ``*`` for each output, the primary one first."""
    rates: list[tuple[bool, str]] = []
    is_primary = False
    for line in text.splitlines():
        if line[:1].strip():
            is_primary = " connected primary " in line
        elif match := re.search(r"\s(\d+(?:\.\d+)?)\*", line):
            rates.append((not is_primary, f"{match.group(1)} Hz"))
    return [rate for _secondary, rate in sorted(rates, key=lambda item: item[0])]


def _refresh_rates() -> list[str]:
    """The displays' refresh rates the OS reports, best effort and read-only."""
    try:
        if sys.platform == "win32":
            import ctypes
            return _windows_refresh_rates(ctypes.windll.user32)
        if sys.platform.startswith("linux"):
            done = subprocess.run(["xrandr", "--current"], capture_output=True, text=True,
                                  timeout=20, check=False)
            return _xrandr_refresh_rates(done.stdout)
    except (OSError, AttributeError, subprocess.SubprocessError):
        pass
    return []


def _project_identity(project_root: Path, build_commit: str = "") -> tuple[str, str]:
    """The Nakagawa version and source commit, best effort. The commit is the player's own
    (the About page's) when it was given; an installed copy has no git folder to ask (#4316)."""
    version = "unknown"
    header = project_root / "src" / "player" / "ui" / "player_ui_nk.h"
    try:
        # Match make_app_icon.read_version without importing its build-time app identity checks.
        # C joins adjacent literals, so the first one alone could mislabel a development build.
        definitions = re.findall(r"^[ \t]*#[ \t]*define[ \t]+NK_PLAYER_VERSION\b.*$",
                                 header.read_text(encoding="utf-8"), re.M)
        if len(definitions) == 1:
            number = r"(?:0|[1-9][0-9]*)"
            match = re.fullmatch(
                rf'#define[ \t]+NK_PLAYER_VERSION[ \t]+"({number}\.{number}\.{number}(?:-(?:dev|rc\.[1-9][0-9]*))?)"'
                r'[ \t]*(?://.*|/\*(?:[^*]|\*(?!/))*\*/[ \t]*)?', definitions[0])
            if match:
                version = match.group(1)
    except OSError:
        pass
    if build_commit:
        return version, build_commit
    commit = "unknown"
    try:
        done = subprocess.run(["git", "-C", str(project_root), "rev-parse", "--short=12", "HEAD"],
                              capture_output=True, text=True, timeout=10, check=False)
        if done.returncode == 0 and done.stdout.strip():
            commit = done.stdout.strip()
    except (OSError, subprocess.SubprocessError):
        pass
    return version, commit


def _tools_version(project_root: Path) -> str:
    try:
        match = re.search(r'^version\s*=\s*"([^"]+)"', (project_root / "pyproject.toml").read_text(encoding="utf-8"), re.M)
        return match.group(1) if match else "unknown"
    except OSError:
        return "unknown"


def build_about(inputs: ReportInputs, entries: Sequence[BundleEntry], project_root: Path,
                now: _dt.datetime, gpu: Callable[[], list[str]] = _gpu_lines,
                memory: Callable[[], int | None] = _memory_bytes,
                redact: Callable[[str], str] = lambda text: text,
                power: Callable[[], str] = _power_state,
                refresh: Callable[[], list[str]] = _refresh_rates,
                marks: Sequence[tuple[str, Sequence[str]]] = ()) -> str:
    """``about.txt``: problem marks, versions, machine, title, package state and the file list with times.
    ``redact`` is applied to each value the file quotes, never to its own words, so they stay
    whatever the account or machine is called (#4648)."""
    version, commit = _project_identity(project_root, inputs.build_commit)
    ram = memory()
    lines = [
        "Nakagawa Recomp problem report",
        f"Made: {now.strftime('%Y-%m-%d %H:%M:%SZ')} on this device. Nothing was uploaded.",
        "Redacted: your home folder is shown as ~, your account name as <user> and this device's",
        "name as <host>. Game files, saves, dumps, traces and keys are never included.",
        "",
    ]
    if marks:
        lines.append("Problems marked in the game:")
        for name, moments in marks:
            left = len(moments) - MAX_MARKS_LISTED
            lines.append(f"  {redact(name)}")
            if left > 0:
                lines.append(f"    {left} earlier not listed")
            lines += [f"    {moment}" for moment in moments[-MAX_MARKS_LISTED:]]
        lines.append("")
    lines += [
        f"Report format: {SCHEMA_VERSION}",
        f"Nakagawa version: {redact(version)}",
        f"Source commit: {redact(commit)}",
        f"Tools version: {redact(_tools_version(project_root))}",
        f"Python: {redact(platform.python_version())}",
        f"OS: {redact(platform.platform())}",
        f"CPU: {redact(platform.processor() or platform.machine() or 'unknown')}",
        f"RAM: {f'{ram // (1024 * 1024)} MiB' if ram else 'unknown'}",
    ]
    adapters = [redact(adapter) for adapter in gpu()]
    lines.append("GPU and driver: " + (adapters[0] if adapters else "unknown"))
    lines.extend("                " + extra for extra in adapters[1:])
    if inputs.include_power_and_refresh:
        lines += [
            f"Display refresh rate: {', '.join(refresh()) or 'unknown'}",
            f"Power: {power()}",
        ]
    state, package_times = _package_state(inputs)
    lines += [
        f"Title id: {redact(inputs.title_id) if inputs.title_id else 'none chosen'}",
        f"Title name: {redact(inputs.title_name) if inputs.title_name else 'none chosen'}",
        f"Region: {redact(inputs.region or disc_region(inputs.title_id) or 'unknown')}",
        f"Package state: {state}",
        "",
        "Files in this report:",
    ]
    for entry in entries:
        line = f"  {redact(entry.arcname)}  ({len(entry.data)} bytes)"
        if entry.log_mtime_ns is not None:
            try:
                written = _dt.datetime.fromtimestamp(entry.log_mtime_ns // 1_000_000_000, _dt.timezone.utc)
                line += f"  last written {written:%Y-%m-%d %H:%M:%SZ}"
            except (OSError, OverflowError, ValueError):
                line += "  last written time unknown"
            # A game log names the title, not the variant that ran.
            if (entry.arcname.startswith("logs/game-") and package_times
                    and entry.log_mtime_ns < min(package_times)):
                which = "the package" if len(package_times) == 1 else "all installed packages"
                line += f"  (older than {which})"
        lines.append(line + ("  " + redact(entry.note) if entry.note else ""))
    return "\n".join(lines) + "\n"


def _package_for_title(name: str, title_id: str) -> bool:
    """Match nk_title_manifest_package_dir_name, including a timing and hook pair."""
    if os.path.normcase(name[:len(title_id)]) != os.path.normcase(title_id):
        return False
    suffix = name[len(title_id):]
    if not suffix:
        return True
    if not suffix.startswith("-enhanced-"):
        return False
    variant = suffix.removeprefix("-enhanced-")
    ids = variant.split("+")
    return (len(variant) <= 64 and len(ids) <= 2 and len(set(ids)) == len(ids)
            and all(re.fullmatch(r"[a-z0-9][a-z0-9._-]*", item) for item in ids))


def _package_state(inputs: ReportInputs) -> tuple[str, list[int]]:
    """Report the selected title's state and package times in ns, only if all are known."""
    if not inputs.title_id:
        return "no title chosen", []
    root = inputs.user_data_root
    times: list[int] = []
    unknown = False
    try:
        for folder in (root / "packages").iterdir():
            if not _package_for_title(folder.name, inputs.title_id):
                continue
            try:
                marker = (folder / "package.json").stat()
            except (FileNotFoundError, NotADirectoryError):
                continue
            except OSError:
                unknown = True
                continue
            if stat.S_ISREG(marker.st_mode):
                times.append(marker.st_mtime_ns)
    except (FileNotFoundError, NotADirectoryError):
        pass
    except OSError:
        unknown = True
    state = "built" if times else "unknown" if unknown else "not built"
    staged = (root / "titles" / inputs.title_id).is_dir()
    return f"package {state}; game {'staged' if staged else 'not staged'}", [] if unknown else times


def build_plan(inputs: ReportInputs, identity: Identity, project_root: Path,
               now: _dt.datetime | None = None,
               doctor: Callable[[Path], str] = run_doctor,
               gpu: Callable[[], list[str]] = _gpu_lines,
               memory: Callable[[], int | None] = _memory_bytes,
               power: Callable[[], str] = _power_state,
               refresh: Callable[[], list[str]] = _refresh_rates) -> BundlePlan:
    """Collect, check and redact everything the report will hold; write nothing."""
    now = now or _dt.datetime.now(_dt.timezone.utc)
    if inputs.title_id and not _ID_OK.match(inputs.title_id):
        raise ReportError("The title id may hold only letters, digits, '-' and '_' (at most 32).")
    if inputs.build_commit and not _COMMIT_OK.match(inputs.build_commit):
        raise ReportError("The build commit may hold only lowercase hex digits (4 to 64).")
    stamp = now.strftime("%Y%m%dT%H%M%SZ")
    slug = _slug(inputs.title_name or inputs.title_id, "launcher")
    plan = BundlePlan(archive_name=f"{stamp}-{slug}.zip")

    def take(path: Path, arcname: str, limit: int) -> None:
        entry = _read_allowed(path, limit, plan, arcname, identity)
        if entry is not None:
            plan.entries.append(entry)

    logs = inputs.logs_dir
    marks: list[tuple[str, list[str]]] = []
    if logs.is_dir():
        for path in runtime_logs(logs, inputs.title_id):
            taken = len(plan.entries)
            take(path, f"logs/{path.name}", MAX_LOG_BYTES)
            if len(plan.entries) > taken and (moments := problem_marks(path)):
                marks.append((f"logs/{path.name}", moments))
        for name in ("player-output.txt", "developer-log.txt"):
            if (logs / name).is_file():
                take(logs / name, f"logs/{name}", MAX_LOG_BYTES)
    for path in settings_files(inputs.config_dir):
        entry = _read_allowed(path, MAX_SMALL_BYTES, plan, f"settings/{path.name}", None)
        if entry is None:
            continue
        try:
            settings = _scrub_json(json.loads(entry.data.decode("utf-8")))
            scrubbed = json.dumps(_redact_json(settings, identity), indent=2, sort_keys=True)
            entry = BundleEntry(entry.arcname, (scrubbed + "\n").encode("utf-8"), entry.note)
        except ValueError:
            # Not valid JSON, so its keys cannot be found to redact: it could carry the nickname
            # (#2197) or a token as plain text. It is left out, and a note in its place says why.
            reason = "is not valid JSON, so it was left out: it could hold the nickname or a token"
            plan.skipped.append((entry.arcname, reason))
            note = (f"{path.name} {reason}, which the report removes only from a file it can read "
                    "as JSON.\n")
            plan.entries.append(BundleEntry(f"{entry.arcname}.left-out.txt", note.encode("utf-8")))
            continue
        plan.entries.append(entry)

    recorder = inputs.flight_recorder
    if recorder is None and logs.is_dir():
        found = _newest(logs.glob("flight-recorder*.json"))
        recorder = found[0] if found else None
    if recorder is not None and recorder.is_file():
        excluded = exclusion_reason(recorder.name)
        if excluded:
            plan.skipped.append(("flight-recorder summary", excluded))
        else:
            try:
                summary = flight_recorder_summary(recorder, identity)
                plan.entries.append(BundleEntry("flight-recorder-summary.json", (summary + "\n").encode("utf-8"),
                                                "scalar fields and sizes only"))
            except (OSError, ValueError) as exc:
                plan.skipped.append(("flight-recorder summary", f"could not be summarised ({exc})"))

    # nk_doctor prints JSON; a sentence saying why there are no results is plain text.
    doctor_text = doctor(project_root)
    try:
        doctor_text = json.dumps(_redact_json(json.loads(doctor_text), identity), indent=2, sort_keys=True)
    except ValueError:
        doctor_text = redact_text(doctor_text, identity)
    plan.entries.append(BundleEntry("nk_doctor.txt", (doctor_text.rstrip() + "\n").encode("utf-8")))
    about = build_about(inputs, plan.entries, project_root, now, gpu, memory,
                        lambda text: redact_text(text, identity), power, refresh, marks)
    plan.entries.insert(0, BundleEntry("about.txt", about.encode("utf-8")))
    return plan


def _remove_unfinished(output_dir: Path) -> None:
    """Take away what earlier reports that failed had to leave (write_bundle). One written in the
    last minutes can be another report's that is still being made."""
    for path in output_dir.glob("*.zip.partial"):
        with contextlib.suppress(OSError):
            if _UNFINISHED.fullmatch(path.name) and time.time() - path.stat().st_mtime > 300:
                path.unlink()


def write_bundle(plan: BundlePlan, output_dir: Path, now: _dt.datetime | None = None,
                 answer: Callable[[Path], None] | None = None) -> Path:
    """Write the plan's files as one ZIP in ``output_dir`` (made if missing). The archive is
    written beside its final name and renamed, so a failed write leaves no half-made report.
    ``answer`` tells the caller the final path just before that: when it can't, there is no report."""
    now = now or _dt.datetime.now(_dt.timezone.utc)
    stamp = (max(now.year, 1980), now.month, now.day, now.hour, now.minute, now.second - now.second % 2)
    try:
        output_dir.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        raise ReportError(f"The reports folder could not be made: {exc.strerror or exc}.") from exc
    _remove_unfinished(output_dir)
    final = output_dir / plan.archive_name
    partial = output_dir / (plan.archive_name + ".partial")
    try:
        with zipfile.ZipFile(partial, "w", zipfile.ZIP_DEFLATED) as archive:
            for entry in plan.entries:
                info = zipfile.ZipInfo(entry.arcname, date_time=stamp)
                info.compress_type = zipfile.ZIP_DEFLATED
                info.external_attr = 0o644 << 16
                archive.writestr(info, entry.data)
        if answer:
            answer(final)
        os.replace(partial, final)
    except OSError as exc:
        reason = f"The report could not be written: {exc.strerror or exc}."
        try:
            partial.unlink(missing_ok=True)
        except OSError:
            # On a line of its own: the player shows the first one (player_report_error_line). The
            # next report takes the file away.
            reason += f"\nAn unfinished file was left in the reports folder: {partial.name}"
        raise ReportError(reason) from exc
    return final
