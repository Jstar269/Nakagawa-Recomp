# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The per-user Windows installer: its script, pinned compiler and build tool (#2208, #324).

Everything here runs without Inno Setup except ``RealCompilerTests``, which skips (reported SKIP, never a
pass) when the pinned compiler is not installed.
"""

from __future__ import annotations

import contextlib
import copy
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import types
import unittest
import unittest.mock
from typing import Any, Callable, Iterator

TOOLS = Path(__file__).resolve().parent
ROOT = TOOLS.parent
sys.path.insert(0, str(TOOLS))

import build_installer  # noqa: E402
import stage_install  # noqa: E402
import verify_installer  # noqa: E402

SCRIPT = ROOT / "assets" / "installer" / "nakagawa.iss"
FAKE_BYTES = b"installer test bytes"


def _directive(text: str, name: str) -> str | None:
    match = re.search(rf"^{name}=(.*)$", text, re.MULTILINE)
    return match.group(1).strip() if match else None


def _code(text: str) -> str:
    """The script without its ``;`` comment lines, which name the very things the rules forbid."""
    return "\n".join(line for line in text.splitlines() if not line.lstrip().startswith(";"))


_PROBE_BLOCK = re.compile(r"^#ifdef TestProbe\n(.*?)(?:^#else\n(.*?))?^#endif\n?",
                          re.MULTILINE | re.DOTALL)


def _release(text: str) -> str:
    """Keep only the release side of each test seam."""
    return _PROBE_BLOCK.sub(lambda match: match[2] or "", text)


def _section(text: str, name: str) -> str:
    match = re.search(rf"^\[{name}\]\n(.*?)(?=^\[|\Z)", text, re.MULTILINE | re.DOTALL)
    return match.group(1) if match else ""


def _program_starts(script: str) -> list[str]:
    """The calls that start a program: Exec, ShellExec and every longer name Inno Setup has for them."""
    return re.findall(r"(?i)\b(?:Shell)?Exec\w*\s*\(", script)


def _files_lines(text: str) -> list[str]:
    return [line for line in _code(_section(text, "Files")).splitlines() if line.strip()]


class InstallerScriptTests(unittest.TestCase):
    """Rules the script keeps; each is a promise in the design (docs and issue #2208)."""

    @classmethod
    def setUpClass(cls):
        cls.text = SCRIPT.read_text(encoding="utf-8")

    def test_it_installs_per_user_and_never_asks_for_administrator(self):
        self.assertEqual(_directive(self.text, "PrivilegesRequired"), "lowest")
        # Present and empty: the dialog never offers an all-users install.
        self.assertEqual(_directive(self.text, "PrivilegesRequiredOverridesAllowed"), "")
        self.assertEqual(_directive(self.text, "DefaultDirName"), r"{autopf}\{#AppName}")
        self.assertIn("x64compatible", _directive(self.text, "ArchitecturesAllowed") or "")

    def test_it_writes_nothing_all_users_and_no_registry_values_of_its_own(self):
        lowered = _code(self.text).lower()
        for forbidden in ("hklm", "{commonpf", "{commonappdata}", "{commondesktop", "{commonprograms",
                          "{sys}", "{win}", "{cf", "[registry]", "[ini]", "[services]", "{pf}", "{pf32}", "{pf64}"):
            self.assertNotIn(forbidden, lowered, forbidden)
        self.assertEqual(_directive(self.text, "ChangesEnvironment"), "no")
        self.assertEqual(_directive(self.text, "ChangesAssociations"), "no")

    def test_it_uses_no_network(self):
        self.assertEqual(verify_installer.egress_findings(_code(self.text)), [])
        self.assertEqual(verify_installer.egress_findings("x := DownloadTemporaryFile('https://a', 'b', '', nil);"),
                         ["INSTALLER_NETWORK_CALL: downloadtemporaryfile",
                          "INSTALLER_NETWORK_CALL: https:// in [Code]"])
        for snippet in (
            "Shell.Run('powershell -c iwr https://example.com');",
            "Shell.Exec('curl.exe https://example.com');",
            "Exec('curl.exe', '', '', SW_HIDE, ewWaitUntilTerminated, Code);",
            "ShellExec('', 'https://example.com', '', '', SW_SHOWNORMAL, ewNoWait, Code);",
        ):
            with self.subTest(snippet=snippet):
                self.assertTrue(verify_installer.egress_findings(snippet))

    def test_the_egress_check_sees_download_pages_urls_and_download_tools(self):
        """Inno 6.1+ downloads through a download page; Exec or ShellExec can start a downloader."""
        page = ("[Code]\nvar P: TDownloadWizardPage;\nbegin\n  P := CreateDownloadPage('a', 'b', nil);\n"
                "  P.Add(ExpandConstant('{#Mirror}'), 'f.zip', '');\n  P.Download;\nend;\n")
        self.assertIn("INSTALLER_NETWORK_CALL: downloadpage", verify_installer.egress_findings(page))
        exec_curl = "[Code]\nbegin\n  Exec('curl.exe', '-o f x', '', SW_HIDE, ewWaitUntilTerminated, R);\nend;\n"
        self.assertIn("INSTALLER_NETWORK_CALL: exec(curl)", verify_installer.egress_findings(exec_curl))
        shell_url = "[Code]\nbegin\n  ShellExec('', 'https://example.invalid/x', '', '', SW_SHOW, ewNoWait, R);\nend;\n"
        self.assertIn("INSTALLER_NETWORK_CALL: https:// in [Code]", verify_installer.egress_findings(shell_url))
        # A URL a [Setup] directive only shows is not network use.
        shown = "[Setup]\nAppPublisherURL=https://example.invalid\n[Code]\nbegin\nend;\n"
        self.assertEqual(verify_installer.egress_findings(shown), [])

    def test_the_egress_check_sees_every_function_that_starts_a_program(self):
        """#5395: ExecAsOriginalUser( was no finding, whatever program it started.

        The names are those of Inno Setup's own help (verify_installer.PROGRAM_START_FUNCTIONS)."""
        names = ("Exec", "ExecAsOriginalUser", "ExecWithNativeSysDir", "ExecAndLogOutput",
                 "ExecAndLogOutputWithNativeSysDir", "ExecAndCaptureOutput", "ExecAndCaptureOutputWithNativeSysDir",
                 "ShellExec", "ShellExecAsOriginalUser", "ExecAndGetFirstLine",
                 "RegisterServer", "UnregisterServer")  # these two start regsvr32.exe
        self.assertEqual(sorted(verify_installer.PROGRAM_START_FUNCTIONS), sorted(names))
        for name in names:
            with self.subTest(name=name):
                found = f"INSTALLER_NETWORK_CALL: exec_call({name.lower()}()"
                start = f"[Code]\nbegin\n  {name}('unknown.exe', '', '', SW_HIDE, ewNoWait, R);\nend;\n"
                self.assertEqual(verify_installer.egress_findings(start), [found])
                # Pascal reads a name in any case, and a space or a line break before the bracket.
                self.assertEqual(len(verify_installer.egress_findings(f"[Code]\n{name.upper()}\n  ('a.exe');\n")), 1)
                self.assertEqual(verify_installer.egress_findings(_code(self.text) + start), [found])
                # A download tool among the arguments is named with the function that starts it.
                tool = f"[Code]\nbegin\n  {name}('wget.exe', '', '', SW_HIDE, ewNoWait, R);\nend;\n"
                self.assertIn(f"INSTALLER_NETWORK_CALL: {name.lower()}(wget)", verify_installer.egress_findings(tool))

    def test_the_egress_check_leaves_names_that_only_look_alike(self):
        for snippet in ("NotExec('a.exe');", "MyShellExec('a.exe');", "ExecuteStep(1);", "ExecutableName('a');",
                        "ExecAsOriginalUserAllowed(1);", "ExecAndLogOutputs(1);", "Last_Exec(1);", "ShellExecute2(1);",
                        "RegisterServerName('a');", "PreregisterServer(1);",
                        "Exec := 1;", "Log('ExecAsOriginalUser is not used');", "ExpandConstant('{app}');"):
            with self.subTest(snippet=snippet):
                self.assertEqual(verify_installer.egress_findings(f"[Code]\nbegin\n  {snippet}\nend;\n"), [])

    def test_the_program_start_list_is_of_the_pinned_inno_setup(self):
        self.assertEqual(verify_installer.PROGRAM_START_VERSION, _lock()["version"],
                         "read the new version's ISHelp/isxfunc.xml and ispp.xml for functions that start a program, "
                         "and look for CreateProcess in its Projects/Src, "
                         "then update PROGRAM_START_FUNCTIONS and PROGRAM_START_VERSION")

    def test_the_app_id_is_the_one_the_verifier_and_upgrades_rely_on(self):
        # The script takes the AppId from the build's identity (#3395); a default build's is the
        # one every released installer has used, which upgrades in place depend on.
        self.assertEqual(_directive(self.text, "AppId"), "{{{#AppIdGuid}}")
        self.assertEqual(build_installer.identity_defines()["AppIdGuid"], verify_installer.APP_ID)
        self.assertEqual(verify_installer.APP_ID, "A37F65B8-FB5B-41BB-AC7B-3700FE43CB02")

    def test_both_shortcuts_carry_the_players_taskbar_identity(self):
        self.assertNotIn("#define AppUserModelID", self.text)
        self.assertEqual(build_installer.identity_defines()["AppUserModelID"], stage_install.APP_USER_MODEL_ID)
        self.assertEqual(stage_install.APP_USER_MODEL_ID, "Nakagawa.Recomp")
        icons = [line for line in _section(self.text, "Icons").splitlines() if line.startswith("Name:")]
        self.assertEqual(len(icons), 2)
        for line in icons:
            self.assertIn('AppUserModelID: "{#AppUserModelID}"', line)
        self.assertIn("{userprograms}", icons[0])
        self.assertIn("{userdesktop}", icons[1])
        self.assertIn("Tasks: desktopicon", icons[1])
        self.assertIn("Flags: unchecked", _section(self.text, "Tasks"))

    def test_setup_never_launches_the_player(self):
        script = _code(self.text)
        self.assertIsNone(re.search(r"(?im)^\s*\[run\]", script), "Setup must have no [Run] section")
        self.assertIsNone(re.search(r"(?i)\bpostinstall\b", script), "Setup must have no postinstall flag")
        self.assertEqual(_program_starts(script), [], "Setup must start no program from [Code]")

    def test_every_exec_function_of_inno_setup_counts_as_a_program_start(self):
        # #5395: ExecAsOriginalUser( is not Exec(, so a pattern for the short name alone misses it.
        for name in ("Exec", "ExecAsOriginalUser", "ExecAndLogOutput", "ExecAndCaptureOutput", "ShellExec",
                     "ShellExecAsOriginalUser"):
            with self.subTest(name=name):
                launch = f"  if CurStep = ssDone then\n    {name}(ExpandConstant('{{app}}\\bin\\{{#AppExe}}'), '');\n"
                self.assertEqual(_program_starts(_code(self.text) + launch), [f"{name}("])
        self.assertEqual(_program_starts("ExpandConstant('{app}'); Executable := ''; NotExec('');"), [])

    def test_the_files_are_the_package_and_get_deterministic_times(self):
        files = _files_lines(self.text)
        self.assertEqual(len(files), 2)
        self.assertTrue(files[0].startswith('Source: "{#PackageDir}\\*"'))
        # Everything but the list, then the list: an interrupted upgrade keeps the previous install's (#5578).
        self.assertIn(f'Excludes: "\\{build_installer.SUMS_NAME}"', files[0])
        self.assertTrue(files[1].startswith(f'Source: "{{#PackageDir}}\\{build_installer.SUMS_NAME}"'))
        for line in files:
            self.assertIn("touch", line.split("Flags:")[1])
        self.assertEqual(_directive(self.text, "TouchDate"), "{#TouchDate}")
        self.assertEqual(_directive(self.text, "TouchTime"), "{#TouchTime}")
        self.assertEqual(_directive(self.text, "TimeStampsInUTC"), "yes")

    def test_a_running_player_is_closed_by_the_restart_manager_not_a_fixed_mutex(self):
        # The player names its single-instance mutex from a hash of its data root, so no fixed AppMutex exists.
        self.assertEqual(_directive(self.text, "CloseApplications"), "yes")
        self.assertIsNone(_directive(self.text, "AppMutex"))

    def test_the_developer_install_tools_folder_is_refused(self):
        self.assertIn(stage_install.MARKER, self.text)
        self.assertIn("function PrepareToInstall", self.text)

    def test_another_copys_shortcut_is_refused_not_taken_over(self):
        # tools/stage_install.py writes the same shortcut name and taskbar identity, so installing or removing
        # either copy would replace or remove the other's shortcut.
        prepare = self.text[self.text.index("function PrepareToInstall"):self.text.index("{ Deletes Dir")]
        self.assertIn("{userprograms}\\{#ShortcutName}.lnk", prepare)
        self.assertIn("{userdesktop}\\{#ShortcutName}.lnk", prepare)
        self.assertIn("WizardIsTaskSelected('desktopicon')", prepare)  # the desktop one only when it will be written
        other = self.text[self.text.index("function OtherCopyShortcutTarget"):self.text.index("function PrepareToInstall")]
        self.assertIn("(not SamePath(Target, Ours)) and FileExists(Target)", other)
        self.assertIn("FileExists(Target)", other)  # a stale shortcut (its target is gone) is replaced
        self.assertIn("Ours := ExpandConstant('{app}') + '\\bin\\{#AppExe}'", other)
        self.assertIn("Uninstall or delete that copy", prepare)

    def test_paths_compare_in_long_form(self):
        # A hosted runner's TEMP has the short part RUNNER~1: /DIR= keeps that form, while the shell reads an
        # installed shortcut's target back in long form. A text compare took the install's own shortcut for another
        # copy's and refused the upgrade (Setup exit 7).
        same = self.text[self.text.index("function SamePath"):self.text.index("{ The target of an existing shortcut")]
        self.assertIn("CompareText(LongPathName(RemoveBackslashUnlessRoot(ExpandFileName(A))),", same)
        self.assertIn("LongPathName(RemoveBackslashUnlessRoot(ExpandFileName(B)))) = 0", same)
        self.assertIn("external 'GetLongPathNameW@kernel32.dll stdcall'", self.text)
        self.assertEqual(re.findall(r"external\s+'([^']*)'", self.text),
                         ["GetLongPathNameW@kernel32.dll stdcall",
                          "CredDeleteW@advapi32.dll stdcall"])
        located = self.text[self.text.index("function IsSetupInstallIn"):self.text.index("procedure CurStepChanged")]
        self.assertIn("Result := SamePath(Location, Dir);", located)

    def test_the_only_com_object_is_the_local_scripting_shell(self):
        self.assertEqual(re.findall(r"CreateOleObject\(([^)]*)\)", self.text), ["'WScript.Shell'"])
        self.assertEqual(verify_installer.egress_findings("x := CreateOleObject('WScript.Shell');"), [])
        self.assertEqual(verify_installer.egress_findings("x := CreateOleObject('MSXML2.XMLHTTP');"),
                         ["INSTALLER_NETWORK_CALL: createoleobject('msxml2.xmlhttp')"])


class UninstallRuleTests(unittest.TestCase):
    """The uninstall keeps user data unless the person ticks one box; a silent uninstall never deletes it."""

    @classmethod
    def setUpClass(cls):
        cls.text = SCRIPT.read_text(encoding="utf-8")

    def test_there_is_no_silent_delete_flag(self):
        code = _code(self.text)
        self.assertNotIn("/DELETEUSERDATA", code.upper())  # the variable DeleteUserData is the box, not a flag
        self.assertNotIn("GetCmdTail", code)
        self.assertNotIn("CmdLineParamExists", code)

    def test_the_data_folders_are_the_five_the_player_resolves_and_the_docs_list(self):
        names = dict(re.findall(r"^\s+(\d): Result := '(\w+)';", self.text, re.MULTILINE))
        self.assertEqual([names[str(index)] for index in range(5)], ["config", "data", "cache", "logs", "saves"])
        self.assertIn("USER_DATA_FOLDER_COUNT = 5", self.text)
        # The folders the player itself resolves under %LOCALAPPDATA%\\Nakagawa on Windows: a layout change
        # there (the data-folder work, #324) must change this script with it.
        platform = (ROOT / "src" / "core" / "nk_platform_win32.c").read_text(encoding="utf-8")
        resolve = platform[platform.index("static bool resolve_windows_path"):]
        resolve = resolve[:resolve.index("\n}\n")]
        resolved = re.findall(r'case NK_PATH_\w+:\s+subdir = "(\w+)";', resolve)
        self.assertEqual(sorted(names.values()), sorted(set(resolved)))
        self.assertIn('"%s\\\\" NK_APP_DATA_FOLDER "\\\\%s"', resolve)
        self.assertEqual(build_installer.identity_defines()["DataFolder"], "Nakagawa")
        # The docs data-folder table lists the same five; a format change that the
        # pattern no longer matches fails here as an empty list.
        setup_doc = (ROOT / "docs" / "SETUP.md").read_text(encoding="utf-8")
        rows = re.findall(r"^\| `(\w+)/` \|", setup_doc, re.MULTILINE)
        self.assertEqual(sorted(names.values()), sorted(rows))

    def test_the_delete_is_reached_only_from_the_unchecked_box_and_never_when_silent(self):
        release = _release(self.text)
        self.assertEqual(len(re.findall(r"\bFinishUninstall\b", release)), 2)
        self.assertEqual(len(re.findall(r"\bRemoveUserDataIn\b", release)), 2)
        self.assertIn("Box.Checked := False;", self.text)
        call = re.search(r"CurUninstallStepChanged.*?end;\s*\Z", release, re.DOTALL)
        assert call is not None
        self.assertIn("FinishUninstall(CurUninstallStep, DeleteUserData, UninstallSilent, UserDataRoot);",
                      call.group(0))
        self.assertIn("(Step = usPostUninstall) and Confirmed and (not Silent)", release)
        init = self.text[self.text.index("function InitializeUninstall"):]
        # Silent returns before any form is built, with the flag still False.
        self.assertLess(init.index("if UninstallSilent then"), init.index("CreateCustomForm"))
        self.assertLess(init.index("DeleteUserData := False;"), init.index("if UninstallSilent then"))

    def test_credential_identity_follows_the_build(self):
        for env, compact in (
            ({}, "NakagawaRecomp"),
            ({"NK_APP_NAME": "Probe Player", "NK_APP_ID": "Probe.Player"}, "ProbePlayer"),
        ):
            with self.subTest(compact=compact), unittest.mock.patch.dict(os.environ, env, clear=True):
                self.assertEqual(build_installer.identity_defines().get("AppCompactId"), compact)
        self.assertIn("'{#AppCompactId}/RetroAchievements'", self.text)

    def test_credential_delete_failure_is_visible(self):
        credential = self.text[self.text.index("procedure RemoveAchievementsCredential"):
                               self.text.index("{ True while the player")]
        self.assertRegex(credential, r"if ErrorCode <> NK_CRED_ERROR_NOT_FOUND then\s+begin")
        self.assertIn("MsgBox(Message, mbError, MB_OK)", credential)

    def test_opted_in_uninstall_deletes_the_generic_achievements_credential(self):
        release = _release(self.text)
        step = release[release.index("function FinishUninstall"):release.index("procedure CurUninstallStepChanged")]
        self.assertIn("(Step = usPostUninstall) and Confirmed and (not Silent)", step)
        self.assertRegex(step, r"begin\s+Result := RemoveUserDataIn\(Root\);\s+RemoveAchievementsCredential;\s+end;")
        credential = release[release.index("function DeleteCredential"):release.index("{ True while the player")]
        self.assertIn("DeleteCredential('{#AppCompactId}/RetroAchievements', NK_CRED_TYPE_GENERIC, 0)", credential)
        self.assertIn("if CredDelete(Target, CredentialType, Flags) then", credential)
        self.assertIn("Result := DLLGetLastError;", credential)
        self.assertIn("ErrorCode <> NK_CRED_ERROR_NOT_FOUND", credential)
        self.assertIn("NK_CRED_TYPE_GENERIC = 1", release)
        self.assertIn("NK_CRED_ERROR_NOT_FOUND = 1168", release)

    def test_the_incomplete_delete_message_is_logged_and_shown_once_after_confirmation(self):
        release = _release(self.text)
        finish = release[release.index("function FinishUninstall"):
                         release.index("procedure CurUninstallStepChanged")]
        self.assertRegex(
            finish,
            r"(?s)Result := '';\s+if \(Step = usPostUninstall\) and Confirmed and \(not Silent\) then\s+"
            r"begin\s+Result := RemoveUserDataIn\(Root\);",
        )
        callback = release[release.index("procedure CurUninstallStepChanged"):]
        self.assertRegex(
            callback,
            r"(?s)Message := FinishUninstall\(CurUninstallStep, DeleteUserData, UninstallSilent, "
            r"UserDataRoot\);\s+if Message <> '' then\s+begin\s+"
            r"Log\(Message\);\s+MsgBox\(Message, mbInformation, MB_OK\);",
        )
        self.assertEqual(callback.count("MsgBox("), 1)
        self.assertEqual(callback.count("Log(Message)"), 1)

    def test_the_delete_follows_no_link_and_names_only_the_per_user_root(self):
        body = self.text[self.text.index("function DeleteTreeNoLinks"):self.text.index("{ True while the player")]
        # Every entry is classified before it is entered or deleted; a link is removed as a link.
        self.assertIn("(Found.Attributes and FILE_ATTRIBUTE_REPARSE_POINT) <> 0", body)
        self.assertLess(body.index("if IsLink then"), body.index("else if IsDir then"))
        self.assertIn("RemoveDir(Path)", body)
        self.assertIn("IsReparsePoint(Root)", body)
        self.assertIn("IsReparsePoint(Folder)", body)
        # DelTree (which could follow a link) is used only on one named file, never on a folder.
        self.assertEqual(re.findall(r"DelTree\(([^)]*)\)", self.text), ["Path, False, True, False"])
        self.assertIn("ExpandConstant('{localappdata}') + '\\{#DataFolder}'", self.text)
        # A second, defaulting-to-No confirmation precedes it.
        self.assertIn("MB_YESNO or MB_DEFBUTTON2", self.text)

    def test_a_path_that_cannot_be_examined_counts_as_a_link(self):
        body = self.text[self.text.index("function IsReparsePoint"):self.text.index("{ Two things this installer must not do")]
        body = body[:body.index("\nend;")]
        # The result starts True and only a successful look at the entry can make it False.
        self.assertLess(body.index("Result := True;"), body.index("if FindFirst(Path, Found) then"))
        self.assertNotIn("Result := False", body)
        self.assertIn("Result := (Found.Attributes and FILE_ATTRIBUTE_REPARSE_POINT) <> 0;", body)

    def test_the_uninstall_page_shows_the_heading_for_this_install(self):
        # RealProbeTests runs UninstallHeading itself; this pins what the page hands it.
        init = self.text[self.text.index("function InitializeUninstall"):]
        self.assertIn("Heading.Caption := UninstallHeading(ExpandConstant('{app}'), UserDataRoot);", init)
        # Without this a folder named R&D is shown as RD, with the D underlined.
        self.assertIn("Heading.ShowAccelChar := False;", init)

    def test_an_uninstall_while_the_player_runs_changes_nothing(self):
        # Inno's uninstaller does not close programs (measured: a silent uninstall left the locked player behind
        # after removing the shortcut and the uninstall entry), so the script stops it first.
        init = self.text[self.text.index("function InitializeUninstall"):]
        self.assertLess(init.index("while PlayerIsRunning do"), init.index("if UninstallSilent then\n    Exit;"))
        loop = init[init.index("while PlayerIsRunning do"):init.index("if UninstallSilent then\n    Exit;")]
        self.assertIn("Result := False;", loop)
        self.assertIn("MB_RETRYCANCEL", loop)
        probe = self.text[self.text.index("function PlayerIsRunning"):self.text.index("{ The uninstall page")]
        self.assertIn("not SaveStringToFile(Exe, '', True)", probe)  # open for write, nothing written


class TestProbeHookTests(unittest.TestCase):
    """The compile-time hook RealProbeTests uses is test-only: a release build never has it."""

    @classmethod
    def setUpClass(cls):
        cls.text = SCRIPT.read_text(encoding="utf-8")

    def test_the_probe_entry_is_at_the_end_and_the_only_initialize_setup(self):
        blocks = [match for match in _PROBE_BLOCK.finditer(self.text) if "InitializeSetup" in match[1]]
        self.assertEqual(len(blocks), 1)
        self.assertTrue(self.text.rstrip().endswith(blocks[0][0].rstrip()))
        self.assertIn("function InitializeSetup", blocks[0][1])
        release = _release(self.text)
        self.assertNotIn("InitializeSetup", release)
        self.assertNotIn("ProbeCredential", release)
        # Unknown or missing /PROBE= does nothing and Setup still exits before its wizard.
        self.assertLess(blocks[0][1].index("Result := False;"), blocks[0][1].index("Probe := "))

    def test_a_release_build_never_defines_it(self):
        command = build_installer.compiler_command(Path("ISCC.exe"), Path("p"), "0.0.2", Path("o"), 1793900000)
        self.assertFalse(any("TestProbe" in part for part in command))
        self.assertNotIn("TestProbe", (TOOLS / "build_installer.py").read_text(encoding="utf-8"))
        self.assertNotIn("TestProbe", (TOOLS / "verify_installer.py").read_text(encoding="utf-8"))


class UpgradeRuleTests(unittest.TestCase):
    """An upgrade in place deletes only files the previous install's own manifest lists and the new one drops."""

    text: str
    release: str

    @classmethod
    def setUpClass(cls):
        cls.text = SCRIPT.read_text(encoding="utf-8")
        cls.release = _release(cls.text)

    def _body(self, start: str, end: str) -> str:
        return self.release[self.release.index(start):self.release.index(end)]

    def test_there_is_no_blanket_delete_section(self):
        lowered = _code(self.text).lower()
        self.assertNotIn("[installdelete]", lowered)
        self.assertNotIn("[uninstalldelete]", lowered)

    def test_the_previous_manifest_is_read_before_the_copy_only_for_setups_own_install_here(self):
        step = self._body("procedure CurStepChanged", "{ Deletes Dir")
        self.assertLess(step.index("if CurStep = ssInstall then"), step.index("(CurStep = ssPostInstall)"))
        self.assertLess(step.index("HavePreviousManifest := False;"), step.index("IsSetupInstallIn("))
        self.assertLess(step.index("IsSetupInstallIn("), step.index("ReadManifest("))
        self.assertIn("(CurStep = ssPostInstall) and HavePreviousManifest", step)
        owner = self._body("function IsSetupInstallIn", "procedure CurStepChanged")
        self.assertIn("unins000.dat", owner)
        self.assertIn("RegQueryStringValue(HKCU, UNINSTALL_KEY, 'InstallLocation', Location)", owner)
        # The script's key is the verifier's, with the build's AppId where the compiler puts it.
        self.assertIn("UNINSTALL_KEY = '" + verify_installer.UNINSTALL_KEY.replace(
            verify_installer.APP_ID, "{#AppIdGuid}") + "';", self.release)
        self.assertIn("{" + verify_installer.APP_ID + "}_is1", verify_installer.UNINSTALL_KEY)
        self.assertIn(f"MANIFEST_NAME = '{build_installer.SUMS_NAME}';", self.release)

    def test_a_file_is_deleted_only_when_dropped_unchanged_and_not_behind_a_link(self):
        remove = self._body("procedure RemoveDroppedFiles", "{ True only when the uninstall entry")
        self.assertIn("if not ReadManifest(Dir + '\\' + MANIFEST_NAME, NewPaths, NewDigests) then\n    Exit;", remove)
        self.assertIn("if not Carried.Find(Lowercase(OldPaths[Index]), Found) then", remove)
        delete = remove.index("DeleteFile(Path)")
        for guard in ("FileExists(Path)", "(not LinkOnPath(Dir, Relative))", "FileHasDigest(Path, OldDigests[Index])"):
            with self.subTest(guard):
                self.assertLess(remove.index(guard), delete)
        self.assertEqual(remove.count("DeleteFile("), 1)
        # Only emptied folders go, never the install folder itself.
        self.assertIn("while (Length(Folder) > Length(Dir)) and RemoveDir(Folder) do", remove)

    def test_a_manifest_that_is_not_a_plain_relative_list_is_not_used(self):
        part = self._body("function IsSafeManifestPart", "{ A manifest path that stays inside")
        # A trailing dot or space is an alias Windows strips; '~' may be an 8.3 short name.
        self.assertIn("if (Part[Length(Part)] = '.') or (Part[Length(Part)] = ' ') then\n    Exit;", part)
        self.assertIn("(Ord(Part[Index]) < 32) or (Ord(Part[Index]) = 127) or (Pos(Part[Index], '~*?:<>\"|\\/') > 0)",
                      part)
        self.assertIn("if Part = '' then\n    Exit;", part)
        names = self._body("function IsSafeManifestName", "{ The paths and SHA-256 values")
        self.assertIn("Lowered := Lowercase(Name);", names)
        for refused in ("(Pos('unins', Lowered) = 1)", "(Lowered = 'sha256sums.txt')", "(Lowered = 'bin/portable.txt')",
                        "(Lowered = 'bin/data')", "(Pos('bin/data/', Lowered) = 1)", "if not IsSafeManifestPart(Part) then"):
            with self.subTest(refused):
                self.assertIn(refused, names)
        self.assertEqual(verify_installer.INNO_OWN_PREFIX, "unins")
        self.assertEqual(build_installer.SUMS_NAME.lower(), "sha256sums.txt")
        read = self._body("function ReadManifest", "{ True when Dir, or any folder")
        self.assertIn("if IsReparsePoint(FileName) then\n    Exit;", read)
        # One bad line empties both lists and returns False.
        bad = read[read.index("if (Copy(Line, 65, 2) <> '  ')"):]
        self.assertLess(bad.index("SetArrayLength(Paths, 0);"), bad.index("Exit;"))

    def test_every_folder_on_the_path_is_checked_for_a_link(self):
        body = self._body("function LinkOnPath", "function FileHasDigest")
        self.assertIn("Result := IsReparsePoint(Dir);", body)
        self.assertIn("Result := IsReparsePoint(Current);", body)


class SetupLogReasonTests(unittest.TestCase):
    """A failed Setup run names its reason from the /LOG= file, so a hosted failure says why (exit 7 alone does not)."""

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="nk-installer-log-")
        self.addCleanup(temp.cleanup)
        self.log = Path(temp.name) / "setup.log"

    def test_the_prepare_to_install_message_is_named(self):
        self.log.write_text("﻿2026-11-08 09:00:00.000   Setup version: Inno Setup version 7.1.1\n"
                            "2026-11-08 09:00:01.000   PrepareToInstall failed: A shortcut named X already starts "
                            "another copy\n2026-11-08 09:00:01.100   Need to restart Windows? No\n", encoding="utf-8")
        reason = verify_installer.setup_log_reason(self.log)
        self.assertIn("PrepareToInstall failed: A shortcut named X already starts another copy", reason)
        self.assertNotIn("Need to restart", reason)

    def test_without_that_message_the_last_lines_are_shown(self):
        self.log.write_text("".join(f"line {index}\n" for index in range(30)), encoding="utf-8")
        reason = verify_installer.setup_log_reason(self.log)
        self.assertIn("line 29", reason)
        self.assertIn("line 18", reason)
        self.assertNotIn("line 17", reason)

    def test_no_log_is_no_reason(self):
        self.assertEqual(verify_installer.setup_log_reason(self.log), "")


