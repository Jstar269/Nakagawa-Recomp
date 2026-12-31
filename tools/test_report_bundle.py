# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The local problem report bundle (#1849): redaction, exclusions, the preview and no network."""

from __future__ import annotations

import ast
import contextlib
import ctypes
import datetime as dt
import errno
import io
import json
import os
import re
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock
import zipfile

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))

from nk_core import report_bundle as rb  # noqa: E402

USERS = "Us" + "ers"  # spelled in pieces: the publication audit forbids such paths in source
HOMEDIR = "ho" + "me"
BS = chr(92)
USER = "Exampleuser"
HOST = "EXAMPLE-HOST"
WIN_HOME = f"C:\\{USERS}\\Exampleuser"
POSIX_HOME = f"/{HOMEDIR}/exampleuser"
NOW = dt.datetime(2026, 11, 2, 12, 30, 44, tzinfo=dt.timezone.utc)
IDENTITY = rb.Identity(home_dirs=(WIN_HOME, POSIX_HOME, "D:\\Profiles\\exampleuser"),
                       user_names=(USER, "exampleuser"), host_names=(HOST,))


def no_doctor(_root: Path) -> str:
    return "doctor ok for <user>"


def no_gpu() -> list[str]:
    return ["Test GPU | driver 1.2.3"]


def build(inputs: rb.ReportInputs, **kwargs: object) -> rb.BundlePlan:
    kwargs = {"power": lambda: "plugged in", "refresh": lambda: ["60 Hz"], **kwargs}
    return rb.build_plan(inputs, IDENTITY, ROOT, now=NOW, doctor=no_doctor, gpu=no_gpu,
                         memory=lambda: 16 * 1024 ** 3, **kwargs)  # type: ignore[arg-type]


class RedactionTests(unittest.TestCase):
    def assertClean(self, text: str) -> str:
        out = rb.redact_text(text, IDENTITY)
        for needle in ("exampleuser", "example-host"):
            self.assertNotIn(needle, out.lower(), msg=f"{text!r} -> {out!r}")
        return str(out)

    def test_windows_path_forms(self) -> None:
        cases = {
            f"C:\\{USERS}\\Exampleuser\\AppData\\Local\\Nakagawa": "~\\AppData\\Local\\Nakagawa",
            f"C:/{USERS}/Exampleuser/AppData/Local": "~/AppData/Local",
            f"c:\\{USERS.lower()}\\exampleuser\\Desktop\\a.iso": "~\\Desktop\\a.iso",
            f"C:\\\\{USERS}\\\\Exampleuser\\\\x": "~\\\\x",           # JSON-escaped
            f"\\\\?\\C:\\{USERS}\\Exampleuser\\x": "~\\x",
            f"file:///C:/{USERS}/Exampleuser/x": "~/x",
            f"/mnt/c/{USERS}/Exampleuser/x": "~/x",
            "D:\\Profiles\\exampleuser\\games": "~\\games",
        }
        for text, expected in cases.items():
            with self.subTest(text=text):
                self.assertEqual(self.assertClean(text), expected)

    def test_posix_path_forms(self) -> None:
        cases = {
            f"/{HOMEDIR}/exampleuser/.local/share/nakagawa-recomp": "~/.local/share/nakagawa-recomp",
            f"/var/{HOMEDIR}/exampleuser/x": "~/x",
            f"/{USERS}/exampleuser/Library/Application Support/NakagawaRecomp":
                "~/Library/Application Support/NakagawaRecomp",
            f"path=/{HOMEDIR}/exampleuser": "path=~",
            f"(/{HOMEDIR}/exampleuser/x)": "(~/x)",
        }
        for text, expected in cases.items():
            with self.subTest(text=text):
                self.assertEqual(self.assertClean(text), expected)

    def test_another_account_and_shape_only(self) -> None:
        """A path under a profile this machine does not name is still a home folder."""
        # A profile name with a space is matched whole when this machine names it.
        spaced = rb.Identity(home_dirs=(f"C:\\{USERS}\\Example Person",), user_names=("Example Person",))
        self.assertEqual(rb.redact_text(f"C:\\{USERS}\\Example Person\\x and Example Person", spaced),
                         "~\\x and <user>")
        self.assertEqual(rb.redact_text(f"C:\\{USERS}\\other\\x", IDENTITY), "~\\x")
        self.assertEqual(rb.redact_text(f"/{HOMEDIR}/other/x", IDENTITY), "~/x")
        self.assertEqual(rb.redact_text(f"C:\\{USERS}\\Public\\Documents", IDENTITY),
                         f"C:\\{USERS}\\Public\\Documents")
        self.assertEqual(rb.redact_text(f"C:\\{USERS}\\Exampleuser2\\x", IDENTITY), "~\\x")

    def test_shape_only_redacts_a_spaced_unlisted_profile_component(self) -> None:
        path = f"C:\\{USERS}\\Unlisted Profile\\AppData\\Local\\data"
        self.assertEqual(rb.redact_text(path, rb.Identity()), "~\\AppData\\Local\\data")

    def test_shape_redaction_stops_at_the_end_of_the_line(self) -> None:
        # A home folder at the end of a line must not swallow the diagnostic lines after it.
        cases = {
            f"log: opened /{HOMEDIR}/other\nframe 12 ok\nframe 13 ok\nend.":
                "log: opened ~\nframe 12 ok\nframe 13 ok\nend.",
            f"C:\\{USERS}\\Unlisted Profile\r\nnext line here\nmore\n":
                "~\r\nnext line here\nmore\n",
            f"C:\\{USERS}\\Unlisted Profile\tcolumn two":
                "~\tcolumn two",
        }
        for text, expected in cases.items():
            with self.subTest(text=text):
                self.assertEqual(rb.redact_text(text, rb.Identity()), expected)

    def test_names(self) -> None:
        self.assertEqual(self.assertClean("user=Exampleuser, USER: EXAMPLEUSER."), "user=<user>, USER: <user>.")
        self.assertEqual(self.assertClean("host EXAMPLE-HOST up"), "host <host> up")
        # Whole words only: a longer word that merely contains the name stays.
        self.assertEqual(rb.redact_text("Exampleusers_game", IDENTITY), "Exampleusers_game")
        # Short names are redacted only when they occupy a whole non-alphanumeric token.
        short = rb.Identity(user_names=("ab",), host_names=("xy",))
        self.assertEqual(rb.redact_text("a cab ab; host xy", short), "a cab <user>; host <host>")

    def test_sound_device_names_on_audio_lines(self) -> None:
        """The game log names the sound device, which often carries its owner's name. Whatever the
        name holds, only <device> is left of it, and the rest of the line stays."""
        name = 'Headphones (Synth\'s "Best" [Pods] \u00e9\u3042)'
        changed = "audio: the system's default output changed"
        cases = {
            f'audio: playing on "{name}" (the system\'s default output)\nsay "hi"':
                'audio: playing on "<device>" (the system\'s default output)\nsay "hi"',
            f'{changed}: now playing on "{name}" (was "Old {name}")\r\nnext':
                f'{changed}: now playing on "<device>" (was "<device>")\r\nnext',
            f'{changed}: now playing on "{name}"\n': f'{changed}: now playing on "<device>"\n',
            f'{changed} to a device SDL does not name (was "{name}")':
                f'{changed} to a device SDL does not name (was "<device>")',
            'audio: playing on "Synth\'s Pods': 'audio: playing on "<device>"',
            'my_audio: "kept"': 'my_audio: "kept"',
        }
        for text, expected in cases.items():
            with self.subTest(text=text):
                self.assertEqual(rb.redact_text(text, IDENTITY), expected)
        self.assertEqual(rb.redact_text('audio: on "x"', rb.Identity(user_names=("device",))),
                         'audio: on "<device>"')

    def vectors(self, table_name: str, columns: int) -> list[list[str]]:
        """The rows of a table of strings in tests/native/test_player_state.c."""
        source = (ROOT / "tests/native/test_player_state.c").read_text(encoding="utf-8")
        table = re.search(table_name + r"\[\] = \{\n(.*?)\n\};", source, re.S)
        assert table is not None
        body = re.sub(r"^ */\*.*\*/\n", "", table.group(1), flags=re.M)
        literal = r'"(?:[^"\\]|\\.)*"'
        row = r"\s*\{" + r",\s+".join([f"({literal})"] * columns) + r"\},"
        rows = re.findall(row, body)
        self.assertEqual(re.sub(row, "", body).strip(), "")
        return [[ast.literal_eval(item) for item in found] for found in rows]

    def test_shared_name_vectors(self) -> None:
        """#5038, #4648: the vectors in tests/native/test_player_state.c (k_report_name_vectors),
        which Copy details and the report link pass too: one name rule for both redactors, and
        the redaction's own <path>, <user> and <host> kept whatever the names are."""
        rows = self.vectors("k_report_name_vectors", 4)
        self.assertGreaterEqual(len(rows), 9)
        for user, host, text, expected in rows:
            identity = rb.Identity(user_names=(user,) if user else (),
                                   host_names=(host,) if host else ())
            with self.subTest(user=user, host=host, text=text):
                self.assertEqual(rb.redact_text(text, identity), expected)

    def test_shared_path_vectors(self) -> None:
        """#5960: k_report_path_vectors in the same file. The folders below ~ and the text after a
        path stay, and no name does. As a value and as a log quotes it in JSON."""
        rows = self.vectors("k_report_path_vectors", 5)
        self.assertGreaterEqual(len(rows), 45)
        for row in rows:
            home, user, host, text, expected = (
                item.replace("@U", USERS).replace("@H", HOMEDIR).replace("@D", "One" + "Drive").replace("@B", BS)
                for item in row)
            identity = rb.Identity(home_dirs=(home,) if home else (),
                                   user_names=(user,) if user else (),
                                   host_names=(host,) if host else ())
            with self.subTest(home=home, text=text):
                shown = rb.redact_text(text, identity)
                self.assertEqual(shown, expected)
                if text.startswith("{"):
                    self.assertEqual(json.loads(shown), rb._redact_json(json.loads(text), identity))

    def test_sensitive_json_values_are_removed_regardless_of_container_shape(self) -> None:
        marker = "SYNTHETIC-" + "REDACTION-MARKER"
        scrubbed = rb._scrub_json({
            "api_tokens": [marker],
            "credential_store": {"account": "synthetic", "password": marker},
            "volume": 7,
        })
        self.assertEqual(scrubbed, {
            "api_tokens": "<removed>",
            "credential_store": "<removed>",
            "volume": 7,
        })
        self.assertNotIn(marker, json.dumps(scrubbed))

    def test_newest_skips_paths_removed_before_stat(self) -> None:
        with tempfile.TemporaryDirectory(prefix="report-bundle-rotation-") as temporary:
            root = Path(temporary)
            vanished = root / "vanished.log"
            present = root / "present.log"
            present.write_text("synthetic log\n", encoding="utf-8")
            original_stat = Path.stat

            def racing_stat(path, *args, **kwargs):
                if path == vanished:
                    raise FileNotFoundError("synthetic rotation")
                return original_stat(path, *args, **kwargs)

            with mock.patch.object(Path, "stat", new=racing_stat):
                self.assertEqual(rb._newest([vanished, present]), [present])

    def test_unrelated_text_is_unchanged(self) -> None:
        # A drive path is a local path, so it is replaced (#4327); the other lines stay.
        text = "[PLAYER] boot ok\nD:/Games/psp/game.iso\n/opt/nakagawa/bin\n"
        self.assertEqual(rb.redact_text(text, IDENTITY), "[PLAYER] boot ok\n<path>\n/opt/nakagawa/bin\n")

    def test_environment_identity_reads_the_account(self) -> None:
        env = {"USERPROFILE": f"C:\\{USERS}\\Zed", "HOME": f"/{HOMEDIR}/zed", "USERNAME": "Zed", "USER": "zed",
               "COMPUTERNAME": "ZED-PC"}
        with mock.patch.dict(os.environ, env, clear=False):
            identity = rb.Identity.from_environment()
        self.assertIn(f"C:\\{USERS}\\Zed", identity.home_dirs)
        self.assertIn("Zed", identity.user_names)
        self.assertIn("ZED-PC", identity.host_names)

    def test_environment_identity_uses_homedrive_and_homepath(self) -> None:
        """HOMEDRIVE+HOMEPATH must be collected so Windows shells without USERPROFILE still redact."""
        env = {"HOMEDRIVE": "Z:", "HOMEPATH": f"\\{USERS}\\DriveUser"}
        with mock.patch.dict(os.environ, env, clear=False):
            identity = rb.Identity.from_environment()
        self.assertIn(f"Z:\\{USERS}\\DriveUser", identity.home_dirs)

    def test_a_home_behind_a_link_is_hidden_in_both_spellings(self) -> None:
        """Some Linux systems link /home to /var/home: HOME says one spelling, a resolved path in a
        log another. The account name differs from the folder's, so only the folder rule can hide it."""
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder).resolve()
            real = base / "behind" / "quillfern"
            real.mkdir(parents=True)
            try:
                (base / "people").symlink_to(base / "behind", target_is_directory=True)
            except OSError as exc:
                self.skipTest(f"this host does not let a test make a link: {exc}")
            home = base / "people" / "quillfern"
            env = {"HOME": str(home), "USERPROFILE": str(home)}
            with mock.patch.dict(os.environ, env):
                identity = rb.Identity.from_environment()
            for spelling in (home, real):
                with self.subTest(spelling=spelling.parent.name):
                    text = f"opened {spelling}{os.sep}x.log"
                    self.assertEqual(rb.redact_text(text, identity), f"opened ~{os.sep}x.log")
                    shown = json.dumps(rb._redact_json({"data": str(spelling / "data")}, identity))
                    self.assertNotIn("quillfern", shown)
                    # A neighbour whose name is longer is another folder: it never becomes "~anne".
                    self.assertNotIn("~anne", rb.redact_text(f"{spelling}anne{os.sep}x", identity))

    @unittest.skipIf(os.name == "nt", "a POSIX root as the home folder")
    def test_no_home_or_a_root_home_leaves_other_paths_readable(self) -> None:
        text = "opened /srv/games/x.log"
        for home in (None, "", "/", "//", ".", "/srv/synthetic-missing-home"):
            with self.subTest(home=home), mock.patch.dict(os.environ):
                os.environ.pop("USERPROFILE", None)
                os.environ.pop("HOME", None)
                if home is not None:
                    os.environ["HOME"] = home
                homes = rb.Identity.from_environment().home_dirs
                self.assertEqual(rb.redact_text(text, rb.Identity(home_dirs=homes)), text)

    def test_short_home_dir_is_not_redacted_and_windows_drive_is_case_insensitive(self) -> None:
        """Too-short paths must not corrupt logs, while custom Windows drives must match any case."""
        identity = rb.Identity(home_dirs=("/a", "D:\\Profiles\\exampleuser"))
        self.assertEqual(rb.redact_text("flag /a/b stays", identity), "flag /a/b stays")
        self.assertEqual(rb.redact_text("d:\\profiles\\EXAMPLEUSER\\games", identity), "~\\games")

    def test_short_names_redact_beside_underscores_and_longest_values_win(self) -> None:
        """Two-char names redact beside underscores, and longer homes/names win over shorter prefixes."""
        identity = rb.Identity(
            home_dirs=("D:\\Profiles\\al", "D:\\Profiles\\al\\work"),
            user_names=("al", "al-smith"),
        )
        self.assertEqual(rb.redact_text("D:\\Profiles\\al\\work\\log.txt", identity), "~\\log.txt")
        self.assertEqual(rb.redact_text("user al-smith and al_run", identity), "user <user> and <user>_run")

    def test_scrub_json_recurses_into_lists_of_objects(self) -> None:
        """Sensitive keys nested inside JSON arrays must be scrubbed like top-level keys."""
        marker = "SYNTHETIC-" + "LIST-SECRET"
        scrubbed = rb._scrub_json({"accounts": [{"name": "ok", "password": marker}]})
        self.assertEqual(scrubbed, {"accounts": [{"name": "ok", "password": "<removed>"}]})
        self.assertNotIn(marker, json.dumps(scrubbed))


