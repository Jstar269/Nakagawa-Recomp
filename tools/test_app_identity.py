#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The application's identity is defined once and a renamed build moves all of it (#3395).

A build with neither setting is Nakagawa Recomp, with exactly the names and IDs it had before
the two settings existed. A build that sets APP_NAME and APP_ID carries its own display name
and application ID in every place the desktop, the installer and the per-user folders read,
and still names Nakagawa Recomp where the upstream is credited. A pair the build cannot use is
refused by name, in the Makefile, in CMake and in the release tools alike.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import build_profile  # noqa: E402

FORK_NAME = "Example Fork 2"
FORK_ID = "Example.Fork"
#: What every default build was before the settings existed. A change here is a change to
#: every install, shortcut and data folder in use, so each value is spelled out.
UPSTREAM = {
    "name": "Nakagawa Recomp",
    "user_model_id": "Nakagawa.Recomp",
    "desktop_id": "nakagawa-recomp",
    "compact_id": "NakagawaRecomp",
    "data_folder": "Nakagawa",
    "vulkan_name": "psp_recomp",
    "installer_guid": "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02",
}
FORK = {
    "name": FORK_NAME,
    "user_model_id": FORK_ID,
    "desktop_id": "example-fork",
    "compact_id": "ExampleFork",
    "data_folder": FORK_ID,
    "vulkan_name": FORK_NAME,
}

HARNESS = r"""
#include "recomp.h"
#include <stdio.h>
int main(void) {
    char caption[SR_WINDOW_TITLE_CAP];
    char bare[SR_WINDOW_TITLE_CAP];
    sr_window_title_format("Game", caption, sizeof caption);
    sr_window_title_format(NULL, bare, sizeof bare);
    printf("name=%s\n", NK_APP_NAME);
    printf("user_model_id=%s\n", NK_APP_USER_MODEL_ID);
    printf("desktop_id=%s\n", NK_APP_DESKTOP_ID);
    printf("compact_id=%s\n", NK_APP_COMPACT_ID);
    printf("data_folder=%s\n", NK_APP_DATA_FOLDER);
    printf("vulkan_name=%s\n", NK_APP_VULKAN_NAME);
    printf("upstream=%s\n", NK_UPSTREAM_NAME);
    printf("title=%s\n", SR_APP_TITLE);
    printf("caption=%s\n", caption);
    printf("bare=%s\n", bare);
#ifdef NK_APP_IDENTITY_RENAMED
    printf("renamed=1\n");
#else
    printf("renamed=0\n");
#endif
    return 0;
}
"""


PATHS_HARNESS = r"""
#include "nk_platform.h"
#include <stdio.h>
int main(void) {
    static const struct { NkPathType type; const char *name; } kinds[] = {
        {NK_PATH_DATA, "data"}, {NK_PATH_CONFIG, "config"}, {NK_PATH_SAVES, "saves"},
        {NK_PATH_CACHE, "cache"}, {NK_PATH_LOGS, "logs"},
    };
    char path[4096];
    for (size_t i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        if (!nk_platform_resolve_path(kinds[i].type, path, sizeof path)) return 2;
        printf("%s=%s\n", kinds[i].name, path);
    }
    return 0;
}
"""

def _source(relative: str) -> str:
    return (ROOT / relative).read_text(encoding="utf-8")


def _code_lines(relative: str) -> list[str]:
    """The lines of a C source that are not comment lines."""
    return [line for line in _source(relative).splitlines()
            if not line.lstrip().startswith(("/*", "*", "//"))]


def _identity_env(name: str | None, app_id: str | None) -> dict[str, str]:
    env = {key: value for key, value in os.environ.items()
           if key not in ("NK_APP_NAME", "NK_APP_ID", "APP_NAME", "APP_ID")}
    if name is not None:
        env["NK_APP_NAME"] = name
    if app_id is not None:
        env["NK_APP_ID"] = app_id
    return env


def _product_name(data: bytes) -> str:
    """The ProductName a version-resource object holds: the script's line when a stand-in
    windres copied the script, else the UTF-16 string of the compiled VERSIONINFO."""
    script = re.search(rb'VALUE\s+"ProductName",\s*"([^"]*)"', data)
    if script:
        return script.group(1).decode("utf-8")
    at = data.find("ProductName\0".encode("utf-16-le"))
    if at < 0:
        raise AssertionError("the version resource holds no ProductName")
    at += len("ProductName\0".encode("utf-16-le"))
    while data[at:at + 2] == b"\0\0":  # the padding to the value's 32-bit boundary
        at += 2
    end = at
    while end + 2 <= len(data) and data[end:end + 2] != b"\0\0":
        end += 2
    return data[at:end].decode("utf-16-le")


def _python(code: str, name: str | None = None, app_id: str | None = None) -> subprocess.CompletedProcess:
    """Run ``code`` in a fresh interpreter whose environment names this identity."""
    return subprocess.run([sys.executable, "-c", code], cwd=ROOT, env=_identity_env(name, app_id),
                          capture_output=True, text=True, encoding="utf-8")