class VerifierUpgradeTests(unittest.TestCase):
    """The upgrade leg's older package and its expectation, without Inno Setup."""

    root: Path
    package: Path
    older: Path

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.package = self.root / "package"
        (self.package / "bin").mkdir(parents=True)
        (self.package / "bin" / "nakagawa_player.exe").write_bytes(b"player")
        (self.package / "LICENSE").write_bytes(b"l")
        (self.package / "NOTICE.md").write_bytes(b"n")
        (self.package / "CREDITS.md").write_bytes(b"c")
        stage_install.write_sha256sums(self.package)
        self.older = self.root / "older"
        verify_installer.make_older_package(self.package, self.older)

    def _upgraded(self) -> Path:
        """A folder as a correct upgrade leaves it: the new package, the person's files and their changed file."""
        dest = self.root / "upgraded"
        shutil.copytree(self.package, dest)
        (dest / "unins000.exe").write_bytes(b"u")
        verify_installer.add_person_files(dest)
        (dest / verify_installer.UPGRADE_EDITED).write_text("changed by the person\n", encoding="utf-8")
        return dest

    def test_the_older_package_is_the_new_one_plus_the_dropped_files_under_its_own_manifest(self):
        sums = build_installer.read_sums(self.older)
        self.assertEqual(build_installer.compare_with_sums(self.older, sums), [])
        new = build_installer.read_sums(self.package)
        self.assertEqual(sorted(set(sums) - set(new)),
                         sorted({*verify_installer.UPGRADE_DROPPED, verify_installer.UPGRADE_EDITED}))
        self.assertEqual({name: sums[name] for name in new}, new)
        self.assertEqual(build_installer.read_sums(self.package), new)  # the package itself is untouched

    def test_a_correct_upgrade_has_no_problem(self):
        self.assertEqual(verify_installer.upgrade_problems(self.package, self._upgraded()), [])

    def test_a_dropped_file_left_behind_is_a_problem(self):
        dest = self._upgraded()
        for name in verify_installer.UPGRADE_DROPPED:
            (dest / name).parent.mkdir(parents=True, exist_ok=True)
            (dest / name).write_text("stale", encoding="utf-8")
        self.assertEqual(verify_installer.upgrade_problems(self.package, dest),
                         [f"UNLISTED: {name}" for name in sorted(verify_installer.UPGRADE_DROPPED)]
                         + [f"LEFT_FOLDER: {verify_installer.UPGRADE_DROPPED_FOLDER}"])

    def test_an_emptied_folder_left_behind_is_a_problem(self):
        dest = self._upgraded()
        (dest / verify_installer.UPGRADE_DROPPED_FOLDER / "nested").mkdir(parents=True)
        self.assertEqual(verify_installer.upgrade_problems(self.package, dest),
                         [f"LEFT_FOLDER: {verify_installer.UPGRADE_DROPPED_FOLDER}"])

    def test_a_removed_person_file_or_changed_file_is_a_problem(self):
        dest = self._upgraded()
        (dest / "notes.txt").unlink()
        (dest / verify_installer.UPGRADE_EDITED).unlink()
        self.assertEqual(verify_installer.upgrade_problems(self.package, dest),
                         ["REMOVED_KEPT_FILE: bin/installer-verify-edited.txt", "REMOVED_KEPT_FILE: notes.txt"])

    def test_a_missing_or_stale_new_file_is_a_problem(self):
        dest = self._upgraded()
        (dest / "LICENSE").unlink()
        (dest / "bin" / "nakagawa_player.exe").write_bytes(b"older player")
        self.assertEqual(verify_installer.upgrade_problems(self.package, dest),
                         ["MISSING: LICENSE", "CHANGED: bin/nakagawa_player.exe"])