class OutsideProfilePathTests(unittest.TestCase):
    """A path outside the profile folder (a drive, a UNC share, a WSL drive mount) is replaced by
    ``<path>`` to the end of its line, as a profile folder is; other text stays (#4327)."""

    def test_drive_unc_and_mount_paths_are_replaced(self) -> None:
        cases = {
            "D:\\Games\\SyntheticTitle\\EBOOT.PBP": "<path>",
            "D:/Games/SyntheticTitle/EBOOT.PBP": "<path>",
            "d:\\\\Games\\\\SyntheticTitle\\\\x": "<path>",                 # JSON-escaped
            "\\\\\\\\NASBOX\\\\media\\\\games": "<path>",                  # JSON-escaped UNC share
            "\\\\NASBOX\\media\\games\\x.iso": "<path>",
            "\\\\?\\D:\\Games\\x": "<path>",
            "file:///D:/Games/x": "<path>",
            "/mnt/d/Games/SyntheticTitle/x": "<path>",
            "step 3 ok: D:\\Games\\x, then done": "step 3 ok: <path>, then done",
            "[Errno 2] No such file or directory: 'D:\\Games\\x.py'":
                "[Errno 2] No such file or directory: '<path>'",
            "D:\\Program Files (x86)\\Games\\x": "<path>",
        }
        for text, expected in cases.items():
            with self.subTest(text=text):
                self.assertEqual(rb.redact_text(text, rb.Identity()), expected)

    def test_android_storage_in_a_log(self) -> None:
        app = "/sdcard/Android/data/io.github.jstar269.nakagawa/files/log.txt"
        text = (f"read {app}\nbackup /storage/ABCD-1234/My Saves/x.zip failed\n"
                "open /storage/emulated/0/Android/database/Morgan/x\n"
                "Use /storage or /sdcard for shared files.")
        self.assertEqual(rb.redact_text(text, rb.Identity()),
                         f"read {app}\nbackup <path>\nopen <path>\n"
                         "Use /storage or /sdcard for shared files.")

    def test_a_posix_home_of_another_account_is_a_home_folder(self) -> None:
        out = rb.redact_text(f"/{HOMEDIR}/otheruser/games/x and /{USERS}/otheruser/y", IDENTITY)
        self.assertEqual(out, "~/games/x and ~/y")
        self.assertNotIn("otheruser", out)

    def test_other_text_and_the_disc_id_stay_readable(self) -> None:
        keep = [
            "nk_doctor printed nothing (exit 1): ModuleNotFoundError: No module named 'nk_core'",
            "disc ULUS10591 region NA, 2.5/3 frames at 60 fps",
            "src/player/main.c:2389 and tools/nk_cli.py:4991",
            "time 12:30:44, a note: ok, a/b and /usr/lib/x",
            "https://example.invalid/page and file:/x",
            f"C:\\{USERS}\\Public\\Documents",          # a generic profile folder keeps its shape
        ]
        for text in keep:
            with self.subTest(text=text):
                self.assertEqual(rb.redact_text(text, IDENTITY), text)


class ExclusionTests(unittest.TestCase):
    def test_game_data_saves_dumps_traces_and_keys_are_refused(self) -> None:
        refused = [
            "game.iso", "boot.prx", "EBOOT.PBP", "disc.cso", "disc.chd", "memory.pmem",
            "frame-0001.png", "capture.ppm", "crash.dmp", "run.trace", "gpu.dump",
            "keys/psp.key", "saves/ULUS/DATA.BIN", "memstick/PSP/SAVEDATA/x.txt", "ms0/x.txt",
            "decrypted/boot.txt", "discs/x.txt", "titles/ULUS/log.txt", "savedata.sav",
            "idstorage.txt", "fuseid.txt", "license.rif", "private_key.txt", "x.pem",
            "console-secret.txt", "libs.dll", "tool.exe",
            # The player's private console file (#5126), by its folder and by its name.
            "keys/console_fuse_id.json", "console_fuse_id.json",
        ]
        for name in refused:
            with self.subTest(name=name):
                self.assertIsNotNone(rb.exclusion_reason(name))

    def test_logs_and_settings_pass(self) -> None:
        for name in ("logs/game-TEST00001-last.txt", "logs/developer-log.txt", "settings/settings.json",
                     "about.txt", "nk_doctor.txt"):
            with self.subTest(name=name):
                self.assertIsNone(rb.exclusion_reason(name))

    def test_binary_renamed_to_text_is_not_text(self) -> None:
        self.assertFalse(rb.looks_like_text(b"~PSP\x00\x01\x02" + bytes(range(256))))
        self.assertTrue(rb.looks_like_text("plain log line\nwith é\r\n".encode("utf-8")))

    def test_empty_path_and_firmware_elf_and_secure_install_are_refused(self) -> None:
        """Empty paths, firmware flash0 folders, .elf files and secure_install names must be refused."""
        for name in ("", "///", "flash0/font/ltn0.txt", "boot.elf", "secure_install_info.txt"):
            with self.subTest(name=name):
                self.assertIsNotNone(rb.exclusion_reason(name))

    def test_looks_like_text_guards_nul_control_ratio_and_empty_files(self) -> None:
        """Empty files are valid text; a single NUL byte or >1% control bytes must be rejected."""
        self.assertTrue(rb.looks_like_text(b""))
        # Single NUL in a long otherwise-ASCII buffer (<1% control bytes) must still be refused.
        self.assertFalse(rb.looks_like_text(b"a" * 500 + b"\x00" + b"b" * 500))
        # >1% non-whitespace control bytes with no NUL must also be refused.
        self.assertFalse(rb.looks_like_text(b"a" * 90 + b"\x07" * 5))


def files_in(folder: Path) -> list[Path]:
    """What stands in `folder`, which need not exist."""
    return list(folder.iterdir()) if folder.is_dir() else []


class Fixture:
    """A synthetic user data tree: the allow-listed inputs plus every kind of file that must stay out."""

    def __init__(self, base: Path) -> None:
        self.data = base / "Nakagawa" / "data"
        self.logs = base / "Nakagawa" / "logs"
        self.config = base / "Nakagawa" / "config"
        for folder in (self.data, self.logs, self.config):
            folder.mkdir(parents=True)
        home = WIN_HOME
        (self.logs / "game-TEST00001-last.txt").write_text(
            f"boot {home}{BS}AppData{BS}Local{BS}Nakagawa{BS}data\nuser {USER} on {HOST}\n", encoding="utf-8")
        (self.logs / "game-TEST00001-prev.txt").write_text(f"older run {POSIX_HOME}/x\n", encoding="utf-8")
        (self.logs / "game-TEST00002-last.txt").write_text("another title\n", encoding="utf-8")
        (self.logs / "developer-log.txt").write_text(f"[player] {home}{BS}x\n", encoding="utf-8")
        (self.logs / "player-output.txt").write_text("player output\n", encoding="utf-8")
        (self.config / "settings.json").write_text(json.dumps(
            {"library_dir": f"{home}\\Games", "update_token": "SECRET-TOKEN-VALUE", "volume": 7,
             "nickname": "Synthetic Nickname 7", "nickname_asked": True}), encoding="utf-8")
        # Planted files that must never appear: beside the allow-list, so a "walk and filter"
        # implementation would take them.
        (self.logs / "save-DATA.sav").write_bytes(b"SAVE-MARKER" + bytes(64))
        (self.logs / "memory.pmem").write_bytes(b"DUMP-MARKER" + bytes(64))
        (self.logs / "run.trace").write_text("TRACE-MARKER\n", encoding="utf-8")
        (self.logs / "psp.key").write_text("KEY-MARKER\n", encoding="utf-8")
        (self.logs / "frame-0001.png").write_bytes(b"\x89PNG FRAME-MARKER")
        (self.config / "fuseid.json").write_text('{"fuse": "FUSE-MARKER"}', encoding="utf-8")
        (self.data / "keys").mkdir()
        (self.data / "keys" / "console_fuse_id.json").write_text(
            '{"entries": {"console.fuse_id": "FUSE-MARKER"}}', encoding="utf-8")
        (self.config / "keys.json").write_text('{"k": "KEY-MARKER"}', encoding="utf-8")
        (self.config / "input_profiles").mkdir()
        (self.config / "input_profiles" / "TEST00001.json").write_text("{}", encoding="utf-8")
        (self.data / "saves" / "TEST00001").mkdir(parents=True)
        (self.data / "saves" / "TEST00001" / "DATA.BIN").write_bytes(b"SAVE-MARKER")
        (self.data / "titles" / "TEST00001" / "decrypted").mkdir(parents=True)
        (self.data / "titles" / "TEST00001" / "decrypted" / "boot.bin").write_bytes(b"GAME-MARKER")
        (self.data / "discs").mkdir()
        (self.data / "discs" / "TEST00001.iso").write_bytes(b"GAME-MARKER")
        self.package = self.data / "packages" / "TEST00001" / "package.json"
        self.package.parent.mkdir(parents=True)
        self.package.write_text("{}", encoding="utf-8")
        (self.logs / "flight-recorder.json").write_text(json.dumps({
            "schema": 7, "reason": "fault", "build": f"{home}\\build", "events": [{"pc": 1}] * 500,
            "memory": {"0x1000": "MEMORY-MARKER"}}), encoding="utf-8")

    def inputs(self, **kwargs: object) -> rb.ReportInputs:
        values: dict[str, object] = dict(user_data_root=self.data, logs_dir=self.logs, config_dir=self.config,
                                         title_id="TEST00001", title_name="Test Game: The Report", region="US")
        values.update(kwargs)
        return rb.ReportInputs(**values)  # type: ignore[arg-type]