class IdentityRulesTests(unittest.TestCase):
    def test_a_build_with_neither_setting_is_the_upstream_exactly(self):
        for identity in (build_profile.default_app_identity(), build_profile.app_identity(None, None),
                         build_profile.app_identity("", ""), build_profile.app_identity_from_env({})):
            self.assertFalse(identity.renamed)
            self.assertEqual({field: getattr(identity, field) for field in UPSTREAM}, UPSTREAM)
            self.assertEqual(identity.macros(), [], "a default build passes no define at all")
            self.assertEqual(build_profile.app_identity_make_flags(identity), "")

    def test_the_upstreams_own_two_values_are_the_default_build(self):
        identity = build_profile.app_identity(UPSTREAM["name"], UPSTREAM["user_model_id"])
        self.assertEqual(identity, build_profile.default_app_identity())

    def test_a_renamed_build_derives_every_value_from_its_two_settings(self):
        identity = build_profile.app_identity(FORK_NAME, FORK_ID)
        self.assertTrue(identity.renamed)
        self.assertEqual({field: getattr(identity, field) for field in FORK}, FORK)
        self.assertEqual(dict(identity.macros()), {
            "NK_APP_NAME": FORK_NAME, "NK_APP_USER_MODEL_ID": FORK_ID,
            "NK_APP_DESKTOP_ID": "example-fork", "NK_APP_COMPACT_ID": "ExampleFork",
            "NK_APP_DATA_FOLDER": FORK_ID, "NK_APP_VULKAN_NAME": FORK_NAME,
        })
        self.assertEqual(build_profile.app_identity_from_env(
            {"NK_APP_NAME": FORK_NAME, "NK_APP_ID": FORK_ID}), identity)

    def test_a_renamed_build_shares_no_value_with_the_upstream(self):
        identity = build_profile.app_identity(FORK_NAME, FORK_ID)
        taken = {value.lower() for value in UPSTREAM.values()}
        for field in list(FORK) + ["installer_guid"]:
            self.assertNotIn(getattr(identity, field).lower(), taken, field)

    def test_the_installer_id_of_a_renamed_build_is_stable_and_its_own(self):
        first = build_profile.app_identity(FORK_NAME, FORK_ID).installer_guid
        self.assertEqual(first, build_profile.app_identity("Another Name", FORK_ID).installer_guid,
                         "one application ID is one installed program, whatever it is called")
        self.assertNotEqual(first, build_profile.app_identity(FORK_NAME, "Example.Other").installer_guid)
        self.assertRegex(first, r"\A[0-9A-F]{8}(-[0-9A-F]{4}){3}-[0-9A-F]{12}\Z")

    def test_a_pair_the_build_cannot_use_is_refused_by_name(self):
        long_id = "A." + "b" * build_profile.APP_ID_MAX
        cases = [
            (FORK_NAME, "", "APP_IDENTITY_INCOMPLETE"),
            ("", FORK_ID, "APP_IDENTITY_INCOMPLETE"),
            ("x" * (build_profile.APP_NAME_MAX + 1), FORK_ID, "APP_NAME_TOO_LONG"),
            ("Bad/Name", FORK_ID, "APP_NAME_INVALID_CHARACTER"),
            ('Bad"Name', FORK_ID, "APP_NAME_INVALID_CHARACTER"),
            ("Bad\\Name", FORK_ID, "APP_NAME_INVALID_CHARACTER"),
            ("Café", FORK_ID, "APP_NAME_INVALID_CHARACTER"),
            ("Two  Spaces", FORK_ID, "APP_NAME_INVALID_SHAPE"),
            (" Leading", FORK_ID, "APP_NAME_INVALID_SHAPE"),
            ("Trailing.", FORK_ID, "APP_NAME_INVALID_SHAPE"),
            ("NUL", FORK_ID, "APP_NAME_RESERVED"),
            (FORK_NAME, long_id, "APP_ID_TOO_LONG"),
            (FORK_NAME, "Example Fork", "APP_ID_INVALID_CHARACTER"),
            (FORK_NAME, "Example\\Fork", "APP_ID_INVALID_CHARACTER"),
            (FORK_NAME, "example-fork.app", "APP_ID_INVALID_CHARACTER"),
            (FORK_NAME, "Example", "APP_ID_INVALID_SHAPE"),
            (FORK_NAME, "Example..Fork", "APP_ID_INVALID_SHAPE"),
            (FORK_NAME, ".Example.Fork", "APP_ID_INVALID_SHAPE"),
            (FORK_NAME, "Example.2Fork", "APP_ID_INVALID_SHAPE"),
            (FORK_NAME, "Example.Con", "APP_ID_RESERVED"),
            (FORK_NAME, UPSTREAM["user_model_id"], "APP_ID_IS_UPSTREAM"),
            (FORK_NAME, "NAKAGAWA.RECOMP", "APP_ID_IS_UPSTREAM"),
            (FORK_NAME, "Naka.gawaRecomp", "APP_ID_IS_UPSTREAM"),
            (UPSTREAM["name"], FORK_ID, "APP_NAME_IS_UPSTREAM"),
            ("nakagawa recomp", FORK_ID, "APP_NAME_IS_UPSTREAM"),
        ]
        for name, app_id, code in cases:
            with self.subTest(name=name, app_id=app_id):
                with self.assertRaises(build_profile.AppIdentityError) as raised:
                    build_profile.app_identity(name, app_id)
                self.assertEqual(raised.exception.code, code)
                self.assertTrue(str(raised.exception).startswith(code + ": "))

    def test_the_longest_and_shortest_values_are_accepted(self):
        name = "x" * build_profile.APP_NAME_MAX
        app_id = "A." + "b" * (build_profile.APP_ID_MAX - 2)
        identity = build_profile.app_identity(name, app_id)
        self.assertEqual((identity.name, identity.user_model_id), (name, app_id))
        self.assertTrue(build_profile.app_identity("A", "A.B").renamed)

    def test_the_makefile_defines_hold_no_space_and_only_escaped_quotes(self):
        flags = build_profile.app_identity_make_flags(build_profile.app_identity(FORK_NAME, FORK_ID))
        words = flags.split(" ")
        self.assertEqual(len(words), len(build_profile.APP_IDENTITY_MACROS))
        self.assertEqual(words[0], '-DNK_APP_NAME=\\"Example\\"NK_APP_SP\\"Fork\\"NK_APP_SP\\"2\\"')
        self.assertEqual(words[1], '-DNK_APP_USER_MODEL_ID=\\"Example.Fork\\"')
        for word in words:
            self.assertNotRegex(word.replace('\\"', ""), r"[^A-Za-z0-9._+=-]", word)

    def test_each_validated_pair_has_its_own_key(self):
        """Two display names that differ only by a space and an underscore, or by letter case,
        get different keys (the Make stamp is named by it); the default build has none."""
        keys = {name: build_profile.app_identity_key(build_profile.app_identity(name, "Example.Fold"))
                for name in ("Example Fold", "Example_Fold", "Example fold", "Example Fold 2")}
        self.assertEqual(len(set(keys.values())), len(keys), keys)
        for key in keys.values():
            self.assertRegex(key, r"\A[0-9a-f]{16}\Z")
        self.assertEqual(keys["Example Fold"],
                         build_profile.app_identity_key(build_profile.app_identity("Example Fold", "Example.Fold")))
        self.assertNotEqual(keys["Example Fold"],
                            build_profile.app_identity_key(build_profile.app_identity("Example Fold", "Example.Fold2")))
        self.assertEqual(build_profile.app_identity_key(build_profile.app_identity(None, None)), "")

    def test_messages_call_a_default_build_nakagawa_and_a_renamed_one_by_its_name(self):
        self.assertEqual(build_profile.app_prose_name(build_profile.app_identity(None, None)), "Nakagawa")
        self.assertEqual(build_profile.app_prose_name(build_profile.app_identity(FORK_NAME, FORK_ID)), FORK_NAME)

    def test_the_subcommand_answers_make_cmake_and_json(self):
        tool = [sys.executable, str(TOOLS / "build_profile.py"), "app-identity"]
        fork = ["--name", FORK_NAME, "--id", FORK_ID]

        def run(*arguments: str) -> subprocess.CompletedProcess:
            return subprocess.run([*tool, *arguments], capture_output=True, text=True,
                                  env=_identity_env(None, None))

        self.assertEqual(run("--format", "make").stdout.strip(), "OK")
        answer = run("--format", "make", *fork).stdout.split()
        self.assertEqual(answer[:2], ["OK", build_profile.app_identity_key(build_profile.app_identity(FORK_NAME, FORK_ID))])
        self.assertTrue(answer[2].startswith("-DNK_APP_NAME="))
        refused = run("--format", "make", "--name", FORK_NAME)
        self.assertEqual(refused.returncode, 0, "make reads the refusal from the output")
        self.assertTrue(refused.stdout.startswith("ERROR APP_IDENTITY_INCOMPLETE: "))
        self.assertEqual(run("--format", "cmake").stdout.strip(), "")
        self.assertEqual(
            run("--format", "cmake", *fork).stdout.strip().split(";")[:2],
            ['NK_APP_NAME="Example Fork 2"', 'NK_APP_USER_MODEL_ID="Example.Fork"'])
        refused = run("--format", "cmake", "--name", FORK_NAME, "--id", "Example")
        self.assertEqual(refused.returncode, 2)
        self.assertIn("APP_ID_INVALID_SHAPE: ", refused.stderr)
        document = json.loads(run(*fork).stdout)
        self.assertEqual(document["upstream_name"], "Nakagawa Recomp")
        self.assertEqual(document["desktop_id"], "example-fork")


