# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""The failure-code taxonomy and everything that emits a code agree.

``assets/failure_codes.json`` is the machine-readable list, ``docs/FAILURE_CODES.md`` explains
each code, and the emitters are the bring-up (``nk_cli.py``, ``title_qualification.py``), the
tool routes, game-file staging, built-in decryption, the disc checks, the player's problem
report and the library tools. Each test reads the emitter's source, so a code added anywhere
without its entry fails here. ``CitedRecordTests`` holds the PSP records that sources and pages
cite to their rows in the same way.
"""

from __future__ import annotations

import ast
import functools
import json
import re
import sys
import unittest
from collections.abc import Iterator
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / "tools"
sys.path.insert(0, str(TOOLS))

from nk_core import decrypt_tool  # noqa: E402
import hle_sources  # noqa: E402

REGISTRY = json.loads((ROOT / "assets" / "failure_codes.json").read_text(encoding="utf-8"))
DOC = (ROOT / "docs" / "FAILURE_CODES.md").read_text(encoding="utf-8")
CODE = re.compile(r"^[A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+$")
#: Any quoted all-caps literal of the registry's shape, with or without an underscore.
C_CODE = re.compile(r'"([A-Z][A-Z0-9_]*[A-Z0-9])"')


#: A C lookup-table row ``{"CODE", "text"}``, such as the player's badge table: it names a code
#: without emitting it.
C_TABLE_ROW = re.compile(r'\{\s*"[A-Z][A-Z0-9_]*"\s*,\s*"[^"\n]*"\s*\}')


def _emitted_literals(path: Path, text: str) -> set[str]:
    """The quoted all-caps literals in an emitter source, leaving out C lookup-table rows."""
    if path.suffix in (".c", ".h"):
        text = C_TABLE_ROW.sub("", text)
    return set(re.findall(r"[\"']([A-Z][A-Z0-9_]*)[\"']", text))


def codes_in(*vocabularies: str) -> set[str]:
    return {code for code, entry in REGISTRY["codes"].items()
            if set(entry["in"]) & set(vocabularies)}


def _tree(relative: str) -> ast.Module:
    return ast.parse((ROOT / relative).read_text(encoding="utf-8"))


def _values(node: ast.AST | None) -> set[str]:
    """The code constants an expression can evaluate to (not the ones it only compares)."""
    if isinstance(node, ast.Constant) and isinstance(node.value, str) and CODE.match(node.value):
        return {node.value}
    if isinstance(node, ast.IfExp):
        return _values(node.body) | _values(node.orelse)
    if isinstance(node, ast.BoolOp):
        return set().union(*(_values(value) for value in node.values))
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) \
            and node.func.attr == "get" and isinstance(node.func.value, ast.Dict):
        # {kind: code, ...}.get(kind, default)
        found = set().union(*(_values(value) for value in node.func.value.values))
        return found | (_values(node.args[1]) if len(node.args) > 1 else set())
    return set()


def _assigned(tree: ast.Module, names: set[str], keys: set[str], calls: dict[str, int],
              keywords: set[str]) -> set[str]:
    """Codes a module assigns to ``names``, stores under ``keys`` or passes to ``calls``."""
    found: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Call):
            func = node.func
            name = func.id if isinstance(func, ast.Name) else getattr(func, "attr", None)
            if name in calls and len(node.args) > calls[name]:
                found |= _values(node.args[calls[name]])
            for keyword in node.keywords:
                if keyword.arg in keywords:
                    found |= _values(keyword.value)
        elif isinstance(node, ast.Dict):
            for key, value in zip(node.keys, node.values, strict=True):
                if isinstance(key, ast.Constant) and key.value in keys:
                    found |= _values(value)
        elif isinstance(node, (ast.Assign, ast.AnnAssign)):
            assigned_value = node.value
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            for target in targets:
                if isinstance(target, ast.Name) and target.id in names:
                    found |= _values(assigned_value)
                elif isinstance(target, ast.Subscript) and isinstance(target.slice, ast.Constant) \
                        and target.slice.value in keys:
                    found |= _values(assigned_value)
                elif isinstance(target, ast.Tuple):
                    for index, element in enumerate(target.elts):
                        if isinstance(element, ast.Name) and element.id in names:
                            found |= _values(
                                assigned_value.elts[index]
                                if isinstance(assigned_value, ast.Tuple)
                                else assigned_value
                            )
    return found


def _module_dict(tree: ast.Module, name: str) -> ast.Dict:
    for node in tree.body:
        value: ast.expr | None
        if isinstance(node, ast.Assign):
            targets = node.targets
            value = node.value
        elif isinstance(node, ast.AnnAssign):
            targets = [node.target]
            value = node.value
        else:
            continue
        if any(isinstance(target, ast.Name) and target.id == name for target in targets):
            assert isinstance(value, ast.Dict), name
            return value
    raise AssertionError(f"{name} is not a module-level dict")


def _c_function(relative: str, name: str) -> str:
    return _c_body((ROOT / relative).read_text(encoding="utf-8"), name, relative)


def _c_block(text: str, start: int) -> str:
    """The braced block that opens at or after ``start``."""
    depth = 0
    for index in range(text.index("{", start), len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[start:index + 1]
    raise AssertionError("unbalanced block")


def _c_body(text: str, name: str, relative: str) -> str:
    start = re.search(rf"^[A-Za-z_][\w \t*]*\b{re.escape(name)}\s*\([^;{{]*\)\s*\{{", text, re.M)
    assert start, f"{name} not found in {relative}"
    depth, index = 0, start.end() - 1
    for index in range(start.end() - 1, len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            break
    return text[start.start():index + 1]


#: Python modules whose exceptions carry a route code (the ``route`` vocabulary).
ROUTE_SOURCES = (
    "tools/nk_cli.py", "tools/title_codegen_plan.py", "tools/package_notices.py",
    "tools/imports.py", "tools/psp_import_table.py", "tools/analyze.py", "tools/codegen.py",
    "tools/nk_core/iso_inspect.py", "tools/nk_core/n3ds_export.py",
)
ROUTE_EXCEPTIONS = {
    "PackageRouteError": 0, "ImportTableError": 0, "ExperimentalModuleIntakeError": 0,
    "ExperimentalProfileBuildError": 0, "N3dsExportError": 0,
}

#: Player and core sources whose literals the problem report can show.
PLAYER_SOURCES = (
    sorted(str(path.relative_to(ROOT).as_posix()) for path in (ROOT / "src" / "player").glob("*.c"))
    + ["src/core/nk_launch.c", "src/core/nk_disc_expand.c", "src/core/nk_disc_expand.h",
       "src/core/nk_psp_crypto.c", "src/core/nk_iso.c", "src/core/nk_memstick_layout.c"]
)
#: Uppercase literals in those sources that are not failure codes.
PLAYER_NOT_CODES = {
    # preflight check names (the bring-up report's preflight_checks[].code)
    "AUDIO_OUTPUT", "DATA_ROOT", "DISC_SFO", "GAME_BUILD", "GUEST_MODULES", "RUNTIME_PACKAGE", "SYSTEM_FONTS",
    "TITLE_PROFILE",
    # countries that write Traditional Chinese (player_device_language)
    "HK", "MO", "TW",
    # PARAM.SFO keys, disc folders and placeholders
    "DISC_ID", "DISC_VERSION", "PSP_GAME", "SAVEDATA_PARAMS",
    # the success status of a decrypt (nk_psp_status_name for NK_PSP_OK)
    "VALIDATED_DECRYPTED",
    # how a disc check ended, in the player's DISC_CHECK log line (NkDiscVerifyResult)
    "READ_FAILED", "LIST_UNUSABLE",
    # gamepad and pointer names, UI actions and the UI test harness's tokens
    "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT", "DPAD_UP", "LEFT_SHOULDER", "RIGHT_SHOULDER",
    "MOUSE_DOWN", "MOUSE_UP", "MOUSE_X1", "MOUSE_X1_DOWN", "MOUSE_X1_UP", "OPEN_FOLDER",
    "AC_BACK", "TOUCH_DOWN", "TOUCH_UP",
    "ASSERT_GAME_RUNNING", "GAME_STOPPING", "DROP_BEGIN", "DROP_COMPLETE", "FOCUS_GAINED", "FOCUS_LOST",
    "INVALIDATE_PACKAGE_CACHE", "RENDER_DEVICE_RESET", "WINDOW_EXPOSED", "WINDOW_MINIMIZED",
    "WINDOW_RESTORED", "MODAL_EXPOSE", "FAIL_JOB_WITH_RETURN", "FINISH_JOB_WITH_RETURN",
    "QUEUE_BEHIND_BUILD_CHECK", "SYNC_DURING_BUILD_CHECK", "SETTINGS_WRITABLE",
    "PICK_CANCEL", "CONTENT_RELEASE",
    "DISPLAY_SCALE_CHANGED", "KEY_DOWN", "KEY_UP", "PAD_DPAD_DOWN", "KEY_RETURN", "MODAL_EXPOSE_AFTER_RETURN", "KEY_RIGHT",
    "MODAL_EXPOSE_AFTER_RIGHT", "KEY_CTRL_F", "KEY_CTRL_V", "START_OTHER_PACKAGE_BUILD",
    "END_OTHER_PACKAGE_BUILD", "FINISH_ORIGINAL_BUILD", "PICK_HOLD", "PICK_HELD", "RELEASE_REMOVAL",
    "RELEASE_BUILD_DISC", "WITH_NEXT", "WINDOW_AWAY",
    # an environment variable the package builder reads to find the MSYS2 UCRT64 bin, and the
    # one it removes from a release-bundle build's environment (#4199)
    "MSYS_PATH", "VK_SDK_PATH",
    # the variables a package build on an Android device hands its child: the compiler, and the
    # SDL3 headers and libraries the title links against (#4900)
    "CC", "ANDROID_SDL3_INCLUDE", "ANDROID_SDL3_TTF_INCLUDE", "ANDROID_SDL3_LIBDIR",
    # cover art: fetch status names (nk_cover_art_status_name), which the developer log carries
    # and the problem report does not
    "INVALID_PNG", "IO_ERROR", "NOT_FOUND", "NO_MATCH", "OWN_PICTURE", "REDIRECT_REFUSED",
    "TOO_LARGE", "UNCHANGED", "UNREACHABLE",
    # Check online features (#4759): the detail under a line that failed, on that page only
    "CUT_SHORT", "CUT_SHORT_OR_TOO_LARGE", "NOT_A_PICTURE", "NOT_REACHED", "OTHER_HOST", "UNREADABLE",
    # Remove build tools with no download folder: a success the Settings notice words itself
    # (#4798); it never reaches the problem report
    "TOOLS_NOT_DOWNLOADED",
    # the bundled licence document the licence viewer opens (player_state.c); a file name, not a code
    "LICENSE",
    # single words. Keyboard keys, gamepad buttons and labels, and the UI test harness's tokens
    "ALT", "BACK", "BACKSPACE", "BKSP", "CLOSE", "CREATE", "CTRL", "DEL", "DOWN", "EAST", "END",
    "ESCAPE", "EXTRA", "F1", "F11", "F12", "GUIDE", "HOME", "INS", "L1", "L2", "L3", "LB", "LEFT",
    "LS", "LT", "NONE", "NORTH", "P1", "P2", "P3", "P4", "PAGEDOWN", "PAGEUP", "QUIT", "R1", "R2",
    "R3", "RB", "RETURN", "RIGHT", "RS", "RT", "SHIFT", "SLASH", "SOUTH", "SPACE", "START", "TAB",
    "TOUCH", "UP", "VIEW", "WEST", "ZL", "ZR",
    # preflight check names
    "EXECUTABLE", "EXPERIMENTAL",
    # runtime-package and cover-art status words, a disc check's result and the package
    # builder's event statuses, none of them a problem-report code
    "OK", "MISSING", "STALE", "INCOMPATIBLE", "UNKNOWN", "UNSUPPORTED", "HASHED", "RUNNING",
    "PASS", "FAIL",
    # Discord RPC event names and the HTTP methods (RetroAchievements' requests are POSTs)
    "READY", "ERROR", "GET", "POST",
    # environment variables without a project prefix
    "APPDATA", "COMPUTERNAME", "HOSTNAME", "PATH", "PYTHON", "USER", "USERNAME", "USERPROFILE",
    # the second half of an environment variable's name: nk_launch.c writes SR_CHEATS_FILE and
    # SR_CHEATS_CHOICES as two adjacent literals, the markers it looks for in a package's
    # executable; SR_ADHOC_CROSS_PLAY is split across adjacent literals the same way
    "FILE", "CHOICES", "CROSS_PLAY",
    # the word the launcher's output relay looks for in a game's output line (#3750)
    "BOOT_EVENT",
    # why a game's process on Android ended before the game ran, recorded beside its exit status 127
    # (TitleLibrary.StartFailure); the card shows a sentence for each (player_early_exit_details)
    "LIBRARY", "ENTRY", "PROCESS", "STICK",
    # disc folders, PARAM.SFO keys, module and folder names, file magic and disc-format names
    "EXTRACTED", "KMODULE", "PPSSPP", "SYSDIR", "TEST", "TITLE", "USRDIR", "CD001", "CISO", "CSO",
    "ELF", "IHDR", "ZISO", "ZSO",
    # PNG chunk names of the UI test's synthetic sample badges (player_ui_test.c)
    "IDAT", "IEND",
    # nk_memstick_layout.c: folder names, single letters, Windows device names, success codes
    "A", "COM", "GAME", "LPT", "PSP", "SAVEDATA", "Z",
    "BRING_IN_OK", "SAVES_CLAIMS_OK", "SAVES_LAYOUT_OK", "SAVES_OWNERSHIP_OK",
    # nk_iso.c: the disc reader's named refusals (printed as notes by the runtime reader, never a
    # problem-report code) and the two-letter Rock Ridge / SUSP entry signatures it parses
    "ISO_CE_CYCLE", "ISO_CE_RANGE", "ISO_CE_READ", "ISO_DESCRIPTOR_READ", "ISO_JOLIET_ROOT",
    "ISO_MALFORMED_DESCRIPTOR", "ISO_MALFORMED_SUSP", "ISO_NO_MEMORY", "ISO_RR_NAME",
    "ISO_SUSP_CHAIN_TOO_LONG", "CE", "ER", "NM", "SL", "SP", "ST",
}
#: Environment variable names.
PLAYER_NOT_CODE_PREFIXES = ("NK_", "SR_", "XDG_", "NAKAGAWA_", "PLAYER_UI_TEST_")
#: Windows reserved device names (the player refuses them as file names) and disc IDs.
PLAYER_NOT_CODE_PATTERN = re.compile(r"^(?:CON|PRN|AUX|NUL|COM[0-9]|LPT[0-9]|[A-Z]{4}[0-9]{5})$")


class RegistryShapeTests(unittest.TestCase):
    def test_every_code_has_one_known_stage_and_known_places(self) -> None:
        stages = REGISTRY["stages"]
        self.assertEqual(stages, ["inspect", "decrypt", "import", "analyze", "codegen", "compile",
                                  "package", "run", "host"])
        self.assertEqual(set(REGISTRY["report_stages"]) - set(stages), set())
        for code, entry in REGISTRY["codes"].items():
            with self.subTest(code=code):
                self.assertRegex(code, r"^[A-Z][A-Z0-9_]*[A-Z0-9]$")
                self.assertIn(entry["stage"], stages)
                self.assertTrue(entry["in"])
                self.assertLessEqual(set(entry["in"]), set(REGISTRY["vocabularies"]))
        self.assertEqual(set(REGISTRY["retired"]) & set(REGISTRY["codes"]), set(),
                         "a retired code is never reused")

    def test_no_code_is_an_unclassified_bucket(self) -> None:
        for code in REGISTRY["codes"]:
            self.assertNotIn("UNCLASSIFIED", code)


class DocumentTests(unittest.TestCase):
    def _rows(self) -> dict[str, tuple[str, list[str]]]:
        rows: dict[str, tuple[str, list[str]]] = {}
        stage = None
        for line in DOC.splitlines():
            heading = re.match(r"^## (\S+)$", line)
            if heading:
                stage = heading.group(1) if heading.group(1) in REGISTRY["stages"] else None
                continue
            row = re.match(r"^\| `([A-Z][A-Z0-9_]*)` \| ([a-z, ]+) \| (.+) \|$", line)
            if stage and row:
                code, where, meaning = row.groups()
                self.assertNotIn(code, rows, f"{code} is listed twice")
                self.assertTrue(meaning.strip(), code)
                rows[code] = (stage, [place.strip() for place in where.split(",")])
        return rows

    def test_the_document_lists_every_code_with_its_stage_and_places(self) -> None:
        documented = self._rows()
        registered = {code: (entry["stage"], entry["in"])
                      for code, entry in REGISTRY["codes"].items()}
        self.assertEqual(sorted(set(registered) - set(documented)), [], "missing from the doc")
        self.assertEqual(sorted(set(documented) - set(registered)), [], "missing from the JSON")
        for code, row in documented.items():
            self.assertEqual(row, registered[code], code)

    def test_the_document_lists_every_stop_boundary(self) -> None:
        section = DOC.split("## Stop boundaries", 1)[1].split("\n## ", 1)[0]
        documented = dict(re.findall(r"^\| `([a-z0-9<>-]+)` \| (\d+|—) \|", section, re.M))
        boundaries = REGISTRY["stop_boundaries"]
        expected = {name: str(entry["issue"] or "—") for name, entry in boundaries["names"].items()}
        expected.update({prefix + "<name>": str(entry["issue"] or "—")
                         for prefix, entry in boundaries["prefixes"].items()})
        self.assertEqual(documented, expected)


class BringupReportTests(unittest.TestCase):
    def test_the_report_schema_enum_is_the_report_vocabulary(self) -> None:
        schema = json.loads((ROOT / "assets" / "bringup_report.schema.json")
                            .read_text(encoding="utf-8"))
        enum = schema["properties"]["failure_class"]["enum"]
        self.assertEqual(len(enum), len(set(enum)))
        self.assertEqual(set(enum) - {"NONE"}, codes_in("report"))

    def test_every_class_the_bringup_writes_is_a_report_code(self) -> None:
        nk_cli = _tree("tools/nk_cli.py")
        emitted = _assigned(nk_cli, {"failure", "failure_class"}, {"failure_class"},
                            {"fail_stage": 2, "_fail_bringup": 2}, {"failure_class"})
        stage_defaults = _module_dict(nk_cli, "_STAGE_FAILURE_CLASS")
        emitted |= set().union(*(_values(value) for value in stage_defaults.values))
        messages = _module_dict(nk_cli, "_ANALYZER_BOUNDARY_MESSAGES")
        emitted |= set().union(*(_values(key) for key in messages.keys))
        qualification = _tree("tools/title_qualification.py")
        emitted |= _assigned(qualification, {"failure", "failure_class"}, {"failure_class"},
                             {"_stage_fail": 2}, {"failure_class"})
        self.assertGreater(len(emitted), 30, "the census found the emit sites")
        self.assertEqual(sorted(emitted - codes_in("report")), [])

    def test_the_analyze_stage_names_each_route_code_it_can_meet(self) -> None:
        nk_cli = _tree("tools/nk_cli.py")
        messages = _module_dict(nk_cli, "_ANALYZER_BOUNDARY_MESSAGES")
        named = set().union(*(_values(key) for key in messages.keys))
        self.assertIn("ANALYZER_INTERNAL_ERROR", named)
        self.assertLessEqual(named, codes_in("report"))


class RouteTests(unittest.TestCase):
    def _census(self) -> set[str]:
        found: set[str] = set()
        for relative in ROUTE_SOURCES:
            tree = _tree(relative)
            # raise PackageRouteError("CODE", ...), super().__init__("CODE", ...) in a subclass,
            # IsoInspectionError(..., boundary_code="CODE"), ImportTableError(..., code="CODE")
            # and title_codegen_plan's printed prefix for an error with no route code
            found |= _assigned(tree, {"prefix"}, set(), {**ROUTE_EXCEPTIONS, "__init__": 0},
                               {"boundary_code", "code"})
            for node in tree.body:
                # named code constants: CODE_REGIONS_MISMATCH = "...", PBP_SFO_INVALID = "..."
                if isinstance(node, ast.Assign) and len(node.targets) == 1 \
                        and isinstance(node.targets[0], ast.Name):
                    name = node.targets[0].id
                    value = _values(node.value)
                    if value and (name.startswith("CODE_") or name.endswith("_CODE")
                                  or value == {name}):
                        found |= value
        return found

    def test_every_module_that_raises_a_route_exception_is_censused(self) -> None:
        raisers: set[str] = set()
        for path in sorted(TOOLS.rglob("*.py")):
            if path.name.startswith("test_"):
                continue
            for node in ast.walk(_tree(path.relative_to(ROOT).as_posix())):
                if isinstance(node, ast.Call):
                    name = getattr(node.func, "id", None) or getattr(node.func, "attr", None)
                elif isinstance(node, ast.ClassDef):
                    name = next((getattr(base, "id", None) or getattr(base, "attr", None)
                                 for base in node.bases
                                 if (getattr(base, "id", None) or getattr(base, "attr", None))
                                 in ROUTE_EXCEPTIONS), None)
                else:
                    continue
                if name in ROUTE_EXCEPTIONS:
                    raisers.add(path.relative_to(ROOT).as_posix())
        self.assertIn("tools/imports.py", raisers)
        self.assertEqual(sorted(raisers - set(ROUTE_SOURCES)), [],
                         "a module that raises a route exception must be in ROUTE_SOURCES")

    def test_every_route_code_is_registered_and_every_registered_one_is_raised(self) -> None:
        census = self._census()
        self.assertEqual(sorted(census - codes_in("route")), [], "raised but not registered")
        self.assertEqual(sorted(codes_in("route") - census), [], "registered but never raised")


class StagingTests(unittest.TestCase):
    def test_every_staging_code_is_registered(self) -> None:
        census = _assigned(_tree("tools/nk_core/prep_engine.py"), set(), set(), {},
                           {"error_code"})
        self.assertEqual(census, codes_in("staging"))


class DecryptTests(unittest.TestCase):
    def _status_names(self) -> dict[str, str]:
        body = _c_function("src/core/nk_psp_crypto.c", "nk_psp_status_name")
        return dict(re.findall(r'case (NK_PSP_[A-Z_]+): return "([A-Z_]+)";', body))

    def test_every_engine_status_is_a_decrypt_code(self) -> None:
        names = set(self._status_names().values()) - {"VALIDATED_DECRYPTED"}
        body = _c_function("src/core/nk_psp_crypto.c", "nk_psp_status_name")
        names |= set(re.findall(r'default: return "([A-Z_]+)";', body))
        player = _c_function("src/player/player_state.c", "player_decrypt_disc_file")
        names |= set(re.findall(r'return "([A-Z_]+)";', player)) - {"VALIDATED_DECRYPTED"}
        self.assertGreater(len(names), 12)
        self.assertEqual(sorted(names - codes_in("decrypt")), [])

    def test_every_code_the_disc_decryption_records_is_registered(self) -> None:
        # decrypt_disc rows feed library_build's decrypt_step.first_failure_code; a coded
        # exception it raised would reach that record only as INTERNAL_ERROR.
        tree = _tree("tools/nk_core/decrypt_tool.py")
        found = _assigned(tree, set(), {"code"}, {}, {"boundary_code", "code"})
        self.assertIn("DISC_DECRYPT_MEMBER_MISSING", found)
        self.assertEqual(sorted(found - codes_in("decrypt", "report")), [],
                         "recorded but not registered")
        raised = [node for node in ast.walk(tree) if isinstance(node, ast.Raise)
                  and isinstance(node.exc, ast.Call)
                  and getattr(node.exc.func, "attr", None) == "IsoInspectionError"]
        self.assertEqual(raised, [], "a disc refusal is a coded row, not a raise")

    def test_nk_decrypt_exit_codes_match_the_tooling(self) -> None:
        names = self._status_names()
        body = _c_function("src/core/nk_decrypt_main.c", "print_diagnostic")
        exits = {int(code): names[status]
                 for status, code in re.findall(r"case (NK_PSP_[A-Z_]+): exit_code = (\d+);",
                                                body)}
        default = re.search(r"default: rc = (NK_PSP_[A-Z_]+); exit_code = (\d+);", body)
        self.assertIsNotNone(default)
        assert default is not None
        exits[int(default.group(2))] = names.get(default.group(1), "INTERNAL_ERROR")
        self.assertEqual(exits, decrypt_tool.EXIT_STATUS_CODES)
        self.assertLessEqual(set(exits.values()), codes_in("decrypt"))
        self.assertIsNone(decrypt_tool.status_code(0))
        self.assertEqual(decrypt_tool.status_code(2), "INTERNAL_ERROR")

    def test_the_key_file_message_uses_the_registered_code(self) -> None:
        """#5059: load_keys prints its own line, so the check of print_diagnostic never saw it."""
        emitted = set(re.findall(r'"([A-Z_]+) %s\\n"', _c_function("src/core/nk_decrypt_main.c", "load_keys")))
        self.assertIn("KEY_FILE_INVALID", emitted)
        self.assertLessEqual(emitted, codes_in("decrypt"))