def _lock() -> dict[str, Any]:
    lock: dict[str, Any] = build_installer.load_lock()
    return lock


class LockTests(unittest.TestCase):
    def test_the_checked_in_lock_is_valid_and_names_the_version_it_documents(self):
        lock = _lock()
        self.assertEqual(lock["version"], "7.1.1")
        self.assertEqual(lock["license"]["name"], "Inno Setup License")
        self.assertIn("ISCC.exe", lock["files"])

    def _written(self, mutate) -> Path:
        lock = copy.deepcopy(_lock())
        mutate(lock)
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        path = Path(temp.name) / "lock.json"
        path.write_text(json.dumps(lock), encoding="utf-8")
        return path

    def test_a_lock_that_is_not_pinned_by_hash_is_refused(self):
        cases = {
            "schema": lambda lock: lock.update(schema_version=2),
            "version": lambda lock: lock.update(version="six"),
            "url host": lambda lock: lock["installer"].update(
                url="https://example.com/jrsoftware/issrc/releases/download/is-7_1_1/innosetup-7.1.1-x64.exe"),
            "x86 asset": lambda lock: lock["installer"].update(file="innosetup-7.1.1-x86.exe"),
            "installer hash": lambda lock: lock["installer"].update(sha256="ABC"),
            "no compiler": lambda lock: lock["files"].pop("ISCC.exe"),
            "path in files": lambda lock: lock["files"].update({"sub/x.dll": "0" * 64}),
            "file hash": lambda lock: lock["files"].update({"ISCC.exe": "short"}),
            "licence": lambda lock: lock["license"].update(text_sha256="x"),
            "licence name": lambda lock: lock["license"].update(name="MIT"),
        }
        for label, mutate in cases.items():
            with self.subTest(label), self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_LOCK_INVALID"):
                build_installer.load_lock(self._written(mutate))

    def test_a_missing_or_unreadable_lock_is_refused(self):
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_LOCK_INVALID"):
            build_installer.load_lock(Path("does-not-exist.json"))