class OnePlaceTests(unittest.TestCase):
    """The defaults are the header's block, and no other source names the identity itself."""

    def test_the_header_block_is_what_the_tools_read(self):
        text = _source("src/core/nk_platform.h")
        block = text[text.index("/* APP-IDENTITY-DEFAULTS-BEGIN */"):text.index("/* APP-IDENTITY-DEFAULTS-END */")]
        defined = dict(re.findall(r'#define (NK_APP_\w+) "([^"]*)"', block))
        self.assertEqual(defined, {
            "NK_APP_NAME": UPSTREAM["name"], "NK_APP_USER_MODEL_ID": UPSTREAM["user_model_id"],
            "NK_APP_DESKTOP_ID": UPSTREAM["desktop_id"], "NK_APP_COMPACT_ID": UPSTREAM["compact_id"],
            "NK_APP_DATA_FOLDER": UPSTREAM["data_folder"], "NK_APP_VULKAN_NAME": UPSTREAM["vulkan_name"],
            "NK_APP_INSTALLER_GUID": UPSTREAM["installer_guid"],
        })
        self.assertEqual(text.count('#define NK_UPSTREAM_NAME "Nakagawa Recomp"'), 1)

    def test_a_changed_block_is_refused_not_guessed(self):
        text = _source("src/core/nk_platform.h")
        with tempfile.TemporaryDirectory(prefix="app-identity-") as folder:
            header = Path(folder) / "nk_platform.h"
            for broken in (text.replace('#define NK_APP_DATA_FOLDER "Nakagawa"\n', ""),
                           text.replace("APP-IDENTITY-DEFAULTS-BEGIN", "APP-IDENTITY-BEGIN"),
                           text.replace('#define NK_APP_NAME "Nakagawa Recomp"\n',
                                        '#define NK_APP_NAME "Nakagawa Recomp"\n#define NK_APP_EXTRA "x"\n')):
                header.write_text(broken, encoding="utf-8")
                with self.assertRaises(build_profile.AppIdentityError) as raised:
                    build_profile.default_app_identity(header)
                self.assertEqual(raised.exception.code, "APP_IDENTITY_DEFAULTS_MISSING")

    def test_no_other_file_holds_the_application_id_or_the_installer_id(self):
        holders = []
        for folder, pattern in (("src", "*.[ch]"), ("src", "*.inc"), ("tools", "*.py"), ("mk", "*.mk"),
                                ("assets/installer", "*.iss")):
            for path in sorted((ROOT / folder).rglob(pattern)):
                if path.name.startswith("test_"):
                    continue
                text = path.read_text(encoding="utf-8", errors="replace")
                if '"Nakagawa.Recomp"' in text or UPSTREAM["installer_guid"] in text:
                    holders.append(path.relative_to(ROOT).as_posix())
        for name in ("Makefile", "CMakeLists.txt"):
            text = _source(name)
            if '"Nakagawa.Recomp"' in text or UPSTREAM["installer_guid"] in text:
                holders.append(name)
        self.assertEqual(holders, ["src/core/nk_platform.h"])

    def test_the_launcher_the_game_window_and_the_runtime_read_the_one_place(self):
        self.assertEqual(re.findall(r'#define NK_APP_\w+ "', _source("src/core/nk_launch.h")), [])
        game = _source("src/rt/gpu_sdl3vk/sdl3vk.c")
        for alias, macro in (("SDL3VK_APP_USER_MODEL_ID", "NK_APP_USER_MODEL_ID"),
                             ("SDL3VK_APP_DESKTOP_ID", "NK_APP_DESKTOP_ID"), ("SDL3VK_APP_NAME", "NK_APP_NAME")):
            self.assertIn(f"#define {alias} {macro}\n", game)
        self.assertIn("title ? title : NK_APP_NAME);", game)
        self.assertIn("ai.pApplicationName = NK_APP_VULKAN_NAME;", game)
        runtime = _source("src/rt/recomp.h")
        self.assertIn('#define NK_PLATFORM_IDENTITY_ONLY 1\n#include "../core/nk_platform.h"\n'
                      "#undef NK_PLATFORM_IDENTITY_ONLY\n", runtime)
        self.assertRegex(runtime, r"#define SR_APP_TITLE NK_APP_NAME\b")
        xr = _source("src/rt/xr/nk_xr.c")
        self.assertIn("app_name != NULL ? app_name : NK_APP_NAME);", xr)
        self.assertIn("engineName, NK_UPSTREAM_NAME,", xr, "the engine stays the upstream's")
        player = _source("src/player/main.c")
        self.assertIn("SDL_CreateWindow(NK_APP_NAME,", player)
        self.assertIn('k_ach_credential_target[] = NK_APP_COMPACT_ID "/RetroAchievements";', player)

    def test_the_per_user_folders_are_named_by_the_identity_alone(self):
        # A renamed build must never resolve a folder of a Nakagawa Recomp install: every
        # folder name in the two platform sources is one of the identity's macros.
        windows = [line for line in _code_lines("src/core/nk_platform_win32.c") if "Nakagawa\\\\" in line]
        self.assertEqual(windows, [])
        self.assertEqual(_source("src/core/nk_platform_win32.c").count('"%s\\\\" NK_APP_DATA_FOLDER "\\\\'), 2)
        posix = [line.strip() for line in _code_lines("src/core/nk_platform_posix.c")
                 if re.search(r'"[^"]*(/Nakagawa[/"]|NakagawaRecomp|nakagawa-recomp)', line)]
        self.assertEqual(posix, [])
        text = _source("src/core/nk_platform_posix.c")
        self.assertEqual(text.count("NK_APP_DATA_FOLDER"), 8)
        self.assertEqual(text.count("NK_APP_DESKTOP_ID"), 12)
        self.assertEqual(text.count("NK_APP_COMPACT_ID"), 6)

    def test_the_installer_script_names_no_identity_of_its_own(self):
        script = _source("assets/installer/nakagawa.iss")
        self.assertEqual(re.findall(r"(?m)^#define (AppName|AppUserModelID|AppIdGuid|DataFolder)\b", script), [])
        for name in ("AppName", "AppUserModelID", "AppIdGuid", "DataFolder"):
            self.assertIn(f"#ifndef {name}\n  #error {name} is required", script)
        self.assertIn("AppId={{{#AppIdGuid}}\n", script)
        self.assertIn("Uninstall\\{{#AppIdGuid}}_is1'", script)
        self.assertIn("ExpandConstant('{localappdata}') + '\\{#DataFolder}'", script)
        self.assertIn("#ifndef OtherCopyName\n  #error OtherCopyName is required", script)
        self.assertIn("already starts another copy of {#OtherCopyName} (", script)

    def test_the_licence_and_credit_text_names_the_upstream_in_every_build(self):
        text = _source("src/ui/nk_ui_text.h")
        summary = re.search(r'#define NK_UI_EN_SETTINGS_NOTICES_LICENCE_SUMMARY (.+)', text)
        self.assertIsNotNone(summary)
        assert summary is not None
        self.assertTrue(summary.group(1).startswith('"Nakagawa Recomp is free software'))
        credits = [line for line in text.splitlines() if re.match(r"#define NK_UI_EN_(ABOUT|LOVE)_", line)]
        self.assertTrue(credits)
        for line in credits + [summary.group(0)]:
            self.assertNotIn("NK_APP_", line, "credit and licence text is never the build's own name")
        about = _source("src/player/ui/scr_about.c")
        self.assertIn('"github.com/Jstar269/nakagawa-recomp"', about)
        self.assertNotIn("NK_APP_", about)
        self.assertIn("NK_UI_STR(SHARED_LAUNCHER_WORDMARK)", _source("src/player/ui/scr_welcome.c"))