class DiscTests(unittest.TestCase):
    def test_every_disc_refusal_is_a_disc_code(self) -> None:
        header = "".join((ROOT / "src" / "core" / name).read_text(encoding="utf-8")
                         for name in ("nk_disc_expand.h", "nk_disc_verify.h"))
        source = (ROOT / "src" / "core" / "nk_disc_expand.c").read_text(encoding="utf-8")
        found = set(re.findall(r'#define NK_DISC_[A-Z_]+\s+"([A-Z_]+)"', header + source))
        iso = (ROOT / "src" / "core" / "nk_iso.c").read_text(encoding="utf-8")
        found |= set(re.findall(r'"((?:PBP|DISC)_[A-Z_]+)"', iso)) - {"DISC_ID", "DISC_VERSION"}
        self.assertGreater(len(found), 18)
        self.assertEqual(sorted(found - codes_in("disc")), [])


# Tokenize comments separately so a description (or a commented-out call) is not an emitter.
_C_PART = re.compile(r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|[A-Za-z_]\w*|[^\s]')
_C_DETAIL = re.compile(r'^"(?:Guest modules: %u of %u ready; )?([A-Z][A-Z0-9_]+):\s')
_C_SPLICE = re.compile(r"\\(?:\r\n|\n|\r)")
# The old, broad scans are retained for older registry entries. These reviewed
# entries must be proven by the dedicated player routes, even if another string
# happens to contain the same literal.
_PLAYER_ROUTE_REQUIRED = {
    "ARCHIVE_INVALID",
    "ARCHIVE_LINK_REJECTED",
    "ARCHIVE_LINK_UNRESOLVED",
    "ARCHIVE_PATH_REJECTED",
    "ARCHIVE_SPECIAL_FILE_REJECTED",
    "ARCHIVE_UNSUPPORTED",
    "DISC_MODULE_CANDIDATE_LIMIT",
    "DISC_MODULE_DIRECTORY_LIMIT",
    "DISC_MODULE_EMBEDDED_OVERLAP",
    "DISC_MODULE_PATH_LIMIT",
    "DISC_MODULE_SCAN_ALLOCATION_FAILED",
    "DISC_MODULE_TREE_INVALID",
    "DISC_MODULE_TREE_OPEN_FAILED",
    "DUPLICATE_DISC_MODULE_BASENAME",
    "ENCRYPTED_EXECUTABLE",
    "ENCRYPTED_MODULE",
    "INSTALL_PATH_CONFLICT",
    "INSTALL_ROOT_REJECTED",
    "INSTALL_WRITE_FAILED",
    "LINUX_BUNDLED_SDL3_UNUSABLE",
    "PACKAGE_FOLDER_LOCKED",
    "PACKAGE_METADATA_MISMATCH",
    "PACKAGE_RESTORE_UNREADABLE",
    "PREREQUISITE_MANIFEST_NOT_FOUND",
    "REMOVE_PLAN_FAILED",
    "SELECTED_EXECUTABLE_CHANGED",
    "SOURCE_ISO_IDENTITY_MISMATCH",
    "SOURCE_ISO_MISSING",
    "SOURCE_ISO_SFO_MISSING",
    "SOURCE_ISO_UNREADABLE",
    "TITLE_PROFILE_DATA_ROOT_UNAVAILABLE",
    "TITLE_PROFILE_IDENTITY_MISMATCH",
    "TITLE_PROFILE_IDENTITY_MISSING",
}
# Deliberate non-player-facing candidates: defensive scanner statuses without
# a reachable check, an unexposed wizard detail, and an impossible ISO selection.
_PLAYER_ROUTE_NOT_VISIBLE = {
    "DISC_MODULE_SCAN_CALLBACK_STOPPED",
    "DISC_MODULE_SCAN_FAILED",
    "DISC_MODULE_SCAN_INVALID_ARGUMENT",
    "DISC_MODULE_SCAN_STATUS_UNKNOWN",
    "SELECTED_EXECUTABLE_MISSING",
    "SOURCE_ISO_CHANGED",
}


# This is a source scan, not proof of runtime reachability. It handles comments
# (including spliced lines), literal-zero C if arms (blocks, simple statements and
# nested unbraced if/else, for, while, do and switch statements), literal #if 0 /
# #elif 0 arms, macro definition bodies, and nested or uncalled Python functions
# outside the supported routes. It does not expand macros or evaluate other
# conditions: an emitter written as another call's argument, where a macro could
# discard it, stops the census by name (_c_call_sites).
_C_DIRECTIVE = re.compile(r"[ \t]*#[ \t]*(\w+)([^\r\n]*)")
_C_COMMENT_OR_LITERAL = re.compile(
    r'//[^\n]*|/\*[\s\S]*?\*/|"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\''
)


def _c_evidence_source(text: str) -> str:
    """Splice lines, replace comments, and remove directives and literal #if 0 arms."""
    def uncomment(match: re.Match[str]) -> str:
        token = match[0]
        if token.startswith(("//", "/*")):
            return "".join("\n" if ch == "\n" else " " for ch in token)
        return token

    text = _C_COMMENT_OR_LITERAL.sub(uncomment, _C_SPLICE.sub("", text))
    dead: list[bool] = []
    lines: list[str] = []
    for line in text.splitlines(keepends=True):
        directive = _C_DIRECTIVE.match(line)
        if directive:
            kind, value = directive.groups()
            if kind in {"if", "ifdef", "ifndef"}:
                dead.append(kind == "if" and value.strip() == "0")
            elif kind in {"else", "elif"} and dead:
                dead[-1] = kind == "elif" and value.strip() == "0"
            elif kind == "endif" and dead:
                dead.pop()
            # No directive body is a direct C call; this also excludes continued #defines.
        elif not any(dead):
            lines.append(line)
    return "".join(lines)


def _c_group_end(tokens: list[str], start: int) -> int | None:
    """The position after the ")" that closes the "(" at start, or None."""
    if tokens[start:start + 1] != ["("]:
        return None
    depth = 0
    for pos in range(start, len(tokens)):
        depth += {"(": 1, ")": -1}.get(tokens[pos], 0)
        if depth == 0:
            return pos + 1
    return None


def _c_statement_end(tokens: list[str], start: int) -> int | None:
    """The position after the one C statement at start, or None when it cannot be told.

    A block ends at its closing brace, a simple statement at its first top-level semicolon,
    and an if (with the else that binds to it), for, while, switch or do statement after its
    body. Give up at a scope or arm boundary rather than skip unrelated text.
    """
    head = tokens[start] if start < len(tokens) else None
    if head == "{":
        depth = 0
        for pos in range(start, len(tokens)):
            depth += {"{": 1, "}": -1}.get(tokens[pos], 0)
            if depth == 0:
                return pos + 1
        return None
    if head in {"if", "for", "while", "switch"}:
        body = _c_group_end(tokens, start + 1)
        end = None if body is None else _c_statement_end(tokens, body)
        if head == "if" and end is not None and tokens[end:end + 1] == ["else"]:
            return _c_statement_end(tokens, end + 1)
        return end
    if head == "do":
        body = _c_statement_end(tokens, start + 1)
        if body is None or tokens[body:body + 1] != ["while"]:
            return None
        condition = _c_group_end(tokens, body + 1)
        if condition is None or tokens[condition:condition + 1] != [";"]:
            return None
        return condition + 1
    depth = 0
    for pos in range(start, len(tokens)):
        part = tokens[pos]
        if depth == 0:
            if part == ";":
                return pos + 1
            if part in {"{", "}", "else"}:
                return None
        if part in {"(", "[", "{"}:
            depth += 1
        elif part in {")", "]", "}"}:
            depth -= 1
        if depth < 0:
            return None
    return None


def _c_tokens(text: str) -> list[str]:
    tokens = _C_PART.findall(_c_evidence_source(text))
    visible: list[str] = []
    i = 0
    while i < len(tokens):
        if tokens[i:i + 4] == ["if", "(", "0", ")"]:
            end = _c_statement_end(tokens, i + 4)
            if end is not None:
                # Keep a separator for formatter-to-sink matching. A following else stays visible.
                visible.append(";")
                i = end
                continue
        visible.append(tokens[i])
        i += 1
    return visible


# The parenthesized heads that are not calls: an emitter in one of these still runs.
_C_NOT_CALLS = frozenset({"if", "for", "while", "switch", "return"})


def _c_initializer_brace(tokens: list[str], brace: int) -> bool:
    """Distinguish an initializer list from the start of a statement block."""
    if brace == 0:
        return False
    before = tokens[brace - 1]
    if before in {"=", ",", "{"}:
        return True
    if before != ")":
        return False
    # A compound literal's type is parenthesized, but a function or control
    # statement followed by a body has a name or keyword before its parentheses.
    depth = 1
    for pos in range(brace - 2, -1, -1):
        depth += {")": 1, "(": -1}.get(tokens[pos], 0)
        if depth == 0:
            return (pos == 0 or tokens[pos - 1] == "return" or
                    re.fullmatch(r"[A-Za-z_]\w*", tokens[pos - 1]) is None)
    return False


def _c_enclosing_call(tokens: list[str], start: int) -> str | None:
    """The name of the call or macro whose argument list holds the token at start, if any."""
    depth = 0
    for pos in range(start - 1, -1, -1):
        part = tokens[pos]
        if part in {")", "]", "}"}:
            depth += 1
        elif part in {"(", "[", "{"}:
            if depth:
                depth -= 1
                continue
            if part == "[" or (part == "{" and _c_initializer_brace(tokens, pos)):
                continue
            if part != "(" or pos == 0:
                return None
            name = tokens[pos - 1]
            if re.fullmatch(r"[A-Za-z_]\w*", name) and name not in _C_NOT_CALLS:
                return name
        elif part == ";" and depth == 0:
            return None
    return None


def _c_call_sites(tokens: list[str], name: str):
    """Split calls into top-level arguments and keep their token positions.

    An emitter that is another call's argument stops the scan: the census does not expand
    macros, so it cannot tell whether a macro such as `#define DISCARD(x) ((void)0)` keeps it.
    """
    for start, token in enumerate(tokens[:-1]):
        if token != name or tokens[start + 1] != "(":
            continue
        caller = _c_enclosing_call(tokens, start)
        assert caller is None, (
            f"{name}(...) is an argument of {caller}(...): the census cannot tell whether "
            f"{caller} keeps it; call {name} as its own statement")
        args: list[list[str]] = [[]]
        depth = 0
        for end in range(start + 2, len(tokens)):
            part = tokens[end]
            if part == ")" and depth == 0:
                yield start, end + 1, args
                break
            if part in ("(", "[", "{"):
                depth += 1
            if part in (")", "]", "}"):
                depth -= 1
            if part == "," and depth == 0:
                args.append([])
            else:
                args[-1].append(part)


def _c_calls(tokens: list[str], name: str):
    for _, _, args in _c_call_sites(tokens, name):
        yield args


def _c_details(text: str, function: str) -> set[str]:
    """Follow each supported native format to its actual forwarded argument."""
    tokens = _c_tokens(text)
    found: set[str] = set()

    def add(token: str) -> None:
        if match := _C_DETAIL.match(token):
            found.add(match[1])

    sinks = {"player_preflight_add": 3, "player_package_preflight_set_blocker": 2}
    forwarding: dict[int, list[str]] = {}
    for sink, index in sinks.items():
        for start, _, args in _c_call_sites(tokens, sink):
            if len(args) > index and args[index]:
                value = args[index]
                forwarding[start] = value
                add(value[0])

    output_buffers = {
        "player_scan_module_entry": ("context->boundary_message", "context->boundary_message_size"),
        "player_scan_disc_modules": ("boundary_message", "boundary_message_size"),
        "player_assign_module_host_names": ("boundary_message", "boundary_message_size"),
        "package_builder_load_prerequisites": ("error", "error_size"),
    }
    for _, end, args in _c_call_sites(tokens, "snprintf"):
        if len(args) < 3 or not args[2]:
            continue
        target, capacity = ("".join(arg) for arg in args[:2])
        if output_buffers.get(function) == (target, capacity):
            name = target.split("->")[0]
            body = tokens[tokens.index("{") + 1:] if "{" in tokens else tokens
            # The callback's context is the userdata alias, not an arbitrary
            # local with the same name. The other sinks take output parameters.
            if name == "context":
                binding = ["PlayerModuleScanContext", "*", "context", "=", "(",
                           "PlayerModuleScanContext", "*", ")", "userdata", ";"]
                if body[:len(binding)] != binding:
                    continue
                body = body[len(binding):]
            types = {"char", "PlayerModuleScanContext"}
            shadowed = any(part == name and i > 0 and i + 1 < len(body)
                           and body[i + 1] in {"[", "=", ";"}
                           and (body[i - 1] in types or (
                               i > 1 and body[i - 1] == "*" and body[i - 2] in types))
                           for i, part in enumerate(body))
            if not shadowed:
                add(args[2][0])
        if (target == "message" and tokens[end:end + 1] == [";"]
                and forwarding.get(end + 1) == ["message"]):
            add(args[2][0])
        if (function == "player_assign_module_host_names" and target == "diagnostic"
                and args[2] == ["format"] and tokens[end:end + 2] == [";", "nk_shared_text_copy"]):
            forwards = any(i == end + 1 and a[:3] == [
                ["boundary_message"], ["boundary_message_size"], ["diagnostic"]
            ] for i, _, a in _c_call_sites(tokens, "nk_shared_text_copy"))
            if forwards:
                for i in range(len(tokens) - 7):
                    if tokens[i:i + 7] == ["static", "const", "char", "format", "[", "]", "="]:
                        add(tokens[i + 7])
    return found - _PLAYER_ROUTE_NOT_VISIBLE


def _ui_error_codes(text: str) -> set[str]:
    """Count only the code argument of a nested UI error-card call."""
    return {args[1][0][1:-1] for name in ("player_app_set_error", "player_app_set_error_with_details")
            for args in _c_calls(_c_tokens(text), name)
            if len(args) > 1 and len(args[1]) == 1 and C_CODE.fullmatch(args[1][0])}


def _message_prefix(node: ast.AST) -> str | None:
    if isinstance(node, ast.JoinedStr) and node.values:
        node = node.values[0]
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        prefix, sep, rest = node.value.partition(":")
        if sep and rest.startswith(" ") and CODE.fullmatch(prefix):
            return prefix
    return None


def _scope_nodes(node: ast.AST):
    """Walk one executable scope, not bodies of nested definitions."""
    pending = list(ast.iter_child_nodes(node))
    while pending:
        child = pending.pop()
        if isinstance(child, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef, ast.Lambda)):
            continue
        yield child
        if isinstance(child, ast.If) and isinstance(child.test, ast.Constant):
            pending.extend(child.body if child.test.value else child.orelse)
        else:
            pending.extend(ast.iter_child_nodes(child))