class BuildToolTests(unittest.TestCase):
    """build_installer with a fake compiler: the checks come before it and nothing is written when they fail."""

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.iscc_dir = self.root / "inno"
        self.iscc_dir.mkdir()
        self.lock = copy.deepcopy(_lock())
        self.lock["files"] = {"ISCC.exe": self._file(self.iscc_dir / "ISCC.exe", b"compiler"),
                              "Setup.e32": self._file(self.iscc_dir / "Setup.e32", b"loader")}
        self.package = self.root / "package"
        (self.package / "bin").mkdir(parents=True)
        for name, data in (("bin/nakagawa_player.exe", b"player"), ("bin/runtime-manifest.json", b"{}"),
                           ("LICENSE", b"licence"), ("NOTICE.md", b"notice"), ("CREDITS.md", b"credits"), ("docs/README.md", b"readme")):
            path = self.package / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        stage_install.write_sha256sums(self.package)
        self.calls: list[list[str]] = []

    @staticmethod
    def _file(path: Path, data: bytes) -> str:
        path.write_bytes(data)
        digest: str = build_installer.sha256_file(path)
        return digest

    def _fake_run(self, *, returncode=0, produce=True):
        def run(command, **_kwargs):
            self.calls.append(command)
            if produce:
                out = Path(next(part[2:] for part in command if part.startswith("/O")))
                name = next(part[2:] for part in command if part.startswith("/F"))
                (out / f"{name}.exe").write_bytes(FAKE_BYTES)
            return subprocess.CompletedProcess(command, returncode, "", "boom" if returncode else "")
        return run

    def build(self, **overrides):
        arguments = dict(source_date_epoch=1793900000, iscc=self.iscc_dir / "ISCC.exe", lock=self.lock,
                         run=self._fake_run(), verify_runtime=lambda _bin: None, environ={})
        arguments.update(overrides)
        return build_installer.build_installer(self.package, "0.0.2", self.root / "out", **arguments)

    def test_it_compiles_with_the_documented_inputs_and_writes_the_checksum(self):
        summary = self.build()
        installer = Path(summary["installer"])
        self.assertEqual(installer.name, "nakagawa-recomp-0.0.2-windows-x64-setup.exe")
        self.assertEqual(Path(summary["checksum_file"]).read_text(encoding="utf-8"),
                         f"{summary['sha256']}  {installer.name}\n")
        command = self.calls[0]
        # Compare resolved paths: on a hosted runner the temp folder is an 8.3 short name
        # (RUNNER~1) while the tool reports the long form of the same folder.
        self.assertEqual(Path(command[0]).resolve(), (self.iscc_dir / "ISCC.exe").resolve())
        for expected in (f"/DPackageDir={self.package.resolve()}", "/DAppVersion=0.0.2",
                         "/DTouchDate=2026-11-05", "/DTouchTime=17:33:20", "/Onakagawa"[:2]):
            self.assertTrue(any(part.startswith(expected) for part in command), expected)
        self.assertEqual(command[-1], str(build_installer.SCRIPT_PATH))
        self.assertEqual(summary["inno_setup"], "7.1.1")

    def test_the_time_inside_the_installer_follows_the_epoch_not_the_clock(self):
        self.assertEqual(build_installer.touch_for_epoch(1793900000), ("2026-11-05", "17:33:20"))
        self.assertEqual(build_installer.touch_for_epoch(0), ("1980-01-01", "00:00:00"))
        self.assertEqual(build_installer.compiler_command(
            Path("ISCC.exe"), Path("p"), "0.0.2", Path("o"), 1793900000),
            build_installer.compiler_command(Path("ISCC.exe"), Path("p"), "0.0.2", Path("o"), 1793900000))
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_EPOCH_MISSING"):
            build_installer.resolve_epoch(None, {})
        self.assertEqual(build_installer.resolve_epoch(None, {"SOURCE_DATE_EPOCH": "42"}), 42)

    def test_an_unpinned_compiler_is_refused_before_anything_is_compiled(self):
        (self.iscc_dir / "Setup.e32").write_bytes(b"patched loader")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_COMPILER_UNPINNED: Setup.e32"):
            self.build()
        self.assertEqual(self.calls, [])
        self.assertFalse((self.root / "out").exists())

    def test_a_missing_compiler_says_how_to_install_it(self):
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_COMPILER_MISSING"):
            self.build(iscc=self.root / "nowhere" / "ISCC.exe")

    def test_duplicate_checksum_rows_are_refused_before_the_compile(self):
        # #3659: a dictionary kept the later row, so a wrong earlier digest for the same path was ignored.
        sums = self.package / build_installer.SUMS_NAME
        rows = sums.read_text(encoding="utf-8")
        correct = next(line for line in rows.splitlines() if line.endswith("  bin/nakagawa_player.exe"))
        for first in ("0" * 64 + "  bin/nakagawa_player.exe", correct):
            with self.subTest(first=first[:8]):
                sums.write_text(f"{first}\n{rows}", encoding="utf-8")
                line = 1 + rows.splitlines().index(correct) + 1
                with self.assertRaisesRegex(build_installer.InstallerError,
                                            f"INSTALLER_PACKAGE_INVALID: .*line {line} repeats bin/nakagawa_player.exe"):
                    self.build()
                self.assertEqual(self.calls, [])
                self.assertFalse((self.root / "out").exists())

    def test_a_package_that_changed_after_its_checksums_is_refused(self):
        (self.package / "bin" / "nakagawa_player.exe").write_bytes(b"tampered")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_CHANGED.*CHANGED: bin/nakagawa_player.exe"):
            self.build()
        (self.package / "extra.txt").write_text("x", encoding="utf-8")
        with self.assertRaisesRegex(build_installer.InstallerError, "UNLISTED: extra.txt"):
            self.build()
        self.assertEqual(self.calls, [])

    def test_a_folder_that_is_not_a_package_is_refused(self):
        (self.package / "LICENSE").unlink()
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_INVALID: LICENSE"):
            self.build()
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_MISSING"):
            build_installer.check_package(self.root / "nothing")

    def test_the_release_recipe_copies_every_root_document_the_installer_requires(self):
        # #3719: the recipe's Copy-Item lines and REQUIRED_PACKAGE_FILES drifted (CREDITS.md was only
        # required). Read the recipe itself, so a new required root document must be named there too.
        recipe = (ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        copied: list[str] = []
        for line in recipe.splitlines():
            match = re.match(r"\s*Copy-Item\s+([^()]+?)\s+\(Join-Path \$Layout '\.'\)\s*$", line)
            if match and not match.group(1).startswith("-"):
                copied += [name.strip() for name in match.group(1).split(",")]
        root_documents = [name for name in build_installer.REQUIRED_PACKAGE_FILES
                          if "/" not in name and name != build_installer.SUMS_NAME and (ROOT / name).is_file()]
        self.assertIn("CREDITS.md", root_documents)
        for name in root_documents:
            with self.subTest(required=name):
                self.assertIn(name, copied)
        # A package holding the recipe's root copies, the binaries and the checksum list is accepted.
        package = self.root / "recipe-package"
        for name in [*copied, "bin/nakagawa_player.exe", "bin/runtime-manifest.json"]:
            path = package / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(name.encode("utf-8"))
        stage_install.write_sha256sums(package)
        build_installer.check_package(package, verify_runtime=lambda _bin: None)

    def test_an_unreadable_checksum_list_is_a_named_refusal_not_a_traceback(self):
        sums = self.package / build_installer.SUMS_NAME
        sums.write_bytes(sums.read_bytes() + b"\xff\n")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_INVALID: SHA256SUMS.txt is unreadable"):
            self.build()
        sums.unlink()
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_INVALID: SHA256SUMS.txt is unreadable"):
            build_installer.read_sums(self.package)
        self.assertEqual(self.calls, [])

    def test_a_runtime_manifest_that_does_not_verify_is_refused(self):
        def reject(_bin):
            raise RuntimeError("RUNTIME_FILE_CHANGED: bin/SDL3.dll")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_RUNTIME_UNVERIFIED.*RUNTIME_FILE_CHANGED"):
            self.build(verify_runtime=reject)

    def test_an_existing_output_is_never_overwritten(self):
        self.build()
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_OUTPUT_EXISTS"):
            self.build()

    def test_an_output_inside_the_package_is_refused(self):
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_OUTPUT_INSIDE_PACKAGE"):
            build_installer.build_installer(self.package, "0.0.2", self.package / "out", source_date_epoch=1,
                                            iscc=self.iscc_dir / "ISCC.exe", lock=self.lock, environ={})

    def test_a_failed_compile_leaves_no_installer_and_shows_the_compilers_words(self):
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_COMPILE_FAILED: ISCC exited 2"):
            self.build(run=self._fake_run(returncode=2))
        self.assertEqual(list((self.root / "out").glob("*")), [])

    def test_a_version_that_is_not_semver_is_refused(self):
        for version in ("", "0.0", "v0.0.2", "0.0.2 beta", "../0.0.2"):
            with self.subTest(version), self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_VERSION_INVALID"):
                build_installer.build_installer(self.package, version, self.root / "o", source_date_epoch=1,
                                                lock=self.lock, environ={})

    def test_the_package_is_never_modified(self):
        before = {name: build_installer.sha256_file(path) for name, path in build_installer.files_under(self.package).items()}
        self.build()
        after = {name: build_installer.sha256_file(path) for name, path in build_installer.files_under(self.package).items()}
        self.assertEqual(before, after)


class VerifierPureTests(unittest.TestCase):
    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.root = Path(self._temp.name)
        self.package = self.root / "package"
        (self.package / "bin").mkdir(parents=True)
        (self.package / "bin" / "a.dll").write_bytes(b"a")
        (self.package / "LICENSE").write_bytes(b"l")
        (self.package / "NOTICE.md").write_bytes(b"n")
        (self.package / "CREDITS.md").write_bytes(b"c")
        stage_install.write_sha256sums(self.package)
        self.installed = self.root / "installed"
        shutil.copytree(self.package, self.installed)

    def test_sentinels_are_planted_in_every_data_folder_and_only_what_was_made_is_removed(self):
        base = self.root / "local" / "Nakagawa"
        (base / "data").mkdir(parents=True)
        (base / "data" / "library.json").write_text("mine", encoding="utf-8")
        sentinels = verify_installer.Sentinels(base)
        sentinels.plant()
        for name in verify_installer.USER_DATA_FOLDERS:
            self.assertTrue((base / name / verify_installer.SENTINEL_NAME).is_file(), name)
        self.assertTrue((base / "saves" / verify_installer.SENTINEL_FOLDER_NAME / verify_installer.SENTINEL_NAME).is_file())
        self.assertEqual(len(sentinels.files), 7)
        self.assertEqual(sentinels.problems(), [])
        (base / "logs" / verify_installer.SENTINEL_NAME).unlink()
        self.assertEqual(sentinels.problems(), [f"missing marker: {base / 'logs' / verify_installer.SENTINEL_NAME}"])
        sentinels.remove()
        self.assertEqual(sorted(path.name for path in base.iterdir()), ["data"])  # made folders gone, mine kept
        self.assertEqual((base / "data" / "library.json").read_text(encoding="utf-8"), "mine")
        self.assertEqual(sorted(path.name for path in (base / "data").iterdir()), ["library.json"])

    def test_a_same_size_overwrite_changes_a_sentinel(self):
        base = self.root / "Nakagawa"
        sentinels = verify_installer.Sentinels(base)
        sentinels.plant()
        marker = base / "saves" / verify_installer.SENTINEL_NAME
        original = marker.read_bytes()

        marker.write_bytes(original)
        self.assertEqual(sentinels.problems(), [])

        marker.write_bytes(bytes([original[0] ^ 1]) + original[1:])
        self.assertEqual(marker.stat().st_size, len(original))
        self.assertEqual(sentinels.problems(), [f"changed marker: {marker}"])

    def test_a_check_with_no_sentinel_planted_fails_instead_of_passing_vacuously(self):
        self.assertEqual(verify_installer.Sentinels(self.root / "never").problems(), ["no sentinel was planted"])

    def test_a_linked_root_is_not_written_through(self):
        target = self.root / "elsewhere"
        target.mkdir()
        link = self.root / "Nakagawa"
        try:
            os.symlink(target, link, target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("this host cannot make a symbolic link")
        with self.assertRaises(build_installer.InstallerError):
            verify_installer.Sentinels(link).plant()
        self.assertEqual(list(target.iterdir()), [])

    def test_partial_sentinel_plant_or_finally_install_error_cleans_up_and_reports_coded_failure(self):
        base = self.root / "local" / "Nakagawa"
        (base / "config").mkdir(parents=True)
        (base / "saves").parent.mkdir(parents=True, exist_ok=True)
        (base / "saves").write_text("file instead of folder", encoding="utf-8")
        sentinels = verify_installer.Sentinels(base)
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_VERIFY_REFUSED"):
            try:
                sentinels.plant()
            finally:
                sentinels.remove()
        self.assertFalse((base / "config" / verify_installer.SENTINEL_NAME).exists())
        self.assertFalse((base / "data").exists())

        # main() catches stage_install.InstallError and returns 1 without traceback
        with unittest.mock.patch.object(
            verify_installer, "verify_installer",
            side_effect=stage_install.InstallError("SHORTCUT_FAILED: synthetic"),
        ), unittest.mock.patch("sys.stderr", new=io.StringIO()) as err:
            self.assertEqual(
                verify_installer.main(["--installer", "setup.exe", "--package-dir", str(self.package)]),
                1,
            )
        self.assertIn("SHORTCUT_FAILED", err.getvalue())

    def test_a_failed_cleanup_is_reported_by_name_and_fails_a_passing_check(self):
        folder = self.root / "cleanup-install"
        folder.mkdir()
        (folder / "unins000.exe").write_bytes(b"u")
        shortcut = self.root / "Nakagawa Recomp.lnk"
        shortcut.write_bytes(b"lnk")
        own = verify_installer.CheckedShortcut(shortcut, self.root)
        with unittest.mock.patch.object(verify_installer, "_hkcu_key_exists", return_value=True), \
                unittest.mock.patch.object(verify_installer, "_wait_for", return_value=False), \
                unittest.mock.patch.object(verify_installer.subprocess, "run", side_effect=OSError("synthetic")), \
                unittest.mock.patch.object(verify_installer.stage_install, "read_shortcut_target",
                                           return_value=str(folder / "bin" / "nakagawa_player.exe")), \
                unittest.mock.patch.object(Path, "unlink", side_effect=OSError("held open")):
            failures = verify_installer._cleanup_installs((folder,), (own,), ["/VERYSILENT"])
        self.assertEqual(len(failures), 3, failures)
        self.assertIn("cannot run", failures[0])
        self.assertIn(verify_installer.UNINSTALL_KEY, failures[1])
        self.assertEqual(failures[2], f"cannot remove {shortcut}: held open")

        # After a PASS the cleanup failure is the result; after an earlier failure it is only printed.
        with unittest.mock.patch("sys.stderr", new=io.StringIO()) as err:
            with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_VERIFY_CLEANUP_FAILED"):
                verify_installer._report_cleanup(failures, raise_error=True)
        self.assertEqual(err.getvalue().count("INSTALLER_VERIFY_CLEANUP_FAILED: "), 3)
        with unittest.mock.patch("sys.stderr", new=io.StringIO()) as err:
            verify_installer._report_cleanup(failures, raise_error=False)
            verify_installer._report_cleanup([], raise_error=True)
        self.assertEqual(err.getvalue().count("INSTALLER_VERIFY_CLEANUP_FAILED: "), 3)

    def test_an_install_equal_to_its_package_matches_even_with_the_uninstaller_beside_it(self):
        (self.installed / "unins000.exe").write_bytes(b"u")
        (self.installed / "unins000.dat").write_bytes(b"d")
        self.assertEqual(verify_installer.compare_installed(self.package, self.installed), [])

    def test_a_changed_missing_or_extra_file_is_reported(self):
        (self.installed / "bin" / "a.dll").write_bytes(b"changed")
        (self.installed / "LICENSE").unlink()
        (self.installed / "bin" / "unins001.exe").write_bytes(b"x")  # only unins* at the top level is Inno's
        (self.installed / "stray.txt").write_text("x", encoding="utf-8")
        self.assertEqual(sorted(verify_installer.compare_installed(self.package, self.installed)),
                         ["CHANGED: bin/a.dll", "MISSING: LICENSE", "UNLISTED: bin/unins001.exe", "UNLISTED: stray.txt"])

    def test_a_malformed_checksum_list_is_refused(self):
        (self.package / "SHA256SUMS.txt").write_text("nothex  bin/a.dll\n", encoding="utf-8")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_INVALID"):
            build_installer.read_sums(self.package)
        (self.package / "SHA256SUMS.txt").write_text(f"{'0' * 64}  ../outside\n", encoding="utf-8")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_PACKAGE_INVALID"):
            build_installer.read_sums(self.package)

    def _starts(self, answer):
        """Run ``check_player_starts`` on ``self.installed`` with ``answer(exe, arguments) -> (code, output)`` as
        the player; return its result (or the InstallerError it raised) and each start's folder and keywords."""
        (self.installed / "bin" / "nakagawa_player.exe").write_bytes(b"player")
        (self.installed / "bin" / verify_installer.CONTROL_DLL).write_bytes(b"sdl")
        disc = self.root / "TEST00007.iso"
        disc.write_bytes(b"disc")
        work = self.root / "work"
        work.mkdir()
        calls = []

        def run(command, **kwargs):
            exe = Path(command[0])
            self.assertTrue(exe.is_file(), exe)
            self.assertTrue(Path(kwargs["cwd"]).is_dir())
            calls.append((exe.parent.parent, command[1:], kwargs))
            code, output = answer(exe, command[1:])
            return subprocess.CompletedProcess(command, code, output, "")

        with unittest.mock.patch.object(verify_installer.subprocess, "run", side_effect=run):
            try:
                result = verify_installer.check_player_starts(self.installed, disc, work)
            except build_installer.InstallerError as exc:
                result = exc
        self.assertEqual(list(work.iterdir()), [], "the check left something behind")
        self.assertTrue((self.installed / "bin" / verify_installer.CONTROL_DLL).is_file(), "the install lost a DLL")
        return result, calls

    @staticmethod
    def _working_player(exe, arguments):
        """A complete package's player: it names a missing SDL3.dll itself, and it answers each start."""
        if not (exe.parent / verify_installer.CONTROL_DLL).is_file():
            return verify_installer.CONTROL_EXIT, "Windows couldn't load SDL3.dll. Unpack or install Nakagawa again."
        return 0, {"--version": "Nakagawa Recomp 0.0.0-test", "--help": "Usage: nakagawa_player [options]",
                   "--stage-only": "STAGING_RESULT status=PASS disc_id=TEST00007"}[arguments[-1]]

    def test_the_player_starts_from_the_install_and_from_an_accented_folder(self):
        result, calls = self._starts(self._working_player)
        self.assertEqual(result, ["installed folder", "accented folder", "refused without SDL3.dll"])
        self.assertEqual([arguments[-1] for _, arguments, _ in calls],
                         ["--version", "--help", "--stage-only"] * 2 + ["--version"])
        self.assertEqual({folder for folder, _, _ in calls[:3]}, {self.installed.resolve()})
        accented = {folder for folder, _, _ in calls[3:]}
        self.assertEqual(len(accented), 1)
        self.assertIn(verify_installer.ACCENTED_FOLDER, accented.pop().parts)
        self.assertRegex(verify_installer.ACCENTED_FOLDER, r"[^\x00-\x7f].* ")
        # The disc and the data folders of the second start are below the accented name too.
        self.assertIn(verify_installer.ACCENTED_FOLDER, calls[5][1][0])
        self.assertIn(verify_installer.ACCENTED_FOLDER, calls[5][2]["env"]["LOCALAPPDATA"])

    def test_a_started_player_sees_only_windows_own_folders(self):
        with unittest.mock.patch.dict(os.environ, {"SystemRoot": "C:\\Windows", "MSYSTEM": "UCRT64",
                                                   "SDL3_TTF_DLL": "C:\\msys64\\ucrt64\\bin\\SDL3_ttf.dll"}):
            _, calls = self._starts(self._working_player)
        for folder, arguments, kwargs in calls:
            with self.subTest(folder=folder, arguments=arguments):
                environment = kwargs["env"]
                self.assertEqual(environment["PATH"],
                                 "C:\\Windows\\System32;C:\\Windows;C:\\Windows\\System32\\Wbem;"
                                 "C:\\Windows\\System32\\WindowsPowerShell\\v1.0")
                self.assertEqual(set(environment), {
                    "SystemRoot", "windir", "SystemDrive", "ComSpec", "PATH", "PATHEXT", "USERPROFILE", "APPDATA",
                    "LOCALAPPDATA", "TEMP", "TMP", "SDL_VIDEODRIVER", "SR_WINDOW_HIDDEN"})
                self.assertEqual(environment["SR_WINDOW_HIDDEN"], "1", "a message box would wait for a click")
                for name in ("USERPROFILE", "APPDATA", "LOCALAPPDATA", "TEMP", "TMP"):
                    self.assertTrue(Path(environment[name]).is_relative_to((self.root / "work").resolve()), name)
                self.assertFalse(Path(kwargs["cwd"]).is_relative_to(folder), "started from its own folder")
                self.assertEqual(kwargs["timeout"], verify_installer.START_TIMEOUT)

    def test_a_missing_dll_is_named_by_its_code(self):
        result, _ = self._starts(lambda _exe, _arguments: (0xC0000135, ""))
        self.assertIsInstance(result, build_installer.InstallerError)
        self.assertRegex(str(result), r"INSTALLER_PLAYER_DOES_NOT_START: --version in .*: exit code 0xC0000135 "
                                      r"\(STATUS_DLL_NOT_FOUND: .*\): no output")
        # The same code as a signed number, and one that is not Windows' own.
        self.assertIn("0xC0000135 (STATUS_DLL_NOT_FOUND", verify_installer.explain_exit(0xC0000135 - (1 << 32)))
        self.assertEqual(verify_installer.explain_exit(4), "exit code 0x00000004")

    def test_a_start_that_answers_wrongly_or_never_ends_fails(self):
        def refuses_staging(exe, arguments):
            code, output = self._working_player(exe, arguments)
            return code, output.replace("status=PASS", "status=FAIL")
        result, _ = self._starts(refuses_staging)
        self.assertIn("--stage-only in ", str(result))
        self.assertIn("did not print 'STAGING_RESULT status=PASS'", str(result))
        shutil.rmtree(self.root / "work")

        def hangs(exe, _arguments):
            raise subprocess.TimeoutExpired([str(exe)], verify_installer.START_TIMEOUT)
        result, _ = self._starts(hangs)
        self.assertIn("did not end in 60 s", str(result))

    def test_a_player_that_starts_without_its_dll_fails_the_control(self):
        def finds_it_elsewhere(_exe, arguments):
            return 0, {"--version": "Nakagawa Recomp 0.0.0-test", "--help": "Usage: nakagawa_player [options]",
                       "--stage-only": "STAGING_RESULT status=PASS"}[arguments[-1]]
        result, _ = self._starts(finds_it_elsewhere)
        self.assertRegex(str(result), "INSTALLER_START_CONTROL_FAILED: without SDL3.dll .* but: exit code 0x00000000")

    def test_the_control_accepts_only_the_missing_dll(self):
        """A player that fails without its DLL for another reason does not show that the DLL was missing."""
        def crashes(exe, arguments):
            code, output = self._working_player(exe, arguments)
            return (0xC0000005, "") if code else (code, output)

        def names_another(exe, arguments):
            code, output = self._working_player(exe, arguments)
            return code, output.replace("SDL3.dll", "SDL3_ttf.dll")

        def ends_otherwise(exe, arguments):
            code, output = self._working_player(exe, arguments)
            return 11 if code else code, output

        def hangs(exe, arguments):
            code, output = self._working_player(exe, arguments)
            if code:
                raise subprocess.TimeoutExpired([str(exe)], verify_installer.START_TIMEOUT)
            return code, output

        for answer, ended in ((crashes, r"exit code 0xC0000005 \(STATUS_ACCESS_VIOLATION: .*\): no output"),
                              (names_another, r"exit code 0x0000000A: .*SDL3_ttf\.dll.*"),
                              (ends_otherwise, r"exit code 0x0000000B: .*SDL3\.dll.*"),
                              (hangs, "it did not end in time: no output")):
            with self.subTest(ended=ended):
                result, _ = self._starts(answer)
                self.assertRegex(str(result), rf"\AINSTALLER_START_CONTROL_FAILED: .*, but: {ended}\Z")
            shutil.rmtree(self.root / "work")

    def test_start_only_needs_a_disc_and_no_installer(self):
        for arguments in (["--start-only", "x"], ["--start-only", "x", "--start-disc", "d", "--installer", "s.exe"],
                          ["--package-dir", "x"]):
            with self.subTest(arguments=arguments), unittest.mock.patch("sys.stderr", new=io.StringIO()), \
                    self.assertRaises(SystemExit):
                verify_installer.main(arguments)

    def test_the_whole_check_names_the_option_that_is_missing(self):
        for arguments, named in ((["--package-dir", "x"], "--installer"), (["--installer", "s.exe"], "--package-dir"),
                                 (["--start-disc", "d"], "--installer and --package-dir"),
                                 ([], "--installer and --package-dir")):
            with self.subTest(arguments=arguments), unittest.mock.patch("sys.stderr", new=io.StringIO()) as err, \
                    unittest.mock.patch.object(verify_installer, "verify_installer") as check:
                with self.assertRaises(SystemExit) as stopped:
                    verify_installer.main(arguments)
                self.assertEqual(stopped.exception.code, 2)
                self.assertIn(f"error: {named} missing: the whole check needs both", err.getvalue())
                check.assert_not_called()

    @staticmethod
    def _as_on_windows():
        """``verify_installer`` alone sees Windows, on every host: pathlib and subprocess keep the real ``os``."""
        return unittest.mock.patch.object(
            verify_installer, "os", types.SimpleNamespace(name="nt", environ=os.environ))

    def test_the_whole_check_starts_the_player_it_installed(self):
        """``--start-disc`` goes from the command line through the install to the starts, and a wrong start fails
        the check. Setup, its uninstaller and the per-user places are stand-ins, so this runs on every host."""
        disc = self.root / "TEST00007.iso"
        disc.write_bytes(b"disc")
        (self.root / "desktop").mkdir()
        (self.package / "bin" / "nakagawa_player.exe").write_bytes(b"player")
        stage_install.write_sha256sums(self.package)
        shortcut = self.root / f"{verify_installer.DEFAULT_SHORTCUT_NAME}.lnk"
        entry = []  # the uninstall entry: there while the list holds something

        def run(command, **_kwargs):
            if Path(command[0]).name == "unins000.exe":
                entry.clear()
                shortcut.unlink()
            elif shortcut.exists():  # another copy's: Setup refuses
                return subprocess.CompletedProcess(command, 1, "", "")
            elif verify_installer.SELECT_DESKTOP_TASK in command:  # the same on the Desktop
                return subprocess.CompletedProcess(command, verify_installer.PREPARE_REFUSED, "", "")
            else:
                folder = Path(next(part for part in command if part.startswith("/DIR=")).removeprefix("/DIR="))
                shutil.copytree(self.package, folder)
                (folder / "unins000.exe").write_bytes(b"u")
                shortcut.write_bytes(b"lnk")
                entry.append(folder)
            return subprocess.CompletedProcess(command, 0, "", "")

        def wrong_start(folder, start_disc, _temp):
            self.assertEqual([folder], entry, "the player was not started from the install")
            self.assertFalse((folder / "bin" / "portable.txt").exists(), "its data would go beside it")
            self.assertEqual(start_disc, disc.resolve())
            raise build_installer.InstallerError("INSTALLER_PLAYER_DOES_NOT_START: synthetic")

        patch = unittest.mock.patch.object
        with self._as_on_windows(), \
                unittest.mock.patch.dict(os.environ, {"LOCALAPPDATA": str(self.root / "local")}), \
                patch(stage_install, "start_menu_folder", return_value=self.root), \
                patch(stage_install, "desktop_folder", return_value=self.root / "desktop"), \
                patch(stage_install, "read_shortcut_target", side_effect=lambda _link: str(entry[0])), \
                patch(stage_install, "write_shortcut", side_effect=lambda path, _folder: path.write_bytes(b"other")), \
                patch(stage_install, "read_shortcut_app_id", return_value=stage_install.APP_USER_MODEL_ID), \
                patch(build_installer, "build_installer", return_value={"installer": "older-setup.exe"}), \
                patch(verify_installer, "_hkcu_key_exists", side_effect=lambda: bool(entry)), \
                patch(verify_installer, "_hklm_key_exists", return_value=False), \
                patch(verify_installer.subprocess, "run", side_effect=run), \
                patch(verify_installer, "check_player_starts", side_effect=wrong_start) as starts, \
                unittest.mock.patch("sys.stderr", new=io.StringIO()) as err:
            code = verify_installer.main(["--installer", "setup.exe", "--package-dir", str(self.package),
                                          "--start-disc", str(disc)])
        self.assertEqual(starts.call_count, 1, f"the installed player was never started: {err.getvalue()}")
        self.assertEqual((code, err.getvalue()), (1, "INSTALLER_PLAYER_DOES_NOT_START: synthetic\n"))

    def test_start_only_names_a_folder_without_the_player(self):
        disc = self.root / "TEST00007.iso"
        disc.write_bytes(b"disc")
        for folder in (self.installed, self.root / "no-such-folder"):
            with self.subTest(folder=folder.name), self._as_on_windows(), \
                    unittest.mock.patch.object(verify_installer, "_no_error_boxes", contextlib.nullcontext), \
                    unittest.mock.patch("sys.stderr", new=io.StringIO()) as err:
                self.assertEqual(
                    verify_installer.main(["--start-only", str(folder), "--start-disc", str(disc)]), 1)
                self.assertRegex(err.getvalue(), r"\AINSTALLER_START_NO_PLAYER: .*nakagawa_player\.exe does not exist\n\Z")

    def test_the_check_refuses_to_run_off_windows(self):
        if os.name == "nt":
            self.skipTest("this host is Windows")
        with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_VERIFY_UNSUPPORTED"):
            verify_installer.verify_installer(Path("x.exe"), self.package)


class _StandInWindows:
    """Setup, its uninstaller and the per-user places, as files below ``root``: enough for the whole check.

    ``fault`` makes it go wrong in one way, as a changed installer script could. A shortcut is a JSON file with
    its target and taskbar identity. It shows the check's logic; what a real Setup does, only Windows shows."""

    def __init__(self, root: Path, fault: str = "",
                 shortcut: str = verify_installer.DEFAULT_SHORTCUT_NAME) -> None:
        self.fault = fault
        self.name = shortcut
        #: What happens at the n-th moment, before and after each call out of the check.
        self.moment = 0
        self.at: dict[int, Callable[[], None]] = {}
        #: The shortcuts that the running Setup or uninstaller is about to delete, wherever they came from.
        self.deletes: list[Path] = []
        #: Ctrl+C the next time the uninstaller is started.
        self.stop_uninstall = False
        self.temp = root / "temp"
        self.start_menu, self.desktop, self.local = root / "start-menu", root / "desktop", root / "local"
        for folder in (self.temp, self.start_menu, self.desktop, self.local):
            folder.mkdir()
        self.packages: dict[str, Path] = {}
        self.entry: Path | None = None
        self.made_desktop = False
        self.running = False
        self.commands: list[list[str]] = []

    def link(self, folder: Path) -> Path:
        return folder / f"{self.name}.lnk"

    def _now(self) -> None:
        self.moment += 1
        self.at.get(self.moment, lambda: None)()

    @contextlib.contextmanager
    def outside(self) -> Iterator[None]:
        self._now()
        yield
        self._now()

    def write_shortcut(self, shortcut: Path, copy: Path, app_id: str = stage_install.APP_USER_MODEL_ID) -> None:
        shortcut.write_text(json.dumps({"target": str(copy / "bin" / "nakagawa_player.exe"), "app_id": app_id}),
                            encoding="utf-8")

    def write_for_the_check(self, shortcut: Path, copy: Path) -> None:
        with self.outside():
            self.write_shortcut(shortcut, copy)

    def target_for_the_check(self, shortcut: Path) -> str:
        with self.outside():
            return self.read(shortcut, "target")

    @staticmethod
    def read(shortcut: Path, key: str) -> str:
        return str(json.loads(shortcut.read_text(encoding="utf-8"))[key])

    def build(self, package: Path, _version: str, _out: Path, **_options: Any) -> dict[str, str]:
        with self.outside():
            self.packages["older-setup.exe"] = package
        return {"installer": "older-setup.exe"}

    def hold_open(self, _path: Path):
        self.running = True
        return lambda: setattr(self, "running", False)

    def run(self, command: list[str], **_options: Any) -> subprocess.CompletedProcess[str]:
        self.commands.append(command)
        program = Path(command[0])
        if program.name == "unins000.exe" and not self.running:
            self.deletes = [self.link(self.start_menu), *([self.link(self.desktop)] if self.made_desktop else [])]
        with self.outside():
            code = self._uninstall(program.parent) if program.name == "unins000.exe" else self._setup(
                self.packages[program.name], command)
            self.deletes = []
        return subprocess.CompletedProcess(command, code, "", "")

    def _make_icon(self, shortcut: Path, copy: Path, *app_id: str) -> None:
        """As Inno's Setup: it deletes the .lnk, .pif and .url of that name, then writes the .lnk."""
        for ending in (".lnk", ".pif", ".url"):
            shortcut.with_suffix(ending).unlink(missing_ok=True)
        self.write_shortcut(shortcut, copy, *app_id)

    def _other_copys(self, shortcut: Path, folder: Path) -> bool:
        if not shortcut.is_file():
            return False
        target = Path(self.read(shortcut, "target"))
        return target.is_file() and target != folder / "bin" / "nakagawa_player.exe"

    def _setup(self, package: Path, command: list[str]) -> int:
        folder = Path(next(part for part in command if part.startswith("/DIR=")).removeprefix("/DIR="))
        task = "/TASKS=desktopicon" in command
        desktop = self.link(self.desktop)
        refuse = self._other_copys(self.link(self.start_menu), folder)
        if task and self.fault != "takes over" and self._other_copys(desktop, folder):
            refuse = True
            if self.fault == "deletes, then refuses":
                desktop.unlink()
            elif self.fault == "refuses with a shortcut made":
                self.write_shortcut(self.link(self.start_menu), folder)
            elif self.fault == "refuses with files there":
                (folder / "bin").mkdir(parents=True)
                (folder / "bin" / "left.dll").write_bytes(b"left")
            elif self.fault == "refuses with an entry there":
                self.entry = folder
            elif self.fault == "fails for another reason":
                return 1
        if refuse:
            return 7
        unasked = self.fault == "unchecked replaces" or (self.fault == "unasked" and not desktop.exists())
        on_desktop = (task and self.fault != "task ignored") or unasked
        self.deletes = [self.link(self.start_menu), *([desktop] if on_desktop else [])]
        self._now()  # Setup has looked for another copy's shortcut and now copies the files, which takes seconds
        self._copy(package, folder)
        self.entry = folder
        self._make_icon(self.link(self.start_menu), folder)
        if on_desktop:
            made_for = folder.parent / "other-copy" if self.fault == "wrong target" else folder
            self._make_icon(desktop, made_for, *([""] if self.fault == "no identity" else []))
            self.made_desktop = True
        return 0

    @staticmethod
    def _copy(package: Path, folder: Path) -> None:
        """Copy the package, then delete what the previous one alone listed and nobody changed."""
        before = build_installer.read_sums(folder) if (folder / build_installer.SUMS_NAME).is_file() else {}
        shutil.copytree(package, folder, dirs_exist_ok=True)
        for name in set(before) - set(build_installer.read_sums(package)):
            path = folder / name
            if build_installer.sha256_file(path) == before[name]:
                path.unlink()
                for parent in list(path.relative_to(folder).parents)[:-1]:
                    if not any((folder / parent).iterdir()):
                        (folder / parent).rmdir()
        (folder / "unins000.exe").write_bytes(b"uninstaller")

    def _uninstall(self, folder: Path) -> int:
        if self.stop_uninstall:
            self.stop_uninstall = False
            raise KeyboardInterrupt
        if self.running:
            return 1
        for name in build_installer.read_sums(folder):
            (folder / name).unlink(missing_ok=True)
        (folder / build_installer.SUMS_NAME).unlink()
        (folder / "unins000.exe").unlink()
        gone = [self.link(self.start_menu)]
        if (self.made_desktop and self.fault != "uninstall leaves it") or self.fault == "uninstall removes another's":
            gone.append(self.link(self.desktop))
        for shortcut in gone:
            for ending in (".lnk", ".pif"):
                shortcut.with_suffix(ending).unlink(missing_ok=True)
        self.made_desktop = False
        self.entry = None
        return 0


class DesktopShortcutTests(unittest.TestCase):
    """#5177: the check exercises the optional Desktop shortcut. Runs on every host, with ``_StandInWindows``."""

    def setUp(self) -> None:
        temp = tempfile.TemporaryDirectory(prefix="nk-installer-desktop-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.package = self.root / "package"
        (self.package / "bin").mkdir(parents=True)
        for name in ("bin/nakagawa_player.exe", "LICENSE", "NOTICE.md", "CREDITS.md"):
            (self.package / name).write_text(name, encoding="utf-8")
        stage_install.write_sha256sums(self.package)

    def _check(self, windows: _StandInWindows, *options: str) -> tuple[int, str, str]:
        """``main`` on the stand-in: its exit code, what it printed and its errors."""
        windows.packages["setup.exe"] = self.package
        patch = unittest.mock.patch.object
        # The verifier alone sees Windows: pathlib and tempfile keep the real ``os``.
        as_windows = types.SimpleNamespace(name="nt", environ=os.environ, path=os.path)
        out, err = io.StringIO(), io.StringIO()
        with patch(verify_installer, "os", as_windows), \
                unittest.mock.patch.dict(os.environ, {"LOCALAPPDATA": str(windows.local)}), \
                patch(tempfile, "tempdir", str(windows.temp)), \
                patch(stage_install, "start_menu_folder", return_value=windows.start_menu), \
                patch(stage_install, "desktop_folder", return_value=windows.desktop), \
                patch(stage_install, "write_shortcut", side_effect=windows.write_for_the_check), \
                patch(stage_install, "read_shortcut_target", side_effect=windows.target_for_the_check), \
                patch(stage_install, "read_shortcut_app_id", side_effect=lambda link: windows.read(link, "app_id")), \
                patch(build_installer, "build_installer", side_effect=windows.build), \
                patch(verify_installer, "_hkcu_key_exists", side_effect=lambda: windows.entry is not None), \
                patch(verify_installer, "_hklm_key_exists", return_value=False), \
                patch(verify_installer, "_hold_open", side_effect=windows.hold_open), \
                patch(verify_installer, "_wait_for", side_effect=lambda condition, _seconds=0.0: condition()), \
                patch(verify_installer.subprocess, "run", side_effect=windows.run), \
                unittest.mock.patch("sys.stdout", new=out), unittest.mock.patch("sys.stderr", new=err):
            code = verify_installer.main(["--installer", "setup.exe", "--package-dir", str(self.package), *options])
        return code, out.getvalue(), err.getvalue()

    def _left(self, windows: _StandInWindows) -> list[Path]:
        return [path for folder in (windows.start_menu, windows.desktop, windows.local, windows.temp)
                for path in folder.rglob("*") if path.is_file()]

    def test_a_right_installer_passes_and_nothing_is_left(self) -> None:
        windows = _StandInWindows(self.root)
        code, out, err = self._check(windows)
        self.assertEqual((code, err), (0, ""))
        result = json.loads(out)
        self.assertEqual(result["status"], "PASS")
        self.assertEqual(len(result["desktop_shortcut"]), 4)
        self.assertEqual(self._left(windows), [])
        # The task is selected twice, once to be refused and once to be made, and never otherwise.
        setups = [command for command in windows.commands if not command[0].endswith("unins000.exe")]
        self.assertEqual([verify_installer.SELECT_DESKTOP_TASK in command for command in setups],
                         [False, True, False, False, True])

    def test_the_task_on_the_command_line_is_the_scripts(self) -> None:
        name = verify_installer.SELECT_DESKTOP_TASK.removeprefix("/TASKS=")
        script = SCRIPT.read_text(encoding="utf-8")
        self.assertIn(f'Name: "{name}"', _section(script, "Tasks"))
        self.assertIn(f"Tasks: {name}", _section(script, "Icons"))

    def test_each_wrong_desktop_shortcut_fails_the_check_by_name(self) -> None:
        cases = {
            # Another copy's shortcut, with the task selected.
            "takes over": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "the install that has to refuse"),
            "deletes, then refuses": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "the install that has to refuse"),
            "refuses with a shortcut made": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "Setup exited 7 and installed"),
            "refuses with files there": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "Setup exited 7 and installed"),
            "refuses with an entry there": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "Setup exited 7 and installed"),
            "fails for another reason": ("INSTALLER_DESKTOP_REFUSAL_UNKNOWN", "Setup exited 1, not 7"),
            # Another copy's shortcut, with the task unchecked.
            "unchecked replaces": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "removed by an install without"),
            "uninstall removes another's": ("INSTALLER_TOOK_OVER_DESKTOP_SHORTCUT", "the uninstall of an install"),
            # Its own.
            "unasked": ("INSTALLER_UNASKED_DESKTOP_SHORTCUT", "although the task is unchecked"),
            "task ignored": ("INSTALLER_DESKTOP_SHORTCUT", "was not created"),
            "wrong target": ("INSTALLER_DESKTOP_SHORTCUT", "other-copy"),
            "no identity": ("INSTALLER_DESKTOP_SHORTCUT", f"carries '', not '{stage_install.APP_USER_MODEL_ID}'"),
            "uninstall leaves it": ("INSTALLER_UNINSTALL_LEFT_DESKTOP_SHORTCUT", "is still there"),
        }
        for number, (fault, (code, words)) in enumerate(cases.items()):
            with self.subTest(fault=fault):
                root = self.root / str(number)
                root.mkdir()
                windows = _StandInWindows(root, fault)
                exit_code, out, err = self._check(windows)
                self.assertEqual((exit_code, out), (1, ""))
                self.assertIn(f"{code}: ", err.splitlines()[-1])
                self.assertIn(words, err)
                self.assertEqual(self._left(windows), [], "a failed check cleans up too")

    def test_a_desktop_shortcut_that_is_there_before_stops_the_check(self) -> None:
        windows = _StandInWindows(self.root)
        mine = windows.link(windows.desktop)
        mine.write_bytes(b"the person's own shortcut")
        code, _, err = self._check(windows)
        self.assertEqual(code, 1)
        self.assertRegex(err, r"\AINSTALLER_VERIFY_REFUSED: .*desktop")
        self.assertEqual(mine.read_bytes(), b"the person's own shortcut")
        self.assertEqual(windows.commands, [], "nothing was started")
        self.assertEqual(self._left(windows), [mine])

    def test_every_file_that_setup_would_delete_stops_the_check(self) -> None:
        """Setup deletes a .pif and a .url of the shortcut's name too: a web shortcut that has been there for months."""
        for place in ("desktop", "start_menu"):
            for ending in (".lnk", ".pif", ".url"):
                with self.subTest(place=place, ending=ending):
                    windows = self._stand_in(f"{place}{ending}")
                    mine = windows.link(getattr(windows, place)).with_suffix(ending)
                    mine.write_bytes(b"the person's own")
                    code, _, err = self._check(windows)
                    self.assertEqual(code, 1)
                    self.assertTrue(err.startswith(f"INSTALLER_VERIFY_REFUSED: already on this device: {mine};"), err)
                    self.assertEqual((mine.read_bytes(), windows.commands), (b"the person's own", []))
                    self.assertEqual(self._left(windows), [mine])
        windows = self._stand_in("other-names")  # what Setup leaves alone is no reason to refuse
        others = [windows.start_menu / "Nakagawa Recomp.txt", windows.desktop / "Nakagawa Recomp 2.lnk"]
        for path in others:
            path.write_bytes(b"other")
        self.assertEqual(self._check(windows)[0], 0)
        self.assertEqual(self._left(windows), others)

    def test_an_installed_copy_stops_the_check(self) -> None:
        windows = self._stand_in("installed")
        windows.entry = installed = self.root / "Programs" / "Nakagawa"
        code, _, err = self._check(windows)
        self.assertEqual((code, windows.commands, windows.entry), (1, [], installed))
        self.assertTrue(err.startswith("INSTALLER_VERIFY_REFUSED: already on this device: the installer's uninstall entry;"), err)

    def test_a_shortcut_put_back_never_replaces_a_newer_one(self) -> None:
        place = self.root / "place"
        place.mkdir()
        link = place / "Nakagawa Recomp.lnk"
        link.write_bytes(b"first")
        with unittest.mock.patch.object(stage_install, "read_shortcut_target", return_value=""):
            own = verify_installer.CheckedShortcut(link, self.root / "temp")
            with verify_installer._others_kept((own,)):
                link.unlink()
            self.assertEqual(link.read_bytes(), b"first")
            with verify_installer._others_kept((own,)):
                link.write_bytes(b"newer")
                # Even one that a look just before the write would miss.
                missed = unittest.mock.patch.object(Path, "exists", return_value=False)
                missed.start()
                self.addCleanup(missed.stop)
            self.assertEqual(link.read_bytes(), b"newer")

    def _stand_in(self, name: str, **options: Any) -> _StandInWindows:
        root = self.root / name
        root.mkdir()
        return _StandInWindows(root, **options)

    def _moments(self) -> int:
        windows = self._stand_in("count")
        self.assertEqual(self._check(windows)[0], 0)
        return windows.moment

    def test_a_persons_shortcut_that_appears_while_the_check_runs_is_kept(self) -> None:
        """Another real copy's shortcut has the player's taskbar identity too, so the clean-up took it for the check's."""
        persons_copy = self.root / "Programs" / "Nakagawa"
        (persons_copy / "bin").mkdir(parents=True)
        (persons_copy / "bin" / "nakagawa_player.exe").write_bytes(b"player")
        moments = self._moments()
        self.assertGreater(moments, 20)
        # The gap: a shortcut that appears while Setup or its uninstaller runs, which delete that name themselves
        # before they write or remove their own. No check can prevent it. Counted here, so that it can't grow.
        gaps = []
        for place in ("desktop", "start_menu"):
            for moment in range(1, moments + 1):
                with self.subTest(place=place, moment=moment):
                    windows = self._stand_in(f"{place}-{moment}")
                    theirs = windows.link(getattr(windows, place))

                    def appear(w: _StandInWindows = windows, link: Path = theirs, at: str = place) -> None:
                        if link in w.deletes:
                            gaps.append(at)
                        else:  # also in the place of the check's own one, where that is there at the time
                            w.write_shortcut(link, persons_copy)

                    before = len(gaps)
                    windows.at[moment] = appear
                    code, _, err = self._check(windows)
                    if len(gaps) > before:
                        continue
                    self.assertEqual(code, 1, "a check that was disturbed never passes")
                    self.assertIn(str(theirs), err)
                    # Setup is not blamed for a shortcut that it did not make.
                    self.assertNotIn("INSTALLER_UNASKED_DESKTOP_SHORTCUT", err)
                    self.assertNotIn("INSTALLER_UNINSTALL_LEFT_DESKTOP_SHORTCUT", err)
                    self.assertTrue(theirs.is_file(), "the person's shortcut is gone")
                    self.assertEqual(Path(windows.read(theirs, "target")).parents[1], persons_copy)
                    self.assertEqual(self._left(windows), [theirs])
                    self.assertIsNone(windows.entry)
        # The task's install and its uninstall; in the Start menu all three installs and both uninstalls.
        self.assertEqual(gaps, ["desktop"] * 2 + ["start_menu"] * 5)

    def test_a_stopped_check_leaves_nothing(self) -> None:
        def stop() -> None:
            raise KeyboardInterrupt

        for moment in range(1, self._moments() + 1):
            with self.subTest(moment=moment):
                windows = self._stand_in(f"stop-{moment}")
                windows.at[moment] = stop
                with self.assertRaises(KeyboardInterrupt):
                    self._check(windows)
                self.assertEqual(self._left(windows), [])
                self.assertIsNone(windows.entry)

    def test_a_check_stopped_again_in_its_uninstall_leaves_no_shortcut(self) -> None:
        for moment in range(1, self._moments() + 1):
            with self.subTest(moment=moment):
                windows = self._stand_in(f"again-{moment}")

                def stop(w: _StandInWindows = windows) -> None:
                    w.stop_uninstall = True
                    raise KeyboardInterrupt

                windows.at[moment] = stop
                with self.assertRaises(KeyboardInterrupt):
                    self._check(windows)
                self.assertEqual([path for path in self._left(windows) if path.suffix == ".lnk"], [])

    def test_only_what_the_check_put_there_is_its_own(self) -> None:
        temp, place = self.root / "temp", self.root / "place"
        temp.mkdir()
        place.mkdir()
        windows = self._stand_in("reader")
        link = place / "Nakagawa Recomp.lnk"
        patch = unittest.mock.patch.object
        with patch(stage_install, "write_shortcut", side_effect=windows.write_shortcut), \
                patch(stage_install, "read_shortcut_target",
                      side_effect=lambda path: windows.read(path, "target")) as target:
            own = verify_installer.CheckedShortcut(link, temp)
            data = own.put(temp / "other-copy")
            self.assertEqual(link.read_bytes(), data)
            target.side_effect = AssertionError("known by its bytes")
            self.assertTrue(own.is_ours())
            link.write_bytes(data[:7])  # stopped while it was written
            self.assertEqual((own.remove(), link.exists()), ("", False))
            self.assertEqual(own.remove(), "")

            target.side_effect = lambda path: windows.read(path, "target")
            windows.write_shortcut(link, temp / "install")  # Setup's, which this run made
            self.assertTrue(verify_installer.CheckedShortcut(link, temp).is_ours())
            windows.write_shortcut(link, self.root / "temp-of-another" / "install")
            theirs = link.read_bytes()
            with self.assertRaisesRegex(build_installer.InstallerError, "INSTALLER_VERIFY_REFUSED: .* appeared while"):
                own.put(temp / "other-copy")
            for answer in (lambda path: windows.read(path, "target"), lambda _path: "",
                           stage_install.InstallError("INSTALL_SHORTCUT_UNREADABLE: synthetic")):
                target.side_effect = answer
                self.assertEqual(own.remove(), f"{link} is not this check's and was left as it is")
            self.assertEqual(link.read_bytes(), theirs)

            def swapped(path: Path) -> str:
                """The person's takes the place of Setup's while its target is read."""
                was = windows.read(path, "target")
                link.write_bytes(theirs)
                return was

            windows.write_shortcut(link, temp / "install")
            target.side_effect = swapped
            self.assertEqual(own.remove(), f"{link} is not this check's and was left as it is")
            self.assertEqual(link.read_bytes(), theirs)

    def test_another_shortcut_name_is_the_one_that_is_looked_for(self) -> None:
        name = "Nakagawa Check"
        windows = self._stand_in("named", shortcut=name)
        real = windows.desktop / f"{verify_installer.DEFAULT_SHORTCUT_NAME}.lnk"
        real.write_bytes(b"the real one")
        code, _, err = self._check(windows, "--shortcut-name", name)
        self.assertEqual((code, err), (0, ""))
        self.assertEqual(self._left(windows), [real])
        self.assertEqual(real.read_bytes(), b"the real one")

        for place in ("desktop", "start_menu"):
            with self.subTest(place=place):
                windows = self._stand_in(f"named-{place}", shortcut=name)
                there = windows.link(getattr(windows, place))
                there.write_bytes(b"one of that name")
                code, _, err = self._check(windows, "--shortcut-name", name)
                self.assertEqual(code, 1)
                self.assertTrue(err.startswith("INSTALLER_VERIFY_REFUSED: "), err)
                self.assertEqual((windows.commands, there.read_bytes()), ([], b"one of that name"))