class ReleaseToolsTests(unittest.TestCase):
    """stage_install, make_app_icon, build_installer and verify_installer follow the build."""

    REPORT = (
        "import json, sys; sys.path.insert(0, 'tools'); "
        "import stage_install, make_app_icon, build_installer, verify_installer; "
        "print(json.dumps({'shortcut': stage_install.SHORTCUT_NAME, 'model': stage_install.APP_USER_MODEL_ID, "
        "'desktop': stage_install.APP_DESKTOP_ID, 'entry': stage_install.DESKTOP_ENTRY_NAME, "
        "'icon': stage_install.DESKTOP_ICON_NAME, 'product': make_app_icon.PRODUCT_NAME, "
        "'company': make_app_icon.COMPANY_NAME, "
        "'rc': make_app_icon.render_version_rc(make_app_icon.PRODUCT_NAME, 'x.exe', '1.2.3'), "
        "'defines': build_installer.identity_defines(), "
        "'verify': [verify_installer.DEFAULT_SHORTCUT_NAME, verify_installer.APP_ID, "
        "verify_installer.DATA_FOLDER, verify_installer.UNINSTALL_KEY]}))"
    )

    def _report(self, name: str | None, app_id: str | None) -> dict:
        result = _python(self.REPORT, name, app_id)
        self.assertEqual(result.returncode, 0, result.stderr)
        report: dict = json.loads(result.stdout)
        return report

    def test_a_default_build_writes_what_it_always_wrote(self):
        report = self._report(None, None)
        self.assertEqual(report["shortcut"], "Nakagawa Recomp.lnk")
        self.assertEqual(report["model"], "Nakagawa.Recomp")
        self.assertEqual(report["desktop"], "nakagawa-recomp")
        self.assertEqual(report["entry"], "nakagawa-recomp.desktop")
        self.assertEqual(report["icon"], "nakagawa-recomp.png")
        self.assertEqual(report["product"], "Nakagawa Recomp")
        self.assertIn('VALUE "ProductName", "Nakagawa Recomp"\n', report["rc"])
        self.assertIn('VALUE "FileDescription", "Nakagawa Recomp"\n', report["rc"])
        self.assertEqual(report["defines"], {
            "AppName": "Nakagawa Recomp", "AppUserModelID": "Nakagawa.Recomp",
            "AppCompactId": "NakagawaRecomp",
            "AppIdGuid": "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02", "DataFolder": "Nakagawa",
            "OtherCopyName": "Nakagawa"})
        self.assertEqual(report["verify"], [
            "Nakagawa Recomp", "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02", "Nakagawa",
            "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{A37F65B8-FB5B-41BB-AC7B-3700FE43CB02}_is1"])

    def test_a_renamed_build_writes_its_own_name_and_ids_everywhere(self):
        report = self._report(FORK_NAME, FORK_ID)
        guid = build_profile.app_identity(FORK_NAME, FORK_ID).installer_guid
        self.assertEqual(report["shortcut"], "Example Fork 2.lnk")
        self.assertEqual(report["model"], FORK_ID)
        self.assertEqual(report["desktop"], "example-fork")
        self.assertEqual(report["entry"], "example-fork.desktop")
        self.assertEqual(report["icon"], "example-fork.png")
        self.assertEqual(report["product"], FORK_NAME)
        self.assertIn('VALUE "ProductName", "Example Fork 2"\n', report["rc"])
        self.assertIn('VALUE "FileDescription", "Example Fork 2"\n', report["rc"])
        self.assertEqual(report["defines"], {
            "AppName": FORK_NAME, "AppUserModelID": FORK_ID, "AppCompactId": "ExampleFork",
            "AppIdGuid": guid, "DataFolder": FORK_ID,
            "OtherCopyName": FORK_NAME})
        self.assertEqual(report["verify"], [
            FORK_NAME, guid, FORK_ID,
            "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{" + guid + "}_is1"])
        # The authors of the code are who they were.
        self.assertEqual(report["company"], "the Nakagawa Recomp authors")
        self.assertIn("the Nakagawa Recomp authors", report["rc"])
        for value in (report["shortcut"], report["model"], report["desktop"], report["entry"], report["icon"],
                      *report["defines"].values(), *report["verify"]):
            self.assertNotIn("nakagawa", value.lower(), value)

    def test_the_installer_command_carries_the_identity(self):
        code = ("import sys; sys.path.insert(0, 'tools'); import build_installer; from pathlib import Path; "
                "print('\\n'.join(build_installer.compiler_command(Path('ISCC.exe'), Path('p'), '0.0.2', "
                "Path('o'), 1793900000)))")
        default = _python(code).stdout.splitlines()
        for expected in ("/DAppName=Nakagawa Recomp", "/DAppUserModelID=Nakagawa.Recomp", "/DDataFolder=Nakagawa",
                         "/DAppIdGuid=A37F65B8-FB5B-41BB-AC7B-3700FE43CB02", "/DOtherCopyName=Nakagawa"):
            self.assertIn(expected, default)
        renamed = _python(code, FORK_NAME, FORK_ID).stdout.splitlines()
        for expected in ("/DAppName=Example Fork 2", "/DAppUserModelID=Example.Fork", "/DDataFolder=Example.Fork",
                         "/DOtherCopyName=Example Fork 2"):
            self.assertIn(expected, renamed)
        self.assertFalse([part for part in renamed if "Nakagawa" in part and part.startswith("/DApp")])

    def test_a_renamed_build_says_its_own_name_when_a_shortcut_belongs_to_another_copy(self):
        code = ("import sys, tempfile; sys.path.insert(0, 'tools'); from pathlib import Path; "
                "from unittest import mock; import stage_install; d = Path(tempfile.mkdtemp()); "
                "link = d / 'x.lnk'; link.write_bytes(b'lnk'); other = d / 'other.exe'; other.write_bytes(b'MZ'); "
                "mock.patch.object(stage_install, 'read_shortcut_target', return_value=str(other)).start()\n"
                "try:\n    stage_install._check_shortcut_not_another_copys(link, d / 'install')\n"
                "except stage_install.InstallError as exc:\n    print(exc)")
        self.assertIn("already starts another copy of Example Fork 2 (", _python(code, FORK_NAME, FORK_ID).stdout)
        self.assertIn("already starts another copy of Nakagawa (", _python(code).stdout)

    def test_a_bad_environment_stops_each_tool_by_name(self):
        for module in ("stage_install", "make_app_icon"):
            with self.subTest(module=module):
                result = _python(f"import sys; sys.path.insert(0, 'tools'); import {module}", FORK_NAME, None)
                self.assertNotEqual(result.returncode, 0)
                self.assertRegex(result.stderr, r"\A\w+: APP_IDENTITY_INCOMPLETE: ")
                self.assertNotIn("Traceback", result.stderr)

    def test_the_linux_desktop_entry_follows_the_identity(self):
        code = ("import os, sys; sys.path.insert(0, 'tools'); import stage_install; from pathlib import Path; "
                "entry, icon = stage_install.write_desktop_entry(Path(os.environ['NK_TEST_DEST'])); "
                "print(entry.name); print(icon.name); print(entry.read_text(encoding='utf-8'))")
        for name, app_id, expected in (
                (None, None, ("nakagawa-recomp.desktop", "nakagawa-recomp.png", "Nakagawa Recomp", "nakagawa-recomp")),
                (FORK_NAME, FORK_ID, ("example-fork.desktop", "example-fork.png", FORK_NAME, "example-fork"))):
            with self.subTest(name=name), tempfile.TemporaryDirectory(prefix="app-identity-") as folder:
                env = _identity_env(name, app_id)
                env.update(XDG_DATA_HOME=str(Path(folder) / "data"), NK_TEST_DEST=str(Path(folder) / "install"))
                result = subprocess.run([sys.executable, "-c", code], cwd=ROOT, env=env, capture_output=True,
                                        text=True, encoding="utf-8")
                self.assertEqual(result.returncode, 0, result.stderr)
                lines = result.stdout.splitlines()
                self.assertEqual(tuple(lines[:2]), expected[:2])
                self.assertIn(f"Name={expected[2]}", lines)
                self.assertIn(f"Comment={expected[2]} player", lines)
                self.assertIn(f"StartupWMClass={expected[3]}", lines)
        self.assertIn('"NK_SHORTCUT_DESCRIPTION": APP_NAME,', _source("tools/stage_install.py"))