def _functions(tree: ast.Module) -> dict[str, ast.FunctionDef]:
    return {node.name: node for node in tree.body if isinstance(node, ast.FunctionDef)}


def _reachable_scopes(functions: dict[str, ast.FunctionDef], start: str):
    """Follow direct calls between top-level functions, starting at a real route."""
    pending = [start]
    seen: set[str] = set()
    while pending:
        name = pending.pop()
        if name in seen or name not in functions:
            continue
        seen.add(name)
        scope = functions[name]
        yield scope
        pending.extend(n.func.id for n in _scope_nodes(scope) if isinstance(n, ast.Call)
                       and isinstance(n.func, ast.Name))


def _raised_codes(functions: dict[str, ast.FunctionDef], start: str, exception: str) -> set[str]:
    """Count raised exception prefixes, including a factory only at an actual raise call."""
    def code_in(call: ast.AST | None) -> str | None:
        if (isinstance(call, ast.Call) and isinstance(call.func, ast.Name)
                and call.func.id == exception and call.args):
            return _message_prefix(call.args[0])
        return None

    found: set[str] = set()
    for scope in _reachable_scopes(functions, start):
        for node in _scope_nodes(scope):
            if not isinstance(node, ast.Raise):
                continue
            if code := code_in(node.exc):
                found.add(code)
            elif (isinstance(node.exc, ast.Call) and isinstance(node.exc.func, ast.Name)
                  and node.exc.func.id in functions):
                factory = functions[node.exc.func.id]
                found |= {code for n in _scope_nodes(factory) if isinstance(n, ast.Return)
                          and (code := code_in(n.value))}
    return found