def _short_path(path: Path) -> str | None:
    """Windows' 8.3 short spelling of an existing path, or None when it cannot be read."""
    if sys.platform != "win32":
        return None
    import ctypes
    from ctypes import wintypes

    get_short = ctypes.windll.kernel32.GetShortPathNameW
    get_short.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
    get_short.restype = wintypes.DWORD
    buffer = ctypes.create_unicode_buffer(1024)
    written = get_short(str(path), buffer, len(buffer))
    return buffer.value if 0 < written < len(buffer) else None


def _pinned_compiler() -> Path | None:
    try:
        iscc: Path = build_installer.find_iscc()
        build_installer.verify_toolchain(iscc, _lock())
    except build_installer.InstallerError:
        return None
    return iscc


#: Set to 1 where the pinned compiler must be present (the hosted installer job): then a missing compiler fails
#: these tests instead of skipping them.
REQUIRE_COMPILER_ENV = "NK_INSTALLER_REQUIRE_COMPILER"
_RUN_COMPILER_TESTS = os.name == "nt" and (os.environ.get(REQUIRE_COMPILER_ENV) == "1" or _pinned_compiler() is not None)
_NO_COMPILER = "the pinned Inno Setup is not installed (SKIP, not a pass)"


def _player_package(package: Path) -> None:
    """A minimal package whose player is a real Windows program, so the script compiles."""
    for name, data in (("bin/runtime-manifest.json", b"{}"), ("LICENSE", b"licence"), ("NOTICE.md", b"notice"), ("CREDITS.md", b"credits"), ("docs/README.md", b"readme")):
        path = package / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    shutil.copy(Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32" / "notepad.exe",
                package / "bin" / "nakagawa_player.exe")
    stage_install.write_sha256sums(package)