class BuildSystemTextTests(unittest.TestCase):
    """What the Makefile and CMakeLists.txt say about the two settings (parsed, not run)."""

    def test_cmake_takes_the_two_settings_and_asks_the_same_validator(self):
        cmake = _source("CMakeLists.txt")
        self.assertIn('set(APP_NAME "" CACHE STRING', cmake)
        self.assertIn('set(APP_ID "" CACHE STRING', cmake)
        block = cmake[cmake.index('if(NOT "${APP_NAME}${APP_ID}" STREQUAL "")'):]
        block = block[:block.index("\nendif()\n")]
        self.assertIn('app-identity --format cmake --name "${APP_NAME}" --id "${APP_ID}"', block)
        self.assertIn("tools/build_profile.py", block)
        self.assertIn('message(FATAL_ERROR "${NK_APP_IDENTITY_ERROR}")', block)
        for code in ("APP_IDENTITY_INVALID_CHARACTER", "APP_IDENTITY_UNSUPPORTED_TARGET", "APP_IDENTITY_UNRESOLVED"):
            self.assertIn(f'message(FATAL_ERROR "{code}: ', block)
        self.assertIn("add_compile_definitions(${NK_APP_IDENTITY_DEFINITIONS})", block)
        self.assertLess(cmake.index("add_compile_definitions(${NK_APP_IDENTITY_DEFINITIONS})"),
                        cmake.index("add_library("), "the definitions reach every target")
        self.assertIn('COMMAND ${NK_APP_IDENTITY_ENV} "${Python3_EXECUTABLE}" tools/make_app_icon.py', cmake)

    def test_the_makefile_adds_nothing_unless_the_build_is_renamed(self):
        makefile = _source("Makefile")
        start = makefile.index("NK_APP_NAME_SETTING :=")
        guard = "ifneq ($(NK_APP_NAME_SETTING)$(NK_APP_ID_SETTING),)\n"
        self.assertIn(guard, makefile)
        body = makefile[makefile.index(guard):]
        for line in ("override CFLAGS += $(NK_APP_IDENTITY_FLAGS)", "export NK_APP_NAME :=", "export NK_APP_ID :=",
                     "NK_APP_IDENTITY_ANSWER := $(shell "):
            self.assertIn(line, body)
            self.assertNotIn(line, makefile[:makefile.index(guard)])
        self.assertGreater(makefile.index(guard), start)
        pipeline = _source("mk/pipeline.mk")
        self.assertIn("ifdef NK_APP_IDENTITY_FLAGS\nPLAYER_NK_UI_DEFS += $(NK_APP_IDENTITY_FLAGS)\nendif\n", pipeline)

    def test_the_renamed_player_hands_its_identity_to_the_builds_it_starts(self):
        builder = _source("src/player/package_builder.c")
        self.assertEqual(builder.count("#ifdef NK_APP_IDENTITY_RENAMED"), 1)
        self.assertIn('envp[envc++] = "NK_APP_NAME=" NK_APP_NAME;', builder)
        self.assertIn('envp[envc++] = "NK_APP_ID=" NK_APP_USER_MODEL_ID;', builder)