def _build_failure_codes(tree: ast.Module) -> set[str]:
    return _raised_codes(_functions(tree), "cmd_build_package", "PackageBuildError")


def _install_failure_codes(tree: ast.Module) -> set[str]:
    """Read the actual install-failed JSON code; follow the exception-prefix arm into install helpers."""
    functions = _functions(tree)
    main = functions.get("main")
    if main is None:
        return set()
    found: set[str] = set()
    for handler in (n for n in _scope_nodes(main) if isinstance(n, ast.ExceptHandler)):
        writes = (n.args[0] for n in _scope_nodes(handler)
                  if isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute)
                  and n.func.attr == "write" and isinstance(n.func.value, ast.Name)
                  and n.func.value.id == "progress_stream" and n.args)
        for expr in writes:
            call = expr.left if isinstance(expr, ast.BinOp) and isinstance(expr.op, ast.Add) else expr
            if (not isinstance(call, ast.Call) or not isinstance(call.func, ast.Attribute)
                    or call.func.attr != "dumps" or not isinstance(call.func.value, ast.Name)
                    or call.func.value.id != "json" or not call.args
                    or not isinstance(call.args[0], ast.Dict)):
                continue
            data = {k.value: v for k, v in zip(call.args[0].keys, call.args[0].values, strict=True)
                    if isinstance(k, ast.Constant)}
            event, value = data.get("event"), data.get("code")
            if not isinstance(event, ast.Constant) or event.value != "install-failed":
                continue
            found |= _values(value)
            if not isinstance(value, ast.Name):
                continue
            for assignment in _scope_nodes(handler):
                if isinstance(assignment, ast.Assign) and any(
                    isinstance(t, ast.Name) and t.id == value.id for t in assignment.targets
                ):
                    found |= _values(assignment.value)
            if (not isinstance(handler.type, ast.Name) or handler.type.id != "PrerequisiteFetchError"
                    or not any(isinstance(n, ast.Assign) and any(
                        isinstance(t, ast.Name) and t.id == value.id for t in n.targets
                    ) and isinstance(n.value, ast.Subscript)
                        and ast.unparse(n.value) == f"str({handler.name}).partition(':')[0]"
                        for n in _scope_nodes(handler))):
                continue
            # Bundle/source-archive commands also construct these exceptions, but
            # they do not run as part of install and do not emit install-failed.
            if any(n.func.id == "install_items" for n in _scope_nodes(main)
                   if isinstance(n, ast.Call) and isinstance(n.func, ast.Name)):
                found |= _raised_codes(functions, "install_items", "PrerequisiteFetchError")
    return found


def _additional_player_codes() -> set[str]:
    codes = set()
    relative = "src/player/player_state.c"
    source = _c_evidence_source((ROOT / relative).read_text(encoding="utf-8"))
    for function in (
        "player_scan_module_entry", "player_assign_module_host_names",
        "player_scan_disc_modules", "player_check_guest_modules",
        "player_build_compatibility_preflight_for_game", "player_package_preflight_for_game",
    ):
        codes |= _c_details(_c_body(source, function, relative), function)
    loader = "package_builder_load_prerequisites"
    builder_file = "src/player/package_builder.c"
    builder_source = (ROOT / builder_file).read_text(encoding="utf-8")
    codes |= _c_details(_c_body(_c_evidence_source(builder_source), loader, builder_file), loader)
    for path in (ROOT / "src/player/ui").rglob("*.c"):
        codes |= _ui_error_codes(path.read_text(encoding="utf-8"))
    builder = (ROOT / "src/player/package_builder.c").read_text(encoding="utf-8")
    main = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
    assert 'strcmp(event_name, "install-failed")' in builder
    assert 'safe_str_copy(out_event->error_code, sizeof(out_event->error_code), code);' in builder
    assert 'player_app_prereq_fail(app,' in main and 'app->build_session.failure_code[0]' in main
    codes |= _install_failure_codes(_tree("tools/nk_core/prereq_fetcher.py"))
    # These build errors are printed for the player by nk_cli's build route.
    codes |= _build_failure_codes(_tree("tools/nk_cli.py"))
    return codes


def _player_route_evidence(legacy: set[str], dedicated: set[str]) -> set[str]:
    return (legacy - _PLAYER_ROUTE_REQUIRED) | dedicated


#: A clause that tells the player what to do: a verb in the imperative at the start of a sentence
#: or after a comma, a semicolon or "then". "Use Copy details" and "report it" count:
#: Copy details is a button of every card.
_CARD_STEP = re.compile(
    r"(?:^|[.;:,)]\s+|%s\s+(?-i:(?=[A-Z]))|\bthen\s+|\band\s+(?=use Copy details))"
    r"(?:add|build|check|choose|close|connect|copy|download|drop|extract|free|install|locate|make|"
    r"move|open|pick|play|press|put|reinstall|remove|reset|restart|review|select|set|start|stop|try|"
    r"turn|update|use|wait)\b", re.IGNORECASE)
#: The calls that open an error card: where each has its code, sentence and main button.
_CARD_CALLS = {
    "player_app_set_error": (1, 3, 4),
    "player_app_set_error_with_details": (1, 3, 5),
    "player_app_set_saves_error": (1, 3, 4),          # the sentence follows a code and ": "
    "player_app_set_pick_again_error": (1, 3, None),  # its button opens the file picker
    "player_app_prereq_fail": (1, 2, None),           # its button is Retry download
}
_C_NAME = re.compile(r"[A-Za-z_]\w*")