@unittest.skipUnless(_RUN_COMPILER_TESTS, _NO_COMPILER)
class RealCompilerTests(unittest.TestCase):
    """Compile the real script with the pinned compiler: two builds are byte-identical, and the file times follow the epoch."""

    def test_the_script_compiles_and_the_bytes_do_not_depend_on_the_path_or_the_clock(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            package = root / "package"
            _player_package(package)
            moved = root / "elsewhere" / "copy"
            shutil.copytree(package, moved)
            for path in moved.rglob("*"):
                os.utime(path, (4_000_000_000, 4_000_000_000))
            digests = []
            for index, source in enumerate((package, moved)):
                summary = build_installer.build_installer(source, "0.0.2", root / f"out{index}",
                                                          source_date_epoch=1793900000, verify_runtime=lambda _bin: None)
                digests.append(summary["sha256"])
            self.assertEqual(digests[0], digests[1])
            later = build_installer.build_installer(package, "0.0.2", root / "out-later", source_date_epoch=1793900000 + 86400,
                                                    verify_runtime=lambda _bin: None)
            self.assertNotEqual(later["sha256"], digests[0])


@unittest.skipUnless(_RUN_COMPILER_TESTS, _NO_COMPILER)
class RealInterruptedUpgradeTests(unittest.TestCase):
    """The script's own ``[Files]`` lines in a Setup that only copies: no uninstall entry, shortcut or ``[Code]``."""

    def test_an_interrupted_upgrade_keeps_the_previous_list_until_every_file_is_copied(self):
        with tempfile.TemporaryDirectory(prefix="nk-installer-interrupt-") as temp:
            root = Path(temp)
            package = root / "package"
            _player_package(package)
            script = root / "copy-only.iss"
            script.write_text(
                "[Setup]\nAppName=Nakagawa copy-only test\nAppVersion=1\nDefaultDirName={autopf}\\" "nakagawa-copy-only-test\n"
                "PrivilegesRequired=lowest\nUninstallable=no\nCloseApplications=no\nOutputBaseFilename=copy-only\n"
                "[Files]\n" + "\n".join(_files_lines(SCRIPT.read_text(encoding="utf-8"))) + "\n", encoding="utf-8")
            compiled = subprocess.run([str(build_installer.find_iscc()), "/Q", f"/DPackageDir={package}", f"/O{root}",
                                       str(script)], capture_output=True, text=True, timeout=120, check=False)
            self.assertEqual(compiled.returncode, 0, compiled.stdout + compiled.stderr)

            app = root / "app"
            player = app / "bin" / "nakagawa_player.exe"
            player.parent.mkdir(parents=True)
            for path in (player, app / "LICENSE", app / build_installer.SUMS_NAME):
                path.write_bytes(b"previous")
            command = [str(root / "copy-only.exe"), "/VERYSILENT", "/SUPPRESSMSGBOXES", "/CURRENTUSER", "/NORESTART",
                       "/SP-", f"/DIR={app}"]
            # On Windows an open file cannot be replaced, so Setup stops at the player with other files copied.
            with player.open("rb"):
                stopped = subprocess.run(command, timeout=120, check=False)
            self.assertNotEqual(stopped.returncode, 0)
            self.assertEqual((app / "LICENSE").read_bytes(), b"licence")
            self.assertEqual((app / build_installer.SUMS_NAME).read_bytes(), b"previous")

            self.assertEqual(subprocess.run(command, timeout=120, check=False).returncode, 0)
            self.assertEqual(verify_installer.compare_installed(package, app), [])


def _junction(target: Path, link: Path) -> None:
    import _winapi  # Windows only; a junction needs no privilege, unlike a symbolic link
    # The repository's mypy run checks with Linux's stubs, which lack this Windows-only function.
    _winapi.CreateJunction(str(target), str(link))  # type: ignore[attr-defined,unused-ignore]


def _is_link(path: Path) -> bool:
    return path.is_symlink() or path.is_junction()


def _sums_line(path: Path, name: str) -> str:
    return f"{build_installer.sha256_file(path)}  {name}\n"


@unittest.skipUnless(_RUN_COMPILER_TESTS, _NO_COMPILER)
class RealProbeTests(unittest.TestCase):
    """The script's own delete routines, compiled with the test-only ``TestProbe`` hook and run on temp folders.

    The probe Setup runs one routine on the folder it is given and exits before its wizard, so nothing is installed:
    no program folder, shortcut or uninstall entry, and nothing under the real ``%LOCALAPPDATA%\\Nakagawa``. It is
    started without ``/SILENT``: if the hook were ever missing, Setup would only show its wizard (the timeout ends
    it), never install."""

    probe: Path
    root: Path
    outside: Path

    @classmethod
    def setUpClass(cls):
        cls._temp = tempfile.TemporaryDirectory(prefix="nk-installer-probe-")
        root = Path(cls._temp.name)
        _player_package(root / "package")
        summary = build_installer.build_installer(
            root / "package", "0.0.2", root / "out", source_date_epoch=1793900000, verify_runtime=lambda _bin: None,
            extra_defines={"TestProbe": "1", "ShortcutName": "Nakagawa Recomp installer probe"})
        cls.probe = Path(summary["installer"])

    @classmethod
    def tearDownClass(cls):
        cls._temp.cleanup()

    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="nk-installer-probe-case-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.outside = self.root / "outside"
        self.outside.mkdir()

    def run_probe(self, probe: str, *, installer: Path | None = None, **params: Path | str) -> None:
        done = self.root / f"done-{probe}.txt"
        done.unlink(missing_ok=True)
        command = [str(installer or self.probe), f"/PROBE={probe}", *(f"/{name}={value}" for name, value in params.items()),
                   f"/DONE={done}"]
        process = subprocess.Popen(command)
        try:
            process.wait(timeout=120)
        except subprocess.TimeoutExpired:
            subprocess.run(["taskkill", "/T", "/F", "/PID", str(process.pid)], capture_output=True, check=False)
            self.fail("the probe did not exit: Setup was built without its TestProbe hook (nothing was installed)")
        self.assertEqual(done.read_text(encoding="utf-8"), probe)  # the routine ran; not a vacuous pass

    def test_uninstall_credential_probe_uses_consent_identity_and_error(self):
        for name, post, confirmed, silent, code in (
            ("wrong-step", "0", "1", "0", "0"),
            ("unchecked", "1", "0", "0", "0"),
            ("silent", "1", "1", "1", "0"),
            ("removed", "1", "1", "0", "0"),
            ("already-absent", "1", "1", "0", "1168"),
            ("failed", "1", "1", "0", "5"),
        ):
            with self.subTest(case=name):
                root = self.root / name
                (root / "config").mkdir(parents=True)
                out = self.root / f"{name}.txt"
                self.run_probe("credential", ROOT=root, OUT=out, POST=post, CONFIRMED=confirmed,
                               SILENTCASE=silent, CODE=code)
                removed = post == confirmed == "1" and silent == "0"
                self.assertEqual((root / "config").exists(), not removed)
                self.assertEqual(out.exists(), removed)
                if removed:
                    lines = ["NakagawaRecomp/RetroAchievements 1 0"]
                    if code == "5":
                        lines.append("Could not remove the RetroAchievements credential (Windows error 5).")
                    self.assertEqual(out.read_text(encoding="utf-8").splitlines(), lines)

        renamed = self.root / "renamed-package"
        _player_package(renamed)
        with unittest.mock.patch.dict(os.environ, {"NK_APP_NAME": "Probe Player", "NK_APP_ID": "Probe.Player"}):
            summary = build_installer.build_installer(
                renamed, "0.0.2", self.root / "renamed-out", source_date_epoch=1793900000,
                verify_runtime=lambda _bin: None, extra_defines={"TestProbe": "1"})
        data = self.root / "renamed-data"
        (data / "config").mkdir(parents=True)
        out = self.root / "renamed.txt"
        self.run_probe("credential", installer=Path(summary["installer"]), ROOT=data, OUT=out)
        self.assertFalse((data / "config").exists())
        self.assertEqual(out.read_text(encoding="utf-8").splitlines(), ["ProbePlayer/RetroAchievements 1 0"])

    def test_the_uninstall_page_names_the_folder_that_stays(self):
        out = self.root / "heading.txt"
        app = self.root / "app"
        root = self.root / "local" / "Nakagawa"
        (app / "bin").mkdir(parents=True)
        (app / "bin" / "portable.txt").touch()  # the marker alone: no data was kept there yet
        self.run_probe("heading", APP=app, ROOT=root, OUT=out)
        self.assertEqual(out.read_text(encoding="utf-8"),
                         f"This removes the program. Your imported games, saves and settings stay in {root} unless you "
                         "tick the box below.")
        (app / "bin" / "data").mkdir()
        self.run_probe("heading", APP=app, ROOT=root, OUT=out)
        self.assertEqual(out.read_text(encoding="utf-8"),
                         f"This removes the program. Your games, saves and settings in {app / 'bin' / 'data'} stay. "
                         f"The box below is only about those in {root}.")

    def same_path(self, a: str, b: str) -> str:
        out = self.root / "samepath.txt"
        out.unlink(missing_ok=True)
        self.run_probe("samepath", A=Path(a), B=Path(b), OUT=out)
        return out.read_text(encoding="utf-8")

    def test_a_short_and_a_long_spelling_of_one_path_are_the_same_path(self):
        # The upgrade leg on a hosted runner: /DIR= under the short RUNNER~1, the shortcut's target in long form.
        folder = self.root / "longfoldername-for-a-short-name"
        player = folder / "bin" / "nakagawa_player.exe"
        player.parent.mkdir(parents=True)
        player.write_bytes(b"player")
        other = self.root / "other-copy" / "bin" / "nakagawa_player.exe"
        other.parent.mkdir(parents=True)
        other.write_bytes(b"player")
        short = _short_path(player)
        if short is None or short.lower() == str(player).lower():
            self.skipTest("this volume makes no 8.3 short names (SKIP, not a pass)")
        self.assertEqual(self.same_path(short, str(player)), "same")
        self.assertEqual(self.same_path(str(player).upper(), str(player)), "same")
        self.assertEqual(self.same_path(str(_short_path(folder)) + "\\", str(folder)), "same")
        self.assertEqual(self.same_path(str(other), str(player)), "different")
        self.assertEqual(self.same_path(short, str(other)), "different")

    def _outside(self, name: str, text: str = "keep me") -> Path:
        path = self.outside / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
        return path

    def _data_root(self) -> Path:
        base = self.root / "local" / "Nakagawa"
        for name in verify_installer.USER_DATA_FOLDERS:
            (base / name).mkdir(parents=True)
            (base / name / "file.txt").write_text(name, encoding="utf-8")
        (base / "data" / "library" / "deep").mkdir(parents=True)
        (base / "data" / "library" / "deep" / "save.bin").write_bytes(b"save")
        (base / "other").mkdir()
        (base / "other" / "untouched.txt").write_text("not a data folder", encoding="utf-8")
        (base / "saves-backup-20261222-101112").mkdir()  # what a factory reset leaves beside the folder it moved
        (base / "saves-backup-20261222-101112" / "save.bin").write_bytes(b"backup")
        return base

    def test_the_data_delete_removes_junctions_as_links_and_read_only_files(self):
        base = self._data_root()
        kept = self._outside("keep/target.txt")
        _junction(kept.parent, base / "saves" / "linked")
        cache_kept = self._outside("cache-target/cache.bin")
        (base / "cache" / "file.txt").unlink()
        (base / "cache").rmdir()
        _junction(cache_kept.parent, base / "cache")  # a data folder that is itself a junction
        read_only = base / "saves" / "slot.bin"
        read_only.write_bytes(b"slot")
        os.chmod(read_only, 0o444)
        portable = self.root / "local" / "Nakagawa portable" / "bin" / "data" / "saves" / "save.bin"
        portable.parent.mkdir(parents=True)  # a data root of its own, beside the default one
        portable.write_bytes(b"portable")
        self.run_probe("userdata", ROOT=base)
        for name in ("config", "data", "logs", "saves"):
            with self.subTest(name):
                self.assertFalse(os.path.lexists(base / name))
        self.assertTrue(_is_link(base / "cache"))  # neither followed nor deleted
        self.assertEqual(cache_kept.read_text(encoding="utf-8"), "keep me")
        self.assertEqual(kept.read_text(encoding="utf-8"), "keep me")
        self.assertEqual((base / "other" / "untouched.txt").read_text(encoding="utf-8"), "not a data folder")
        self.assertEqual((base / "saves-backup-20261222-101112" / "save.bin").read_bytes(), b"backup")
        self.assertEqual(portable.read_bytes(), b"portable")

    def test_the_data_delete_removes_symbolic_links_as_links(self):
        base = self._data_root()
        file_target = self._outside("file.txt")
        folder_target = self._outside("folder/inside.txt").parent
        try:
            os.symlink(file_target, base / "logs" / "file-link.txt")
            os.symlink(folder_target, base / "config" / "folder-link", target_is_directory=True)
        except OSError:
            self.skipTest("this account cannot make a symbolic link (SKIP, not a pass)")
        self.run_probe("userdata", ROOT=base)
        self.assertFalse(os.path.lexists(base / "logs"))
        self.assertFalse(os.path.lexists(base / "config"))
        self.assertEqual(file_target.read_text(encoding="utf-8"), "keep me")
        self.assertEqual((folder_target / "inside.txt").read_text(encoding="utf-8"), "keep me")

    def test_the_data_delete_reports_a_locked_folder_and_the_remaining_root(self):
        base = self._data_root()
        locked = base / "saves" / "slot.bin"
        locked.write_bytes(b"slot")
        outcome = self.root / "delete-outcome.txt"
        # On Windows a regular open file handle does not share delete access.
        with locked.open("rb"):
            self.run_probe("userdata", ROOT=base, OUT=outcome)
            self.assertEqual(locked.read_bytes(), b"slot")
        self.assertTrue(outcome.is_file(), "the deletion outcome was not reported")
        self.assertEqual(
            outcome.read_text(encoding="utf-8"),
            "Some of your data couldn't be deleted: saves. You can delete it yourself.\n"
            f"Still there: {base}",
        )
        for name in ("config", "data", "cache", "logs"):
            self.assertFalse((base / name).exists(), name)

        # After the lock is released, the backup outside the five folders is kept by design.
        backup = base / "other" / "untouched.txt"
        self.run_probe("userdata", ROOT=base, OUT=outcome)
        self.assertFalse((base / "saves").exists())
        self.assertEqual(backup.read_text(encoding="utf-8"), "not a data folder")
        self.assertEqual(outcome.read_text(encoding="utf-8"), "")

    def test_the_data_delete_does_nothing_through_a_linked_root(self):
        real = self.outside / "real-root"
        (real / "config").mkdir(parents=True)
        (real / "config" / "settings.json").write_text("{}", encoding="utf-8")
        (self.root / "local").mkdir()
        _junction(real, self.root / "local" / "Nakagawa")
        self.run_probe("userdata", ROOT=self.root / "local" / "Nakagawa")
        self.assertEqual((real / "config" / "settings.json").read_text(encoding="utf-8"), "{}")

    def _upgrade_tree(self) -> tuple[Path, Path]:
        """An install folder after the new files were copied, and the previous install's manifest."""
        app = self.root / "app"
        files = {"bin/nakagawa_player.exe": b"new player", "bin/kept.dll": b"kept", "LICENSE": b"licence"}
        for name, data in files.items():
            (app / name).parent.mkdir(parents=True, exist_ok=True)
            (app / name).write_bytes(data)
        (app / "SHA256SUMS.txt").write_text("".join(_sums_line(app / name, name) for name in sorted(files)),
                                            encoding="utf-8", newline="\n")
        old = {"bin/dropped.dll": b"dropped", "bin/edited.txt": b"as installed",
               "dropped-folder/nested/old.txt": b"old"}
        for name, data in old.items():
            (app / name).parent.mkdir(parents=True, exist_ok=True)
            (app / name).write_bytes(data)
        lines = [_sums_line(app / name, name) for name in sorted(old)]
        lines.append(f"{'0' * 64}  bin/nakagawa_player.exe\n")  # the older player: overwritten, never deleted
        lines.append(_sums_line(app / "bin" / "kept.dll", "BIN/Kept.DLL"))  # names compare without case
        (app / "bin" / "edited.txt").write_bytes(b"changed by the person")
        linked = self._outside("linked-target/old.txt", "behind a link")
        _junction(linked.parent, app / "linked")
        lines.append(_sums_line(linked, "linked/old.txt"))
        for name in verify_installer.PERSON_FILES:
            (app / name).parent.mkdir(parents=True, exist_ok=True)
            (app / name).write_bytes(b"mine")
        old_sums = self.root / "previous-SHA256SUMS.txt"
        old_sums.write_text("".join(lines), encoding="utf-8", newline="\n")
        return app, old_sums

    def test_an_upgrade_removes_only_dropped_unchanged_files_and_their_emptied_folders(self):
        app, old_sums = self._upgrade_tree()
        self.run_probe("upgrade", ROOT=app, OLDSUMS=old_sums)
        self.assertFalse((app / "bin" / "dropped.dll").exists())
        self.assertFalse((app / "dropped-folder").exists())
        self.assertEqual((app / "bin" / "edited.txt").read_bytes(), b"changed by the person")
        self.assertEqual((app / "bin" / "kept.dll").read_bytes(), b"kept")
        self.assertEqual((app / "bin" / "nakagawa_player.exe").read_bytes(), b"new player")
        self.assertTrue((app / "SHA256SUMS.txt").is_file())
        self.assertTrue(_is_link(app / "linked"))
        self.assertEqual((self.outside / "linked-target" / "old.txt").read_text(encoding="utf-8"), "behind a link")
        for name in verify_installer.PERSON_FILES:
            with self.subTest(name):
                self.assertEqual((app / name).read_bytes(), b"mine")

    #: A bad old-list line and the file it would name if Windows resolved it, carrying that file's real digest:
    #: each must make the whole list unused, so nothing at all is deleted.
    BAD_LINES = {
        "../outside.txt": "notes.txt",
        "C:/Windows/notepad.exe": "notes.txt",
        "bin//x": "notes.txt",
        "bin\\x": "notes.txt",
        "/notes.txt": "notes.txt",
        "notes.txt/": "notes.txt",
        "./notes.txt": "notes.txt",
        "bin/./dropped.dll": "bin/dropped.dll",
        "bin/../notes.txt": "notes.txt",
        # The person's portable data, in any case and through the aliases Windows strips.
        "bin/data/save.bin": "bin/data/save.bin",
        "BIN/Data/Save.bin": "bin/data/save.bin",
        "bin/data./save.bin": "bin/data/save.bin",
        "bin/data /save.bin": "bin/data/save.bin",
        "bin/data": "bin/data/save.bin",
        "bin/portable.txt": "bin/portable.txt",
        "Bin/PORTABLE.TXT": "bin/portable.txt",
        "bin/portable.txt.": "bin/portable.txt",
        "bin/portable.txt ": "bin/portable.txt",
        "bin/portable.txt..": "bin/portable.txt",
        "bin/PORTAB~1.TXT": "bin/portable.txt",
        # Setup's own top-level files.
        "unins000.exe": "unins000.exe",
        "UNINS000.DAT": "unins000.dat",
        "unins000.exe.": "unins000.exe",
        "SHA256SUMS.txt": "SHA256SUMS.txt",
        "sha256sums.TXT": "SHA256SUMS.txt",
        # Wildcards, streams, reserved and control characters.
        "bin/*.dll": "bin/dropped.dll",
        "bin/dropped?dll": "bin/dropped.dll",
        "bin/dropped.dll:stream": "bin/dropped.dll",
        "bin/<dropped>.dll": "bin/dropped.dll",
        "bin/\"dropped\".dll": "bin/dropped.dll",
        "bin/dropped|.dll": "bin/dropped.dll",
        "bin/drop\tped.dll": "bin/dropped.dll",
        "bin/drop\x01ped.dll": "bin/dropped.dll",
        "bin/drop\x7fped.dll": "bin/dropped.dll",
    }

    def test_an_upgrade_uses_no_manifest_with_a_bad_line(self):
        for bad, target_name in self.BAD_LINES.items():
            with self.subTest(bad):
                app, old_sums = self._upgrade_tree()
                try:
                    for own in ("unins000.exe", "unins000.dat"):
                        (app / own).write_bytes(b"Setup's own " + own.encode())
                    target = app / target_name
                    before = target.read_bytes()
                    with old_sums.open("a", encoding="utf-8", newline="\n") as stream:
                        stream.write(_sums_line(target, bad))
                    self.run_probe("upgrade", ROOT=app, OLDSUMS=old_sums)
                    self.assertTrue(target.is_file(), f"{target_name} was deleted")
                    self.assertEqual(target.read_bytes(), before)
                    self.assertTrue((app / "bin" / "dropped.dll").is_file(), "the list was used")
                finally:
                    shutil.rmtree(app)  # a junction inside is removed as a link
                    shutil.rmtree(self.outside / "linked-target")

    def test_an_upgrade_without_a_new_manifest_deletes_nothing(self):
        app, old_sums = self._upgrade_tree()
        (app / "SHA256SUMS.txt").unlink()
        self.run_probe("upgrade", ROOT=app, OLDSUMS=old_sums)
        self.assertEqual((app / "bin" / "dropped.dll").read_bytes(), b"dropped")


if __name__ == "__main__":
    unittest.main()