class MakefileTests(unittest.TestCase):
    """The Makefile, parsed by GNU Make with each kind of setting (nothing is compiled)."""

    def setUp(self):
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.make:
            self.skipTest("GNU Make is required")
        # Parsing the Makefile writes beneath BUILD_ROOT (the SDL3 discovery fragment), so each
        # parse gets a scratch one and the checkout's build/ is never touched.
        self.build_root = Path(tempfile.mkdtemp(prefix="app-identity-make-"))
        self.addCleanup(shutil.rmtree, self.build_root, True)

    def _database(self, *settings: str, env: dict[str, str] | None = None) -> tuple[int, dict[str, str], str]:
        result = subprocess.run([self.make, "--no-print-directory", "-n", "-p", "help",
                                 f"BUILD_ROOT={self.build_root.as_posix()}", *settings], cwd=ROOT,
                                env=env if env is not None else _identity_env(None, None),
                                capture_output=True, text=True, encoding="utf-8", errors="replace")
        values = dict(re.findall(r"(?m)^(CFLAGS|PLAYER_NK_UI_DEFS|PLAYER_IDENTITY_STAMP|NK_APP_\w+) [:+]?= ?(.*)$",
                                 result.stdout))
        return result.returncode, values, result.stdout + result.stderr

    def test_a_default_parse_has_no_identity_flag_stamp_or_export(self):
        code, values, output = self._database()
        self.assertEqual(code, 0, output[-2000:])
        self.assertNotIn("NK_APP_IDENTITY", values["CFLAGS"])
        self.assertNotIn("NK_APP_IDENTITY", values["PLAYER_NK_UI_DEFS"])
        self.assertRegex(values["PLAYER_IDENTITY_STAMP"], r"\.player-identity-[^-]+-[^-]+\Z")
        for name in ("NK_APP_IDENTITY_FLAGS", "NK_APP_IDENTITY_ANSWER", "NK_APP_NAME", "NK_APP_ID"):
            self.assertNotIn(name, values, "a default build never asks, exports or defines")
        for stamp in ("NK_APP_PLAYER_IDENTITY_STAMP", "NK_APP_TITLE_IDENTITY_STAMP"):
            self.assertEqual(values.get(stamp, ""), "", "a folder no renamed build used gets no identity stamp")

    def test_the_upstreams_own_values_on_the_command_line_are_the_default_build(self):
        code, values, output = self._database("APP_NAME=Nakagawa Recomp", "APP_ID=Nakagawa.Recomp")
        self.assertEqual(code, 0, output[-2000:])
        self.assertEqual(values.get("NK_APP_IDENTITY_FLAGS", ""), "")
        self.assertNotIn("NK_APP_IDENTITY", values["CFLAGS"])
        self.assertNotIn("NK_APP_NAME", values)

    def test_a_renamed_parse_defines_the_identity_for_the_runtime_and_the_player(self):
        expected = build_profile.app_identity_make_flags(build_profile.app_identity(FORK_NAME, FORK_ID))
        for settings, env in (((f"APP_NAME={FORK_NAME}", f"APP_ID={FORK_ID}"), None),
                              ((), _identity_env(FORK_NAME, FORK_ID))):
            with self.subTest(command_line=bool(settings)):
                code, values, output = self._database(*settings, env=env)
                self.assertEqual(code, 0, output[-2000:])
                self.assertEqual(values["NK_APP_IDENTITY_FLAGS"], expected)
                self.assertIn("$(NK_APP_IDENTITY_FLAGS)", values["CFLAGS"])
                self.assertIn("$(NK_APP_IDENTITY_FLAGS)", values["PLAYER_NK_UI_DEFS"])
                key = build_profile.app_identity_key(build_profile.app_identity(FORK_NAME, FORK_ID))
                self.assertEqual(values["NK_APP_IDENTITY_KEY"], key)
                # One stamp the build owns in the build root (the player's) and one in the
                # title's build folder (its version resource's), named for nothing else.
                root = re.escape(self.build_root.as_posix())
                self.assertRegex(values["NK_APP_PLAYER_IDENTITY_STAMP"], rf"\A{root}/\.app-identity-player\Z")
                self.assertRegex(values["NK_APP_TITLE_IDENTITY_STAMP"], rf"\A{root}/[^/]+/\.app-identity-title\Z")
                # The player's commit stamp keeps its name, the one staging reads (stage_install
                # player_build_identity), so a renamed player's build commit is still checked.
                import stage_install  # reads this process's identity: none is set here

                self.assertIsNotNone(stage_install._PLAYER_IDENTITY_STAMP.fullmatch(
                    Path(values["PLAYER_IDENTITY_STAMP"]).name), values["PLAYER_IDENTITY_STAMP"])
                self.assertEqual((values["NK_APP_NAME"], values["NK_APP_ID"]), (FORK_NAME, FORK_ID))

    def test_app_name_and_app_id_in_the_environment_do_not_rename_the_build(self):
        env = _identity_env(None, None)
        env.update(APP_NAME="ci-job", APP_ID="123456")
        code, values, output = self._database(env=env)
        self.assertEqual(code, 0, output[-2000:])
        self.assertNotIn("NK_APP_IDENTITY_FLAGS", values)
        self.assertNotIn("NK_APP_IDENTITY", values["CFLAGS"])

    def test_each_display_name_gives_the_identity_stamp_its_own_value(self):
        """Names that differ only by a space and an underscore, or by case, must not leave the
        stamp the player and the Windows version resource are rebuilt from unchanged (#3498
        review). The stamp holds the key, so a file system that ignores case changes nothing."""
        keys = {}
        for name in ("Example Fold", "Example_Fold", "Example fold"):
            code, values, output = self._database(f"APP_NAME={name}", "APP_ID=Example.Fold")
            self.assertEqual(code, 0, output[-2000:])
            keys[name] = values["NK_APP_IDENTITY_KEY"]
            self.assertEqual(keys[name], build_profile.app_identity_key(build_profile.app_identity(name, "Example.Fold")))
        self.assertEqual(len(set(keys.values())), 3, keys)

    def test_the_player_and_each_title_are_rebuilt_from_their_own_identity_stamp(self):
        """The player, its UI test and the player's version resource are shared by every title in
        the build root and depend on the root's stamp alone; a title's version resource depends on
        its own folder's alone. So a second title's first stamp never makes the player stale
        (#3498 review, finding 1: the title stamp deleted the shared player)."""
        code, _values, output = self._database("GAME_NAME=ci", "OS=Windows_NT", "APP_NAME=Example_Fold",
                                               "APP_ID=Example.Fold")
        self.assertEqual(code, 0, output[-2000:])
        root = self.build_root.as_posix()
        player, title = [f"{root}/.app-identity-player"], [f"{root}/ci/.app-identity-title"]
        for target, expected in ((f"{root}/nakagawa_player.exe", player),
                                 (f"{root}/nakagawa_player_ui_test.exe", player),
                                 (f"{root}/nakagawa_icon.rc", player),
                                 (f"{root}/ci/nakagawa_icon.rc", title)):
            with self.subTest(target=Path(target).relative_to(self.build_root).as_posix()):
                rule = re.search(rf"(?m)^{re.escape(target)}: (.*)$", output)
                self.assertIsNotNone(rule, f"the database has no rule for {target}")
                stamps = [prerequisite for prerequisite in rule.group(1).split()
                          if Path(prerequisite).name.startswith(".app-identity-")]
                self.assertEqual(stamps, expected)

    #: Stand-ins for the player and its UI test, which the identity stamp in the build root keeps
    #: up to date (linking the real ones is not needed to see what Make would do with them).
    PLAYERS = ("nakagawa_player.exe", "nakagawa_player_ui_test.exe")
    #: What a Windows resource build in the build root and in the "ci" title folder leaves.
    RESOURCES = ("nakagawa_icon.rc", "nakagawa_icon.o", "ci/nakagawa_icon.rc", "ci/nakagawa_icon.o")
    STAMPS = (".app-identity-player", "ci/.app-identity-title")

    def _files(self, *relative: str) -> dict[str, tuple[bytes, int] | None]:
        """The bytes and modification time of each file (None for one that is not there)."""
        files = {}
        for name in relative:
            path = self.build_root / name
            files[name] = (path.read_bytes(), path.stat().st_mtime_ns) if path.is_file() else None
        return files

    def _link_players(self) -> int:
        """Stand-ins for a player and UI test linked just now, after the build root's identity
        stamp; return their modification time."""
        stamp = self.build_root / ".app-identity-player"
        now = time.time_ns()
        if stamp.is_file():  # made a little before the link, as in a real build
            os.utime(stamp, ns=(now - 20_000_000_000, now - 20_000_000_000))
        linked = now - 10_000_000_000
        for name in self.PLAYERS:
            (self.build_root / name).write_bytes(b"linked under the build root's identity")
            os.utime(self.build_root / name, ns=(linked, linked))
        return linked

    def _make(self, *arguments: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess:
        result = subprocess.run(
            [self.make, "--no-print-directory", f"BUILD_ROOT={self.build_root.as_posix()}", "OS=Windows_NT",
             "SR_SOURCE_COMMIT=0123456789abcdef0123456789abcdef01234567", "SR_SOURCE_DATE_EPOCH=1764000000",
             *arguments],
            cwd=ROOT, env=env if env is not None else _identity_env(None, None),
            capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-3000:])
        return result

    def _build_version_resources(self, *settings: str, env: dict[str, str] | None = None,
                                 game: str = "ci") -> dict[str, str]:
        """Make the player's and a title's version-resource objects (the ones the player and the
        title link) in this build root, and return the ProductName each holds.

        Off Windows the Makefile is told it is on Windows and windres is a stand-in that copies
        the generated script into the object; on Windows a real windres is used when there is
        one, and the name is read from the compiled VERSIONINFO."""
        windres = shutil.which("windres") if os.name == "nt" else None
        if windres is None:
            stand_in = self.build_root / "stand_in_windres.py"
            stand_in.write_text("import sys\n"
                                "a = sys.argv[1:]\n"
                                "open(a[a.index('-o') + 1], 'wb').write(open(a[a.index('-i') + 1], 'rb').read())\n",
                                encoding="utf-8")
            windres = f'"{Path(sys.executable).as_posix()}" "{stand_in.as_posix()}"'
        objects = {"player": self.build_root / "nakagawa_icon.o", "title": self.build_root / game / "nakagawa_icon.o"}
        self._make(f"GAME_NAME={game}", f"WINDRES={windres}", *settings,
                   *(path.as_posix() for path in objects.values()), env=env)
        return {kind: _product_name(path.read_bytes()) for kind, path in objects.items()}

    def test_each_identity_change_rebuilds_the_version_resources_in_one_build_root(self):
        """Successive builds in one build folder: each identity's resources say its own name, and
        the build root's stamp, which the player and its UI test are linked from, is then newer
        than a player linked under the previous identity, so Make links them again. A default
        build takes the folder back (#3498 review: .SECONDARY let Make skip a missing stamp and
        keep the first name's ProductName)."""
        upstream = build_profile.default_app_identity().name
        stamp = self.build_root / ".app-identity-player"
        for settings, expected in ((("APP_NAME=Example Fold", "APP_ID=Example.Fold"), "Example Fold"),
                                   (("APP_NAME=Example_Fold", "APP_ID=Example.Fold"), "Example_Fold"),
                                   ((), upstream),
                                   (("APP_NAME=Example_Fold", "APP_ID=Example.Fold"), "Example_Fold")):
            with self.subTest(settings=settings):
                linked = self._link_players()
                names = self._build_version_resources(*settings)
                self.assertEqual(names, {"player": expected, "title": expected})
                self.assertGreater(stamp.stat().st_mtime_ns, linked,
                                   "a player linked under the previous identity would be kept")
        # The same identity again changes nothing: no stamp, script, object or player is touched.
        self._link_players()
        kept = self._files(*self.PLAYERS, *self.RESOURCES, *self.STAMPS)
        self.assertEqual(self._build_version_resources("APP_NAME=Example_Fold", "APP_ID=Example.Fold"),
                         {"player": "Example_Fold", "title": "Example_Fold"})
        self.assertEqual(self._files(*kept), kept)

    def test_a_second_title_keeps_the_shared_player(self):
        """Building a second title's resources with the same identity touches nothing of the
        player's: the player, its UI test, the root's stamp and the player's version resource
        keep their bytes and modification times, and the first title's are kept too (#3498
        review, finding 1: the second title's new stamp deleted the shared player)."""
        fold = ("APP_NAME=Example_Fold", "APP_ID=Example.Fold")
        self.assertEqual(self._build_version_resources(*fold), {"player": "Example_Fold", "title": "Example_Fold"})
        linked = self._link_players()
        kept = self._files(*self.PLAYERS, *self.RESOURCES, *self.STAMPS)
        self.assertEqual(self._build_version_resources(*fold, game="second"),
                         {"player": "Example_Fold", "title": "Example_Fold"})
        self.assertEqual(self._files(*kept), kept)
        self.assertLess(kept[".app-identity-player"][1], linked, "the player is still up to date")
        self.assertTrue((self.build_root / "second" / ".app-identity-title").is_file())

    def test_a_read_only_goal_or_a_dry_run_changes_nothing(self):
        """In a folder a renamed build used, `make -n help`, `make help` and a dry run of the
        resources with neither setting given keep the player, its UI test, both stamps and the
        resources, and add no stamp: only a build that needs an output rewrites its stamp (#3498
        review, finding 2: Make remade the included stamp during -n help, which deleted both
        executables)."""
        self._build_version_resources("APP_NAME=Example_Fold", "APP_ID=Example.Fold")
        self._link_players()
        stamps = sorted(path.relative_to(self.build_root).as_posix()
                        for path in self.build_root.rglob(".app-identity-*"))
        self.assertTrue(stamps, "the renamed build stamped the folder")
        kept = self._files(*self.PLAYERS, *self.RESOURCES, *stamps)
        self.assertNotIn(None, kept.values())
        for goal in (("-n", "help"), ("help",),
                     ("-n", (self.build_root / "nakagawa_icon.o").as_posix(),
                      (self.build_root / "ci" / "nakagawa_icon.o").as_posix())):
            with self.subTest(goal=goal):
                self._make("GAME_NAME=ci", *goal)
                self.assertEqual(self._files(*kept), kept)
                self.assertEqual(sorted(path.relative_to(self.build_root).as_posix()
                                        for path in self.build_root.rglob(".app-identity-*")), stamps)

    def test_a_file_that_shares_the_stamp_prefix_is_never_taken_for_one(self):
        """A file of the user's whose name starts like a stamp is neither read as a previous
        renamed build nor deleted, by a default build or a renamed one (#3498 review, finding 3:
        a default build deleted .app-identity-notes.txt and stamped the fresh folder)."""
        notes = {name: f"the user's own notes in {name}\n".encode() for name in
                 (".app-identity-notes.txt", "ci/.app-identity-notes.txt", ".app-identity-player.bak",
                  "ci/.app-identity-title~")}
        for name, data in notes.items():
            (self.build_root / name).parent.mkdir(parents=True, exist_ok=True)
            (self.build_root / name).write_bytes(data)
        kept = self._files(*notes)
        upstream = build_profile.default_app_identity().name
        self.assertEqual(self._build_version_resources(), {"player": upstream, "title": upstream})
        self.assertEqual(self._files(*notes), kept)
        self.assertEqual(sorted(path.relative_to(self.build_root).as_posix()
                                for path in self.build_root.rglob(".app-identity-*")), sorted(notes),
                         "a default build in a folder no renamed build used adds no stamp")
        for settings, expected in ((("APP_NAME=Example_Fold", "APP_ID=Example.Fold"), "Example_Fold"),
                                   ((), upstream)):
            with self.subTest(settings=settings):
                self.assertEqual(self._build_version_resources(*settings), {"player": expected, "title": expected})
                self.assertEqual(self._files(*notes), kept)

    def test_an_explicit_default_pair_replaces_an_inherited_identity(self):
        """APP_NAME and APP_ID naming Nakagawa Recomp itself select the default build even when
        NK_APP_NAME and NK_APP_ID in the environment name another; no recipe may see those."""
        upstream = build_profile.default_app_identity()
        names = self._build_version_resources(f"APP_NAME={upstream.name}", f"APP_ID={upstream.user_model_id}",
                                              env=_identity_env("Ambient Port", "Ambient.Port"))
        self.assertEqual(names, {"player": upstream.name, "title": upstream.name})
        self.assertEqual(list(self.build_root.rglob(".app-identity-*")), [],
                         "a default build in a fresh folder gets no identity stamp")

    def test_a_dollar_sign_or_a_blank_setting_is_refused_by_name(self):
        """Make reads each setting as written: a "$" is not taken for a variable, and a setting
        that is given but holds nothing never means the default build."""
        cases = [
            (("APP_NAME=Example$Fold", "APP_ID=Example.Fold"), "APP_IDENTITY_INVALID_CHARACTER"),
            (("APP_NAME=Example $(SHELL) Fold", "APP_ID=Example.Fold"), "APP_IDENTITY_INVALID_CHARACTER"),
            (("APP_NAME=",), "APP_NAME_INVALID_SHAPE"),
            (("APP_NAME= ",), "APP_NAME_INVALID_SHAPE"),
            (("APP_NAME=Example Fold", "APP_ID= "), "APP_ID_INVALID_SHAPE"),
        ]
        for settings, code_name in cases:
            with self.subTest(settings=settings):
                code, _values, output = self._database(*settings)
                self.assertNotEqual(code, 0)
                self.assertRegex(output, rf"\*\*\* {code_name}: ")

    def test_make_stops_by_name_on_a_pair_it_cannot_use(self):
        cases = [
            ((f"APP_NAME={FORK_NAME}",), "APP_IDENTITY_INCOMPLETE"),
            ((f"APP_ID={FORK_ID}",), "APP_IDENTITY_INCOMPLETE"),
            (("APP_NAME=Bad&Name", f"APP_ID={FORK_ID}"), "APP_IDENTITY_INVALID_CHARACTER"),
            (('APP_NAME=Bad"Name', f"APP_ID={FORK_ID}"), "APP_IDENTITY_INVALID_CHARACTER"),
            ((f"APP_NAME={FORK_NAME}", "APP_ID=Example Fork"), "APP_ID_INVALID_CHARACTER"),
            ((f"APP_NAME={FORK_NAME}", "APP_ID=Example"), "APP_ID_INVALID_SHAPE"),
            ((f"APP_NAME={FORK_NAME}", "APP_ID=A." + "b" * 70), "APP_ID_TOO_LONG"),
            ((f"APP_NAME={FORK_NAME}", "APP_ID=Nakagawa.Recomp"), "APP_ID_IS_UPSTREAM"),
            (("APP_NAME=Nakagawa Recomp", f"APP_ID={FORK_ID}"), "APP_NAME_IS_UPSTREAM"),
            ((f"APP_NAME={FORK_NAME}", f"APP_ID={FORK_ID}", "NK_TARGET=android"), "APP_IDENTITY_UNSUPPORTED_TARGET"),
        ]
        for settings, code_name in cases:
            with self.subTest(settings=settings):
                code, _values, output = self._database(*settings)
                self.assertNotEqual(code, 0)
                self.assertRegex(output, rf"\*\*\* {code_name}: ")

    def test_make_never_builds_the_upstream_when_the_validator_gives_no_answer(self):
        # A scratch BUILD_ROOT is checked with $(PYTHON) first, so this parse, whose interpreter
        # does not exist, runs in a copy of the files it reads instead of in the checkout.
        tree = Path(tempfile.mkdtemp(prefix="app-identity-tree-"))
        self.addCleanup(shutil.rmtree, tree, True)
        shutil.copy2(ROOT / "Makefile", tree / "Makefile")
        shutil.copytree(ROOT / "mk", tree / "mk")
        (tree / "tools").mkdir()
        shutil.copy2(ROOT / "tools" / "build_profile.py", tree / "tools" / "build_profile.py")
        (tree / "src" / "core").mkdir(parents=True)
        shutil.copy2(ROOT / "src" / "core" / "nk_platform.h", tree / "src" / "core" / "nk_platform.h")
        result = subprocess.run(
            [self.make, "--no-print-directory", "-n", "help", f"APP_NAME={FORK_NAME}", f"APP_ID={FORK_ID}",
             "PYTHON=nk-no-such-python-interpreter"],
            cwd=tree, env=_identity_env(None, None), capture_output=True, text=True, encoding="utf-8",
            errors="replace")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("APP_IDENTITY_UNRESOLVED: ", result.stdout + result.stderr)