def _ui_text() -> dict[str, str]:
    """Each English launcher text by its NK_UI_STR name."""
    header = (ROOT / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
    return {name: "".join(re.findall(r'"((?:\\.|[^"\\])*)"', value))
            for name, value in re.findall(r"^#define NK_UI_EN_(\w+) (.*)$", header, re.M)}


def _c_functions(tokens: list[str]) -> dict[str, tuple[int, int]]:
    """Each function definition's name and where its body starts and ends."""
    found: dict[str, tuple[int, int]] = {}
    pos = 0
    while pos < len(tokens):
        if tokens[pos] != "{":
            pos += 1
            continue
        end = _c_statement_end(tokens, pos) or len(tokens)
        if tokens[pos - 1:pos] == [")"]:
            depth, head = 1, pos - 2
            while depth:
                depth += {")": 1, "(": -1}.get(tokens[head], 0)
                head -= 1
            found[tokens[head]] = (pos, end)
        pos = end
    return found


def _c_arms(expr: list[str]) -> list[list[str]]:
    """The values a C expression can have: each arm of its conditional operators."""
    depth = 0
    question = None
    nested = 0
    for pos, part in enumerate(expr):
        depth += {"(": 1, "[": 1, ")": -1, "]": -1}.get(part, 0)
        if depth:
            continue
        if part == "?":
            question = pos if question is None else question
            nested += 1
        elif part == ":" and question is not None:
            nested -= 1
            if nested == 0:
                return _c_arms(expr[question + 1:pos]) + _c_arms(expr[pos + 1:])
    return [expr]


def _c_flow_after(body: list[str], start: int) -> list[str]:
    """The tokens that can run after ``start``: up to a return, without the other branches."""
    after: list[str] = []
    pos, depth = start, 0
    while pos < len(body):
        part = body[pos]
        if part == "return" and depth == 0:
            break
        if part == "}" and depth == 0:
            pos += 1
            while body[pos:pos + 1] == ["else"]:
                pos = _c_statement_end(body, pos + 1) or len(body)
            continue
        depth += {"{": 1, "}": -1}.get(part, 0)
        after.append(part)
        pos += 1
    return after


class _CardSource:
    """One player source file: the error cards it opens and the sentences they can show."""

    def __init__(self, text: str, ui_text: dict[str, str]) -> None:
        self.tokens = _c_tokens(text)
        self.ui_text = ui_text
        self.functions = _c_functions(self.tokens)
        inside = [False] * len(self.tokens)
        for start, end in self.functions.values():
            inside[start:end] = [True] * (end - start)
        self.file_scope = [part for part, skip in zip(self.tokens, inside, strict=True) if not skip]

    def _stored(self, name: str, body: list[str]) -> list[list[str]]:
        """What ``body`` writes to the text variable ``name``: assignments and formats."""
        values = []
        for pos, part in enumerate(body):
            if part != name:
                continue
            after = pos + 1
            if body[after:after + 1] == ["["]:
                after = body.index("]", after) + 1
            if body[after:after + 1] == ["="] and body[after + 1:after + 2] != ["="]:
                values.append(body[after + 1:body.index(";", after)])
        for args in _c_calls(body, "snprintf"):
            if len(args) > 2 and args[0] == [name]:
                values.append(args[3] if args[2] == ['"%s"'] and len(args) > 3 else args[2])
        return values

    def sentences(self, expr: list[str], body: list[str], depth: int = 0) -> set[str | None]:
        """The texts ``expr`` can be; None stands for one that this scan cannot read."""
        found: set[str | None] = set()
        for arm in _c_arms(expr):
            if arm and all(part.startswith('"') or part in self.ui_text or
                           part in {"NK_UI_STR", "(", ")"} for part in arm):
                text = "".join(self.ui_text.get(part, part[1:-1]) for part in arm
                               if part.startswith('"') or part in self.ui_text)
                if text:
                    found.add(text)
            elif depth < 3 and len(arm) == 1 and _C_NAME.fullmatch(arm[0]):
                stored = self._stored(arm[0], body) or self._stored(arm[0], self.file_scope)
                written = any(arm[0] in "".join(body[at:at + 1]) and body[at + 1:at + 4] ==
                              [",", "sizeof", "("] and body[at - 1:at] == [","]
                              for at in range(1, len(body)))
                for value in stored:
                    if value not in (['""'], ["NULL"], ["{", "0", "}"]):
                        found |= self.sentences(value, body, depth + 1)
                if written or not stored:
                    found.add(None)
            else:
                found.add(None)
        return found or {None}

    def cards(self) -> Iterator[tuple[str, str, bool, set[str | None]]]:
        """Each card: its function, its code, whether it has a button beside Back, its texts."""
        for function, (start, end) in self.functions.items():
            if function in _CARD_CALLS:
                continue
            body = self.tokens[start:end]
            sites = sorted((at, stop, name, args) for name in _CARD_CALLS
                           for at, stop, args in _c_call_sites(body, name))
            for _, stop, name, args in sites:
                code_at, text_at, label_at = _CARD_CALLS[name]
                code = ("/".join(part[1:-1] for part in args[code_at] if part.startswith('"')) or
                        "".join(args[code_at]))
                rest = _c_flow_after(body, stop)
                labels = [] if label_at is None else [
                    text or "" for text in self.sentences(args[label_at], body)]
                button = (label_at is None or
                          bool(labels) and not any(re.match("Back|$", text) for text in labels) or
                          any(part.startswith("PLAYER_ERROR_RETRY_") and
                              part != "PLAYER_ERROR_RETRY_NONE" for part in rest) or
                          code in _reported_codes())
                yield function, code, button, self.sentences(args[text_at], body)


@functools.cache
def _reported_codes() -> frozenset[str]:
    """The codes whose cards have Report this game."""
    return frozenset(C_CODE.findall(
        _c_function("src/player/player_state.c", "player_error_offers_report")))


def _cards_without_a_step(text: str, ui_text: dict[str, str]) -> dict[tuple[str, str], str]:
    """The cards of one source with no button beside Back and a text that names no next step."""
    found: dict[tuple[str, str], str] = {}
    for function, code, button, sentences in _CardSource(text, ui_text).cards():
        if button:
            continue
        for sentence in sentences:
            if sentence is None:
                found.setdefault((function, code), "<text made elsewhere>")
            elif not _CARD_STEP.search(sentence):
                found[function, code] = sentence
    return found


#: Cards whose text this scan cannot read whole, checked by hand: every text names a step.
_CARD_STEP_ELSEWHERE = {
    ("player_app_launch_finish", "block.code"):
        "nk_launch_describe_spawn_block says what to check, whom to ask and where to report",
    ("player_app_run_package_build", "block.code"):
        "nk_launch_describe_spawn_block, as above",
    ("player_python_blocked", "block.code"):
        "nk_launch_describe_spawn_block, as above",
    ("player_app_run_package_build", "BUILD_TOOLCHAIN_MISSING"):
        "package_builder_toolchain_missing names what to install",
    ("player_build_places", "DATA_DIR_UNAVAILABLE"):
        "player_data_dir_unavailable_text says what to set or how to start Nakagawa",
    ("player_app_open_prerequisite_about", "DATA_DIR_UNAVAILABLE"):
        "player_data_dir_unavailable_text, as above",
    ("player_app_request_user_folder", "DATA_DIR_UNAVAILABLE"):
        "player_data_dir_unavailable_text, as above",
    ("player_app_save_copy_failed", "SAVES_ADD_FAILED"):
        "each sentence of its table says what to choose, check or wait for",
    ("player_app_stick_start_failure", "STICK_IN_USE"):
        "both of its sentences end with what to close and start; the scan reads the other "
        "card's message of this function too",
}
#: Cards that can still stop without a next step, and why each is not mended here. Take a card
#: off when it gets its step; add one only with the reason.
_CARD_WITHOUT_STEP = {
    ("player_ui_open_save_folder", "FOLDER_OPEN_FAILED"): "its fallback sentence is #4886's",
    ("player_ui_saves_work_show", "SAVES_ADD_FAILED"): "#4886's sentence",
    ("player_ui_saves_work_show", "SAVES_BACKUP_FAILED"): "#4886's sentence",
    ("player_ui_saves_work_show", "SAVES_RESTORE_FAILED"): "its fallback sentence, beside #4886's",
    ("player_ui_saves_set_aside", "SAVES_SET_ASIDE_FAILED"):
        "the reason why the save could not be moved, or a fallback that names no step (#4850)",
    ("player_app_launch_begin", "SAVES_LAYOUT_IO"):
        "the save recovery's own reason; a lock file that can't be opened has no step",
    ("player_take_picked_disc_from", "EXPERIMENTAL_PROFILE_FAILED"):
        "the profile writer's reason or a fallback; the step depends on the cause",
    ("player_take_texpack_folder_pick", "TEXTURE_PACK_PICKER_FAILED"):
        "the folder picker did not open; the other pickers' cards say to try again",
    ("player_take_texpack_zip_pick", "TEXTURE_PACK_PICKER_FAILED"):
        "the .zip's picker did not open, as for the folder's",
    ("texpack_card", "TEXTURE_PACK_REFUSED"):
        "some refusals only say what the .zip is, such as a pack for a different game",
    ("android_file_refused", "ANDROID_FILE_FAILED"):
        "some refusals only say what the file is, such as one for a different game",
    ("player_removal_failed", "REMOVE_FAILED"):
        "the removal's reason; a library file that could not be read has no step",
    ("player_ui_nk_render", "REMOVE_PLAN_FAILED"):
        "a folder path that is too long, or a game that can't be removed",
    ("player_load_library", "GAME_FILES_NOT_READY"):
        "the setup's own reason or a fallback; the step depends on the cause",
    ("player_app_title_play_store", "TITLE_SETTINGS_FULL"):
        "the list of game settings is full; what to clear is not decided",
    ("player_app_launch_finish", "RUNTIME_PACKAGE_NOT_READY"):
        "Replace and play points at the details only",
    ("player_app_rebuild_package", "PACKAGE_REBUILD_NOT_INCOMPATIBLE"):
        "the package check's reason or a fallback",
    ("player_app_remove_prerequisites", "TOOLS_REMOVE_FAILED"):
        "some of the package builder's refusals, such as a path that is too long",
    ("player_app_delete_kept_from_error", "HOMEBREW_KEPT_COPY_NOT_DELETED"):
        "the reason why a file could not be deleted",
}


class PlayerTests(unittest.TestCase):
    def test_discarded_c_buffer_is_not_a_diagnostic(self) -> None:
        self.assertEqual(_c_details(
            '{ char message[16]; snprintf(message, sizeof(message), "FAKE_NO_ROUTE: discard"); }',
            "player_scan_disc_modules"), set())
        self.assertEqual(_c_details(
            '{ char boundary_message[16]; '
            'snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: shadow"); }',
            "player_scan_disc_modules"), set())
        self.assertEqual(_c_details(
            'snprintf(boundary_message, boundary_message_size, "SYNTHETIC_DETAIL_CODE: summary");',
            "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE"})

    def test_c_spliced_comment_does_not_forward_a_diagnostic(self) -> None:
        body = "// comment " + "\\" + "\n" + (
            'snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: comment");')
        self.assertEqual(_c_details(body, "player_scan_disc_modules"), set())

    def test_c_spliced_comment_does_not_open_a_card(self) -> None:
        ui = "// comment " + "\\" + "\r\n" + (
            'player_app_set_error(app, "FAKE_NO_ROUTE", title);')
        self.assertEqual(_ui_error_codes(ui), set())
        self.assertEqual(_ui_error_codes(
            'player_app_set_error(app, "SYNTHETIC_CARD_CODE", "FAKE_NO_ROUTE");'),
            {"SYNTHETIC_CARD_CODE"})

    def test_literal_dead_c_block_is_not_a_diagnostic(self) -> None:
        def detail(code: str) -> str:
            return f'snprintf(boundary_message, boundary_message_size, "{code}: example");'
        text = ("if ( /* literal */ 0 ) { if (1) {" + detail("FAKE_NO_ROUTE") + "} } else {"
                + detail("SYNTHETIC_DETAIL_CODE") + "}")
        self.assertEqual(_c_details(text, "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE"})

    def test_literal_dead_unbraced_c_statement_is_not_a_diagnostic(self) -> None:
        dead = 'snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: dead; code")'
        for statement in (dead + ";", "(sizeof(struct { int member; }), " + dead + ");"):
            with self.subTest(statement=statement):
                self.assertEqual(_c_details("if (0) " + statement, "player_scan_disc_modules"), set())

    def test_literal_dead_nested_unbraced_c_statement_is_not_a_diagnostic(self) -> None:
        # Under if (0) a whole unbraced control statement is dead, an else that binds to the
        # inner if included. The outer if's own else stays live.
        dead = 'snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: nested");'
        live = 'snprintf(boundary_message, boundary_message_size, "SYNTHETIC_DETAIL_CODE: live");'
        for statement in ("if (ready) " + dead, "if (ready) count++; else " + dead,
                          "if (ready) if (other) count++; else " + dead,
                          "for (i = 0; i < 2; i++) " + dead, "while (ready) " + dead,
                          "do { " + dead + " } while (ready);", "switch (kind) { case 1: " + dead + " }"):
            with self.subTest(statement=statement):
                self.assertEqual(_c_details("if (0) " + statement + " " + live, "player_scan_disc_modules"),
                                 {"SYNTHETIC_DETAIL_CODE"})
        other = 'snprintf(boundary_message, boundary_message_size, "SYNTHETIC_OTHER_CODE: live");'
        self.assertEqual(_c_details("if (0) if (ready) count++; else count--; else " + other + " " + live,
                                    "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE", "SYNTHETIC_OTHER_CODE"})

    def test_an_emitter_in_another_calls_arguments_stops_the_census(self) -> None:
        # The census does not expand macros, so it cannot tell whether `#define DISCARD(x)
        # ((void)0)` keeps its argument; sizeof never evaluates its own. An emitter written as
        # another call's argument stops the census by name instead of counting as live.
        detail = 'snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: argument")'
        for text, caller in (("#define DISCARD(x) ((void)0)\nDISCARD(" + detail + ");", "DISCARD"),
                             ("(void)sizeof(" + detail + ");", "sizeof"),
                             ("LOG(app, (" + detail + "));", "LOG")):
            with self.subTest(text=text):
                with self.assertRaisesRegex(AssertionError, rf"snprintf\(\.\.\.\) is an argument of {caller}\("):
                    _c_details(text, "player_scan_disc_modules")
        with self.assertRaisesRegex(AssertionError, r"player_app_set_error\(\.\.\.\) is an argument of IGNORE\("):
            _ui_error_codes('IGNORE(player_app_set_error(app, "FAKE_NO_ROUTE", title));')
        # A condition, a cast, a grouping and a return are not calls: those emitters still count.
        live = 'snprintf(boundary_message, boundary_message_size, "SYNTHETIC_DETAIL_CODE: live")'
        for text in ("if (!ready || " + live + " < 0) { return; }", "(void)" + live + ";",
                     "((" + live + "));", "while (" + live + " < 0) { }", "return (" + live + ");"):
            with self.subTest(text=text):
                self.assertEqual(_c_details(text, "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE"})

    def test_literal_zero_unbraced_c_else_is_a_diagnostic(self) -> None:
        text = ('if (0) snprintf(boundary_message, boundary_message_size, "FAKE_NO_ROUTE: dead"); '
                'else snprintf(boundary_message, boundary_message_size, "SYNTHETIC_DETAIL_CODE: live");')
        self.assertEqual(_c_details(text, "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE"})

    def test_subscripts_and_compound_literals_do_not_hide_an_enclosing_macro(self) -> None:
        detail = 'snprintf(boundary_message, boundary_message_size, "SYNTHETIC_DETAIL_CODE: text")'
        for expr in (f"values[{detail}]", f"(int[]){{{detail}}}",
                     f"(int[][1]){{{{{detail}}}}}"):
            with self.subTest(expr=expr):
                with self.assertRaisesRegex(AssertionError, r"snprintf\(\.\.\.\) is an argument of DISCARD\("):
                    _c_details(f"#define DISCARD(x) ((void)0)\nDISCARD({expr});", "player_scan_disc_modules")
                for live in (f"return {expr};", f"if (ready) {{ (void){expr}; }}"):
                    self.assertEqual(_c_details(live, "player_scan_disc_modules"), {"SYNTHETIC_DETAIL_CODE"})

    def test_literal_dead_preprocessor_arm_is_not_an_emitter(self) -> None:
        text = """
#if 0
# if OTHER_SETTING
player_app_set_error(app, "FAKE_NESTED_ROUTE", title);
# endif
#elif 0
player_app_set_error(app, "FAKE_OTHER_ROUTE", title);
#else
player_app_set_error(app, "SYNTHETIC_CARD_CODE", title);
#endif
"""
        self.assertEqual(_ui_error_codes(text), {"SYNTHETIC_CARD_CODE"})

    def test_unused_macro_replacement_is_not_a_card(self) -> None:
        ui = ('#define UNUSED(app) player_app_set_error(app, "FAKE_NO_ROUTE", title)\n'
              '#define UNUSED_MULTILINE(app) ' + "\\" + '\n'
              'player_app_set_error(app, "FAKE_OTHER_ROUTE", title);\n'
              'player_app_set_error(app, "SYNTHETIC_CARD_CODE", title);')
        self.assertEqual(_ui_error_codes(ui), {"SYNTHETIC_CARD_CODE"})

    def test_nested_installer_factory_is_not_executed(self) -> None:
        tree = ast.parse("""
def factory():
    return PrerequisiteFetchError("SYNTHETIC_INSTALL_CODE: real factory")

def install_items():
    def never_called():
        return PrerequisiteFetchError("FAKE_NO_ROUTE: nested")
    unused = PrerequisiteFetchError("FAKE_NO_ROUTE: not raised")
    raise factory()

def main():
    try:
        install_items()
    except PrerequisiteFetchError as exc:
        code = str(exc).partition(":")[0]
        progress_stream.write(json.dumps({"event": "install-failed", "code": code}))
        progress_stream.write(json.dumps({"event": "install-complete", "code": "FAKE_NO_ROUTE"}))
""")
        self.assertEqual(_install_failure_codes(tree), {"SYNTHETIC_INSTALL_CODE"})

    def test_unreferenced_cli_factory_is_not_a_build_diagnostic(self) -> None:
        tree = ast.parse("""
def never_called():
    return PackageBuildError("FAKE_NO_ROUTE: uncalled")

def build():
    raise PackageBuildError("SYNTHETIC_BUILD_CODE: actual build")

def cmd_build_package():
    build()
""")
        self.assertEqual(_build_failure_codes(tree), {"SYNTHETIC_BUILD_CODE"})

    def test_reviewed_route_cannot_fall_back_to_arbitrary_literal(self) -> None:
        self.assertIn("REMOVE_PLAN_FAILED", _PLAYER_ROUTE_REQUIRED)
        self.assertEqual(_player_route_evidence({"REMOVE_PLAN_FAILED", "LEGACY_CODE"}, set()),
                         {"LEGACY_CODE"})

    def test_a_single_word_literal_is_a_census_candidate(self) -> None:
        # The registry allows a code with no underscore (CANCELLED is one), so the census must
        # see one in both directions.
        self.assertEqual(C_CODE.findall('player_app_set_error(app, "TIMEOUT", detail);'),
                         ["TIMEOUT"])
        self.assertIn("CANCELLED", codes_in("player"))

    def test_every_code_the_problem_report_can_show_is_registered(self) -> None:
        literals: set[str] = set()
        for relative in PLAYER_SOURCES:
            literals |= set(C_CODE.findall((ROOT / relative).read_text(encoding="utf-8")))
        candidates = {literal for literal in literals
                      if literal not in PLAYER_NOT_CODES
                      and not literal.startswith(PLAYER_NOT_CODE_PREFIXES)
                      and not PLAYER_NOT_CODE_PATTERN.match(literal)}
        additional = _additional_player_codes()
        literals = _player_route_evidence(literals, additional)
        candidates |= additional - PLAYER_NOT_CODES
        shown = codes_in("player", "disc", "decrypt")
        self.assertEqual(sorted(candidates - shown), [],
                         "a new uppercase literal is a registered code or a listed non-code")
        self.assertEqual(sorted(codes_in("player") - literals), [],
                         "registered but no longer in the player")


def _c_block_at(text: str, start: int) -> str:
    """The braced block that opens at or after ``start``, braces included."""
    open_brace = text.index("{", start)
    depth = 0
    for index in range(open_brace, len(text)):
        depth += {"{": 1, "}": -1}.get(text[index], 0)
        if depth == 0:
            return text[open_brace:index + 1]
    raise AssertionError("unbalanced block")


def _registered_literals(text: str) -> set[str]:
    return set(C_CODE.findall(text)) & set(REGISTRY["codes"])


class CardStepTests(unittest.TestCase):
    """#5056: every error card has a button beside Back or a sentence with a next step."""

    def test_every_card_names_a_next_step(self) -> None:
        ui_text = _ui_text()
        found: dict[tuple[str, str], str] = {}
        cards = 0
        for path in sorted((ROOT / "src" / "player").rglob("*.c")):
            if path.name == "player_ui_test.c":  # the UI test's synthetic cards
                continue
            text = path.read_text(encoding="utf-8")
            cards += sum(1 for _ in _CardSource(text, ui_text).cards())
            found |= _cards_without_a_step(text, ui_text)
        self.assertGreater(cards, 80, "the scan no longer finds the player's cards")
        listed = _CARD_STEP_ELSEWHERE.keys() | _CARD_WITHOUT_STEP.keys()
        self.assertEqual({}, {card: text for card, text in found.items() if card not in listed},
                         "end the sentence with what to do, or give the card a button")
        self.assertEqual(set(), listed - found.keys(), "these name a step now: unlist them")

    def _without(self, body: str) -> dict[tuple[str, str], str]:
        return _cards_without_a_step("static void card(PlayerApp *app) {" + body + "}",
                                     {"PLAIN": "The game stopped.", "STEP": "Free some space."})

    def test_a_card_that_only_says_what_failed_is_found(self) -> None:
        call = 'player_app_set_error(app, "SYNTHETIC_CODE", "Title", %s, "%s", VIEW_LIBRARY);'
        key = ("card", "SYNTHETIC_CODE")
        for text in ('"The build stopped. Nothing was changed."', "NK_UI_STR(PLAIN)",
                     'full ? NK_UI_STR(STEP) : "It failed."', "unknown_text(app)"):
            with self.subTest(text=text):
                self.assertIn(key, self._without(call % (text, "Back to library")))
                self.assertEqual({}, self._without(call % (text, "Retry download")))
        message = 'char message[64]; snprintf(message, sizeof(message), "%s", 3);'
        self.assertIn(key, self._without(message % "%d files failed." + call % ("message", "Back")))
        self.assertEqual({}, self._without(
            message % "%d files failed. Close them, then try again." + call % ("message", "Back")))

    def test_a_retry_counts_only_for_the_card_it_is_set_on(self) -> None:
        call = 'player_app_set_error(app, "%s", "Title", "It failed.", "Back", VIEW_LIBRARY);'
        retry = "app->last_error.retry = PLAYER_ERROR_RETRY_BUILD;"
        self.assertEqual({}, self._without(call % "FIRST_CODE" + "if (game) { " + retry + " }"))
        self.assertEqual({("card", "FIRST_CODE")}, self._without(
            "if (early) { " + call % "FIRST_CODE" + " return; } "
            + call % "OTHER_CODE" + retry).keys())
        self.assertEqual({("card", "FIRST_CODE")}, self._without(
            "if (early) { " + call % "FIRST_CODE" + " } else { "
            + call % "OTHER_CODE" + retry + " }").keys())


class EstablishedCauseTests(unittest.TestCase):
    """#5217: a player card's code names what its branch established, and nothing more."""

    def test_a_logs_folder_that_was_not_made_is_not_reported_as_a_full_disk(self) -> None:
        # player_app_logs_dir fails when the folder's path or the folder itself cannot be made;
        # nothing there measures free space, so DISK_FULL would name an unestablished cause.
        sites = 0
        for path in sorted((ROOT / "src" / "player").glob("*.c")):
            text = path.read_text(encoding="utf-8")
            for match in re.finditer(r"if \(!player_app_logs_dir\(", text):
                sites += 1
                with self.subTest(path=path.name, offset=match.start()):
                    self.assertEqual(_registered_literals(_c_block_at(text, match.end())),
                                     {"DATA_DIR_UNAVAILABLE"})
        self.assertGreaterEqual(sites, 2, "the build and the build-tools download both check it")

    def test_a_full_title_settings_table_has_its_own_code(self) -> None:
        body = _c_function("src/player/player_state.c", "player_app_title_play_store")
        self.assertEqual(_registered_literals(body), {"TITLE_SETTINGS_FULL"})

    def test_a_title_missing_after_its_add_is_not_a_library_write_failure(self) -> None:
        # Every branch of main.c that finds no title after its add either stops without a card
        # or raises the lookup's own card; none raises a code of its own.
        main = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        carded = 0
        for match in re.finditer(
                r"(\w+) = player_app_find_added_game\([^;]*\);\s*if \(\1 < 0\) \{", main):
            branch = _c_block_at(main, match.end() - 1)
            with self.subTest(offset=match.start()):
                self.assertEqual(_registered_literals(branch), set())
            carded += "player_app_set_added_title_missing_error(app);" in branch
        self.assertEqual(carded, 1, "PLAY NOW after adding a disc raises the lookup's card")
        helper = _c_function("src/player/player_state.c",
                             "player_app_set_added_title_missing_error")
        self.assertEqual(_registered_literals(helper), {"LIBRARY_TITLE_NOT_FOUND"})


class LibraryTests(unittest.TestCase):
    def test_library_records_use_registered_codes(self) -> None:
        found: set[str] = set()
        for relative in ("tools/library_build.py", "tools/library_sweep.py"):
            found |= _assigned(_tree(relative), {"boundary_code", "failure_class"},
                               {"failure_class", "boundary_code", "identify_error",
                                "first_failure_code"}, {}, set())
        sweep = _tree("tools/library_sweep.py")
        for node in sweep.body:
            if isinstance(node, ast.Assign) and any(
                    isinstance(target, ast.Name) and target.id == "_PUBLIC_SWEEP_BLOCKER_CODES"
                    for target in node.targets):
                found |= {element.value for element in ast.walk(node.value)
                          if isinstance(element, ast.Constant) and isinstance(element.value, str)}
        self.assertGreater(len(found), 5)
        self.assertEqual(sorted(found - codes_in("library", "report", "decrypt")), [])


#: What ends the run, or raises the fatal flow that does.
_RUN_END = re.compile(
    r"\b(?:exit|_Exit|_exit|abort|longjmp|sr_run_end|driver_run_end|aot_return_stop)\s*\("
    r"|\bflow_kind\s*=\s*SR_FLOW_FATAL\b")
_RUN_END_OR_RETURN = re.compile(_RUN_END.pattern + r"|\breturn\b(?!\s+driver_run_end)")
#: What writes a stop event: the runtime's recorders, or the event line itself.
_STOP_EVENT = re.compile(
    r"BOOT_EVENT phase=stop |\b(?:dispatch_record_\w+|aot_return_stop|sched_record_deadlock_stop"
    r"|hle_record_unsupported_import_stop)\s*\(")
_LOG_LINE = re.compile(
    r'\b(?:f?printf\s*\(\s*stderr\s*,|nk_guest_log\s*\(|fputs\s*\()'
    r'\s*((?:"(?:\\.|[^"\\])*"|\s|PRI[a-zA-Z]\d+)+)')
#: The name a log line starts with: NAME_WITH_PARTS, or any name after "SEMANTIC_BOUNDARY: ".
_LOG_NAME = re.compile(
    r"\s*(?:SEMANTIC_BOUNDARY: (%s|[A-Za-z][\w-]*)|([A-Z][A-Z0-9]*(?:_[A-Z0-9]+)+))(?=[:; ])")
_SELFTEST_ARM = re.compile(r"[ \t]*#[ \t]*(if|ifdef|ifndef|else|elif|endif)\b(.*)")
#: Parts of src/rt that are other projects' libraries, or that no game's run links.
_NOT_A_GAME_RUN = re.compile(r"/(?:h264_ffmpeg_sub|atrac3p)/|selftest|_harness\.c$|/funcdiff\.c$")


def _without_selftest_arms(text: str) -> str:
    """The arms a shipped build compiles: a condition on a selftest macro is false there."""
    kept: list[str] = []
    dead: list[bool] = []
    arms: list[bool] = []   # whether the open condition is a selftest's; else both arms may ship
    for line in text.splitlines(keepends=True):
        if match := _SELFTEST_ARM.match(line):
            kind, condition = match.groups()
            selftest = re.search(r"\w*(?:SELFTEST|LIVENESS_TEST)\b", condition) is not None
            if kind in {"if", "ifdef", "ifndef"}:
                negated = kind == "ifndef" or re.search(r"!\s*defined", condition) is not None
                dead.append(selftest and not negated)
                arms.append(selftest)
            elif kind in {"else", "elif"} and arms[-1]:
                dead[-1] = not dead[-1]
            elif kind == "endif":
                dead.pop()
                arms.pop()
            kept.append("\n")
        else:
            kept.append("\n" if any(dead) else line)
    return "".join(kept)


def _named_stops(text: str) -> list[tuple[str, bool]]:
    """(name, whether a stop event is written) for each named log line that a run ends after.

    A line counts when the run ends after it, in the same function and before any return: an
    error the game gets back is no stop. A line printed by a helper whose caller ends the run is
    not seen here.
    """
    code = _without_selftest_arms(_C_COMMENT_OR_LITERAL.sub(
        lambda m: m[0] if m[0].startswith(('"', "'")) else re.sub(r"[^\n]", " ", m[0]), text))
    stops = []
    for line in _LOG_LINE.finditer(code):
        words = "".join(re.findall(r'"((?:\\.|[^"\\])*)"', line[1]))
        name = _LOG_NAME.match(words)
        if name is None:
            continue
        close = re.compile(r"^\}", re.M).search(code, line.end())
        rest = code[line.end():close.start() if close else len(code)]
        # The words of a string end nothing.
        plain = _C_COMMENT_OR_LITERAL.sub(lambda m: " " * len(m[0]), rest)
        end = _RUN_END_OR_RETURN.search(plain)
        if end is None or end[0] == "return":
            continue
        # A fatal flow ends the run after the function's return: the event may follow it.
        after = re.compile(r"\breturn\b").search(plain, end.end())
        limit = end.end() if "flow_kind" not in end[0] else after.start() if after else len(rest)
        event = _STOP_EVENT.search(rest, 0, limit) is not None
        found = [name[1] or name[2]]
        if found == ["%s"]:
            # The name is the function's argument: its callers give it.
            heads = re.findall(r"^\w[\w \t*]*?\b(\w+)\([^;{}]*\)\s*\{", code[:line.start()], re.M)
            found = re.findall(rf'\b{heads[-1]}\(\s*"([\w-]+)"', code) or [heads[-1]]
        stops += [(one, event) for one in found]
    return stops


#: Every named stop in src/rt that writes no stop event, by the reason. A new one belongs here only
#: with a reason of its own: a stop a game can reach needs an event, or the launcher shows no name.
STOPS_WITHOUT_EVENT = {
    "it follows a stop that has written its own event": {
        "HLE_BOUNDARY_STOP", "adhocctl-handler-fault", "matching-handler-fault",
    },
    "a developer's switch or script was refused, or ended the run as it was asked to": {
        "DIRECTSTATE_LOAD_REFUSED", "DIRECTSTATE_REFUSED", "DRIVER_EXPECT_U32", "GE_CAPTURE",
        "INTERP_FLOOR_STOP",   # SR_STOP_AT_FLOOR
        "LOADSTATE_REFUSED", "LOADSTATE_STOPPED",
        "PORT_CHECK_UNAVAILABLE", "PORT_WROTE_GUEST_MEMORY",   # make NK_PORT_CHECK=1, a port author's build
        "REPLAY_REFUSED", "ROUTE_FAIL", "SAVESTATE_REFUSED", "SR_COSIM_FATAL", "SR_DEBUG_COMMANDS",
        "SR_DETERMINISTIC_CLOCK", "SR_DETERMINISTIC_SLICE_US", "SR_DIRECT_STATE", "SR_DIRECT_STATE_IMAGE",
        "SR_FBDUMP", "SR_NOVBPACE", "SR_PAUSE_SCRIPT",
        "SR_REPLAY_CHECKPOINTS", "SR_REPLAY_CHECKPOINT_EVERY", "SR_SAMPLE_SPEC", "SR_SAVESTATE_AT",
        "STALE_CODE_DETECT",
    },
    "the line reports state; the run's end after it is the watchdog's or the game's own": {
        "BOOT_EVENT", "TRACE_EXIT", "WATCHDOG_DISPLAY", "WATCHDOG_MPEG", "WATCHDOG_PSMF",
    },
    "a Lite build has no launcher that reads events": {
        "LITE_64M_RAM_REQUIRED", "LITE_DISC_METADATA_UNSUPPORTED", "LITE_ENTRY_INVALID",
        "LITE_GUEST_ADDRESS_OUT_OF_RANGE", "LITE_GUEST_STACK_UNAVAILABLE",
        "LITE_HOST_HEAP_UNAVAILABLE", "LITE_LOAD_SEGMENT_OUT_OF_RANGE", "LITE_METADATA_UNREADABLE",
        "LITE_PARTITION_UNAVAILABLE", "LITE_STACK_GUARD_UNMAP_FAILED",
        "LITE_TITLE_IMAGE_SIZE_MISMATCH",
    },
    "a gap: the launcher shows this stop without its name once a frame was drawn": {
        "DISPATCH_TABLE_FULL", "ENHANCEMENT_DATA_MISMATCH", "GE_CALL_GUEST", "GE_CALL_GUEST_RV",
        "GE_THREAD",   # after one of the two VRAM stops below, when the GE thread made it
        "GUEST_MEMORY_CHANNEL_UNAVAILABLE", "HLE_REGISTRY_FULL",
        "LOAD_EXEC_ARGUMENT_STAGE_REFUSED", "LOAD_EXEC_SCHEDULER_RESET_REFUSED", "MPEG_CALL_GUEST",
        "SR_CPU_FATAL",
        "SR_IMPORT_FATAL", "SR_PAUSE", "SR_PROCESS_END", "TAIL_TRANSFER_FAULT",
        "RAM_RENDERER_READBACK_FAILED",   # the same exit as the two VRAM stops below
        "VARIABLE_IMPORT_INVALID", "VRAM_DEPTH_WRITEBACK_FAILED", "VRAM_RENDERER_READBACK_FAILED",
        "VTIMER_HANDLER",
    },
}


class NamedStopEventTests(unittest.TestCase):
    def test_every_named_stop_of_the_runtime_writes_an_event_or_has_a_reason(self) -> None:
        silent: dict[str, set[str]] = {}
        recorded: set[str] = set()
        for path in sorted((ROOT / "src" / "rt").rglob("*.[ch]")):
            where = path.relative_to(ROOT).as_posix()
            if _NOT_A_GAME_RUN.search(where):
                continue
            for name, event in _named_stops(path.read_text(encoding="utf-8")):
                if event:
                    recorded.add(name)
                else:
                    silent.setdefault(name, set()).add(where)
        reasons = [name for names in STOPS_WITHOUT_EVENT.values() for name in names]
        self.assertEqual(len(reasons), len(set(reasons)), "a name has two reasons")
        new = {name: sorted(files) for name, files in silent.items() if name not in reasons}
        self.assertEqual(new, {}, "a named stop writes no stop event for the launcher")
        self.assertEqual(set(reasons) - set(silent), set(), "no such stop any more")
        self.assertLessEqual(
            {"AOT_RETURN_SCOPE_CORRUPT", "AOT_RETURN_SCOPE_POP", "AOT_RETURN_TARGET_MISMATCH",
             "AOT_RETURN_TRACKING_CORRUPT", "AOT_RETURN_TRACKING_UNAVAILABLE", "GUEST_DEADLOCK",
             "RESUME_FAULT", "UNSUPPORTED_IMPORT", "null-data-pointer"}, recorded)

    def test_a_new_named_stop_without_an_event_is_found(self) -> None:
        def stops(body: str) -> list[tuple[str, bool]]:
            return _named_stops("static void f(CpuState *s) {\n" + body + "\n}\n")
        line = 'fprintf(stderr, "SEMANTIC_BOUNDARY: NEW_STOP: at 0x%08" PRIx32 "\\n", pc);\n'
        record = 'dispatch_record_semantic_stop_issue("new-stop", 1u);\n'
        self.assertEqual(stops(line + "exit(1);"), [("NEW_STOP", False)])
        self.assertEqual(stops(line + "s->flow_kind = SR_FLOW_FATAL;\nreturn;"), [("NEW_STOP", False)])
        self.assertEqual(stops(line + record + "exit(1);"), [("NEW_STOP", True)])
        self.assertEqual(stops(line + "exit(1);\n" + record), [("NEW_STOP", False)])
        self.assertEqual(stops(line + "/* " + record.strip() + " */ exit(1);"), [("NEW_STOP", False)])
        self.assertEqual(stops(line + "return;"), [])   # an error the game gets back
        self.assertEqual(stops(line + 'puts("no return here");\nexit(1);'), [("NEW_STOP", False)])
        self.assertEqual(stops("#ifdef SR_X_SELFTEST\n" + line + "#endif\nexit(1);"), [])
        named = ('static void g(const char *code) {\n'
                 'fprintf(stderr, "SEMANTIC_BOUNDARY: %s; x\\n", code);\nexit(1);\n}\n'
                 'void h(void) {\ng("ONE_STOP");\n}\n')
        self.assertEqual(_named_stops(named), [("ONE_STOP", False)])

    def test_the_player_reads_both_spellings_of_a_stop_as_one(self) -> None:
        """A stop whose log line is spelled otherwise is in the table the player folds names by."""
        player = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        table = player.split("k_processor_stops[] = {", 1)[1].split("};", 1)[0]
        folded = set(re.findall(r'"([a-z0-9-]+)"', table))
        spelled = set()
        for path in sorted((ROOT / "src" / "rt").rglob("*.[ch]")):
            for log in re.findall(r"SEMANTIC_BOUNDARY: ([A-Z][A-Z0-9_]+)",
                                  path.read_text(encoding="utf-8")):
                spelled.add(log.lower().replace("_", "-"))
        both = spelled & set(REGISTRY["stop_boundaries"]["names"])
        self.assertIn("aot-return-target-mismatch", both)
        self.assertLessEqual(both, folded)


class StopBoundaryTests(unittest.TestCase):
    def test_every_stop_boundary_the_runtime_writes_is_registered(self) -> None:
        body = _c_function("src/rt/recomp.c", "dispatch_semantic_boundary_name")
        names = set(re.findall(r'return "([a-z0-9-]+)";', body))
        recomp = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8")
        names |= set(re.findall(r'return "(interpreter-rejection)";', recomp))
        # Boundaries the dispatcher names directly when it records a stop, with their issue.
        recorded = dict(re.findall(
            r'dispatch_record_semantic_stop_issue\(\s*"([a-z0-9-]+)",\s*(\d+)u\)', recomp))
        self.assertGreater(len(recorded), 1)
        # The linked-call tracking's stops go through aot_return_stop, under the same issue.
        helper = _c_function("src/rt/recomp.c", "aot_return_stop")
        self.assertIn("dispatch_record_semantic_stop_issue(boundary, 0u);", helper)
        recorded.update(dict.fromkeys(re.findall(r'"(aot-return-[a-z-]+)"', recomp), "0"))
        # The scheduler names a deadlock end the same way, without an issue.
        sched = (ROOT / "src" / "rt" / "sched.c").read_text(encoding="utf-8")
        deadlock = re.findall(r'#define SCHED_GUEST_DEADLOCK_BOUNDARY\s+"([a-z0-9-]+)"', sched)
        # Both the relayed stop and the event file omit the issue.
        self.assertNotIn("boundary=%s issue=", sched)
        deadlock_issue = sorted(set(re.findall(r'SCHED_GUEST_DEADLOCK_BOUNDARY, (\d+)u\);', sched)))
        self.assertEqual((len(deadlock), deadlock_issue), (1, ["0"]))
        recorded[deadlock[0]] = deadlock_issue[0]
        names |= set(recorded)
        hle = hle_sources.text()
        names |= set(re.findall(r'#define HLE_LIBFONT_STARTUP_BOUNDARY\s+"([a-z0-9-]+)"', hle))
        # The presenter names a lost graphics device (#3741).
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        lost = re.findall(r'#define GUI_RENDERER_LOST_BOUNDARY\s+"([a-z0-9-]+)"', gui)
        self.assertEqual(len(lost), 1)
        names |= set(lost)
        # And a display the window cannot show the game, its pause menu and its HUD in (#4545).
        display = re.findall(r'#define GUI_DISPLAY_UNSUPPORTED_BOUNDARY\s+"([a-z0-9-]+)"', gui)
        self.assertEqual(len(display), 1)
        names |= set(display)
        # And no presenter able to open the window a launch needs (#5083).
        window = re.findall(r'#define GUI_WINDOW_UNAVAILABLE_BOUNDARY\s+"([a-z0-9-]+)"', gui)
        self.assertEqual(len(window), 1)
        names |= set(window)
        prefixes = set(re.findall(r'"(unsupported-import-)"', hle))
        boundaries = REGISTRY["stop_boundaries"]
        self.assertEqual(names, set(boundaries["names"]))
        for name, issue in recorded.items():
            self.assertEqual(boundaries["names"][name]["issue"], int(issue) or None, name)
        self.assertEqual(prefixes, set(boundaries["prefixes"]))


class BuildToolsStorageTests(unittest.TestCase):
    """#5411: the build tools download calls the disk full only when the system said so."""

    SOURCE = "src/player/package_builder.c"

    def test_disk_full_is_raised_only_from_the_systems_own_error(self) -> None:
        text = (ROOT / self.SOURCE).read_text(encoding="utf-8")
        helper = _c_function(self.SOURCE, "prereq_storage_failure")
        self.assertRegex(helper, r'if \(nk_platform_os_error_is_disk_full\(os_error\)\) \{\s*'
                                 r'if \(code && code_size\) snprintf\(code, code_size, "DISK_FULL"\);')
        self.assertEqual(helper.count('"DISK_FULL"'), 1)
        self.assertEqual(text.count('"DISK_FULL"'), 1,
                         "every other branch hands its OS error to prereq_storage_failure")

    def test_every_save_and_folder_failure_hands_over_its_os_error(self) -> None:
        # The close failure and the Windows Python folders are not reached by the Linux tests.
        download = _c_function(self.SOURCE, "package_builder_download_verified")
        for call in ('nk_fopen_utf8(partial_path, "wb");', "if (fwrite(",
                     "if (fflush(partial_file) != 0)", "if (fclose(partial_file) != 0)"):
            with self.subTest(call=call):
                self.assertRegex(download, r"nk_platform_clear_stream_error\(\);\s*(?:partial_file = )?"
                                           + re.escape(call))
        self.assertEqual(download.count("nk_platform_last_stream_error()"), 4)
        text = (ROOT / self.SOURCE).read_text(encoding="utf-8")
        start = text.index("static DWORD WINAPI bootstrap_python_thread(")
        self.assertEqual(_c_block(text, start).count("prereq_make_folder("), 3)


class LiveCodeTests(unittest.TestCase):
    def test_a_lookup_table_row_does_not_count_as_an_emitter(self) -> None:
        # The player's badge table names codes it can show, but a row there emits nothing.
        table = 'static const T k_error_badges[] = {\n    {"OLD_GONE_CODE", "Game stopped"},\n};\n'
        self.assertNotIn("OLD_GONE_CODE", _emitted_literals(Path("player_state.c"), table))
        emit = 'player_app_set_error(app, "OLD_GONE_CODE", "x");\n'
        self.assertIn("OLD_GONE_CODE", _emitted_literals(Path("player_state.c"), emit))

    def test_every_registered_code_still_appears_in_an_emitter(self) -> None:
        quoted: set[str] = set()
        for path in list((ROOT / "tools").rglob("*.py")) + list((ROOT / "src").rglob("*.[ch]")):
            if path.name.startswith("test_") or "selftest" in path.name:
                continue
            quoted |= _emitted_literals(path, path.read_text(encoding="utf-8", errors="replace"))
        quoted = _player_route_evidence(quoted, _additional_player_codes())
        self.assertEqual(sorted(set(REGISTRY["codes"]) - quoted), [],
                         "move a code no emitter uses to \"retired\"")


class CitedRecordTests(unittest.TestCase):
    """A PSP record that a source or a page cites has its row in ``tools/psp_oracle/manifest.json``."""

    #: Cited records that have no row: older runs, a program that prints an id of its own, the host's stand-in for a
    #: probe, and PSP-GE-EXACT-009, whose program ge-one-over-w is not in the tree yet.
    WITHOUT_ROW = frozenset({
        "PSP-GE-EXACT-009", "PSP-AT3-002", "PSP-AT3-003", "PSP-FONTFILES-001", "PSP-HLE-MODULE-RESULT-001",
        "PSP-MPEG-001", "PSP-REGISTRY-002", "PSP-SAS-001", "PSP-THREAD-K0-001", "PSP-VFPU-001",
    })

    def test_every_cited_record_has_a_row(self) -> None:
        document = json.loads((TOOLS / "psp_oracle" / "manifest.json").read_text(encoding="utf-8"))
        rows = {test["id"] for test in document["tests"]}
        cited: dict[str, str] = {}
        for folder in ("src", "docs", "tests/native"):
            for path in sorted((ROOT / folder).rglob("*")):
                if path.suffix in {".c", ".h", ".md", ".py", ".inc", ".vert", ".frag", ".comp"}:
                    for record in re.findall(r"\bPSP-[A-Z][A-Z0-9]*(?:-[A-Z0-9]+)*-\d{3}\b", path.read_text(encoding="utf-8")):
                        cited.setdefault(record, path.relative_to(ROOT).as_posix())
        self.assertIn("PSP-VFPU-PREFIX-004", cited)
        self.assertEqual({record: where for record, where in cited.items()
                          if record not in rows and record not in self.WITHOUT_ROW}, {})
        self.assertEqual({record for record in self.WITHOUT_ROW if record in rows or record not in cited}, set(),
                         "these have a row now, or nothing cites them: take them out of WITHOUT_ROW")


class DestinationConflictStepsTests(unittest.TestCase):
    """The MIGRATION_DESTINATION_CONFLICT card points at its row, and the row's by-hand steps are
    the ones the refusal-cards case in ``tests/native/test_player_state.c`` follows: the record
    check, the new folder's name and the folders moved, in the row's order."""

    TEST = (ROOT / "tests" / "native" / "test_player_state.c").read_text(encoding="utf-8")
    CARD = (ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8")

    @classmethod
    def _row(cls) -> str:
        rows = [line for line in DOC.splitlines()
                if line.startswith("| `MIGRATION_DESTINATION_CONFLICT` |")]
        assert len(rows) == 1, rows
        return rows[0]

    @classmethod
    def _steps(cls) -> dict[int, str]:
        parts = re.split(r"\((\d)\) ", cls._row())
        return {int(number): text for number, text in zip(parts[1::2], parts[2::2], strict=True)}

    def _c_string(self, name: str) -> str:
        match = re.search(r'#define %s ("(?:[^"\\]|\\.)*")' % name, self.TEST)
        self.assertIsNotNone(match, name)
        assert match is not None
        value = ast.literal_eval(match.group(1))
        self.assertIsInstance(value, str, name)
        assert isinstance(value, str)
        return value

    def test_the_card_names_the_row_and_keeps_only_the_old_folders(self) -> None:
        match = re.search(r'#define NK_UI_EN_ERROR_SAVES_CONFLICT_MESSAGE ((?:"[^"]*"\s*)+)',
                          self.CARD)
        self.assertIsNotNone(match)
        assert match is not None
        card = "".join(re.findall(r'"([^"]*)"', match.group(1)))
        self.assertIn("Leave your original save folders where they are", card)
        self.assertIn("Copy details has the steps", card)
        self.assertNotIn("docs/", card)
        self.assertNotIn("already copied", card)
        steps = re.search(r'#define NK_UI_EN_ERROR_SAVES_CONFLICT_STEPS ("[^"]*")', self.CARD)
        self.assertIsNotNone(steps)
        assert steps is not None
        self.assertEqual('"docs/FAILURE_CODES.md, MIGRATION_DESTINATION_CONFLICT"', steps.group(1))
        self.assertLess(len(card.encode("utf-8")), 512)  # ErrorState.message

    def test_the_row_moves_exactly_what_the_native_test_moves(self) -> None:
        steps = self._steps()
        self.assertEqual(sorted(steps), [1, 2, 3, 4, 5, 6])
        listed = re.search(r"memstick_by_hand_moves\[\] = \{(.*?)\};", self.TEST, re.S)
        self.assertIsNotNone(listed)
        assert listed is not None
        moves = re.findall(r'"([^"]*)"', listed.group(1))
        self.assertEqual(re.findall(r"`saves/([^`]+)`", steps[5]), moves)
        self.assertIn("`%s`" % self._c_string("MEMSTICK_BY_HAND_STATE"), steps[3])
        self.assertIn("`%s`" % self._c_string("MEMSTICK_BY_HAND_FOLDER"), steps[4])

    def test_no_step_moves_without_a_copy_or_merges_two_folders(self) -> None:
        steps = self._steps()
        self.assertEqual(sorted(steps), [1, 2, 3, 4, 5, 6])
        self.assertIn("Copy the whole `saves` folder into a new, empty folder", steps[2])
        self.assertIn("keep that copy until your saves load", steps[2])
        self.assertTrue(steps[5].startswith("With the copy from step 2 kept, move"))
        self.assertIn("never use a folder that already exists", steps[4])
        for number, text in steps.items():
            if number != 5:
                self.assertNotRegex(text, r"\b[Mm]ove (each|the|it|them)\b", number)
        self.assertIn("delete nothing", self._row())
        self.assertNotIn("any files already copied in place", self._row())

if __name__ == "__main__":
    unittest.main()