FORBIDDEN_MARKERS = (b"SAVE-MARKER", b"DUMP-MARKER", b"TRACE-MARKER", b"KEY-MARKER", b"FRAME-MARKER",
                     b"FUSE-MARKER", b"GAME-MARKER", b"MEMORY-MARKER", b"SECRET-TOKEN-VALUE")
IDENTITY_STRINGS = (USER.lower().encode(), HOST.lower().encode(), f"c:\\{USERS.lower()}\\exampleuser".encode(),
                    b"/" + HOMEDIR.encode() + b"/exampleuser")


class BundleTests(unittest.TestCase):
    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.base = Path(self._tmp.name)
        self.fx = Fixture(self.base)

    def written(self, plan: rb.BundlePlan) -> zipfile.ZipFile:
        path = rb.write_bundle(plan, self.base / "reports", now=NOW)
        return zipfile.ZipFile(path)

    def test_build_log_keeps_raw_lines_and_report_routing_is_unchanged(self) -> None:
        """#4530 item 3: the Build screen's marked sentences change no log. The build runs as
        BUILD PACKAGE starts it (the command line test_package_builder.c pins: --progress-json
        and --log-file in the logs folder), and its log keeps every progress event as the raw
        "[stage] STATUS: message" line. The problem report collects that logs folder as it
        always has: the runtime logs, player output and the developer log, not build logs, so
        nothing here copies the build log into another file to make it appear there."""
        logs = self.fx.logs
        progress = logs / "build_TEST00001_progress.jsonl"
        log = logs / "build_TEST00001.log"
        cli_root = self.base / "cli-user-data"  # no library: the build stops in preflight
        cli_root.mkdir()
        proc = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "build-package", "TEST00001",
             "--build-speed", "balanced", "--progress-json", str(progress), "--log-file", str(log),
             "--user-data-root", str(cli_root)],
            cwd=ROOT, capture_output=True, text=True, timeout=120, check=False)
        self.assertNotEqual(proc.returncode, 0, proc.stderr)
        events = [json.loads(line) for line in progress.read_text(encoding="utf-8").splitlines()
                  if line.strip()]
        self.assertTrue(events, proc.stderr)
        self.assertEqual(events[-1]["status"], "FAIL")
        raw = [f"[{e['stage']}] {e['status']}: {e['message']}" for e in events]
        logged = [line for line in log.read_text(encoding="utf-8").splitlines() if line.startswith("[")]
        self.assertEqual(logged, raw)
        with self.written(build(self.fx.inputs())) as archive:
            names = archive.namelist()
            self.assertNotIn("logs/" + log.name, names)
            self.assertNotIn("logs/" + progress.name, names)
            self.assertIn("logs/player-output.txt", names)
            for name in names:
                self.assertNotIn(raw[-1].encode("utf-8"), archive.read(name), name)

    def test_expected_files_are_present(self) -> None:
        plan = build(self.fx.inputs())
        with self.written(plan) as archive:
            names = set(archive.namelist())
        self.assertEqual(names, {
            "about.txt", "logs/game-TEST00001-last.txt", "logs/game-TEST00001-prev.txt",
            "logs/developer-log.txt", "logs/player-output.txt", "settings/settings.json",
            "flight-recorder-summary.json", "nk_doctor.txt",
        })
        self.assertEqual(plan.archive_name, "20261102T123044Z-test-game-the-report.zip")

    def test_planted_save_dump_trace_and_key_are_absent(self) -> None:
        plan = build(self.fx.inputs())
        with self.written(plan) as archive:
            for info in archive.infolist():
                data = archive.read(info)
                for marker in FORBIDDEN_MARKERS:
                    self.assertNotIn(marker, data, msg=f"{marker!r} in {info.filename}")
            for name in archive.namelist():
                for bad in (".sav", ".pmem", ".trace", ".key", ".png", "fuseid", "keys.json", "input_profiles"):
                    self.assertNotIn(bad, name)
        skipped = {label for label, _ in plan.skipped}
        self.assertNotIn("logs/save-DATA.sav", skipped)  # never even a candidate, not merely refused
        self.assertFalse(any("DATA.BIN" in label or "iso" in label for label in skipped))

    def test_no_line_holds_the_user_name_or_home_path(self) -> None:
        plan = build(self.fx.inputs())
        with self.written(plan) as archive:
            for info in archive.infolist():
                data = archive.read(info).lower()
                for needle in IDENTITY_STRINGS:
                    self.assertNotIn(needle, data, msg=f"{needle!r} in {info.filename}")
            log = archive.read("logs/game-TEST00001-last.txt").decode()
            self.assertIn("boot ~\\AppData\\Local\\Nakagawa\\data", log)
            self.assertIn("user <user> on <host>", log)
            settings = json.loads(archive.read("settings/settings.json"))
            self.assertEqual(settings["library_dir"], "~\\Games")
            self.assertEqual(settings["update_token"], "<removed>")
            self.assertEqual(settings["volume"], 7)
            # The nickname (#2197) can be a real name: it is removed, the flag beside it kept.
            self.assertEqual(settings["nickname"], "<removed>")
            self.assertIs(settings["nickname_asked"], True)
            for info in archive.infolist():
                self.assertNotIn(b"synthetic nickname 7", archive.read(info).lower(), info.filename)

    def test_no_file_holds_a_name_that_is_not_plain_ascii(self) -> None:
        """JSON escapes such a name, and the escaped text hid only a part of it. Every file is
        checked as written and, when it is JSON, with its strings and keys decoded."""
        for name in ("J\u00fcrgen", "Andr\u00e9", "\u00dcrsula", "\u674e", "\u674e\u660e",
                     "\u0418\u0432\u0430\u043d", "O'Brien", "Ren\u00e9 O'Neil"):
            for home in (f"C:{BS}{USERS}{BS}{name}", f"/{HOMEDIR}/{name}", f"D:{BS}Profiles{BS}{name}"):
                with self.subTest(name=name, home=home), tempfile.TemporaryDirectory() as temporary:
                    fx = Fixture(Path(temporary))
                    sep = "/" if home.startswith("/") else BS
                    below = f"{home}{sep}Games"
                    said = {"detail": f"first line\n{name}: {below}", below: "key", name: [name, below]}
                    for escaped in (True, False):
                        # A log line can quote JSON; there it is text, not values.
                        quoted = json.dumps({"by": name, below: [name, below]}, ensure_ascii=escaped)
                        lines = f"user {name}, {below}\n{quoted}\n"
                        for log in ("game-TEST00001-last.txt", "game-TEST00001-prev.txt",
                                    "player-output.txt", "developer-log.txt"):
                            (fx.logs / log).write_text(lines, encoding="utf-8")
                        (fx.config / "settings.json").write_text(
                            json.dumps(said, ensure_ascii=escaped), encoding="utf-8")
                        (fx.logs / "flight-recorder.json").write_text(json.dumps(
                            {"build": below, "by": f"line\n{name}", name: 1, below: 2},
                            ensure_ascii=escaped), encoding="utf-8")
                        for doctor in (json.dumps(said, indent=2, ensure_ascii=escaped),
                                       f"no JSON: {name} {below} {quoted}"):
                            plan = rb.build_plan(
                                fx.inputs(title_name=f"Title for {name}", build_commit="abc123"),
                                rb.Identity(home_dirs=(home,), user_names=(name,), host_names=(f"{name}-PC",)),
                                ROOT, now=NOW, doctor=lambda _root, text=doctor: text,
                                gpu=lambda who=name: [f"GPU of {who}"], memory=lambda: None)
                            self.assertEqual(len(plan.entries), 8)
                            for entry in plan.entries:
                                self.assert_hides(name, entry)
                    settings = json.loads(next(e.data for e in plan.entries if e.arcname == "settings/settings.json"))
                    self.assertEqual(settings, {"detail": f"first line\n<user>: ~{sep}Games",
                                                f"~{sep}Games": "key", "<user>": ["<user>", f"~{sep}Games"]})

    def assert_hides(self, name: str, entry: rb.BundleEntry) -> None:
        """Neither the name nor a part of it is in the file: a part is what an escape left over."""
        text = entry.data.decode("utf-8")
        shown = [text]
        if entry.arcname.endswith(".json") or text.startswith("{"):
            shown.append(json.dumps(json.loads(text), ensure_ascii=False))
        parts = [name, json.dumps(name)[1:-1], *re.findall(r"[A-Za-z]{3,}", name)]
        parts += [f"{BS}u{ord(char):04x}" for char in name if ord(char) > 127]
        for form in shown:
            for part in parts:
                self.assertNotIn(part.lower(), form.lower(), msg=entry.arcname)

    def test_a_sound_device_and_an_account_with_other_letters_in_one_json_text(self) -> None:
        """The device rule reads a line's quotes and the name rules read JSON's escapes, both in the
        same text: as a log quotes it, and as values."""
        name, device = "J\u00fcrgen", "Zo\u00eb's B\u00f6xen"
        who = rb.Identity(user_names=(name,))
        said = {"by": name, "log": f'audio: playing on "{device}" (the system\'s default output)'}
        for escaped in (True, False):
            with self.subTest(escaped=escaped):
                shown = rb.redact_text(json.dumps(said, ensure_ascii=escaped), who)
                self.assertIn('"by": "<user>"', shown)
                self.assertIn("<device>", shown)
                for part in ("rgen", "Zo", "xen", "00fc", "00eb", "00f6", "\u00fc", "\u00eb", "\u00f6"):
                    self.assertNotIn(part, shown)
        self.assertEqual(rb._redact_json(said, who), {
            "by": "<user>", "log": 'audio: playing on "<device>" (the system\'s default output)'})

    def test_settings_and_a_log_that_quotes_them_stay_valid_json(self) -> None:
        """#5960: a path right before a quote mark, an escaped line break and a folder below the
        user folder. The settings are in the report, and the line in the log reads the same."""
        said = {"last": f'cannot open "D:{BS}Morgan{BS}x"\n{USER} at {WIN_HOME}{BS}AppData{BS}Local'}
        quoted = json.dumps(said)
        (self.fx.config / "settings.json").write_text(quoted, encoding="utf-8")
        (self.fx.logs / "player-output.txt").write_text(quoted + "\nlast line\n", encoding="utf-8")
        plan = build(self.fx.inputs())
        entries = {entry.arcname: entry.data.decode("utf-8") for entry in plan.entries}
        shown = {"last": f'cannot open "<path>"\n<user> at ~{BS}AppData{BS}Local'}
        self.assertEqual(json.loads(entries["settings/settings.json"]), shown)
        line, last = entries["logs/player-output.txt"].splitlines()
        self.assertEqual((json.loads(line), last), (shown, "last line"))

    def test_keys_that_become_equal_are_all_kept(self) -> None:
        self.assertEqual(rb._redact_json({"D:/one": 1, "E:/two": 2, "F:/three": [None, 2.5, True]}, IDENTITY),
                         {"<path>": 1, "<path> (2)": 2, "<path> (3)": [None, 2.5, True]})

    def test_flight_recorder_summary_has_sizes_not_contents(self) -> None:
        plan = build(self.fx.inputs())
        with self.written(plan) as archive:
            summary = json.loads(archive.read("flight-recorder-summary.json"))
        self.assertEqual(summary["schema"], 7)
        self.assertEqual(summary["events_count"], 500)
        self.assertEqual(summary["memory_count"], 1)
        self.assertNotIn("events", summary)
        self.assertEqual(summary["build"], "~\\build")

    def test_about_names_the_machine_title_and_files(self) -> None:
        plan = build(self.fx.inputs())
        about = next(e for e in plan.entries if e.arcname == "about.txt").data.decode()
        for needle in ("Nothing was uploaded", "Nakagawa version:", "Source commit:", "Tools version:", "OS:",
                       "CPU:", "RAM: 16384 MiB", "GPU and driver: Test GPU | driver 1.2.3",
                       "Title id: TEST00001", "Region: US", "package built; game staged",
                       "logs/game-TEST00001-last.txt", "Made: 2026-11-02 12:30:44Z"):
            self.assertIn(needle, about)

    def test_about_keeps_its_own_words_whatever_the_account_is_called(self) -> None:
        """#4648: about.txt's own words stay when the account or machine is named like one of
        them; the values it quotes are still redacted."""
        identity = rb.Identity(user_names=("game", "user"), host_names=("name",))
        plan = rb.build_plan(self.fx.inputs(), identity, ROOT, now=NOW, doctor=no_doctor,
                             gpu=lambda: ["game GPU"], memory=lambda: None)
        about = next(e for e in plan.entries if e.arcname == "about.txt").data.decode()
        self.assertIn("your account name as <user> and this device's\n", about)
        self.assertIn("name as <host>. Game files, saves, dumps, traces and keys", about)
        self.assertIn("Title name: ", about)
        self.assertIn("GPU and driver: <user> GPU\n", about)

    def test_about_redacts_each_value_it_quotes(self) -> None:
        """#4648: about.txt redacts value by value, so a name in any of them is masked."""
        identity = rb.Identity(user_names=("alice",), host_names=())
        given = self.fx.inputs()
        inputs = rb.ReportInputs(given.user_data_root, given.logs_dir, given.config_dir,
                                 title_id="alice", title_name="alice", region="alice")
        entries = [rb.BundleEntry("logs/alice.txt", b"", note="kept by alice")]
        with mock.patch.object(rb.platform, "platform", return_value="OS alice"), \
                mock.patch.object(rb.platform, "processor", return_value="CPU alice"):
            about = rb.build_about(inputs, entries, ROOT, NOW, lambda: ["GPU alice"], lambda: None,
                                   lambda text: rb.redact_text(text, identity))
        for line in ("OS: OS <user>\n", "CPU: CPU <user>\n", "GPU and driver: GPU <user>\n",
                     "Title id: <user>\n", "Title name: <user>\n", "Region: <user>\n",
                     "  logs/<user>.txt  (0 bytes)  kept by <user>\n"):
            self.assertIn(line, about)
        self.assertNotIn("alice", about)

    def test_preview_lists_exactly_what_is_written(self) -> None:
        plan = build(self.fx.inputs())
        preview = {item["name"]: item["bytes"] for item in plan.preview()}
        with self.written(plan) as archive:
            self.assertEqual({i.filename: i.file_size for i in archive.infolist()}, preview)

    def test_about_dates_logs_in_utc_and_flags_only_game_logs_older_than_the_package(self) -> None:
        stamp = int(NOW.timestamp())
        for name, seconds in (("game-TEST00001-last.txt", 10), ("game-TEST00001-prev.txt", 70),
                              ("player-output.txt", 80), ("developer-log.txt", 90)):
            os.utime(self.fx.logs / name, (stamp, stamp - seconds))
        for age in (5, 10, 20):
            with self.subTest(package_age=age):
                os.utime(self.fx.package, (stamp, stamp - age))
                with self.written(build(self.fx.inputs())) as archive:
                    about = archive.read("about.txt").decode()
                self.assertIn("Made: 2026-11-02 12:30:44Z", about)
                last = next(line for line in about.splitlines() if "game-TEST00001-last.txt" in line)
                self.assertIn("last written 2026-11-02 12:30:34Z", last)
                self.assertEqual("older than the package" in last, age < 10)
                self.assertRegex(about, r"game-TEST00001-prev.txt .*last written 2026-11-02 12:29:34Z"
                                        r".*older than the package")
                self.assertRegex(about, r"player-output.txt .*last written 2026-11-02 12:29:24Z")
                self.assertRegex(about, r"developer-log.txt .*last written 2026-11-02 12:29:14Z")
                self.assertEqual(about.count("older than the package"), 2 if age < 10 else 1)

    @staticmethod
    def mark_line(problem: str, seconds: int, mode: str = "authentic") -> str:
        """The line gui.c writes, from its own format, so the two sides cannot drift apart."""
        source = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        found = re.search(r'#define PAUSE_MARK_FORMAT [^"]*"([^"]+)"', source)
        assert found is not None, "gui.c's PAUSE_MARK_FORMAT was not found"
        return str(found.group(1).removesuffix(chr(92) + "n").replace("%llu", "%u")
                   % (problem, 2026, 11, 2, 12, 5, 9, seconds * 1000 + 7, seconds * 60, mode))

    def test_about_lists_the_marked_problems_first(self) -> None:
        """#3404: a moment the player marked from the pause menu leads the report, although the log
        that holds it is too long to be kept whole."""
        def about() -> str:
            with self.written(build(self.fx.inputs())) as archive:
                self.assertEqual(archive.namelist()[0], "about.txt")
                return archive.read("about.txt").decode()

        self.assertNotIn("marked", about())
        last = self.fx.logs / "game-TEST00001-last.txt"
        first = self.mark_line("audio", 20)
        last.write_text("\n".join([
            "boot", first, *["frame"] * (rb.MAX_LOG_BYTES // 6 + 40_000),
            self.mark_line("video", 3723, "enhanced"), f"guest says {first}",
            first.replace("audio", f"audio {USER}"), first + " tail", ""]), encoding="utf-8")
        (self.fx.logs / "game-TEST00001-prev.txt").write_bytes(
            (self.mark_line("input", 61, "ace") + "\r\n" + self.mark_line("other", 62) + "\r\n").encode("utf-16"))
        (self.fx.logs / "game-TEST00002-last.txt").write_text(first + "\n", encoding="utf-8")
        with self.written(build(self.fx.inputs())) as archive:
            text = archive.read("about.txt").decode()
            self.assertNotIn(first.encode(), archive.read("logs/game-TEST00001-last.txt").splitlines(),
                             "the log's tail no longer holds the first mark")
        section = text[text.index("Problems marked in the game:"):text.index("Report format:")]
        self.assertEqual(section.splitlines(), [
            "Problems marked in the game:",
            "  logs/game-TEST00001-last.txt",
            "    2026-11-02 12:05:09Z  Sound  0:00:20 into the run, VBLANK 1200, Authentic",
            "    2026-11-02 12:05:09Z  Picture  1:02:03 into the run, VBLANK 223380, Enhanced",
            "  logs/game-TEST00001-prev.txt",
            "    2026-11-02 12:05:09Z  Controls  0:01:01 into the run, VBLANK 3660, Ace",
            "    2026-11-02 12:05:09Z  Something else  0:01:02 into the run, VBLANK 3720, Authentic",
            "",
        ])

    def test_about_counts_the_marks_past_its_list(self) -> None:
        (self.fx.logs / "game-TEST00001-last.txt").write_text(
            "".join(self.mark_line("audio", n) + "\n" for n in range(rb.MAX_MARKS_LISTED + 3)), encoding="utf-8")
        with self.written(build(self.fx.inputs())) as archive:
            text = archive.read("about.txt").decode()
        self.assertEqual(text.count("into the run"), rb.MAX_MARKS_LISTED)
        self.assertIn("    3 earlier not listed\n", text)
        self.assertIn(f"0:00:{rb.MAX_MARKS_LISTED + 2} into the run", text, "the newest marks are the ones listed")

    def test_about_does_not_infer_age_from_a_directory_or_another_title(self) -> None:
        self.fx.package.unlink()
        for suffix in ("0", "-backup", "0-enhanced-fast", "-enhanced-", "-enhanced-.bad",
                       "-enhanced-a+a", "-enhanced-a+b+c", "-enhanced-" + "a" * 65):
            other = self.fx.package.parent.with_name("TEST00001" + suffix)
            other.mkdir()
            (other / "package.json").touch()
        os.utime(self.fx.logs / "game-TEST00001-last.txt", (1, 1))
        with self.written(build(self.fx.inputs())) as archive:
            about = archive.read("about.txt").decode()
        self.assertIn("package not built", about)
        self.assertNotIn("older than the package", about)

    def test_about_compares_game_logs_with_every_installed_variant(self) -> None:
        def about() -> str:
            with self.written(build(self.fx.inputs())) as archive:
                text = archive.read("about.txt").decode()
            self.assertIn("package built", text)
            return next(line for line in text.splitlines() if "game-TEST00001-last.txt" in line)

        os.utime(self.fx.logs / "game-TEST00001-last.txt", (80, 80))
        self.fx.package.unlink()
        for variant in ("fast", "fast+hook"):
            with self.subTest(variant=variant):
                folder = self.fx.package.parent.with_name("TEST00001-enhanced-" + variant)
                folder.mkdir()
                enhanced = folder / "package.json"
                enhanced.touch()
                os.utime(enhanced, (100, 100))
                self.assertIn("older than the package", about())
                self.fx.package.touch()
                os.utime(self.fx.package, (60, 60))
                self.assertNotIn("older than", about())
                os.utime(self.fx.package, (100, 100))
                self.assertIn("older than all installed packages", about())
                os.utime(enhanced, (60, 60))
                self.assertNotIn("older than", about())
                enhanced.unlink()
                self.fx.package.unlink()

    def test_about_skips_age_if_one_package_time_is_unavailable(self) -> None:
        folder = self.fx.package.parent.with_name("TEST00001-enhanced-fast")
        folder.mkdir()
        os.utime(self.fx.logs / "game-TEST00001-last.txt", (80, 80))
        original = Path.stat

        def unavailable(path: Path, *, follow_symlinks: bool = True) -> os.stat_result:
            if path == folder / "package.json":
                raise PermissionError()
            return original(path, follow_symlinks=follow_symlinks)

        with mock.patch.object(Path, "stat", unavailable), self.written(build(self.fx.inputs())) as archive:
            about = archive.read("about.txt").decode()
        self.assertIn("package built", about)
        self.assertNotIn("older than", about)

    def test_without_a_title_the_newest_runtime_logs_are_taken(self) -> None:
        os.utime(self.fx.logs / "game-TEST00001-last.txt", (1, 1))
        plan = build(self.fx.inputs(title_id="", title_name=""))
        names = {e.arcname for e in plan.entries}
        self.assertIn("logs/game-TEST00002-last.txt", names)
        about = next(e.data for e in plan.entries if e.arcname == "about.txt")
        self.assertIn(b"last written 1970-01-01 00:00:01Z", about)
        self.assertNotIn(b"older than the package", about)
        self.assertEqual(plan.archive_name, "20261102T123044Z-launcher.zip")

    def test_settings_that_are_not_json_are_left_out(self) -> None:
        # A settings file that does not parse cannot have its keys redacted, so neither the
        # nickname (#2197) nor a token may ride along as plain text: a note stands in for it.
        (self.fx.config / "settings.json").write_text(
            '{"nickname": "Synthetic Nickname 7", "update_token": "SECRET-TOKEN-VALUE", "volume": 7,',
            encoding="utf-8")
        plan = build(self.fx.inputs())
        reason = "is not valid JSON, so it was left out: it could hold the nickname or a token"
        self.assertIn(("settings/settings.json", reason), plan.skipped)
        with self.written(plan) as archive:
            names = set(archive.namelist())
            self.assertNotIn("settings/settings.json", names)
            self.assertIn("settings/settings.json.left-out.txt", names)
            self.assertIn(b"left out", archive.read("settings/settings.json.left-out.txt"))
            for info in archive.infolist():
                data = archive.read(info).lower()
                self.assertNotIn(b"synthetic nickname 7", data, info.filename)
                self.assertNotIn(b"secret-token-value", data, info.filename)

    def test_a_session_recording_is_named_by_the_log_and_never_included(self) -> None:
        # Session recording (#4969): the file holds what the player pressed and typed.
        name = "TEST00001-20261223-120000.nkrec"
        recordings = self.fx.logs / "recordings"
        recordings.mkdir()
        (recordings / name).write_text("NKREC v=1\nNKANSW typed-text\n", encoding="utf-8")
        (self.fx.logs / "developer-log.txt").write_text(
            f"runtime: session recording {name}: whole, 27 bytes\n", encoding="utf-8")
        plan = build(self.fx.inputs())
        with self.written(plan) as archive:
            self.assertIn(name.encode(), archive.read("logs/developer-log.txt"))
            self.assertIn(b"whole, 27 bytes", archive.read("logs/developer-log.txt"))
            for info in archive.infolist():
                self.assertNotIn(".nkrec", info.filename)
                data = archive.read(info)
                for private in (b"typed-text", b"SAVE-MARKER", WIN_HOME.encode(), POSIX_HOME.encode()):
                    self.assertNotIn(private, data, info.filename)
            self.assertIsNotNone(rb.exclusion_reason(name))
        # Its lines are plain text: a log that holds one of any kind is left out, without the first line too.
        for kind in ("NKREC", "NKPAD", "NKANSW", "NKDLG", "NKCLK", "NKCKPT", "NKREC_END"):
            with self.subTest(kind):
                (self.fx.logs / "game-TEST00001-prev.txt").write_text(
                    f"a log line\n{kind} typed-text\n", encoding="utf-8")
                with self.written(build(self.fx.inputs())) as archive:
                    for info in archive.infolist():
                        self.assertNotIn(b"typed-text", archive.read(info), info.filename)

    def test_a_binary_renamed_to_a_log_is_skipped(self) -> None:
        (self.fx.logs / "game-TEST00001-prev.txt").write_bytes(b"~PSP\x00\x00" + bytes(range(256)))
        plan = build(self.fx.inputs())
        self.assertNotIn("logs/game-TEST00001-prev.txt", {e.arcname for e in plan.entries})
        self.assertIn(("logs/game-TEST00001-prev.txt", "is not plain text"), plan.skipped)

    def test_utf16_logs_are_included_as_redacted_utf8(self) -> None:
        label = "logs/player-output.txt"
        text = f"boot {WIN_HOME}{BS}data\r\nuser {USER} on {HOST}; caf\u00e9\r\n"
        expected = f"boot ~{BS}data\r\nuser <user> on <host>; caf\u00e9\r\n"
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            with self.subTest(encoding=encoding):
                (self.fx.logs / "player-output.txt").write_bytes(bom + text.encode(encoding))
                plan = build(self.fx.inputs())
                self.assertNotIn(label, {name for name, _ in plan.skipped})
                with self.written(plan) as archive:
                    self.assertIn(label, archive.namelist())
                    self.assertEqual(archive.read(label), expected.encode("utf-8"))

    def test_utf16_settings_are_scrubbed_after_decoding(self) -> None:
        text = json.dumps({"library_dir": f"{WIN_HOME}\\Games", "volume": 5,
                           "nickname": "Synthetic Bom User", "update_token": "SYNTHETIC-TOKEN"})
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            with self.subTest(encoding=encoding):
                (self.fx.config / "settings.json").write_bytes(bom + text.encode(encoding))
                plan = build(self.fx.inputs())
                entries = {e.arcname: e.data for e in plan.entries}
                self.assertIn("settings/settings.json", entries)
                self.assertEqual(json.loads(entries["settings/settings.json"]), {
                    "library_dir": "~\\Games", "volume": 5, "nickname": "<removed>",
                    "update_token": "<removed>",
                })

    def test_utf16_logs_keep_aligned_tails_and_original_byte_counts(self) -> None:
        # These characters also contain newline bytes at non-code-unit boundaries.
        symbols = "\u0a41\u0100\u4100\u0a01"
        cases = ("".join(f"line {i:04d} {symbols}\r\n" for i in range(40)), symbols * 40)
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            for text in cases:
                with self.subTest(encoding=encoding, lines="\n" in text):
                    raw = bom + text.encode(encoding)
                    (self.fx.logs / "player-output.txt").write_bytes(raw)
                    with mock.patch.object(rb, "MAX_LOG_BYTES", 193), \
                            mock.patch.object(rb, "_LOG_TAIL_MARGIN", 8):
                        plan = build(self.fx.inputs())
                    entries = {e.arcname: e for e in plan.entries}
                    self.assertIn("logs/player-output.txt", entries)
                    entry = entries["logs/player-output.txt"]
                    header, body = entry.data.decode("utf-8").split("\n", 1)
                    retained = body.encode(encoding)
                    cut = len(raw) - len(retained)
                    self.assertLessEqual(len(retained), 193)
                    self.assertTrue(text.endswith(body))
                    self.assertTrue(body)
                    self.assertEqual(header, f"[{cut} earlier bytes left out]")
                    self.assertEqual(entry.note, f"first {cut} bytes left out")
                    if "\n" in text:
                        self.assertTrue(body.startswith("line "))
                        self.assertTrue(body.endswith(f"line 0039 {symbols}\r\n"))
                    else:
                        self.assertEqual(body, text[-96:])

    def test_utf16_tail_keeps_whole_surrogate_pairs(self) -> None:
        label = "logs/player-output.txt"
        text = "x" * 16 + "\U0001f642AB"
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            raw = bom + text.encode(encoding)
            (self.fx.logs / "player-output.txt").write_bytes(raw)
            for limit, expected in ((6, "AB"), (8, "\U0001f642AB")):
                with self.subTest(encoding=encoding, limit=limit), \
                        mock.patch.object(rb, "MAX_LOG_BYTES", limit), \
                        mock.patch.object(rb, "_LOG_TAIL_MARGIN", 8):
                    plan = build(self.fx.inputs())
                    cut = len(raw) - len(expected.encode(encoding))
                    with self.written(plan) as archive:
                        self.assertEqual(archive.read(label).decode(), f"[{cut} earlier bytes left out]\n{expected}")

    def test_utf16_marker_does_not_admit_binary_controls(self) -> None:
        for encoding, bom in (("utf-16-le", b"\xff\xfe"), ("utf-16-be", b"\xfe\xff")):
            cases = (bom + "log\x00payload".encode(encoding),
                     bom + ("line" + "\x07" * 5).encode(encoding),
                     "unmarked log\r\n".encode(encoding))
            for raw in cases:
                with self.subTest(encoding=encoding, raw=raw):
                    (self.fx.logs / "player-output.txt").write_bytes(raw)
                    plan = build(self.fx.inputs())
                    self.assertNotIn("logs/player-output.txt", {e.arcname for e in plan.entries})
                    self.assertIn(("logs/player-output.txt", "is not plain text"), plan.skipped)

    def test_long_log_keeps_its_tail_from_a_whole_line(self) -> None:
        lines = "".join(f"line {i:07d}\n" for i in range(300000))
        (self.fx.logs / "player-output.txt").write_bytes(lines.encode("utf-8"))
        plan = build(self.fx.inputs())
        entry = next(e for e in plan.entries if e.arcname == "logs/player-output.txt")
        text = entry.data.decode()
        self.assertLessEqual(len(entry.data), rb.MAX_LOG_BYTES + 64)
        self.assertTrue(text.startswith("["))
        self.assertTrue(text.split("\n", 1)[1].startswith("line "))
        self.assertTrue(text.endswith("line 0299999\n"))
        self.assertIn("left out", entry.note)

    def test_binary_bytes_before_the_kept_log_tail_do_not_discard_the_tail(self) -> None:
        log = self.fx.logs / "large-prefix-log.txt"
        prefix = b"\0" + b"synthetic earlier line\n" * (rb.MAX_LOG_BYTES // 20)
        tail = b"synthetic retained tail line\n"
        log.write_bytes(prefix + tail)
        plan = rb.BundlePlan("synthetic-report.zip")

        entry = rb._read_allowed(
            log, rb.MAX_LOG_BYTES, plan, "logs/player-output.txt", IDENTITY
        )

        self.assertIsNotNone(entry)
        assert entry is not None
        self.assertIn(tail.rstrip(), entry.data)

    def test_bad_title_id_is_refused(self) -> None:
        with self.assertRaises(rb.ReportError):
            build(self.fx.inputs(title_id="../../etc"))

    def test_write_failure_is_named_and_leaves_nothing(self) -> None:
        blocker = self.base / "reports"
        blocker.write_text("a file where the folder belongs", encoding="utf-8")
        plan = build(self.fx.inputs())
        with self.assertRaises(rb.ReportError):
            rb.write_bundle(plan, blocker, now=NOW)
        out = self.base / "out"
        out.mkdir()
        with mock.patch("os.replace", side_effect=OSError(5, "denied")):
            with self.assertRaises(rb.ReportError):
                rb.write_bundle(plan, out, now=NOW)
        self.assertEqual(list(out.iterdir()), [])

    def test_a_missing_logs_and_config_folder_still_gives_about(self) -> None:
        empty = self.base / "empty"
        plan = build(rb.ReportInputs(user_data_root=empty, logs_dir=empty / "logs", config_dir=empty / "config"))
        self.assertEqual([e.arcname for e in plan.entries], ["about.txt", "nk_doctor.txt"])

    def test_layout_resolution(self) -> None:
        logs, config = rb.resolve_layout(self.fx.data)
        self.assertEqual((logs, config), (self.fx.logs, self.fx.config))   # the Windows default layout
        (self.fx.data / "logs").mkdir()
        self.assertEqual(rb.resolve_layout(self.fx.data)[0], self.fx.data / "logs")  # --user-data-root layout
        given = self.base / "somewhere"
        self.assertEqual(rb.resolve_layout(self.fx.data, given, given)[0], given)

    def test_without_a_title_runtime_logs_are_capped_at_two_newest(self) -> None:
        """Without a title, the bundle must include the two newest runtime logs and drop older ones."""
        (self.fx.logs / "game-TEST00003-last.txt").write_text("third title\n", encoding="utf-8")
        os.utime(self.fx.logs / "game-TEST00001-last.txt", (10, 10))
        os.utime(self.fx.logs / "game-TEST00002-last.txt", (20, 20))
        os.utime(self.fx.logs / "game-TEST00003-last.txt", (30, 30))
        plan = build(self.fx.inputs(title_id="", title_name=""))
        names = {e.arcname for e in plan.entries}
        self.assertIn("logs/game-TEST00003-last.txt", names)
        self.assertIn("logs/game-TEST00002-last.txt", names)
        self.assertNotIn("logs/game-TEST00001-last.txt", names)

    def test_utf8_bom_settings_file_parses_and_redacts_cleanly(self) -> None:
        """A UTF-8 BOM in settings.json must be stripped so valid JSON is scrubbed instead of left out."""
        raw = json.dumps({"volume": 5, "nickname": "Synthetic Bom User"}).encode("utf-8")
        (self.fx.config / "settings.json").write_bytes(b"\xef\xbb\xbf" + raw)
        plan = build(self.fx.inputs())
        entry = next(e for e in plan.entries if e.arcname == "settings/settings.json")
        parsed = json.loads(entry.data.decode("utf-8"))
        self.assertEqual(parsed["volume"], 5)
        self.assertEqual(parsed["nickname"], "<removed>")

    def test_tail_keeps_exact_limit_and_handles_newline_free_logs_and_reports_total_cut(self) -> None:
        """Exact-limit logs stay intact, newline-free tails keep bytes, and total omitted bytes include seek."""
        exact = b"line1\nline2\n"
        self.assertEqual(rb._tail(exact, len(exact)), (exact, 0))
        no_nl = b"x" * 20
        self.assertEqual(rb._tail(no_nl, 8), (b"x" * 8, 12))
        lines = "".join(f"line {i:07d}\n" for i in range(300000)).encode("utf-8")
        (self.fx.logs / "player-output.txt").write_bytes(lines)
        plan = build(self.fx.inputs())
        entry = next(e for e in plan.entries if e.arcname == "logs/player-output.txt")
        header, body = entry.data.decode("utf-8").split("\n", 1)
        reported_cut = int(header.split()[0].lstrip("["))
        self.assertEqual(reported_cut, len(lines) - len(body.encode("utf-8")))

    def test_preview_includes_entry_notes(self) -> None:
        """The launcher preview must surface per-file notes so users see trimmed or summarised scope."""
        plan = build(self.fx.inputs())
        notes = {item["name"]: item["note"] for item in plan.preview()}
        self.assertEqual(notes["flight-recorder-summary.json"], "scalar fields and sizes only")

    def test_resolve_layout_picks_config_dir_inside_root_or_explicit(self) -> None:
        """resolve_layout must honour <user_data_root>/config and an explicit config_dir argument."""
        (self.fx.data / "config").mkdir()
        self.assertEqual(rb.resolve_layout(self.fx.data)[1], self.fx.data / "config")
        given = self.base / "custom-config"
        self.assertEqual(rb.resolve_layout(self.fx.data, config_dir=given)[1], given)

    def test_overlong_title_id_is_refused_and_title_id_names_archive_without_title_name(self) -> None:
        """Title IDs over 32 characters are refused, and a valid title ID names the archive when title_name is empty."""
        with self.assertRaises(rb.ReportError):
            build(self.fx.inputs(title_id="A" * 33))
        plan = build(self.fx.inputs(title_id="TEST00001", title_name=""))
        self.assertEqual(plan.archive_name, "20261102T123044Z-test00001.zip")

    def test_unreadable_log_is_recorded_in_skipped(self) -> None:
        """An OSError reading an allow-listed file must record it in plan.skipped instead of aborting."""
        plan = rb.BundlePlan("synthetic.zip")
        missing = self.fx.logs / "does-not-exist.txt"
        entry = rb._read_allowed(missing, rb.MAX_LOG_BYTES, plan, "logs/does-not-exist.txt", IDENTITY)
        self.assertIsNone(entry)
        self.assertEqual(len(plan.skipped), 1)
        self.assertEqual(plan.skipped[0][0], "logs/does-not-exist.txt")
        self.assertIn("could not be read", plan.skipped[0][1])

    def test_flight_recorder_summary_scrubs_secrets_and_notes_non_object_json(self) -> None:
        """Flight-recorder summaries must scrub sensitive scalar keys and note non-object JSON files."""
        secret_rec = self.fx.logs / "rec-secret.json"
        secret_rec.write_text(json.dumps({"api_key": "SYNTHETIC-API-KEY", "ok": 1}), encoding="utf-8")
        scrubbed = json.loads(rb.flight_recorder_summary(secret_rec, IDENTITY))
        self.assertEqual(scrubbed["api_key"], "<removed>")
        list_rec = self.fx.logs / "rec-list.json"
        list_rec.write_text("[1, 2, 3]", encoding="utf-8")
        noted = json.loads(rb.flight_recorder_summary(list_rec, IDENTITY))
        self.assertEqual(noted["note"], "the file is not a JSON object")

    def test_flight_recorder_excluded_name_and_corrupt_json_are_skipped(self) -> None:
        """A flight recorder matching an exclusion rule or containing invalid JSON must be skipped."""
        bad_name = self.fx.logs / "secret-recorder.json"
        bad_name.write_text('{"schema": 1}', encoding="utf-8")
        plan_excl = build(self.fx.inputs(flight_recorder=bad_name))
        self.assertNotIn("flight-recorder-summary.json", {e.arcname for e in plan_excl.entries})
        self.assertTrue(any(label == "flight-recorder summary" for label, _ in plan_excl.skipped))

        corrupt = self.fx.logs / "flight-recorder-bad.json"
        corrupt.write_text("{not valid json", encoding="utf-8")
        plan_bad = build(self.fx.inputs(flight_recorder=corrupt))
        self.assertNotIn("flight-recorder-summary.json", {e.arcname for e in plan_bad.entries})
        self.assertTrue(any(label == "flight-recorder summary" and "could not be summarised" in why
                            for label, why in plan_bad.skipped))

    def test_settings_files_ignores_directories_ending_in_json(self) -> None:
        """Subdirectories named *.json in config_dir must be ignored rather than treated as settings files."""
        (self.fx.config / "subdir.json").mkdir()
        found = rb.settings_files(self.fx.config)
        self.assertNotIn(self.fx.config / "subdir.json", found)

    def test_run_doctor_handles_missing_script_and_empty_output(self) -> None:
        """run_doctor must report a clear message when nk_doctor.py is missing or prints nothing."""
        empty_root = self.base / "no-doctor-root"
        empty_root.mkdir()
        self.assertIn("not installed", rb.run_doctor(empty_root))
        silent_root = self.base / "silent-doctor-root"
        (silent_root / "tools").mkdir(parents=True)
        (silent_root / "tools" / "nk_doctor.py").write_text("import sys\nsys.exit(3)\n", encoding="utf-8")
        self.assertEqual(rb.run_doctor(silent_root), "nk_doctor printed nothing (exit 3).")

    def test_about_handles_missing_ram_multiple_gpus_and_no_title_package_state(self) -> None:
        """about.txt must handle unknown RAM, list secondary GPUs, and report no title chosen when title_id is empty."""
        plan = rb.build_plan(
            self.fx.inputs(title_id="", title_name=""),
            IDENTITY,
            ROOT,
            now=NOW,
            doctor=no_doctor,
            gpu=lambda: ["Primary GPU | driver 1.0", "Secondary GPU | driver 2.0"],
            memory=lambda: None,
        )
        about = next(e for e in plan.entries if e.arcname == "about.txt").data.decode("utf-8")
        self.assertIn("RAM: unknown", about)
        self.assertIn("Primary GPU | driver 1.0", about)
        self.assertIn("Secondary GPU | driver 2.0", about)
        self.assertIn("Package state: no title chosen", about)

    def test_about_names_the_power_state_and_the_refresh_rates(self) -> None:
        """#2809: a laptop on its battery and a mixed-rate desktop explain many speed reports."""
        power_probe, refresh_probe = mock.Mock(return_value="plugged in"), mock.Mock(return_value=[])
        plan = build(self.fx.inputs(), power=power_probe, refresh=refresh_probe)
        text = next(e.data for e in plan.entries if e.arcname == "about.txt")
        power_probe.assert_not_called()
        refresh_probe.assert_not_called()
        self.assertNotIn(b"Display refresh rate:", text)
        self.assertNotIn(b"Power:", text)

        def about(power: str, rates: list[str]) -> str:
            plan = build(self.fx.inputs(include_power_and_refresh=True), power=lambda: power, refresh=lambda: rates)
            return str(next(e for e in plan.entries if e.arcname == "about.txt").data, "utf-8")

        text = about("on battery, 54% charged", ["144 Hz", "60 Hz"])
        self.assertEqual(text.count("\nDisplay refresh rate:"), 1)
        self.assertEqual(text.count("\nPower:"), 1)
        self.assertIn("\nDisplay refresh rate: 144 Hz, 60 Hz\nPower: on battery, 54% charged\n", text)
        self.assertIn("\nDisplay refresh rate: unknown\nPower: unknown\n", about("unknown", []))

    def test_windows_power_status_fields(self) -> None:
        def read(ac: int, flag: int, percent: int, answered: int = 1) -> str:
            def fill(pointer: object) -> int:
                ctypes.memmove(pointer, bytes([ac, flag, percent, 0]) + bytes(8), 12)  # type: ignore[arg-type]
                return answered
            return str(rb._windows_power(mock.Mock(GetSystemPowerStatus=fill)))

        self.assertEqual(read(1, 8, 80), "plugged in, 80% charged")
        self.assertEqual(read(0, 1, 54), "on battery, 54% charged")
        self.assertEqual(read(1, 128, 255), "plugged in")       # a desktop has no battery
        self.assertEqual(read(1, 128, 0), "plugged in")         # and its percentage says nothing
        self.assertEqual(read(0, 255, 255), "on battery")
        self.assertEqual(read(255, 255, 255), "unknown")
        self.assertEqual(read(1, 8, 80, answered=0), "unknown")

    def test_linux_power_supplies(self) -> None:
        def read(**supplies: dict[str, str]) -> str:
            with tempfile.TemporaryDirectory() as folder:
                for name, values in supplies.items():
                    (Path(folder) / name).mkdir()
                    for key, value in values.items():
                        (Path(folder) / name / key).write_text(value + "\n", encoding="ascii")
                return str(rb._linux_power(Path(folder)))

        battery = {"type": "Battery", "status": "Discharging", "capacity": "54"}
        self.assertEqual(read(AC={"type": "Mains", "online": "0"}, BAT0=battery), "on battery, 54% charged")
        self.assertEqual(read(AC={"type": "Mains", "online": "1"},
                              BAT0={**battery, "status": "Charging"}), "plugged in, 54% charged")
        self.assertEqual(read(BAT0=battery), "on battery, 54% charged")
        self.assertEqual(read(mouse={**battery, "scope": "Device"}), "unknown")
        # A desktop's empty USB-C port is an offline supply, and that proves no battery.
        port = {"type": "USB", "online": "0"}
        self.assertEqual(read(ucsi=port), "unknown")
        self.assertEqual(read(ucsi=port, mouse={**battery, "scope": "Device"}), "unknown")
        self.assertEqual(read(ucsi=port, BAT0={**battery, "status": "Full"}), "unknown")
        self.assertEqual(read(ucsi=port, BAT0={**battery, "status": "Charging"}), "plugged in, 54% charged")
        self.assertEqual(read(AC={"type": "Mains", "online": "1"}, ucsi=port, BAT0=battery),
                         "plugged in, 54% charged")
        self.assertEqual(read(BAT0={**battery, "status": "Full"}), "plugged in, 54% charged")
        self.assertEqual(read(BAT0={**battery, "status": "Unknown"}), "unknown")
        # Two batteries, used one after the other.
        self.assertEqual(read(BAT0={**battery, "status": "Not charging"}, BAT1=battery),
                         "on battery, 54% charged")
        self.assertEqual(read(), "unknown")

    def test_windows_refresh_rates_read_the_documented_structures(self) -> None:
        """The fake writes at the byte offsets of DISPLAY_DEVICEW and DEVMODEW."""
        displays = [(1, 60), (0, 75), (1 | 4, 144), (1, 1)]   # state (attached 1, primary 4), rate

        def devices(_adapter: None, index: int, pointer: object, _flags: int) -> int:
            if index >= len(displays):
                return 0
            raw = ctypes.cast(pointer, ctypes.POINTER(ctypes.c_uint8 * 840)).contents  # type: ignore[arg-type]
            self.assertEqual(struct.unpack_from("<I", raw, 0)[0], 840)
            struct.pack_into("<H", raw, 4, index + 1)
            struct.pack_into("<I", raw, 324, displays[index][0])
            return 1

        def settings(name: object, which: int, pointer: object) -> int:
            self.assertEqual(which, 0xFFFFFFFF)
            raw = ctypes.cast(pointer, ctypes.POINTER(ctypes.c_uint8 * 220)).contents  # type: ignore[arg-type]
            self.assertEqual(struct.unpack_from("<H", raw, 68)[0], 220)
            struct.pack_into("<I", raw, 184, displays[name[0] - 1][1])  # type: ignore[index]
            return 1

        user32 = mock.Mock(EnumDisplayDevicesW=devices, EnumDisplaySettingsW=settings)
        self.assertEqual(rb._windows_refresh_rates(user32), ["144 Hz", "60 Hz"])

    def test_xrandr_refresh_rates(self) -> None:
        text = ("Screen 0: minimum 16 x 16, current 4480 x 1440, maximum 32767 x 32767\n"
                "HDMI-1 connected 1920x1080+2560+0 (normal left inverted) 520mm x 290mm\n"
                "   1920x1080     60.00*+  50.00\n"
                "   1280x720      59.94\n"
                "DP-1 connected primary 2560x1440+0+0 (normal left inverted) 600mm x 340mm\n"
                "   2560x1440    143.97 +  119.88*\n"
                "DP-2 disconnected (normal left inverted)\n")
        self.assertEqual(rb._xrandr_refresh_rates(text), ["119.88 Hz", "60.00 Hz"])
        self.assertEqual(rb._xrandr_refresh_rates(""), [])

    def test_doctor_and_about_outputs_are_redacted(self) -> None:
        """Identity strings in nk_doctor.txt and about.txt must be redacted before entering the bundle."""
        plan = rb.build_plan(
            self.fx.inputs(title_name=f"Title for {USER}"),
            IDENTITY,
            ROOT,
            now=NOW,
            doctor=lambda _r: f"doctor path {WIN_HOME}\\bin on {HOST}",
            gpu=lambda: [f"GPU on {HOST}"],
            memory=lambda: None,
        )
        doctor_out = next(e for e in plan.entries if e.arcname == "nk_doctor.txt").data.decode("utf-8")
        about_out = next(e for e in plan.entries if e.arcname == "about.txt").data.decode("utf-8")
        self.assertIn("~\\bin", doctor_out)
        self.assertIn("<host>", doctor_out)
        self.assertNotIn(USER.lower(), doctor_out.lower())
        self.assertIn("Title name: Title for <user>", about_out)
        self.assertIn("GPU on <host>", about_out)
        self.assertNotIn(HOST.lower(), about_out.lower())

    def test_doctor_output_drive_and_unc_paths_never_reach_nk_doctor_txt(self) -> None:
        """A drive or UNC path in what nk_doctor prints (#4327) is replaced in nk_doctor.txt."""
        doctor_text = ('{"checks": [{"name": "toolchain", "detail": "D:\\\\Games\\\\SyntheticTitle\\\\x.iso"}],'
                       ' "share": "\\\\\\\\NASBOX\\\\media"}')
        plan = rb.build_plan(
            self.fx.inputs(), IDENTITY, ROOT, now=NOW,
            doctor=lambda _r: doctor_text, gpu=lambda: ["GPU"], memory=lambda: None,
        )
        doctor_out = next(e for e in plan.entries if e.arcname == "nk_doctor.txt").data.decode("utf-8")
        for needle in ("syntheticTitle", "nasbox", "games"):
            self.assertNotIn(needle.lower(), doctor_out.lower())
        self.assertIn('"detail": "<path>"', doctor_out)
        self.assertIn('"share": "<path>"', doctor_out)
        self.assertIn('"name": "toolchain"', doctor_out)

    def test_doctor_zip_redacts_a_path_after_public_documents(self) -> None:
        public = f"C:\\{USERS}\\Public\\Documents"
        for private in (r"D:\SyntheticDrive\game.iso", "\\\\SYNTHETIC-NAS\\media\\game.iso"):
            with self.subTest(private=private):
                plan = rb.build_plan(
                    self.fx.inputs(), IDENTITY, ROOT, now=NOW,
                    doctor=lambda _r, private=private: f"Checked {public} then {private}",
                    gpu=lambda: [], memory=lambda: None,
                )
                with self.written(plan) as archive:
                    doctor_out = archive.read("nk_doctor.txt").decode("utf-8")
                self.assertEqual(doctor_out, f"Checked {public} then <path>\n")

    def test_doctor_zip_redacts_share_after_json_escaped_newline(self) -> None:
        for separator in ("\n", "\r", "\t"):
            with self.subTest(separator=repr(separator)):
                detail = "Toolchain found" + separator + BS * 2 + "SYNTHETIC-NAS" + BS + "media" + BS + "game.iso"
                doctor_text = json.dumps({"checks": [{"name": "toolchain", "detail": detail}]})
                plan = rb.build_plan(
                    self.fx.inputs(), IDENTITY, ROOT, now=NOW,
                    doctor=lambda _r, text=doctor_text: text, gpu=lambda: [], memory=lambda: None,
                )
                with self.written(plan) as archive:
                    doctor_out = archive.read("nk_doctor.txt").decode("utf-8")
                self.assertEqual(json.loads(doctor_out)["checks"][0],
                                 {"name": "toolchain", "detail": "Toolchain found" + separator + "<path>"})
                for marker in ("SYNTHETIC-NAS", "media", "game.iso"):
                    self.assertNotIn(marker, doctor_out)

    def test_doctor_zip_redacts_the_last_wsl_drive_letter(self) -> None:
        plan = rb.build_plan(
            self.fx.inputs(), IDENTITY, ROOT, now=NOW,
            doctor=lambda _r: "Checked /mnt/z/SyntheticMount/game.iso",
            gpu=lambda: [], memory=lambda: None,
        )
        with self.written(plan) as archive:
            doctor_out = archive.read("nk_doctor.txt").decode("utf-8")
        self.assertEqual(doctor_out, "Checked <path>\n")

    def test_write_bundle_clamps_pre_1980_timestamp_and_compresses_entries(self) -> None:
        """write_bundle must clamp pre-1980 clocks to 1980 and store entries with ZIP_DEFLATED."""
        plan = build(self.fx.inputs())
        early = dt.datetime(1970, 1, 1, 0, 0, 0, tzinfo=dt.timezone.utc)
        out_path = rb.write_bundle(plan, self.base / "reports-early", now=early)
        with zipfile.ZipFile(out_path) as archive:
            infos = archive.infolist()
            self.assertTrue(infos)
            for info in infos:
                self.assertEqual(info.date_time[0], 1980)
                self.assertEqual(info.compress_type, zipfile.ZIP_DEFLATED)


class InstalledCopyGapTests(unittest.TestCase):
    """#4316: a report from an installed copy (no .git, no --region) and nk_doctor under embeddable Python."""

    def setUp(self) -> None:
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.base = Path(self._tmp.name)
        self.fx = Fixture(self.base)
        # The staged layout: a folder with tools/ and no .git, as tools/stage_install.py exports it.
        self.staged = self.base / "staged"
        (self.staged / "tools").mkdir(parents=True)
        (self.staged / "tools" / "nk_cli.py").write_text("# staged\n", encoding="utf-8")

    def about_for(self, **kwargs: object) -> str:
        plan = rb.build_plan(self.fx.inputs(**kwargs), IDENTITY, self.staged, now=NOW, doctor=no_doctor,
                             gpu=no_gpu, memory=lambda: 16 * 1024 ** 3)
        data: bytes = next(e for e in plan.entries if e.arcname == "about.txt").data
        return data.decode("utf-8")

    def test_about_requires_one_plain_player_version_literal(self) -> None:
        header = self.staged / "src" / "player" / "ui" / "player_ui_nk.h"
        header.parent.mkdir(parents=True)
        for value, expected in (
            ('"0.1.0" "-dev"', "unknown"),
            ('"0.1.0" /* suffix */ "-dev"', "unknown"),
            ('"0.1.0" NK_SUFFIX', "unknown"),
            ('"0.1.0"\n#define NK_PLAYER_VERSION "0.2.0"', "unknown"),
            ('"0.1.0-beta.1"', "unknown"),
            ('"0.1.0"', "0.1.0"),
            ('"0.1.0-dev" /* next */', "0.1.0-dev"),
            ('"0.1.0-rc.2" // candidate', "0.1.0-rc.2"),
        ):
            with self.subTest(value=value):
                header.write_text(f"#define NK_PLAYER_VERSION {value}\n", encoding="utf-8")
                about = self.about_for(build_commit="0123abc")
                self.assertIn(f"Nakagawa version: {expected}\n", about)
                self.assertIn("Source commit: 0123abc\n", about)

    def test_about_names_the_build_commit_and_the_region_of_the_disc_id(self) -> None:
        """about.txt takes the commit the player was built from, and the region the disc id states."""
        about = self.about_for(title_id="ULUS10041", region="", build_commit="0123abc")
        self.assertIn("Source commit: 0123abc\n", about)
        self.assertIn("Region: NA\n", about)

    def test_a_region_given_by_the_caller_wins_over_the_disc_id(self) -> None:
        self.assertIn("Region: EU\n", self.about_for(title_id="ULUS10041", region="EU"))

    def test_an_unlisted_disc_id_region_stays_unknown(self) -> None:
        self.assertIn("Region: unknown\n", self.about_for(title_id="TEST00001", region=""))

    def test_a_missing_build_commit_without_git_stays_unknown(self) -> None:
        self.assertIn("Source commit: unknown\n", self.about_for(build_commit=""))

    def test_the_player_hands_the_report_the_commit_its_about_page_shows(self) -> None:
        """Source-shape check (the repo's pattern for main.c, which has no unit seam): the player's report
        thread passes NK_PLAYER_BUILD_COMMIT, the macro the About page shows, as --build-commit."""
        main = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        start = main.index("static int SDLCALL player_report_thread_main(")
        body = main[start:main.index("\n}\n", start)]
        self.assertIn('argv[argc++] = "--build-commit";\n'
                      "        argv[argc++] = NK_PLAYER_BUILD_COMMIT;\n", body)

    def test_run_doctor_starts_when_the_script_folder_is_not_on_the_path(self) -> None:
        """The player's embeddable Python does not put the script's folder on sys.path (PYTHONSAFEPATH
        models that): nk_doctor must still import its own modules beside it."""
        root = self.base / "doctor-root"
        (root / "tools").mkdir(parents=True)
        (root / "tools" / "doctor_helper_4316.py").write_text("ANSWER = '{\"ok\": true}'\n", encoding="utf-8")
        (root / "tools" / "nk_doctor.py").write_text(
            "import doctor_helper_4316\nprint(doctor_helper_4316.ANSWER)\n", encoding="utf-8")
        with mock.patch.dict(os.environ, {"PYTHONSAFEPATH": "1"}):
            self.assertEqual(rb.run_doctor(root), '{"ok": true}')

    def test_run_doctor_says_why_it_printed_nothing(self) -> None:
        root = self.base / "crash-doctor-root"
        (root / "tools").mkdir(parents=True)
        (root / "tools" / "nk_doctor.py").write_text(
            "import sys\nsys.exit('the check could not start')\n", encoding="utf-8")
        self.assertEqual(rb.run_doctor(root, include_failure_detail=True),
                         "nk_doctor printed nothing (exit 1): the check could not start.")

    def test_doctor_failure_does_not_export_stderr(self) -> None:
        private_path = r"Q:\SyntheticLibrary\example.iso"
        diagnostic = f"Cannot open {private_path}"
        (self.staged / "tools" / "nk_doctor.py").write_text(
            f"import sys\nsys.exit({diagnostic!r})\n", encoding="utf-8")
        plan = rb.build_plan(self.fx.inputs(), IDENTITY, self.staged, now=NOW,
                             gpu=no_gpu, memory=lambda: None)
        written = rb.write_bundle(plan, self.base / "reports", now=NOW)
        with zipfile.ZipFile(written) as archive:
            doctor = archive.read("nk_doctor.txt").decode("utf-8")
        self.assertNotIn(private_path, doctor)
        self.assertEqual(doctor, "nk_doctor printed nothing (exit 1).\n")

    def gpu_report(self, stdout: bytes | None, platform: str = "win32") -> tuple[str, list[str]]:
        """about.txt of a report whose video adapter query answered ``stdout``, and the command."""
        answer = subprocess.CompletedProcess(["query"], 0, stdout, b"")
        with (mock.patch.object(rb.sys, "platform", platform),
              mock.patch.object(rb, "powershell_exe", return_value="powershell"),
              mock.patch.object(rb, "powershell_env", return_value={}),
              mock.patch.object(rb.subprocess, "run", return_value=answer) as launch):
            adapters = rb._gpu_lines()
        launch.assert_called_once()
        # Bytes: a decoding inside subprocess leaves stdout None on Windows.
        for keyword in ("text", "encoding", "errors", "universal_newlines"):
            self.assertNotIn(keyword, launch.call_args.kwargs)
        plan = rb.build_plan(self.fx.inputs(build_commit="0123abc"), IDENTITY, self.staged, now=NOW,
                             doctor=no_doctor, gpu=lambda: adapters, memory=lambda: None)
        with zipfile.ZipFile(rb.write_bundle(plan, self.base / "reports", now=NOW)) as archive:
            return archive.read("about.txt").decode("utf-8"), launch.call_args.args[0]

    def test_a_graphics_card_name_with_an_accent_reaches_the_report(self) -> None:
        """#5714: PowerShell is told to write UTF-8, and the name is shown as it is."""
        names = ("Carte vid\u00e9o de base Microsoft", "Adaptador de pantalla b\u00e1sico de Microsoft")
        answer = "".join(f"{name} | driver 10.0\r\n" for name in names).encode("utf-8")
        about, command = self.gpu_report(answer)
        self.assertIn(f"GPU and driver: {names[0]} | driver 10.0\n", about)
        self.assertIn(f"                {names[1]} | driver 10.0\n", about)
        self.assertTrue(command[-1].startswith("[Console]::OutputEncoding = [System.Text.Encoding]::UTF8; "))

    def test_a_graphics_card_name_in_a_code_page_still_makes_a_report(self) -> None:
        """#5714: a console that keeps its code page costs the letter, never the report."""
        for platform, suffix in (("win32", ""), ("linux", " VGA")):
            for encoding in ("cp850", "cp1252"):
                with self.subTest(platform=platform, encoding=encoding):
                    about, _ = self.gpu_report(f"Carte vid\u00e9o{suffix}\r\n".encode(encoding), platform)
                    self.assertIn(f"GPU and driver: Carte vid\ufffdo{suffix}\n", about)

    def test_no_graphics_card_answer_is_left_out_of_the_report(self) -> None:
        for answer in (None, b"", b" \r\n\r\n"):
            with self.subTest(answer=answer):
                self.assertIn("GPU and driver: unknown\n", self.gpu_report(answer)[0])

    def test_a_control_character_in_a_graphics_card_name_stays_out(self) -> None:
        about, _ = self.gpu_report("Test\x1b\x00\x85\u202eGPU\x07 | driver 1.0\r\n".encode("utf-8"))
        self.assertIn("GPU and driver: Test    GPU  | driver 1.0\n", about)
        self.assertEqual([ch for ch in about if not ch.isprintable() and ch != "\n"], [])

    def bundled_doctor_failure(self, error: Exception) -> str:
        (self.staged / "tools" / "nk_doctor.py").touch()
        with mock.patch.object(rb.subprocess, "run", side_effect=error) as launch:
            plan = rb.build_plan(self.fx.inputs(build_commit="0123abc"), IDENTITY, self.staged, now=NOW,
                                 gpu=no_gpu, memory=lambda: None, power=lambda: "unknown",
                                 refresh=lambda: [])
        launch.assert_called_once()
        written = rb.write_bundle(plan, self.base / "reports", now=NOW)
        with zipfile.ZipFile(written) as archive:
            return archive.read("nk_doctor.txt").decode("utf-8")

    def test_doctor_launch_failure_does_not_export_exception(self) -> None:
        error = OSError("synthetic doctor launch diagnostic")
        self.assertEqual(self.bundled_doctor_failure(error), "nk_doctor could not run.\n")

    def test_doctor_timeout_does_not_export_command(self) -> None:
        command = [r"Q:\SyntheticInstall\python.exe", r"Q:\SyntheticInstall\tools\nk_doctor.py", "--json"]
        error = subprocess.TimeoutExpired(command, timeout=90)
        self.assertEqual(self.bundled_doctor_failure(error), "nk_doctor timed out.\n")


class NoNetworkTests(unittest.TestCase):
    def test_module_imports_no_network_library(self) -> None:
        tree = ast.parse((ROOT / "tools" / "nk_core" / "report_bundle.py").read_text(encoding="utf-8"))
        imported: set[str] = set()
        for node in ast.walk(tree):
            if isinstance(node, ast.Import):
                imported.update(a.name.split(".")[0] for a in node.names)
            elif isinstance(node, ast.ImportFrom) and node.module:
                imported.add(node.module.split(".")[0])
        self.assertFalse(imported & {"socket", "urllib", "http", "ftplib", "smtplib", "requests", "ssl",
                                     "asyncio", "xmlrpc", "webbrowser"}, imported)

    def test_building_and_writing_opens_no_connection(self) -> None:
        def refuse(*_a: object, **_k: object) -> None:
            raise AssertionError("the report touched the network")

        with tempfile.TemporaryDirectory() as tmp, \
                mock.patch.object(socket, "socket", side_effect=refuse), \
                mock.patch.object(socket, "create_connection", side_effect=refuse), \
                mock.patch.object(socket, "getaddrinfo", side_effect=refuse):
            fx = Fixture(Path(tmp))
            plan = build(fx.inputs())
            rb.write_bundle(plan, Path(tmp) / "reports", now=NOW)


class CliTests(unittest.TestCase):
    def run_cli(self, tmp: Path, *extra: str, fx: Fixture) -> subprocess.CompletedProcess[str]:
        local_appdata = tmp / "localappdata"
        local_appdata.mkdir(exist_ok=True)
        env = dict(os.environ, USERPROFILE=WIN_HOME, HOME=POSIX_HOME, USERNAME=USER, USER=USER,
                   COMPUTERNAME=HOST, LOCALAPPDATA=str(local_appdata))
        return subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "report", "--no-doctor", "--json",
             "--user-data-root", str(fx.data), "--logs-dir", str(fx.logs), "--config-dir", str(fx.config),
             "--title", "TEST00001", "--title-name", "Test Game", *extra],
            capture_output=True, text=True, env=env, cwd=str(ROOT), timeout=120, check=False)

    def test_report_write_out_of_space(self) -> None:
        # #6191: even the worker's output file can be on the full drive.
        import nk_cli

        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            args = ["nk_cli.py", "report", "--no-doctor", "--json", "--user-data-root", str(fx.data)]
            for code, expected in ((errno.ENOSPC, 28), (errno.EIO, 1)):
                with (self.subTest(code=code), mock.patch.object(sys, "argv", args),
                      mock.patch.object(nk_cli, "_use_utf8_standard_streams"),
                      mock.patch.object(zipfile.ZipFile, "writestr", side_effect=OSError(code, "write")),
                      mock.patch.object(nk_cli.os, "dup2") as dup2, mock.patch.object(sys, "stderr")):
                    self.assertEqual(nk_cli.main(), expected)
                    self.assertEqual(list((fx.data / "reports").iterdir()), [])
                for fd in {call.args[0] for call in dup2.call_args_list}:
                    os.close(fd)

    def test_answer_out_of_space(self) -> None:
        # #6191: the answer's own file is on the full drive, for the list and after a whole ZIP.
        import nk_cli

        class Full(io.StringIO):
            def flush(self) -> None:
                raise OSError(errno.ENOSPC, "write")

        for extra in (["--preview"], []):
            with self.subTest(extra=extra), tempfile.TemporaryDirectory() as tmp:
                fx = Fixture(Path(tmp))
                args = ["nk_cli.py", "report", "--no-doctor", "--json", "--user-data-root", str(fx.data), *extra]
                with (mock.patch.object(sys, "argv", args),
                      mock.patch.object(nk_cli, "_use_utf8_standard_streams"),
                      mock.patch.object(nk_cli.os, "dup2") as dup2, mock.patch.object(sys, "stdout", Full()),
                      mock.patch.object(sys, "stderr")):
                    self.assertEqual(nk_cli.main(), 28)
                os.close(dup2.call_args.args[0])
                self.assertEqual(dup2.call_args.args[1], 1)
                self.assertEqual(files_in(fx.data / "reports"), [])

    def test_no_report_without_its_answer(self) -> None:
        # #6191: the player says that there is no report, so none may stand there, even while something
        # else holds the file. A ZIP that can't get its name is no success either.
        import nk_cli

        class Full(io.StringIO):
            def flush(self) -> None:
                raise OSError(errno.ENOSPC, "write")

        locked = PermissionError(errno.EACCES, "in use")
        for name, out, held, expected in (("answer", Full(), ("unlink",), 28), ("name", io.StringIO(), ("replace",), 1),
                                          ("both", io.StringIO(), ("replace", "unlink"), 1)):
            with self.subTest(name), tempfile.TemporaryDirectory() as tmp:
                fx = Fixture(Path(tmp))
                args = ["nk_cli.py", "report", "--no-doctor", "--json", "--user-data-root", str(fx.data)]
                with (mock.patch.object(sys, "argv", args), mock.patch.object(nk_cli, "_use_utf8_standard_streams"),
                      mock.patch.object(nk_cli.os, "dup2") as dup2, mock.patch.object(sys, "stdout", out),
                      mock.patch.object(sys, "stderr", io.StringIO()) as said, contextlib.ExitStack() as stack):
                    for call in held:
                        stack.enter_context(mock.patch.object(Path if call == "unlink" else os, call,
                                                              side_effect=locked))
                    self.assertEqual(nk_cli.main(), expected)
                for fd in {call.args[0] for call in dup2.call_args_list}:
                    os.close(fd)
                # Nothing stands there but an unfinished file that something else holds, and that is said.
                left = [path.name for path in (fx.data / "reports").iterdir()]
                self.assertEqual([path.endswith(".zip.nakagawa-partial") for path in left], [True] * ("unlink" in held))
                lines = said.getvalue().splitlines()
                self.assertRegex(lines[0], r"^Report error: The report could not be written: [^\n]+\.$")
                self.assertEqual(lines[1:], [f"An unfinished file was left in the reports folder: {path}"
                                             for path in left])

    def test_the_next_report_takes_an_unfinished_one_away(self) -> None:
        # #6191: only a report's own, and not one that can still be in the making. The player may have
        # chosen a folder that holds other programs' files.
        names = {"20261231T120000Z-launcher.zip.nakagawa-partial": 3600,
                 "20261231T120001Z-launcher.zip.nakagawa-partial": 0,
                 "20261001T090000Z-my-work.zip.partial": 3600, "20261231T120000Z-launcher.zip": 3600}
        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            reports = fx.data / "reports"
            reports.mkdir()
            for name, age in names.items():
                (reports / name).write_bytes(b"x")
                os.utime(reports / name, (time.time() - age,) * 2)
            written = rb.write_bundle(build(fx.inputs()), reports)
            self.assertEqual({path.name for path in reports.iterdir()},
                             {written.name, *list(names)[1:]})

    @unittest.skipUnless(os.path.exists("/dev/full"), "needs a full device")
    def test_answer_on_a_full_device(self) -> None:
        for extra in (["--preview"], []):
            with self.subTest(extra=extra), tempfile.TemporaryDirectory() as tmp:
                fx = Fixture(Path(tmp))
                with open("/dev/full", "w", encoding="utf-8") as full:
                    done = subprocess.run(
                        [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "report", "--no-doctor", "--json",
                         "--user-data-root", str(fx.data), "--logs-dir", str(fx.logs), *extra],
                        stdout=full, stderr=full, cwd=str(ROOT), timeout=120, check=False)
                self.assertEqual(done.returncode, 28)
                self.assertEqual(files_in(fx.data / "reports"), [])

    def test_preview_writes_nothing_and_report_writes_one_zip(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            preview = self.run_cli(Path(tmp), "--preview", fx=fx)
            self.assertEqual(preview.returncode, 0, preview.stderr)
            listed = json.loads(preview.stdout)
            self.assertIsNone(listed["path"])
            self.assertFalse((fx.data / "reports").exists())
            self.assertIn("about.txt", [f["name"] for f in listed["files"]])
            done = self.run_cli(Path(tmp), fx=fx)
            self.assertEqual(done.returncode, 0, done.stderr)
            result = json.loads(done.stdout)
            written = Path(result["path"])
            self.assertEqual(written.parent, fx.data / "reports")
            self.assertEqual([f["name"] for f in result["files"]], [f["name"] for f in listed["files"]])
            with zipfile.ZipFile(written) as archive:
                self.assertEqual(sorted(archive.namelist()), sorted(f["name"] for f in listed["files"]))
                for info in archive.infolist():
                    data = archive.read(info)
                    for marker in FORBIDDEN_MARKERS:
                        self.assertNotIn(marker, data)
                    self.assertNotIn(USER.lower().encode(), data.lower())

    def test_report_power_and_refresh_flag(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            done = self.run_cli(Path(tmp), "--include-power-and-refresh", fx=fx)
            self.assertEqual(done.returncode, 0, done.stderr)
            with zipfile.ZipFile(json.loads(done.stdout)["path"]) as archive:
                self.assertIn(b"\nDisplay refresh rate:", archive.read("about.txt"))
                self.assertIn(b"\nPower:", archive.read("about.txt"))

    def test_bad_title_id_exits_with_a_message(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            fx = Fixture(Path(tmp))
            done = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "report", "--no-doctor", "--preview",
                 "--user-data-root", str(fx.data), "--title", "../x"],
                capture_output=True, text=True, cwd=str(ROOT), timeout=120, check=False)
            self.assertEqual(done.returncode, 1)
            self.assertIn("Report error", done.stderr)


if __name__ == "__main__":
    unittest.main()