class CompiledIdentityTests(unittest.TestCase):
    """The identity a C source really compiles, through Make and the shell it uses."""

    def setUp(self):
        self.cc = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
        self.make = shutil.which("mingw32-make") or shutil.which("make")
        if not self.cc:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        if not self.make:
            self.skipTest("GNU Make is required")
        self.folder = Path(tempfile.mkdtemp(prefix="app-identity-"))
        self.addCleanup(shutil.rmtree, self.folder, True)

    def _values(self, flags: str) -> dict[str, str]:
        (self.folder / "harness.c").write_text(HARNESS, encoding="utf-8")
        include = (ROOT / "src" / "rt").as_posix()
        (self.folder / "Makefile").write_text(
            "harness$(EXE): harness.c\n"
            f"\t$(CC) -std=c11 -O0 -Wall -Wextra -Werror -I{include} $(IDENTITY) harness.c -o $@\n",
            encoding="utf-8")
        exe = "harness.exe" if os.name == "nt" else "harness"
        built = subprocess.run(
            [self.make, "--no-print-directory", "-B", exe, f"CC={self.cc}", f"IDENTITY={flags}",
             "EXE=" + (".exe" if os.name == "nt" else "")],
            cwd=self.folder, capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        ran = subprocess.run([str(self.folder / exe)], capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        return dict(line.split("=", 1) for line in ran.stdout.splitlines())

    def _linux_folders(self, flags: str) -> dict[str, str]:
        """The per-user folders nk_platform_posix.c names, built with these identity flags and run
        with an empty HOME and no XDG variable."""
        if not sys.platform.startswith("linux"):
            self.skipTest("the folders checked are the Linux layout's")
        (self.folder / "paths.c").write_text(PATHS_HARNESS, encoding="utf-8")
        core = (ROOT / "src" / "core").as_posix()
        (self.folder / "Makefile").write_text(
            "paths: paths.c\n"
            f"\t$(CC) -std=c11 -D_GNU_SOURCE -O0 -Wall -Wextra -Werror -I{core} $(IDENTITY) paths.c "
            f"{core}/nk_platform_posix.c {core}/nk_data_migrate.c -lpthread -o $@\n",
            encoding="utf-8")
        built = subprocess.run(
            [self.make, "--no-print-directory", "-B", "paths", f"CC={self.cc}", f"IDENTITY={flags}"],
            cwd=self.folder, capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
        home = self.folder / "home"
        home.mkdir(exist_ok=True)
        env = {key: value for key, value in os.environ.items() if not key.startswith("XDG_")}
        env["HOME"] = str(home)
        ran = subprocess.run([str(self.folder / "paths")], env=env, capture_output=True, text=True,
                             encoding="utf-8")
        self.assertEqual(ran.returncode, 0, ran.stderr)
        values = dict(line.split("=", 1) for line in ran.stdout.splitlines())
        return {kind: os.path.relpath(path, home) for kind, path in values.items()}

    def test_a_renamed_build_keeps_its_own_per_user_folders(self):
        """A renamed build's data, settings and saves are under APP_ID, and its cache and logs
        under the desktop ID; a default build's are where they always were."""
        default = self._linux_folders("")
        self.assertEqual(default, {
            "data": ".local/share/Nakagawa/data", "config": ".local/share/Nakagawa/config",
            "saves": ".local/share/Nakagawa/saves", "cache": ".cache/nakagawa-recomp",
            "logs": ".local/state/nakagawa-recomp/logs"})
        flags = build_profile.app_identity_make_flags(build_profile.app_identity(FORK_NAME, FORK_ID))
        renamed = self._linux_folders(flags)
        self.assertEqual(renamed, {
            "data": f".local/share/{FORK['data_folder']}/data",
            "config": f".local/share/{FORK['data_folder']}/config",
            "saves": f".local/share/{FORK['data_folder']}/saves",
            "cache": f".cache/{FORK['desktop_id']}",
            "logs": f".local/state/{FORK['desktop_id']}/logs"})

    def test_a_default_compile_is_the_upstream(self):
        values = self._values("")
        self.assertEqual({field: values[field] for field in FORK}, {field: UPSTREAM[field] for field in FORK})
        self.assertEqual(values["title"], "Nakagawa Recomp")
        self.assertEqual(values["bare"], "Nakagawa Recomp")
        self.assertEqual(values["caption"], "Nakagawa Recomp - Game")
        self.assertEqual(values["upstream"], "Nakagawa Recomp")
        self.assertEqual(values["renamed"], "0")

    def test_a_renamed_compile_carries_the_new_identity_and_still_names_the_upstream(self):
        flags = build_profile.app_identity_make_flags(build_profile.app_identity(FORK_NAME, FORK_ID))
        values = self._values(flags)
        self.assertEqual({field: values[field] for field in FORK}, FORK)
        self.assertEqual(values["title"], FORK_NAME)
        self.assertEqual(values["bare"], FORK_NAME)
        self.assertEqual(values["caption"], "Example Fork 2 - Game")
        self.assertEqual(values["upstream"], "Nakagawa Recomp")
        self.assertEqual(values["renamed"], "1")

    def test_the_runtime_header_takes_the_identity_block_alone(self):
        """recomp.h brings NK_APP_NAME and none of nk_platform.h's declarations or inline functions,
        so a unit that includes nk_platform.h itself (gui.c) keeps them where its own include puts
        them and a default build is the same object code as before (#3395). Either order of the two
        headers still compiles."""
        sources = {
            "alone.c": '#include "recomp.h"\n#ifdef NK_PLATFORM_H\n'
                       '#error "RECOMP_H_BRINGS_NK_PLATFORM: recomp.h included all of nk_platform.h"\n'
                       "#endif\nstatic const char title[] = SR_APP_TITLE;\n"
                       "int main(void) { return title[0] ? 0 : 1; }\n",
            "runtime_first.c": '#include "recomp.h"\n#include "nk_platform.h"\n'
                               "int main(void) { return nk_platform_path_separator() ? 0 : 1; }\n",
            "platform_first.c": '#include "nk_platform.h"\n#include "recomp.h"\n'
                                "int main(void) { return nk_platform_path_separator() && SR_APP_TITLE[0] ? 0 : 1; }\n",
        }
        for name, text in sources.items():
            (self.folder / name).write_text(text, encoding="utf-8")
            result = subprocess.run(
                [self.cc, "-std=c11", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'src' / 'rt'}",
                 f"-I{ROOT / 'src' / 'core'}", "-fsyntax-only", str(self.folder / name)],
                capture_output=True, text=True, encoding="utf-8", errors="replace")
            self.assertEqual(result.returncode, 0, f"{name}: {result.stderr}")

    def test_one_identity_macro_alone_does_not_compile(self):
        (self.folder / "harness.c").write_text(HARNESS, encoding="utf-8")
        result = subprocess.run(
            [self.cc, "-std=c11", f"-I{ROOT / 'src' / 'rt'}", '-DNK_APP_NAME="Half"', "-fsyntax-only",
             str(self.folder / "harness.c")], capture_output=True, text=True, encoding="utf-8", errors="replace")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("APP_IDENTITY_INCOMPLETE", result.stderr)


if __name__ == "__main__":
    unittest.main()
