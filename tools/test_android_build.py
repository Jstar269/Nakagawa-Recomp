# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Static checks of the Android build (android/, #360) against the rest of the repository.

The Android app is built with Gradle and the NDK, which hosted CI does not run, so the contracts
it shares with the desktop build are checked here, without an SDK:

- the runtime inventory nk_add_title_runtime() compiles (CMakeLists.txt) is the Makefile's
  runtime link (RT_SRCS with the public backends and the POSIX platform, RT_GE_O, the ATRAC3+
  import and bridge, the FFmpeg H.264 subset), so a source added to one is not missing from the
  other;
- SDL3 and SDL3_ttf are pinned to the commits hosted CI builds;
- only opt-in Online play and the update check need INTERNET (AGENTS.md section 5), and only
  the player's INSTALL button uses REQUEST_INSTALL_PACKAGES;
- the names the native and Java halves use to find each other agree;
- machine-local Android state stays out of the repository.

`AndroidShowcaseBuildTests` checks real libraries instead: the showcase packages that hosted
android_build compiles for aarch64-linux-android with the NDK Clang (#3444), or a local build
named by its environment variables.
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping
import contextlib
import functools
import hashlib
import inspect
import io
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import signal
import stat
import struct
import subprocess
import tarfile
import tempfile
import textwrap
import types
from typing import IO, Any, NoReturn
import unittest
from unittest import mock
import sys
import warnings
import xml.etree.ElementTree as ET
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_test_runner as runner  # noqa: E402
import ci_test_shards  # noqa: E402
from makefile_text import read_makefile  # noqa: E402
import stage_install  # noqa: E402
from test_release_notes_download_checks import POWERSHELL_7, find_shell, shell_env  # noqa: E402

ROOT = Path(__file__).resolve().parents[1]
ANDROID = ROOT / "android"


def _make_assignments(*texts: str) -> dict[str, list[str]]:
    """Every `NAME :=|?=|= value` in the texts, continuation lines joined, in order."""
    out: dict[str, list[str]] = {}
    for text in texts:
        text = text.replace("\\\n", " ")
        for line in text.splitlines():
            match = re.match(r"^([A-Za-z0-9_]+)\s*(?::=|\?=|=)\s*(.*)$", line)
            if match:
                out.setdefault(match.group(1), []).append(match.group(2))
    return out


def _expand(value: str, assignments: dict[str, list[str]], choose: dict[str, str]) -> list[str]:
    words: list[str] = []
    for word in value.split():
        match = re.fullmatch(r"\$\(([A-Za-z0-9_]+)\)", word)
        if not match:
            words.append(word)
            continue
        name = match.group(1)
        candidates = assignments.get(name, [])
        chosen = choose.get(name)
        if chosen is not None:
            candidates = [c for c in candidates if chosen in c] or candidates
        words += _expand(candidates[0], assignments, choose) if candidates else []
    return words


def _make_exported_names(text: str) -> set[str]:
    """Every variable the makefile text ``export``s, alone or after a target (``goal: export X``)."""
    return set(re.findall(r"(?m)^(?:[^\s#][^:\n]*:\s*)?export\s+([A-Za-z_][A-Za-z0-9_]*)", text))


def _isolated_make_environment(environ: Mapping[str, str]) -> dict[str, str]:
    """``environ`` without what an outer make hands a child make, for a plan of this repository.

    Run under make (``make contrib-check``, ``make test``), this process inherits every variable
    the makefiles export with the outer make's value, and MAKEFLAGS, which carries the outer
    command line's variable overrides. A child ``make -n`` would take each of those over its own
    ``?=`` default: a Windows outer make exports ``H264_FFMPEG=0``, and the Android plan then
    drops the vendored FFmpeg sources. NK_TARGET, CC and CFLAGS are the overrides the plans set.
    """
    caller_only = {"NK_TARGET", "CC", "CFLAGS", "MAKEFLAGS", "MFLAGS", "MAKELEVEL", "MAKEOVERRIDES"}
    caller_only |= _make_exported_names(read_makefile())
    return {key: value for key, value in environ.items() if key.upper() not in caller_only}


def _compiled_sources(dry_run: str) -> set[str]:
    """The ``.c`` files a ``make -n`` plan compiles, recipes spanning lines joined."""
    commands = dry_run.replace("\\\n", " ").splitlines()
    return {m.group(1) for c in commands for m in [re.search(r" -c (\S+\.c) -o \S+\.o\b", c)] if m}


def _cmake_list(text: str, name: str) -> list[str]:
    match = re.search(r"^set\(" + re.escape(name) + r"\b(.*?)\)", text, re.S | re.M)
    if not match:
        raise AssertionError(f"CMakeLists.txt has no set({name} ...)")
    return [w for w in match.group(1).split() if not w.startswith("#")]


def _unconditional_definitions(text: str, variable: str) -> set[str]:
    """The ``-DNAME`` tokens assigned to ``variable`` outside an ifeq/ifdef/ifndef block.

    A definition a Makefile adds only for one profile is deliberately absent here: the
    parity check is about the macros every normal build of the variable carries.
    """
    definitions: set[str] = set()
    depth = 0
    assignment = re.compile(r"^(?:override\s+)?" + re.escape(variable) + r"\s*(?::=|\?=|\+=|=)\s*(.*)$")
    for line in text.replace("\\\n", " ").splitlines():
        stripped = line.strip()
        if re.match(r"^(?:ifeq|ifneq|ifdef|ifndef)\b", stripped):
            depth += 1
            continue
        if re.match(r"^endif\b", stripped):
            depth = max(0, depth - 1)
            continue
        if depth:
            continue
        match = assignment.match(stripped)
        if match:
            definitions.update(token[2:] for token in match.group(1).split()
                               if token.startswith("-D") and len(token) > 2)
    return definitions


# The licence texts the APK carries, which the app unpacks to <files>/assets/licenses (#4541).
APK_LICENCE_DIR = "assets/app/assets/licenses/"
# The project's replacement PSP fonts and the UI fonts in the APK, each beside its OFL text (#4645).
APK_FONT_DIR = "assets/app/font/"
APK_UI_FONT_DIR = "assets/app/assets/fonts/ui/"
# Those of the SDL3 and SDL3_ttf builds the APK bundles: (path in the pinned checkout, name in the APK).
DEPS_LICENCE_TEXTS = (
    ("SDL_ttf/LICENSE.txt", "SDL_ttf-LICENSE.txt"),
    ("SDL_ttf/external/freetype/LICENSE.TXT", "FreeType-LICENSE.TXT"),
    ("SDL_ttf/external/freetype/docs/FTL.TXT", "FreeType-FTL.TXT"),
    ("SDL_ttf/external/harfbuzz/COPYING", "HarfBuzz-COPYING"),
    ("SDL_ttf/external/plutosvg/LICENSE", "plutosvg-LICENSE"),
    ("SDL_ttf/external/plutovg/LICENSE", "plutovg-LICENSE"),
    ("SDL/src/video/yuv2rgb/LICENSE", "yuv2rgb-LICENSE"),
    ("SDL_ttf/external/freetype/src/bdf/README", "FreeType-bdf-README"),
    ("SDL_ttf/external/freetype/src/pcf/README", "FreeType-pcf-README"),
    ("SDL_ttf/external/harfbuzz/src/ms-use/COPYING", "HarfBuzz-ms-use-COPYING"),
)
# android/app/build.gradle.kts as the source check knows it (#4541). The check is fail-closed: the
# staging task and the asset pattern must read exactly as below, and any other line of the Android
# Gradle files that names the task, its folder or the licence folder, or sets an asset pattern,
# fails it, by its line. A change to them is added here on purpose, once a built APK has shown
# that every licence text still reaches it (AndroidApkLicenceTextTests). It checks the written
# form only: which files repoRoot and depsDir name, and what Gradle runs, the APK check decides.
APK_GRADLE = "android/app/build.gradle.kts"
# Every line of code of the stageBundledAssets task, in order ('//' comment lines and blank lines
# aside, which can neither hold nor hide code).
APK_STAGING_TASK = (
    'val stageBundledAssets = tasks.register<Sync>("stageBundledAssets") {',
    '    dependsOn(fetchNativeDeps)',
    '    dependsOn(generateProjectFonts)',
    '    dependsOn(generateProjectNotices)',
    '    into(bundledAssets)',
    '    from(File(playerRoot, "assets/fonts/ui")) { into("app/assets/fonts/ui") }',
    '    from(projectFontDir) {',
    '        include(projectFonts.flatMap { listOf("$it.pgf", "$it.json", "$it-OFL.txt") })',
    '        into("app/font")',
    '    }',
    '    from(File(depsDir, "SDL_ttf/LICENSE.txt")) { into("app/assets/licenses"); rename { "SDL_ttf-LICENSE.txt" } }',
    '    from(File(depsDir, "SDL_ttf/external/freetype/LICENSE.TXT")) { into("app/assets/licenses"); rename { "FreeType-LICENSE.TXT" } }',
    '    from(File(depsDir, "SDL_ttf/external/freetype/docs/FTL.TXT")) { into("app/assets/licenses"); rename { "FreeType-FTL.TXT" } }',
    '    from(File(depsDir, "SDL_ttf/external/harfbuzz/COPYING")) { into("app/assets/licenses"); rename { "HarfBuzz-COPYING" } }',
    '    from(File(depsDir, "SDL_ttf/external/plutosvg/LICENSE")) { into("app/assets/licenses"); rename { "plutosvg-LICENSE" } }',
    '    from(File(depsDir, "SDL_ttf/external/plutovg/LICENSE")) { into("app/assets/licenses"); rename { "plutovg-LICENSE" } }',
    '    from(File(depsDir, "SDL/src/video/yuv2rgb/LICENSE")) { into("app/assets/licenses"); rename { "yuv2rgb-LICENSE" } }',
    '    from(File(depsDir, "SDL_ttf/external/freetype/src/bdf/README")) { into("app/assets/licenses"); rename { "FreeType-bdf-README" } }',
    '    from(File(depsDir, "SDL_ttf/external/freetype/src/pcf/README")) { into("app/assets/licenses"); rename { "FreeType-pcf-README" } }',
    '    from(File(depsDir, "SDL_ttf/external/harfbuzz/src/ms-use/COPYING")) { into("app/assets/licenses"); rename { "HarfBuzz-ms-use-COPYING" } }',
    '    from(File(repoRoot, "LICENSE")) { into("app/assets/licenses") }',
    '    from(File(repoRoot, "NOTICE.md")) { into("app/assets/licenses") }',
    '    from(File(repoRoot, "CREDITS.md")) { into("app/assets/licenses") }',
    '    from(File(projectNotices, "THIRD_PARTY_NOTICES")) { into("app/assets/licenses/THIRD_PARTY_NOTICES") }',
    '    from(File(playerRoot, "assets/music/launcher/ChillLofi.ogg")) { into("app/assets/music/launcher") }',
    '    from(File(playerRoot, "assets/music/launcher/PROVENANCE.md")) { into("app/assets/music/launcher") }',
    '    from(File(playerRoot, "assets/redump")) { into("app/assets/redump") }',
    '    from(File(repoRoot, "assets/enhancements")) {',
    '        include("*-60hz.json", "*-cull.json")',
    '        into("app/assets/enhancements")',
    '    }',
    '    from(vfpuTables) { into("app/assets/vfpu") }',
    '    for (title in titles) {',
    '        from(title.image) { into("app/titles/${title.id}"); rename { "${title.id}_image.bin" } }',
    '        from(File(title.dir, "package.json")) { into("app/titles/${title.id}") }',
    '    }',
    '    demos?.let { root -> from(File(root, "THIRD_PARTY_NOTICES")) { into("app/demos/THIRD_PARTY_NOTICES") } }',
    '    for (demo in demoPackages) {',
    '        from(demo.dir) {',
    '            include(demo.listed + "completion-manifest.json")',
    '            into("app/demos/packages/${demo.dir.name}")',
    '        }',
    '        from(File(demo.dir.parentFile.parentFile, "images/${demo.dir.name}.iso")) { into("app/demos/images") }',
    '    }',
    '}',
)
# The lines outside the task that name it or its folder: the folder, the app's asset source, and
# the build's dependency on the task. Each must be there once.
APK_STAGING_WIRING = (
    'val bundledAssets: File = layout.buildDirectory.dir("generated/nk-assets").get().asFile',
    '            assets.directories.add(bundledAssets.path)',
    '    dependsOn(fetchNativeDeps, stageBundledAssets)',
)
# The asset pattern: aapt's default without its "." and "_" rules (a demo package lists dot
# files), as the androidResources block sets it, its three lines of code in order.
APK_ASSET_PATTERN = "!.svn:!.git:!.ds_store:!*.scc:!CVS:!thumbs.db:!picasa.ini:!*~"
APK_ASSET_SETTING = (
    "    androidResources {",
    f'        ignoreAssetsPattern = "{APK_ASSET_PATTERN}"',
    "    }",
)
# What a line names that makes it part of the staging or the asset pattern.
_GRADLE_STAGING_NAME = re.compile(r"stageBundledAssets|bundledAssets|assets/licenses")
_GRADLE_ASSET_SETTING_NAME = re.compile(r"ignoreAssets|androidResources|aaptOptions|AAPT_IGNORE",
                                        re.I)
# A copy of a licence text in APK_STAGING_TASK: (root, source path, name in the APK).
_APK_LICENCE_STEP = re.compile(
    r'^    from\(File\((repoRoot|depsDir), "([^"$]+)"\)\) \{ into\("app/assets/licenses"\)'
    r'(?:; rename \{ "([^"$]+)" \})? \}$')


def project_root_documents() -> tuple[str, ...]:
    """The project's own licence, notices and credits every package carries at its root: the
    root documents a Windows package must hold (build_installer.REQUIRED_PACKAGE_FILES) and the
    project notices the package step copies (package_notices.PROJECT_NOTICE_FILES)."""
    import build_installer  # noqa: PLC0415
    import package_notices  # noqa: PLC0415

    names = {name for name in build_installer.REQUIRED_PACKAGE_FILES
             if "/" not in name and name != build_installer.SUMS_NAME}
    names.update(package_notices.PROJECT_NOTICE_FILES)
    return tuple(sorted(names))


def _blank_block_comments(text: str) -> str:
    """text with each '/* */' block comment (nested ones as Kotlin reads them) replaced by spaces,
    its line breaks kept so line numbers stay. A scanner, not a pattern: a '//' comment runs to the
    end of its line and a string or character literal to its closing quote, and a '/*' or '//' inside
    either (or '//' inside a block comment) starts nothing, so code that follows is never eaten."""
    out: list[str] = []
    i, size, depth = 0, len(text), 0
    while i < size:
        two = text[i:i + 2]
        char = text[i]
        if depth:
            if two == "/*":
                depth, step = depth + 1, 2
            elif two == "*/":
                depth, step = depth - 1, 2
            else:
                step = 1
            out.append("".join(c if c == "\n" else " " for c in text[i:i + step]))
            i += step
        elif two == "/*":
            depth = 1
            out.append("  ")
            i += 2
        elif two == "//":
            end = text.find("\n", i)
            end = size if end < 0 else end
            out.append(text[i:end])
            i = end
        elif text.startswith('"""', i):
            end = text.find('"""', i + 3)
            end = size if end < 0 else end + 3
            out.append(text[i:end])
            i = end
        elif char == '"':
            j = i + 1
            while j < size and text[j] not in '"\n':
                j += 2 if text[j] == "\\" else 1
            if j < size and text[j] == '"':
                j += 1
            out.append(text[i:j])
            i = j
        elif char == "'" and (m := re.match(r"'(?:\\.[^'\n]*|[^'\\\n])'", text[i:i + 12])):
            out.append(m.group())
            i += m.end()
        else:
            out.append(char)
            i += 1
    return "".join(out)


def _gradle_code_lines(text: str) -> list[tuple[int, str]]:
    """(line number, line) of each line of Kotlin or properties text that is not blank and not a
    '//' comment line, with the text of each '/* */' block comment taken out (a statement inside
    one does not run)."""
    text = _blank_block_comments(text)
    return [(number, line) for number, line in enumerate(text.splitlines(), 1)
            if line.strip() and not line.lstrip().startswith("//")]


def apk_gradle_problems(gradle: str, others: Mapping[str, str] | None = None) -> list[str]:
    """What in the Android Gradle files is not the licence staging and the asset pattern the source
    check knows (APK_STAGING_TASK, APK_STAGING_WIRING, APK_ASSET_SETTING), each named by its file and
    line: gradle is android/app/build.gradle.kts, others the other Gradle files by their path."""
    problems: list[str] = []
    code = _gradle_code_lines(gradle)
    known: set[int] = set()
    opening = [index for index, (_, line) in enumerate(code) if line == APK_STAGING_TASK[0]]
    if len(opening) != 1:
        problems.append(f"{APK_GRADLE}: {len(opening)} lines open stageBundledAssets as the check "
                        f"knows it: {APK_STAGING_TASK[0]}")
    else:
        for offset, expected in enumerate(APK_STAGING_TASK):
            index = opening[0] + offset
            if index >= len(code):
                problems.append(f"{APK_GRADLE}: the file ends inside stageBundledAssets")
                break
            number, line = code[index]
            if line != expected:
                problems.append(f"{APK_GRADLE}:{number}: stageBundledAssets is not the staging the "
                                f"check knows (it expects {expected.strip()!r}): {line.strip()}")
                break
            known.add(index)
    setting = [index for index, (_, line) in enumerate(code) if line == APK_ASSET_SETTING[0]]
    if len(setting) != 1:
        problems.append(f"{APK_GRADLE}: {len(setting)} androidResources blocks as the check knows it")
    else:
        for offset, expected in enumerate(APK_ASSET_SETTING):
            index = setting[0] + offset
            number, line = code[index] if index < len(code) else (0, "")
            if line != expected:
                problems.append(f"{APK_GRADLE}:{number}: not the asset pattern the check knows (it "
                                f"expects {expected.strip()!r}): {line.strip()}")
                break
            known.add(index)
    wiring = list(APK_STAGING_WIRING)
    for index, (number, line) in enumerate(code):
        if index in known:
            continue
        if line in wiring:
            wiring.remove(line)
        elif _GRADLE_STAGING_NAME.search(line):
            problems.append(f"{APK_GRADLE}:{number}: names the staging or its folder in a way the "
                            f"check does not know: {line.strip()}")
        elif _GRADLE_ASSET_SETTING_NAME.search(line):
            problems.append(f"{APK_GRADLE}:{number}: an asset setting the check does not know: "
                            f"{line.strip()}")
    problems.extend(f"{APK_GRADLE}: missing {line.strip()!r}" for line in wiring)
    for path, other in sorted((others or {}).items()):
        for number, line in _gradle_code_lines(other):
            if _GRADLE_STAGING_NAME.search(line) or _GRADLE_ASSET_SETTING_NAME.search(line):
                problems.append(f"{path}:{number}: names the staging or an asset setting outside "
                                f"{APK_GRADLE}: {line.strip()}")
    return problems


def android_other_gradle_files() -> dict[str, str]:
    """The Android Gradle files besides android/app/build.gradle.kts, by their repository path."""
    return {path.relative_to(ROOT).as_posix(): path.read_text(encoding="utf-8")
            for path in sorted(ANDROID.rglob("*"))
            if path.is_file() and path.suffix in (".kts", ".gradle", ".properties", ".toml")
            and path.relative_to(ROOT).as_posix() != APK_GRADLE
            and not {"build", ".gradle", ".cxx"} & set(path.relative_to(ANDROID).parts)}


def apk_licence_steps() -> list[tuple[str, str, str]]:
    """(root, source path, name in the APK) of each licence text the known staging copies."""
    steps: list[tuple[str, str, str]] = []
    for line in APK_STAGING_TASK:
        match = _APK_LICENCE_STEP.match(line)
        if match:
            root, source, rename = match.groups()
            steps.append((root, source, rename or source.rsplit("/", 1)[-1]))
    return steps


@functools.cache
def generated_notice_texts() -> dict[str, bytes | None]:
    """The third-party notices tools/package_notices.py generates for every package, by their name
    in the APK. The index and the source page name the commit built from, so they are None."""
    import package_notices  # noqa: PLC0415

    with tempfile.TemporaryDirectory(prefix="nk-apk-notices-") as folder:
        root = Path(folder)
        package_notices.generate_package_notices(root, repo_root=ROOT, toolchain_root=root / "no-toolchain")
        return {path.relative_to(root).as_posix(): None if path.name in ("index.json", "SOURCE.txt") else path.read_bytes()
                for path in sorted((root / "THIRD_PARTY_NOTICES").rglob("*")) if path.is_file()}


def apk_expected_licence_texts(deps_dir: Path | None) -> dict[str, bytes | None]:
    """Each licence text an APK built from this checkout must carry, by its name in the APK, with
    the bytes it must hold, independent of the Gradle script that stages them: the project's
    root documents (project_root_documents), the repository's bytes, the generated third-party
    notices (generated_notice_texts), and the SDL3 and SDL3_ttf texts
    (DEPS_LICENCE_TEXTS), the pinned checkout's bytes (deps_dir, Gradle's nk.depsDir), or
    None (present and not empty) without one. A staging that copies the wrong file under a
    right name, or stages a text not listed here, fails against it."""
    expected: dict[str, bytes | None] = {name: (ROOT / name).read_bytes()
                                         for name in project_root_documents()}
    expected.update(generated_notice_texts())
    for source, name in DEPS_LICENCE_TEXTS:
        expected[name] = (deps_dir / source).read_bytes() if deps_dir is not None else None
    return expected


def aapt_ignores(name: str, is_dir: bool, pattern: str) -> bool:
    """Whether the Android asset merge leaves out a file or folder of this name under the aapt
    ignore pattern Gradle's androidResources.ignoreAssetsPattern sets: ':'-separated entries,
    each optionally marked '!' (left out without a warning) and '<dir>' or '<file>' (folders or
    files only), matching a whole name, a '<prefix>*' or a '*<suffix>', case-insensitively. A
    bare '*' matches every name, as the Android Gradle Plugin's asset merge reads it (#4541
    review: ':!<file>*' left every app asset out of a built APK).

    The second check of the asset pattern: the first is that build.gradle.kts sets exactly
    APK_ASSET_PATTERN (apk_gradle_problems); this one says that pattern keeps every licence and
    font file the APK must carry, under the names they have now."""
    if name in (".", ".."):
        return True
    folded = name.casefold()
    for entry in pattern.split(":"):
        entry = entry.removeprefix("!")
        if entry.startswith("<dir>"):
            if not is_dir:
                continue
            entry = entry[len("<dir>"):]
        elif entry.startswith("<file>"):
            if is_dir:
                continue
            entry = entry[len("<file>"):]
        if not entry:
            continue
        entry = entry.casefold()
        if entry.startswith("*"):
            if folded.endswith(entry[1:]):
                return True
        elif entry.endswith("*"):
            if folded.startswith(entry[:-1]):
                return True
        elif folded == entry:
            return True
    return False


def aapt_ignored_paths(paths: Iterable[str], pattern: str) -> list[str]:
    """The asset paths (relative to an asset folder, '/'-separated) the pattern leaves out of the
    APK: a path goes when its file name or any folder above it matches."""
    ignored = []
    for path in paths:
        parts = path.split("/")
        if any(aapt_ignores(part, index < len(parts) - 1, pattern) for index, part in enumerate(parts)):
            ignored.append(path)
    return ignored


def apk_licence_problems(apk: Path, expected: Mapping[str, bytes | None]) -> list[str]:
    """What is wrong with the licence texts the APK carries under APK_LICENCE_DIR: each expected
    name is there exactly once, not empty and, where its text is known, byte for byte that text;
    and nothing else is there."""
    problems: list[str] = []
    with zipfile.ZipFile(apk) as archive:
        found: dict[str, list[zipfile.ZipInfo]] = {}
        for info in archive.infolist():
            if info.filename.startswith(APK_LICENCE_DIR):
                found.setdefault(info.filename[len(APK_LICENCE_DIR):], []).append(info)
        for name, text in sorted(expected.items()):
            entries = found.get(name, [])
            if len(entries) != 1:
                problems.append(f"{name}: {len(entries)} entries")
                continue
            data = archive.read(entries[0])
            if not data:
                problems.append(f"{name}: empty")
            elif text is not None and data != text:
                problems.append(f"{name}: truncated, {len(data)} of {len(text)} bytes"
                                if text.startswith(data) else f"{name}: not the expected text")
        problems.extend(f"{name}: not a licence text the build stages"
                        for name in sorted(set(found) - set(expected)))
    return problems


def apk_project_fonts() -> list[str]:
    """The project fonts the APK ships: build.gradle.kts's projectFonts, which
    test_the_apk_ships_the_project_fonts_where_the_launch_reads_them holds to the Makefile's own set."""
    listed = re.search(r"val projectFonts: List<String> = listOf\((.*?)\)",
                       (ROOT / APK_GRADLE).read_text(encoding="utf-8"), flags=re.S)
    return re.findall(r'"(nk[a-z0-9]+)"', listed.group(1)) if listed else []


def apk_font_licence_problems(apk: Path, fonts: Iterable[str]) -> list[str]:
    """What is wrong with the OFL texts beside the fonts the APK carries (#4645). Each project font
    named, and any other the APK holds, has one <name>-OFL.txt with the whole licence text of every
    source its own manifest (<name>.json) records. Each UI font folder has its OFL.txt, byte for
    byte the repository's."""
    problems: list[str] = []
    with zipfile.ZipFile(apk) as archive:
        members = archive.namelist()

        def one(name: str) -> bytes | None:
            """The one member of this name, or None once its problem is named."""
            data = archive.read(name) if members.count(name) == 1 else b""
            if not data:
                problems.append(f"{name}: empty" if name in members and members.count(name) == 1
                                else f"{name}: {members.count(name)} entries")
            return data or None

        shipped = {name[len(APK_FONT_DIR):-len(".pgf")] for name in members
                   if name.startswith(APK_FONT_DIR) and name.endswith(".pgf")}
        for font in sorted({*fonts, *shipped}):
            text = one(f"{APK_FONT_DIR}{font}-OFL.txt")
            record = one(f"{APK_FONT_DIR}{font}.json")
            if text is None or record is None:
                continue
            manifest = json.loads(record)
            for source in (manifest, manifest.get("fallback")):
                if source and not source["license"]["license_text"].strip():
                    problems.append(f"{APK_FONT_DIR}{font}.json: records no licence text")
                elif source and (source["license"]["license_text"].replace("\r\n", "\n")
                                 not in text.decode("utf-8").replace("\r\n", "\n")):
                    problems.append(f"{APK_FONT_DIR}{font}-OFL.txt: not the whole licence of "
                                    f"{source['license']['family']}")
        ui = ROOT / "assets" / "fonts" / "ui"
        folders = {path.parent.relative_to(ui).as_posix() for path in ui.rglob("*.ttf")}
        folders |= {name[len(APK_UI_FONT_DIR):].rpartition("/")[0] for name in members
                    if name.startswith(APK_UI_FONT_DIR) and name.endswith((".ttf", ".otf"))}
        for folder in sorted(folders):
            text = one(f"{APK_UI_FONT_DIR}{folder}/OFL.txt")
            source_text = ui / folder / "OFL.txt"
            if text is not None and not (source_text.is_file() and source_text.read_bytes() == text):
                problems.append(f"{APK_UI_FONT_DIR}{folder}/OFL.txt: not the expected text")
    return problems


class AndroidRuntimeInventoryTests(unittest.TestCase):
    def setUp(self) -> None:
        self.cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.make = _make_assignments(read_makefile(ROOT))
        # The Android runtime is a POSIX build: the POSIX platform backend, and the H.264 subset
        # (H264_FFMPEG=1 off Windows) rather than the empty list.
        self.choose = {"PLAYER_PLATFORM_SRC": "posix", "H264_SUB_SRCS": "nk_h264_api.c"}

    def test_runtime_sources_match_the_makefile_link(self) -> None:
        make_rt = _expand(self.make["RT_SRCS"][0], self.make, self.choose)
        self.assertIn("src/core/nk_platform_posix.c", make_rt)
        ui = (_cmake_list(self.cmake, "NK_UI_CORE_SOURCES") +
              _cmake_list(self.cmake, "NK_UI_EDGE_SOURCES") +
              ["src/ui/backend/nk_ui_sdlr.c", "src/ui/backend/nk_ui_vk.c"] +
              _cmake_list(self.cmake, "NK_UI_OVERLAY_C9C_SOURCES") +
              ["src/rt/overlay/overlay_host.c"])
        cmake_rt = _cmake_list(self.cmake, "NK_RUNTIME_SOURCES") + ui
        self.assertEqual(sorted(cmake_rt), sorted(make_rt))
        self.assertEqual(len(cmake_rt), len(set(cmake_rt)), "a runtime source is listed twice")

    def test_ge_atrac_and_h264_sources_match(self) -> None:
        self.assertIn("$(RT_GE_O): src/rt/ge.c", read_makefile(ROOT))
        self.assertEqual(_cmake_list(self.cmake, "NK_RUNTIME_GE_SOURCE"), ["src/rt/ge.c"])
        self.assertEqual(_cmake_list(self.cmake, "NK_RUNTIME_ATRAC3P_SOURCES"),
                         _expand(self.make["ATRAC3P_SRCS"][0], self.make, self.choose))
        self.assertEqual(_cmake_list(self.cmake, "NK_RUNTIME_ATRAC3P_BRIDGE_SOURCE"),
                         ["src/rt/atrac3p_bridge.c"])
        self.assertEqual(_cmake_list(self.cmake, "NK_RUNTIME_H264_SUB_SOURCES"),
                         _expand("$(H264_SUB_SRCS)", self.make, self.choose))

    def test_every_listed_source_exists(self) -> None:
        for name in ("NK_RUNTIME_SOURCES", "NK_RUNTIME_ATRAC3P_SOURCES",
                     "NK_RUNTIME_H264_SUB_SOURCES"):
            for source in _cmake_list(self.cmake, name):
                self.assertTrue((ROOT / source).is_file(), f"{name}: {source} does not exist")

    def test_only_the_imported_h264_units_are_compiled_with_w(self) -> None:
        # nk_h264_api.c is project-authored (src/rt/h264_ffmpeg_sub/PROVENANCE.md), so, as in
        # the Makefile's h264sub_nk_h264_api.o rule, it keeps the project warning set; only
        # the imported FFmpeg units, kept byte-identical, take -w.
        def options(name: str) -> list[str]:
            match = re.search(r"target_compile_options\(\$\{target\}_" + name + r" PRIVATE(.*?)\)",
                              self.cmake, re.S)
            self.assertIsNotNone(match, f"no compile options for ${{target}}_{name}")
            assert match is not None
            return match.group(1).split()
        for line in ('list(FILTER h264sub EXCLUDE REGEX "/nk_h264_api[.]c$")',
                     'list(FILTER h264api INCLUDE REGEX "/nk_h264_api[.]c$")',
                     "add_library(${target}_h264_api OBJECT ${h264api})",
                     "$<TARGET_OBJECTS:${target}_h264_api>"):
            self.assertTrue(line in self.cmake, f"CMakeLists.txt lacks {line}")
        self.assertIn("-w", options("h264"))
        self.assertNotIn("-w", options("h264_api"))
        self.assertIn("-Wall", options("h264_api"))

    def _options(self, name: str) -> list[str]:
        match = re.search(r"target_compile_options\(\$\{target\}_" + name + r" PRIVATE(.*?)\)",
                          self.cmake, re.S)
        self.assertIsNotNone(match, f"no compile options for ${{target}}_{name}")
        assert match is not None
        return match.group(1).split()

    def test_generated_c_compiles_as_a_package_build_compiles_it(self) -> None:
        """#3968: the bundled title compiled its generated C at -O0 -w, without
        -fno-strict-aliasing, while a package compiles it at PACKAGE_RECOMP_OPT with RECOMP_FLAGS.
        The level comes from package_cache.py (nk_package_optimization) and the flags are the
        Makefile's RECOMP_FLAGS after $(RECOMP_OPT)."""
        self.assertEqual(self._options("gen"), ["${recomp_opt}", "${recomp_flags}", "${fp_contract}",
                                                "${elf_visibility}"])
        self.assertIn('nk_package_optimization("${root}" runtime_opt recomp_opt)', self.cmake)
        recomp = re.search(r"^\s*set\(recomp_flags ([^)]*)\)", self.cmake, re.M)
        gcc_only = re.search(r"list\(APPEND recomp_flags ([^)]*)\)", self.cmake)
        self.assertIsNotNone(recomp)
        self.assertIsNotNone(gcc_only)
        assert recomp is not None and gcc_only is not None
        smoke = (ROOT / "mk" / "smoke_gates.mk").read_text(encoding="utf-8")
        make_flags = re.search(r"^RECOMP_FLAGS \?= \$\(RECOMP_OPT\) (.*)$", smoke, re.M)
        make_gcc_only = re.search(r"^RECOMP_GCC_ONLY_FLAGS := \$\(if \$\(RECOMP_CC_IS_CLANG\),,(.*)\)$",
                                  smoke, re.M)
        self.assertIsNotNone(make_flags)
        self.assertIsNotNone(make_gcc_only)
        assert make_flags is not None and make_gcc_only is not None
        self.assertEqual(recomp.group(1).split(),
                         [word for word in make_flags.group(1).split() if not word.startswith("$(")])
        self.assertIn("-fno-strict-aliasing", recomp.group(1).split())
        self.assertEqual(gcc_only.group(1).split(), make_gcc_only.group(1).split())
        # A unit codegen gave a lower level takes it after the target's options, so it wins.
        self.assertIn("nk_title_unit_fallbacks(\"${package_dir}\" \"${title_id}\" unit_fallbacks ${generated})",
                      self.cmake)
        self.assertRegex(self.cmake, r"set_property\(SOURCE \"\$\{CMAKE_MATCH_1\}\" APPEND PROPERTY "
                                     r"COMPILE_OPTIONS \"\$\{CMAKE_MATCH_2\}\"\)")

    def test_the_runtime_compiles_at_the_package_runtime_level(self) -> None:
        # The Makefile compiles these with CFLAGS, which start with RUNTIME_OPT; ge.c keeps
        # GE_CFLAGS' own -O2.
        for name in ("rt", "atrac", "h264", "h264_api"):
            with self.subTest(name=name):
                self.assertEqual(self._options(name)[0], "${runtime_opt}")
                self.assertIn("-fno-strict-aliasing", self._options(name))
        self.assertEqual(self._options("ge")[0], "-O2")

    def test_every_title_object_hides_its_symbols_and_the_link_binds_them(self) -> None:
        for name in ("rt", "ge", "atrac", "h264", "h264_api", "gen"):
            with self.subTest(name=name):
                self.assertIn("${elf_visibility}", self._options(name))
        self.assertIn("set(elf_visibility -fvisibility=hidden)", self.cmake)
        self.assertIn("target_compile_options(${target} PRIVATE ${elf_visibility})", self.cmake)
        self.assertIn("target_link_options(${target} PRIVATE -Wl,-Bsymbolic)", self.cmake)
        # #4665: on arm64 the same list, so every object, keeps atomic operations inline.
        self.assertRegex(self.cmake, r'if\(ANDROID AND ANDROID_ABI STREQUAL "arm64-v8a"\)\s+'
                                     r"list\(APPEND elf_visibility -mno-outline-atomics\)")

    def test_ge_compile_definitions_match_the_makefile(self) -> None:
        """The `${target}_ge` object is the Makefile's RT_GE_O (GE_CFLAGS). A macro the
        Makefile always passes to ge.c must reach the Android title build too, or ge.c
        compiles against the header's no-op stubs (for example the flight recorder's
        sr_flight_record() and SR_WATCH_ACTIVE() when SR_FLIGHT_RECORDER_LINKED is absent)."""
        smoke = (ROOT / "mk" / "smoke_gates.mk").read_text(encoding="utf-8")
        make_defs = _unconditional_definitions(smoke, "GE_CFLAGS")
        self.assertIn("SR_SDL3VK", make_defs)
        self.assertIn("SR_FLIGHT_RECORDER_LINKED", make_defs)
        target = re.search(r"target_compile_definitions\(\$\{target\}_ge PRIVATE ([^)]*)\)", self.cmake)
        self.assertIsNotNone(target, "CMakeLists.txt must define ${target}_ge's macros explicitly")
        assert target is not None
        cmake_defs = set(target.group(1).split())
        missing = sorted(make_defs - cmake_defs)
        self.assertEqual(
            missing, [],
            "GE_CFLAGS macros the Android ${target}_ge object does not define:\n  " + "\n  ".join(missing),
        )


_SAVE_TREE_PROBE = r"""
    static final class Document {
        static final int COLUMN_DOCUMENT_ID = 0, COLUMN_DISPLAY_NAME = 1, COLUMN_MIME_TYPE = 2,
                         COLUMN_SIZE = 3, COLUMN_FLAGS = 4, COLUMN_LAST_MODIFIED = 5,
                         FLAG_PARTIAL = 8192;
        static final String MIME_TYPE_DIR = "folder";
    }

    static final class Cursor {
        int flags;
        long size;
        long modified;
        int getColumnIndexOrThrow(int index) { return index; }
        int getColumnIndex(int index) { return index; }
        String getString(int index) { return new String[]{"opaque", "file.bin", "data"}[index]; }
        boolean isNull(int index) {
            return index == Document.COLUMN_SIZE ? size == -1
                    : index == Document.COLUMN_LAST_MODIFIED && modified == 0;
        }
        int getInt(int index) { assert index == Document.COLUMN_FLAGS; return flags; }
        long getLong(int index) {
            assert index == Document.COLUMN_SIZE || index == Document.COLUMN_LAST_MODIFIED;
            return index == Document.COLUMN_SIZE ? size : modified;
        }
    }

    static File inbox;

    static final class Provider implements SaveTree.Source {
        final String mode;
        final SaveTree owner;
        final java.util.concurrent.CountDownLatch reading = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
        Provider(String mode, SaveTree owner) { this.mode = mode; this.owner = owner; }
        public SaveTree.Entry root() {
            return new SaveTree.Entry("opaque:root/42", mode.equals("root") ? "wrong name" :
                                      mode.equals("hd") ? "ULJM05170" : "TEST00005_SAVE",
                                      true, -1, 0);
        }
        public void children(String id, SaveTree.Visitor visitor) throws IOException {
            if (id.equals("opaque:root/42")) {
                if (!mode.matches("missing|hd")) visitor.visit(new SaveTree.Entry("a", "PARAM.SFO", false, 2, 1600000000000L));
                visitor.visit(new SaveTree.Entry("b", "empty.bin", false, 0, 0));
                visitor.visit(new SaveTree.Entry("c", "nested", true, -1, 0));
                if (mode.equals("listing")) throw new IOException("incomplete listing");
                if (mode.equals("duplicate")) visitor.visit(new SaveTree.Entry("e", "empty.bin", false, 0, 0));
                if (mode.equals("invalid")) visitor.visit(new SaveTree.Entry("f", "../other", false, 0, 0));
                if (mode.equals("cycle")) visitor.visit(new SaveTree.Entry(id, "again", true, -1, 0));
            } else {
                assert id.equals("c");
                long size = mode.equals("short") || mode.equals("conflict") ? 4
                        : mode.equals("long") ? 2 : mode.equals("changed") ? 3 : -1;
                visitor.visit(new SaveTree.Entry("opaque:123/456", "file.bin", false, size, 0));
            }
        }
        public SaveTree.OpenFile open(String id, boolean hd) throws IOException {
            // The copy's folder goes before the file is made, so it cannot be created.
            if (mode.equals("storage")) for (File work : inbox.listFiles()) SaveTree.remove(work);
            if (id.equals("a")) return new SaveTree.OpenFile(new java.io.ByteArrayInputStream(new byte[]{1, 2}), 2);
            if (id.equals("b") || id.equals("e")) {
                return new SaveTree.OpenFile(new java.io.ByteArrayInputStream(new byte[0]), 0);
            }
            if (mode.equals("denied")) {
                throw new SecurityException("Permission Denial: opening content://docs/tree/primary%3AJane%20Doe/x");
            }
            assert id.equals("opaque:123/456");
            byte[] contents = mode.equals("changed") ? new byte[]{3, 4, 5, 6} : new byte[]{3, 4, 5};
            InputStream input = new java.io.ByteArrayInputStream(contents) {
                public int read(byte[] b, int off, int n) {
                    if (mode.equals("cancel")) owner.cancel();
                    if (mode.equals("block")) {
                        reading.countDown();
                        try {
                            if (!closed.await(15, TimeUnit.SECONDS)) throw new AssertionError("still blocked");
                        } catch (InterruptedException e) {
                            throw new AssertionError(e);
                        }
                    }
                    return super.read(b, off, n);
                }
                public void close() throws IOException {
                    closed.countDown();
                    if (mode.equals("close")) throw new IOException("close failed");
                    if (mode.equals("late")) owner.cancel();
                }
            };
            long length = mode.equals("descriptor") || mode.equals("changed") ? 4 : mode.equals("conflict") ? 3 : -1;
            return new SaveTree.OpenFile(input, length);
        }
    }

    static final class Log {
        static final java.util.List<String> lines = new java.util.ArrayList<>();
        static synchronized void w(String tag, String text) { lines.add(text); }
    }

    // Which check refused the save, as the player's card reads it (#4872).
    static String check(String mode) {
        switch (mode) {
            case "root": return "folder-name";
            case "missing": return "param-sfo";
            case "invalid": return "file-name";
            case "depth": case "count": case "bytes": return "too-large";
            case "storage": return "storage";
            case "short": case "long": case "descriptor": case "conflict": case "changed": return "changed";
            default: return "read";
        }
    }

    public static void main(String[] args) throws Exception {
        // The log keeps why, never a picked document's address or folders.
        assert NakagawaHost.reason(new IOException("Missing PARAM.SFO")).equals("IOException: Missing PARAM.SFO");
        assert NakagawaHost.reason(new IOException()).equals("IOException");
        // A java.nio error names its path before its reason: only the reason is kept.
        assert NakagawaHost.reason(new FileSystemException("/data/Jane Doe", null, "No space left on device"))
                .equals("FileSystemException: No space left on device");
        assert NakagawaHost.reason(new FileSystemException("/data/Jane Doe")).equals("FileSystemException");
        for (String address : new String[]{"content://docs/tree/primary%3AJane%20Doe", "primary:Jane Doe/save",
                                           "/storage/emulated/0/Jane Doe", "Jane%20Doe"}) {
            String logged = NakagawaHost.reason(new IOException("Missing file for " + address + " at x"));
            assert logged.equals("IOException: Missing file for (address left out)") : logged;
        }
        Cursor cursor = new Cursor();
        for (long size : new long[]{3, -1}) {
            cursor.flags = 0;
            cursor.size = size;
            assert entry(cursor).size == size;
            cursor.flags = Document.FLAG_PARTIAL;
            try {
                entry(cursor);
                throw new AssertionError("Provider marked a partial document");
            } catch (IOException expected) {}
        }
        inbox = new File(args[0], "owned");
        SaveTree hd = new SaveTree(2, 1, 1);
        hd.prepare(new Provider("hd", hd), inbox);
        assert new File(hd.poll(), "nested/file.bin").length() == 3;
        assert hd.remainingBytes == (1L << 32) - 3;
        for (long length : new long[]{0xffffffffL, 0x100000000L}) {
            hd.remainingBytes = 1L << 32;
            try {
                hd.copyFile(new Provider("hd", hd), new SaveTree.Entry("b", "empty", false, length, 0),
                            new File(hd.poll(), "boundary-" + length));
                throw new AssertionError("empty stream with declared length");
            } catch (SaveTree.Refused e) {
                assert e.check.equals(length == 0xffffffffL ? "changed" : "file-size");
            }
        }
        assert hd.remainingEntries == 65536 - 3;
        SaveTree.remove(hd.cancel());
        for (String mode : new String[]{"root", "missing", "listing", "duplicate", "invalid", "cycle",
                                       "short", "long", "denied", "close", "depth", "count", "bytes",
                                       "descriptor", "conflict", "changed", "storage", "cancel", "late", "ok"}) {
            SaveTree tree = new SaveTree(mode.equals("depth") ? 1 : 2, mode.equals("count") ? 3
                                         : mode.matches("duplicate|invalid|cycle") ? 5 : 4,
                                         mode.equals("bytes") ? 4 : mode.equals("ok") ? 5 : 6);
            assert tree.poll() == null;
            tree.prepare(new Provider(mode, tree), inbox);
            if (mode.equals("ok")) {
                File save = new File(tree.poll());
                assert save.getName().equals("TEST00005_SAVE");
                assert new File(save, "empty.bin").isFile() && new File(save, "empty.bin").length() == 0;
                assert java.util.Arrays.equals(Files.readAllBytes(new File(save, "PARAM.SFO").toPath()),
                                               new byte[]{1, 2});
                assert new File(save, "PARAM.SFO").lastModified() == 1600000000000L; // its date (#5559)
                assert java.util.Arrays.equals(Files.readAllBytes(new File(save, "nested/file.bin").toPath()),
                                               new byte[]{3, 4, 5});
                assert tree.poll().equals(save.getAbsolutePath());
                File work = tree.cancel();
                assert work.equals(save.getParentFile()) && work.getParentFile().equals(inbox);
                SaveTree.remove(work);
            } else if (mode.equals("cancel") || mode.equals("late")) {
                assert tree.poll() == null : mode;
            } else {
                assert ("unreadable:" + check(mode)).equals(tree.poll()) : mode + " " + tree.poll();
                String logged = Log.lines.get(Log.lines.size() - 1);
                assert logged.startsWith("SAVE_NOT_COPIED check=" + check(mode) + " ") : logged;
                assert !logged.contains("Jane") && !logged.contains("content:") : logged;
                assert !mode.equals("storage")
                        || logged.endsWith("Refused: Cannot write the copy: NoSuchFileException") : logged;
            }
            assert tree.cancel() == null : mode;
            assert !inbox.exists() || inbox.list().length == 0 : mode;
        }
        // A provider can block after opening its stream. Back must retire the old result
        // even if its final read returns successfully after the same title's retry.
        ExecutorService copies = saveWorkers();
        SaveTree old = new SaveTree(2, 4, 5);
        Provider blocked = new Provider("block", old);
        try {
            java.util.concurrent.Future<?> reading = copies.submit(() -> old.prepare(blocked, inbox));
            assert blocked.reading.await(5, TimeUnit.SECONDS);
            assert old.cancel() == null;
            SaveTree retry = new SaveTree(2, 4, 5);
            copies.submit(() -> retry.prepare(new Provider("ok", retry), inbox)).get(5, TimeUnit.SECONDS);
            File save = new File(retry.poll());
            assert save.isDirectory();
            old.closeInput();
            reading.get(5, TimeUnit.SECONDS);
            assert old.poll() == null && save.isDirectory() && inbox.list().length == 1;
            SaveTree.remove(retry.cancel());
            assert inbox.list().length == 0;
        } finally {
            blocked.closed.countDown();
            copies.shutdownNow();
        }
    }
}
"""

_SAVE_COPY_PROBE = r"""
    // The android.system names the workers use, with the error a sync is to end in.
    static final class OsConstants {
        static final int EINVAL = 22;
        static boolean S_ISREG(int mode) { return (mode & 0170000) == 0100000; }
    }
    static final class StructStat {
        final int st_mode;
        final long st_nlink, st_size;
        StructStat(int mode, long links, long size) { st_mode = mode; st_nlink = links; st_size = size; }
    }
    static final class ErrnoException extends Exception {
        final int errno;
        ErrnoException(int errno) { this.errno = errno; }
    }
    static final class Os {
        static int error;
        static java.io.File file;
        static long synced;  // how much of the file was there at the last sync
        static void fsync(java.io.FileDescriptor open) throws ErrnoException {
            assert open.valid();
            synced = file.length();
            if (error != 0) throw new ErrnoException(error);
        }
        static StructStat stat;  // what the system says about every open file; null: it can't say
        static int asked;
        static StructStat fstat(java.io.FileDescriptor open) throws ErrnoException {
            asked++;
            if (stat == null) throw new ErrnoException(9);
            return stat;
        }
    }

    /** Documents in memory, with opaque IDs and what can go wrong between two of the copy's calls. */
    static final class Folder implements SaveCopy.Target {
        final String mode;
        final SaveCopy copy;
        final java.util.Map<String, SaveTree.Entry> docs = new java.util.LinkedHashMap<>();
        final java.util.Map<String, String> parents = new java.util.HashMap<>();
        final java.util.Map<String, byte[]> bytes = new java.util.HashMap<>();
        final java.util.concurrent.CountDownLatch writing = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
        String made, zip;
        int next, listings;

        Folder(String mode, SaveCopy copy) {
            this.mode = mode;
            this.copy = copy;
            put("root", "", "Backups", true, null);
            put("photo", "root", "photo.jpg", false, new byte[]{7});
            if (mode.equals("taken")) {
                put("old", "root", "GAME one", true, null);
                put("old2", "root", "game ONE-2", true, null);
            }
        }
        void put(String id, String parent, String name, boolean directory, byte[] data) {
            parents.put(id, parent);
            docs.put(id, new SaveTree.Entry(id, name, directory, directory ? -1 : 0, 0));
            if (data != null) bytes.put(id, data);
        }
        /** Another app writes into the new folder. */
        void intrude(String name) { put("other", made, name, false, new byte[]{9, 9, 9}); }
        public SaveTree.Entry look(String id) throws IOException {
            SaveTree.Entry e = docs.get(id);
            if (e == null || (mode.equals("unlisted") && id.equals(made))) throw new IOException("gone");
            long size = e.directory || mode.equals("sizeless") ? -1 : bytes.get(id).length;
            if (mode.equals("size") && id.equals(zip) && size > 0) size++;
            return new SaveTree.Entry(id, e.name, e.directory, size, 0);
        }
        public SaveTree.Entry root() throws IOException {
            if (mode.equals("noroot")) throw new SecurityException("grant is gone");
            return look("root");
        }
        public void children(String id, SaveTree.Visitor visitor) throws IOException {
            if (id.equals(made)) {
                listings++;
                if (mode.equals("before") && listings == 1) intrude("theirs.txt");
                if (mode.equals("after") && listings == 3) intrude("theirs.txt");
                if (mode.equals("nameless") && listings == 3) intrude(null);
                if (mode.equals("swapped") && listings == 3) {
                    docs.remove(zip);
                    intrude("GAME.zip");
                }
                if (mode.equals("vanished") && listings == 3) docs.remove(zip);
            }
            for (String child : new java.util.ArrayList<>(docs.keySet())) {
                if (parents.get(child).equals(id)) visitor.visit(look(child));
            }
        }
        public String create(String parent, String name, boolean directory) throws IOException {
            if (mode.equals("readonly")) throw new IOException("read-only");
            String id = "opaque:" + ++next;
            if (directory) {
                made = id;
                if (mode.equals("renamed")) name += " (1)";
                if (mode.equals("stopfolder")) copy.stop();
            } else {
                zip = id;
                if (mode.equals("nofile")) throw new IllegalArgumentException("bad name");
                if (mode.equals("samename")) {  // the provider keeps the other file and renames ours
                    intrude(name);
                    name = "GAME (1).zip";
                }
                if (mode.equals("refused")) name = name.replace('.', '_');
            }
            put(id, parent, name, directory, directory ? null
                    : mode.equals("existing") ? new byte[]{5, 5} : new byte[0]);
            return id;
        }
        public OutputStream write(String id) throws IOException {
            assert id.equals(zip) : "wrote to a document this run did not make";
            if (mode.startsWith("sync")) {  // a real file, as the platform's own provider gives
                Os.error = Integer.parseInt(mode.substring(4));
                Os.synced = -1;
                return new FileOutputStream(Os.file) {
                    public void close() throws IOException {
                        super.close();
                        bytes.put(id, Files.readAllBytes(Os.file.toPath()));
                    }
                };
            }
            return new java.io.ByteArrayOutputStream() {
                public void write(byte[] b, int off, int n) {
                    super.write(b, off, n);
                    if (mode.equals("stopwrite")) copy.stop();
                    if (mode.equals("block")) {
                        writing.countDown();
                        try {
                            assert closed.await(5, TimeUnit.SECONDS);
                        } catch (InterruptedException e) {
                            throw new AssertionError(e);
                        }
                    }
                }
                public void close() throws IOException {
                    if (mode.equals("block")) closed.countDown();
                    byte[] all = toByteArray();
                    if (mode.equals("full")) {
                        bytes.put(id, java.util.Arrays.copyOf(all, all.length / 2));
                        throw new IOException("ENOSPC");
                    }
                    if (mode.equals("cut")) all = java.util.Arrays.copyOf(all, all.length - 1);
                    if (mode.equals("tail")) all = java.util.Arrays.copyOf(all, all.length + 1);
                    if (mode.equals("mixed")) all[0] ^= 1;  // another writer in our document
                    bytes.put(id, all);
                }
            };
        }
        public SaveTree.OpenFile open(String id, boolean hd) throws IOException {
            if (mode.equals("removed")) throw new java.io.FileNotFoundException("card out");
            return new SaveTree.OpenFile(new java.io.ByteArrayInputStream(bytes.get(id)), -1);
        }
    }

    static String[] run(String mode, File source, byte[] original) throws Exception {
        SaveCopy copy = new SaveCopy();
        Folder folder = new Folder(mode, copy);
        copy.run(folder, source, "GAME one", "GAME.zip");
        assert java.util.Arrays.equals(Files.readAllBytes(source.toPath()), original) : mode;
        assert folder.docs.containsKey("photo") && folder.bytes.get("photo")[0] == 7 : mode;
        if (folder.docs.containsKey("other")) {
            assert java.util.Arrays.equals(folder.bytes.get("other"), new byte[]{9, 9, 9}) : mode;
        }
        if (mode.equals("existing")) {
            assert java.util.Arrays.equals(folder.bytes.get(folder.zip), new byte[]{5, 5});
        }
        String[] result = copy.poll();
        assert result != null && copy.stop() == result : mode;  // the first result stays
        if (result[0].equals("done")) {
            assert java.util.Arrays.equals(folder.bytes.get(folder.zip), original) : mode;
        }
        if (mode.startsWith("sync")) assert Os.synced == original.length : mode + ": " + Os.synced;
        if (mode.equals("stopfolder")) assert folder.zip == null : "made a file after Stop";
        return result;
    }

    public static void main(String[] args) throws Exception {
        File source = new File(args[0], "private.zip");
        Os.file = new File(args[0], "card.zip");
        byte[] original = new byte[200000];
        new java.util.Random(4495).nextBytes(original);
        String one = "GAME one";
        String[][] cases = {
            {"ok", "done", one, null}, {"sizeless", "done", one, null},
            {"taken", "done", one + "-3", null},
            {"noroot", "folder", null, null}, {"readonly", "folder", one, null},
            {"unlisted", "write", one, null},
            // Synced, a pipe that cannot be (EINVAL), and a card that failed (EIO, ENOSPC): the
            // bytes read back whole each time, from memory.
            {"sync0", "done", one, null}, {"sync22", "done", one, null},
            {"sync5", "write", one, null}, {"sync28", "write", one, null},
            {"renamed", "name", one + " (1)", null}, {"refused", "name", one, null},
            {"nofile", "write", one, null}, {"full", "write", one, null},
            {"cut", "compare", one, null}, {"tail", "compare", one, null},
            {"mixed", "compare", one, null}, {"size", "compare", one, null},
            {"removed", "compare", one, null}, {"vanished", "compare", one, null},
            {"before", "other", one, "theirs.txt"}, {"after", "other", one, "theirs.txt"},
            {"samename", "other", one, "GAME.zip"}, {"swapped", "other", one, "GAME.zip"},
            {"existing", "other", one, "GAME.zip"}, {"nameless", "other", one, null},
            {"stopfolder", "stopped", one, null}, {"stopwrite", "stopped", one, null},
        };
        for (String[] c : cases) {
            Files.write(source.toPath(), original);
            String[] result = run(c[0], source, original);
            assert java.util.Arrays.equals(result, java.util.Arrays.copyOfRange(c, 1, 4))
                    : c[0] + ": " + java.util.Arrays.toString(result);
        }
        byte[] empty = new byte[0];
        Files.write(source.toPath(), empty);
        assert run("ok", source, empty)[0].equals("done");
        // Stop before a folder was picked: nothing was made, and nothing is made later.
        Files.write(source.toPath(), original);
        SaveCopy early = new SaveCopy();
        assert early.stop()[0].equals("cancelled");
        Folder untouched = new Folder("ok", early);
        early.run(untouched, source, one, "GAME.zip");
        assert untouched.made == null && early.poll()[0].equals("cancelled");
        // Stop answers at once while the provider's write blocks, and closing the stream frees it.
        SaveCopy stuck = new SaveCopy();
        Folder slow = new Folder("block", stuck);
        Thread worker = new Thread(() -> stuck.run(slow, source, one, "GAME.zip"));
        worker.start();
        assert slow.writing.await(5, TimeUnit.SECONDS);
        assert stuck.poll() == null;
        String[] stopped = stuck.stop();
        assert stopped[0].equals("stopped") && stopped[1].equals(one);
        stuck.closeStream();
        worker.join(5000);
        assert !worker.isAlive() && stuck.poll() == stopped;
        assert SaveCopy.shown(null).isEmpty() && SaveCopy.shown("a\nb\u0000").equals("a b ");
        assert SaveCopy.shown("\uD83D\uDE00".repeat(100)).equals("\uD83D\uDE00".repeat(80));
    }
}
"""


#: A stand-in JNI for the functions _build_java_text cuts from nk_platform_posix.c and
#: player_host.c: strings are UTF-16 units, the call numbered s_fail_at fails as Java does,
#: with an exception pending, and any call but the ones JNI allows then ends the program.
_JAVA_TEXT_HARNESS = r"""
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "setup_staging.h"
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ANDROID_LOG_ERROR 6
#define __android_log_print(priority, tag, ...) ((void)(priority), (void)(tag), printf(__VA_ARGS__), puts(""))

typedef uint16_t jchar;
typedef int32_t jsize, jint;
typedef unsigned char jboolean;
typedef signed char jbyte;
#define JNI_TRUE 1
#define JNI_OK 0
typedef struct Object { size_t count; jchar units[1024]; struct Object *items[16]; } Object;
typedef Object *jobject, *jstring, *jclass, *jobjectArray, *jbyteArray, *jmethodID;
typedef const struct Jni *JNIEnv;

static int s_calls, s_fail_at, s_pending, s_frames;
static Object s_class, s_method, *s_activity_environment;
static jclass s_android_launcher_class = &s_class;
static jmethodID s_android_start_title = &s_method;

static void clean(void) { if (s_pending) { puts("JNI call with an exception pending"); exit(3); } }
static int fails(void) { clean(); if (++s_calls != s_fail_at) return 0; s_pending = 1; return 1; }

static jclass FindClass(JNIEnv *e, const char *name) { (void)e; (void)name; return fails() ? NULL : &s_class; }
static jmethodID GetStaticMethodID(JNIEnv *e, jclass c, const char *n, const char *s) {
    (void)e; (void)c; (void)n; (void)s; clean(); return &s_method;
}
static jclass GetObjectClass(JNIEnv *e, jobject o) { (void)e; (void)o; clean(); return &s_class; }
static jmethodID GetMethodID(JNIEnv *e, jclass c, const char *n, const char *s) {
    (void)e; (void)c; (void)n; (void)s; clean(); return &s_method;
}
/* queryImportMetadata: the document's name and size, as bytes. */
static jobject CallObjectMethod(JNIEnv *e, jobject o, jmethodID m, ...) {
    static Object name = { .count = 5, .units = { 'a', '.', 'i', 's', 'o' } };
    static Object size = { .count = 2, .units = { '4', '2' } };
    static Object both = { .count = 2, .items = { &name, &size } };
    (void)e; (void)o; (void)m; clean();
    return s_fail_at == -1 ? NULL : &both;   /* null means the read grant was taken back */
}
static void GetByteArrayRegion(JNIEnv *e, jbyteArray a, jsize first, jsize count, jbyte *out) {
    (void)e; clean(); for (jsize i = 0; i < count; i++) out[i] = (jbyte)a->units[first + i];
}
static jobject CallStaticObjectMethod(JNIEnv *e, jclass c, jmethodID m, ...) {
    (void)e; (void)c; (void)m; clean(); return s_activity_environment;
}
static jstring NewString(JNIEnv *e, const jchar *units, jsize count) {
    (void)e;
    if (fails()) return NULL;
    Object *s = calloc(1, sizeof *s);
    s->count = (size_t)count;
    memcpy(s->units, units, (size_t)count * sizeof *units);
    return s;
}
static jobjectArray NewObjectArray(JNIEnv *e, jsize count, jclass c, jobject o) {
    (void)e; (void)c; (void)o;
    if (fails()) return NULL;
    Object *a = calloc(1, sizeof *a);
    a->count = (size_t)count;
    return a;
}
static void SetObjectArrayElement(JNIEnv *e, jobjectArray a, jsize at, jobject o) {
    (void)e; clean();
    if ((size_t)at >= a->count) { puts("array index out of bounds"); exit(3); }
    a->items[at] = o;
}
static jobject GetObjectArrayElement(JNIEnv *e, jobjectArray a, jsize at) { (void)e; clean(); return a->items[at]; }
static jsize GetArrayLength(JNIEnv *e, jobjectArray a) { (void)e; clean(); return (jsize)a->count; }
static jsize GetStringLength(JNIEnv *e, jstring s) { (void)e; clean(); return (jsize)s->count; }
static void GetStringRegion(JNIEnv *e, jstring s, jsize first, jsize count, jchar *out) {
    (void)e; clean(); memcpy(out, s->units + first, (size_t)count * sizeof *out);
}
static jboolean ExceptionCheck(JNIEnv *e) { (void)e; return s_pending != 0; }
static void ExceptionClear(JNIEnv *e) { (void)e; s_pending = 0; }
static void DeleteLocalRef(JNIEnv *e, jobject o) { (void)e; (void)o; }
static int PushLocalFrame(JNIEnv *e, int n) { (void)e; (void)n; if (fails()) return -1; s_frames++; return 0; }
static jobject PopLocalFrame(JNIEnv *e, jobject o) { (void)e; s_frames--; return o; }

static void show(const char *name, const Object *s) {
    char text[4096] = "(null)";
    if (s && !nk_utf16_to_utf8(s->units, s->count, text, sizeof text)) strcpy(text, "(not valid)");
    printf("%s=%s\n", name, text);
}
static jboolean CallStaticBooleanMethod(JNIEnv *e, jclass c, jmethodID m, ...) {
    (void)e; (void)c; clean();
    va_list ap;
    va_start(ap, m);
    show("library", va_arg(ap, Object *));
    const Object *args = va_arg(ap, Object *), *env = va_arg(ap, Object *);
    for (size_t i = 0; i < args->count; i++) show("arg", args->items[i]);
    for (size_t i = 0; i < env->count; i++) show("env", env->items[i]);
    show("cwd", va_arg(ap, Object *));
    show("log", va_arg(ap, Object *));
    printf("launch=%d\n", va_arg(ap, jint));
    va_end(ap);
    return JNI_TRUE;
}

struct Jni {
    __typeof__(&FindClass) FindClass;
    __typeof__(&GetStaticMethodID) GetStaticMethodID;
    __typeof__(&GetObjectClass) GetObjectClass;
    __typeof__(&GetMethodID) GetMethodID;
    __typeof__(&CallObjectMethod) CallObjectMethod;
    __typeof__(&GetByteArrayRegion) GetByteArrayRegion;
    __typeof__(&CallStaticObjectMethod) CallStaticObjectMethod;
    __typeof__(&NewString) NewString;
    __typeof__(&NewObjectArray) NewObjectArray;
    __typeof__(&SetObjectArrayElement) SetObjectArrayElement;
    __typeof__(&GetObjectArrayElement) GetObjectArrayElement;
    __typeof__(&GetArrayLength) GetArrayLength;
    __typeof__(&GetStringLength) GetStringLength;
    __typeof__(&GetStringRegion) GetStringRegion;
    __typeof__(&ExceptionCheck) ExceptionCheck;
    __typeof__(&ExceptionClear) ExceptionClear;
    __typeof__(&DeleteLocalRef) DeleteLocalRef;
    __typeof__(&PushLocalFrame) PushLocalFrame;
    __typeof__(&PopLocalFrame) PopLocalFrame;
    __typeof__(&CallStaticBooleanMethod) CallStaticBooleanMethod;
};
static const struct Jni s_table = {
    FindClass, GetStaticMethodID, GetObjectClass, GetMethodID, CallObjectMethod, GetByteArrayRegion,
    CallStaticObjectMethod, NewString, NewObjectArray, SetObjectArrayElement,
    GetObjectArrayElement, GetArrayLength, GetStringLength, GetStringRegion, ExceptionCheck, ExceptionClear,
    DeleteLocalRef, PushLocalFrame, PopLocalFrame, CallStaticBooleanMethod
};

/* What player_host_import_content_uri calls: the staging functions show what they were given, and
 * SDL opens nothing. */
#define __ANDROID__ 1
typedef struct SDL_IOStream SDL_IOStream;
#define SDL_IO_STATUS_EOF 1
static JNIEnv s_env = &s_table;
static void *SDL_GetAndroidJNIEnv(void) { return &s_env; }
static void *SDL_GetAndroidActivity(void) { return &s_class; }
static const char *SDL_GetError(void) { return "SDL opens nothing here"; }
static SDL_IOStream *SDL_IOFromFile(const char *uri, const char *mode) { printf("open(%s, %s)\n", uri, mode); return NULL; }
static size_t SDL_ReadIO(SDL_IOStream *io, void *buf, size_t cap) { (void)io; (void)buf; (void)cap; return 0; }
static int SDL_GetIOStatus(SDL_IOStream *io) { (void)io; return SDL_IO_STATUS_EOF; }
static int64_t SDL_GetIOSize(SDL_IOStream *io) { (void)io; return -1; }
static void SDL_CloseIO(SDL_IOStream *io) { (void)io; }
void player_stage_document_label(const char *name, char *out, size_t size) {
    (void)snprintf(out, size, "%s", name ? name : "");
}
bool player_stage_prepare_document(const char *uri, const char *display_name, int64_t provider_size,
                                   bool font, PlayerStageImportOptions *options,
                                   char *name, size_t name_size, char *error, size_t error_size) {
    (void)uri; (void)font; (void)options; (void)error; (void)error_size;
    printf("document(%s, %lld)\n", display_name ? display_name : "(null)", (long long)provider_size);
    (void)snprintf(name, name_size, "%s", display_name ? display_name : "none");
    return true;
}
bool player_stage_import_stream_verified(PlayerStageReadFn read_fn, void *read_ctx,
                                         const char *dest_dir, const char *filename,
                                         const PlayerStageImportOptions *options,
                                         char *out_path, size_t out_path_size, char out_sha256[65],
                                         char *error, size_t error_size) {
    (void)read_fn; (void)read_ctx; (void)dest_dir; (void)filename; (void)options; (void)out_path;
    (void)out_path_size; (void)out_sha256; (void)error; (void)error_size;
    return false;
}

"""
_JAVA_TEXT_MAIN = r"""
/* "\\u" in an argument stands for a surrogate without its other half, which UTF-8 cannot say. */
static Object *java_string(const char *text) {
    if (strcmp(text, "(null)") == 0) return NULL;
    Object *s = calloc(1, sizeof *s);
    const char *lone = strstr(text, "\\u");
    char head[1024];
    (void)snprintf(head, sizeof head, "%.*s", lone ? (int)(lone - text) : (int)strlen(text), text);
    if (!nk_utf8_to_utf16(head, false, s->units, 1024u, &s->count)) exit(4);
    if (lone) {
        size_t rest = 0;
        s->units[s->count++] = 0xD83Cu;
        if (!nk_utf8_to_utf16(lone + 2, false, s->units + s->count, 512u, &rest)) exit(4);
        s->count += rest;
    }
    return s;
}

int main(int argc, char **argv) {
    JNIEnv env = &s_table;
    if (strcmp(argv[1], "import") == 0) {
        Object list = { .count = (size_t)(argc - 2) };
        for (int i = 2; i < argc; i++) list.items[i - 2] = java_string(argv[i]);
        s_activity_environment = &list;
        const bool applied = android_import_environment(&env);
        for (int i = 2; i < argc; i++) {
            char name[512];
            const char *eq = strchr(argv[i], '=');
            (void)snprintf(name, sizeof name, "%.*s", eq ? (int)(eq - argv[i]) : 0, argv[i]);
            const char *value = name[0] && !strstr(name, "\\u") ? getenv(name) : NULL;
            if (value) printf("%s=%s\n", name, value);
        }
        printf("applied=%d\n", applied);
        return 0;
    }
    s_fail_at = atoi(argv[2]);
    if (strcmp(argv[1], "document") == 0) {
        char name[64] = "the last document", error[256] = "";
        const PlayerStageImportOptions options = { .expected_bytes = -1 };
        const bool ok = player_host_import_content_uri(argv[3], "/imports", false, options, NULL, 0u, NULL,
                                                       name, sizeof name, error, sizeof error);
        if (s_pending || s_frames) { puts("left an exception or a local frame"); return 3; }
        printf("name=%s\n%s\nimported=%d\n", name, error, ok);
        return 0;
    }
    if (strcmp(argv[1], "name") == 0) {   /* one of a game's own files, before it is copied (#4871) */
        char name[64] = "the last document";
        const bool named = player_host_document_name(argv[3], name, sizeof name);
        if (s_pending || s_frames) { puts("left an exception or a local frame"); return 3; }
        printf("named=%d\n", named);
        return 0;
    }
    const char *const args[] = { "/program", argv[4], argv[5], NULL };
    const char *const vars[] = { argv[6], argv[7], NULL };
    const bool started = android_start_title(&env, argv[3], args, vars, argv[8], argv[9], "P=pid", "E=exit", 7u);
    if (s_pending || s_frames) { puts("left an exception or a local frame"); return 3; }
    printf("started=%d\n", started);
    return 0;
}
"""


class AndroidAppContractTests(unittest.TestCase):
    def test_android_start_picture_before_recovery(self):
        source = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        main = source[source.index("int main(int argc, char *argv[])"):]
        early = main[:main.index("player_run_init(&run)")]
        self.assertIn("player_ui_nk_host() == NK_HOST_ANDROID", early)
        draw = early.index("player_render_active_ui(")
        self.assertIn("run.app.nickname_prompt_held = true", early[:draw])
        self.assertIn("opening->start = opening->loading = true", early[:draw])

    # SDL calls that enter Java on Android (SDL3's src/core/android/SDL_android.c): event pumping
    # polls the input and haptic devices, a gamepad's open and close reach the HIDAPI device
    # manager, the text input shows the system keyboard, and window
    # and subsystem teardown and the pointer grab call the activity. SDL_SetWindowFullscreen
    # runs at startup. The presenter refuses later changes on Android before SDL.
    JAVA_REACHING_CALLS = (
        "SDL_PollEvent", "SDL_PumpEvents", "SDL_WaitEvent", "SDL_WaitEventTimeout",
        "SDL_StartTextInput", "SDL_StopTextInput", "SDL_SetWindowRelativeMouseMode",
        "SDL_DestroyWindow", "SDL_QuitSubSystem", "SDL_Quit", "SDL_Init", "SDL_InitSubSystem",
        "SDL_CreateWindow", "SDL_CreateWindowWithProperties", "SDL_RumbleGamepad",
        "SDL_OpenGamepad", "SDL_CloseGamepad",
        "SDL_SetWindowFullscreen", "SDL_SetWindowResizable",
        "SDL_SetWindowTitle", "SDL_ShowCursor", "SDL_HideCursor", "SDL_SetCursor",
        "SDL_MinimizeWindow", "SDL_ShowSimpleMessageBox", "SDL_ShowMessageBox", "SDL_OpenURL",
        "SDL_GetClipboardText", "SDL_SetClipboardText", "SDL_GetPrefPath",
        "SDL_EnableScreenSaver", "SDL_DisableScreenSaver",
        "nk_platform_prefers_reduced_motion",
        "SDL_GetWindows", "SDL_GetAndroidJNIEnv", "SDL_GetAndroidActivity", "ANativeWindow_fromSurface",
        "SDL_SetTextInputArea", "SDL_ScreenKeyboardShown", "SDL_HasClipboardText",
        "SDL_OpenAudioDevice", "SDL_CloseAudioDevice", "SDL_OpenAudioDeviceStream",
        "SDL_GetAndroidInternalStoragePath", "SDL_GetAndroidExternalStoragePath",
        "SDL_GetAndroidCachePath", "SDL_GetUserFolder", "SDL_LoadFile", "SDL_IOFromFile", "SDL_GetPathInfo",
        "SDL_GetClipboardData", "SDL_SetClipboardData", "SDL_HasClipboardData", "SDL_ClearClipboardData",
        "SDL_OpenJoystick", "SDL_CloseJoystick", "SDL_RumbleJoystick", "SDL_UpdateJoysticks",
        "SDL_UpdateGamepads", "SDL_OpenHaptic", "SDL_CloseHaptic", "SDL_PlayHapticRumble",
        "SDL_GetSensors", "SDL_OpenSensor", "SDL_CloseSensor", "SDL_UpdateSensors",
        "SDL_SetGamepadSensorEnabled", "SDL_GetGamepadSensorData", "SDL_GetSensorData",
    )

    def test_presenter_calls_that_reach_java_run_on_the_thread_stack(self) -> None:
        """The JVM takes a JNI call made from a guest coroutine's stack, which lies outside the
        stack it registered for the thread, for a stack overflow. SDL leaves that
        StackOverflowError pending, and the thread's next JNI call aborts the process under
        CheckJNI: a phone died at every system keyboard and save notice, and at the end of a run.
        Check the runtime and its shared UI, including calls split across lines, and that a function
        written for the thread stack is called by name only from another one."""
        from test_platform_seam import tree_sources

        presenter = "src/rt/gpu_sdl3vk/sdl3vk.c"
        # The poll reads the cutout and checks the keyboard. Setting text input places it.
        # The driver opens audio before the guest. The title shim moves all exit handlers
        # to the thread stack, including the matching close (also used on a failed open).
        helpers = {
            presenter: {"sdl3vk_init", "sdl3vk_create_window", "sdl3vk_set_fullscreen", "sdl3vk_android_cutout",
                        "screen_keyboard_shown", "set_text_input_area"},
            "src/rt/audio_sdl3.c": {"sr_audio_init", "sr_audio_release_device",
                                    "test_cleanup_closes_active_device"},
        }
        definition = re.compile(r"^[A-Za-z_][\w *]*?\b(\w+)\([^;{}]*\)\s*\{", re.M)
        calls = re.compile(r"(\b(?:" + "|".join(self.JAVA_REACHING_CALLS) +
                           r")|\(\*\w+\)->\w+)\s*\((?!void\))")
        seen = set()
        for name, source in tree_sources(scopes=("src/rt", "src/ui")).items():
            if not name.endswith(".c"):
                continue
            if not any(word in source for word in ("SDL_", "JNI", "nk_platform_prefers_reduced_motion")):
                continue
            source = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), source, flags=re.S)
            source = re.sub(r"//[^\n]*", "", source)
            # A build without coroutines calls the same function in the #else branch.
            source = re.sub(r"(sr_coro_call_on_thread_stack\([^;]*;\n)#else\n[^#]*#endif", r"\1#endif", source)
            on_thread_stack = set(re.findall(r"sr_coro_call_on_thread_stack\(\s*(\w+)\s*,", source))
            owners = list(definition.finditer(source))
            found, direct = 0, set()
            for call in calls.finditer(source):
                found += 1
                owner = next((m[1] for m in reversed(owners) if m.start() < call.start()), None)
                direct.add(owner)
                with self.subTest(file=name, call=call[1], line=source.count("\n", 0, call.start()) + 1,
                                  function=owner):
                    self.assertIn(owner, on_thread_stack | helpers.get(name, set()))
            # A definition or a prototype starts in the first column, a call does not.
            for call in re.finditer(r"\b(\w+)\(", source):
                if call[1] in direct & on_thread_stack and source[source.rfind("\n", 0, call.start()) + 1].isspace():
                    owner = next((m[1] for m in reversed(owners) if m.start() < call.start()), None)
                    with self.subTest(file=name, direct_call=call[1],
                                      line=source.count("\n", 0, call.start()) + 1, function=owner):
                        self.assertIn(owner, on_thread_stack)
            if found:
                seen.add(name)
            if name == presenter:
                self.assertRegex(source, r"if \(sdl3vk_fullscreen\(\) < 0\) return 0;\s*"
                                 r"if \(!SDL_SetWindowFullscreen\(")
                self.assertGreaterEqual(found, 6)
                self.assertTrue({"poll_input_on_this_stack", "set_text_input_on_this_stack",
                                 "wait_events_on_this_stack", "shutdown_on_this_stack"} <= on_thread_stack)
        self.assertTrue({presenter, "src/rt/gui.c", "src/rt/audio_sdl3.c", "src/rt/overlay/overlay_host.c",
                         "src/ui/nk_ui_ttf.c"} <= seen)

    def test_runtime_vfpu_tables_are_staged_at_the_app_working_directory(self) -> None:
        """The default APK (no -Pnk.demos) must carry assets/vfpu: the launcher sets
        PSP_VFPU_TABLES=assets/vfpu and TitleActivity runs from the files folder. A Gradle Sync
        skips a missing source, so the folder, the live staging line and the require guard
        are each pinned, and a commented or nested line does not count."""
        gradle = (ANDROID / "app/build.gradle.kts").read_text(encoding="utf-8")

        def code_lines(text: str) -> list[str]:
            text = re.sub(r"/\*.*?\*/", "", text, flags=re.DOTALL)
            return [re.sub(r"//.*", "", line).strip() for line in text.splitlines()]

        def top_level(lines: list[str], depth_at_top: int) -> list[str]:
            """The lines that start at brace depth depth_at_top of the given lines."""
            found, depth = [], 0
            for line in lines:
                if depth == depth_at_top:
                    found.append(line)
                depth += line.count("{") - line.count("}")
            return found

        script = code_lines(gradle)
        self.assertIn('val vfpuTables = File(repoRoot, "assets/vfpu")', top_level(script, 0))
        self.assertTrue(
            any(line.startswith('require(File(vfpuTables, "PROVENANCE.json").isFile)')
                for line in top_level(script, 0)),
            "build.gradle.kts must fail the configuration when assets/vfpu is missing",
        )
        opener = 'val stageBundledAssets = tasks.register<Sync>("stageBundledAssets") {'
        self.assertIn(opener, script)
        body: list[str] = []
        depth = 1
        for line in script[script.index(opener) + 1:]:
            if depth <= 0:
                break
            body.append(line)
            depth += line.count("{") - line.count("}")
        self.assertIn('from(vfpuTables) { into("app/assets/vfpu") }', top_level(body, 0),
                      "the VFPU tables must be staged at the task's top level, for every build")

        vfpu = ROOT / "assets" / "vfpu"
        self.assertTrue(vfpu.is_dir(), "assets/vfpu is missing from the repository")
        provenance = json.loads((vfpu / "PROVENANCE.json").read_text(encoding="utf-8"))
        listed = sorted(entry["path"] for entry in provenance["files"])
        self.assertTrue(listed, "assets/vfpu/PROVENANCE.json lists no table")
        for name in listed:
            self.assertTrue((vfpu / name).is_file(), f"assets/vfpu lacks {name}")

        launch = (ROOT / "src" / "core" / "nk_launch.c").read_text(encoding="utf-8")
        self.assertIn('"PSP_VFPU_TABLES=assets%cvfpu"', launch)

    def test_package_build_offers_and_requests_share_one_capability(self) -> None:
        # The screen and state binaries link separately. Check the wiring across
        # them as well as the rendered actions and words in test_player_screens.
        player = ROOT / "src/player"
        callers = {
            "ui/player_ui_nk.c": (
                "player_ui_render_disc", "player_ui_render_wizard", "player_ui_render_settings",
                "player_ui_fill_titles", "player_ui_nk_render",
            ),
            "player_state.c": (
                "player_app_start_package_build_view", "player_app_outdated_scan_begin",
                "player_app_selected_package_outdated", "player_app_rebuild_queue_load",
                "player_rebuild_queue_add",
                "player_preflight_status_word_for_host", "player_preflight_plain_message_for_host",
            ),
        }
        for path, functions in callers.items():
            source = (player / path).read_text(encoding="utf-8")
            for function in functions:
                with self.subTest(function=function):
                    body = re.search(rf"\b{function}\([^;{{}}]*\)\s*\{{(.*?)\n\}}", source, re.S)
                    self.assertIsNotNone(body, function)
                    assert body is not None
                    self.assertIn("title_page_can_build_here(", body[1], function)

    def test_package_import_is_requested_from_the_title_card_and_checked_before_launch(self) -> None:
        java = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
        self.assertIn('getExternalFilesDir("package-import")', java.read_text(encoding="utf-8"))
        ui = (ROOT / "src/player/ui/player_ui_nk.c").read_text(encoding="utf-8")
        # The library opens its title card through the UI router while the player
        # state stays on the library view. Only the actual title page may probe.
        title_fill = ui.split("static PlayerUiPrimaryAction player_ui_fill_title(", 1)[1]
        self.assertIn("player_ui_package_action(out, can_build, package_status, android_import_ready,", title_fill)
        self.assertIn("!can_build && on_title_page && package_status == NK_RUNTIME_PACKAGE_MISSING", title_fill)
        self.assertIn("player_ui_inbox_copy(player, game, android_import_ready)", title_fill)
        self.assertIn("player_ui_title_inbox(out, copy)", title_fill)
        title = (ROOT / "src/player/ui/scr_title.c").read_text(encoding="utf-8")
        action = title.split("void player_ui_package_action(", 1)[1].split("\n}", 1)[0]
        self.assertIn("ADAPTER_TITLE_ACTION_IMPORT_AND_PLAY", action)
        android_gate = title_fill.split("bool android_import_ready =", 1)[1].split(";", 1)[0]
        self.assertIn("on_title_page &&", android_gate)
        self.assertNotIn("app->active_view", android_gate)
        self.assertIn("player_ui_fill_title(player, app, index, true, can_build,", ui)
        self.assertIn("player_ui_fill_title(player, app, (int)i, false, can_build,", ui)
        state = (ROOT / "src/player/player_state.c").read_text(encoding="utf-8")
        availability = state.split("bool player_app_android_package_available(", 1)[1]
        availability = availability.split("void player_launch_work_run(", 1)[0]
        self.assertIn("player_app_data_root(app, root, sizeof(root))", availability)
        launch = state.split("void player_launch_work_run(", 1)[1]
        self.assertLess(launch.index("nk_launch_import_android_package("),
                        launch.index("nk_launch_validate_runtime_package_for_launch("))

    def test_sdl_pins_match_hosted_ci(self) -> None:
        ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        deps = (ANDROID / "app" / "deps.cmake").read_text(encoding="utf-8")
        for ci_name, cmake_name in (("SDL3_COMMIT", "NK_SDL3_COMMIT"),
                                    ("SDL3_TTF_COMMIT", "NK_SDL3_TTF_COMMIT")):
            ci_pin = re.search(ci_name + r"=([0-9a-f]{40})", ci)
            android_pin = re.search(r"set\(" + cmake_name + r" ([0-9a-f]{40})\)", deps)
            self.assertIsNotNone(ci_pin, ci_name)
            self.assertIsNotNone(android_pin, cmake_name)
            assert ci_pin is not None and android_pin is not None
            self.assertEqual(android_pin.group(1), ci_pin.group(1), cmake_name)

    def test_apk_ships_the_notices_of_the_sdl3_ttf_it_bundles(self) -> None:
        """libSDL3_ttf.so carries SDL_ttf (zlib), FreeType (FTL), HarfBuzz (MIT), and plutosvg and
        plutovg (MIT, SDLTTF_PLUTOSVG is on by default with the vendored libraries); the APK carries
        their licence texts from the same pinned checkout it builds them from, beside the project UI
        fonts and their own OFL texts."""
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        stage = re.search(r'tasks\.register<Sync>\("stageBundledAssets"\) \{(.*?)\n\}\n', gradle, re.S)
        self.assertIsNotNone(stage)
        assert stage is not None
        body = stage.group(1)
        # The checkout must exist before Gradle reads the licence files out of it.
        self.assertIn("dependsOn(fetchNativeDeps)", body)
        self.assertIn('val playerBin = File(repoRoot.parentFile, "bin")', gradle)
        self.assertIn('repoRoot.name == "source" && File(playerBin, "assets").isDirectory) playerBin else repoRoot', gradle)
        self.assertIn('from(File(playerRoot, "assets/fonts/ui")) { into("app/assets/fonts/ui") }', body)
        for source, name in (("SDL_ttf/LICENSE.txt", "SDL_ttf-LICENSE.txt"),
                             ("SDL_ttf/external/freetype/LICENSE.TXT", "FreeType-LICENSE.TXT"),
                             ("SDL_ttf/external/freetype/docs/FTL.TXT", "FreeType-FTL.TXT"),
                             ("SDL_ttf/external/harfbuzz/COPYING", "HarfBuzz-COPYING"),
                             ("SDL_ttf/external/plutosvg/LICENSE", "plutosvg-LICENSE"),
                             ("SDL_ttf/external/plutovg/LICENSE", "plutovg-LICENSE"),
                             ("SDL/src/video/yuv2rgb/LICENSE", "yuv2rgb-LICENSE"),
                             ("SDL_ttf/external/freetype/src/bdf/README", "FreeType-bdf-README"),
                             ("SDL_ttf/external/freetype/src/pcf/README", "FreeType-pcf-README"),
                             ("SDL_ttf/external/harfbuzz/src/ms-use/COPYING", "HarfBuzz-ms-use-COPYING")):
            self.assertIn(f'from(File(depsDir, "{source}"))', body)
            self.assertIn(f'rename {{ "{name}" }}', body)
        # Ten third-party texts and the project's own three (the case below).
        self.assertEqual(len(re.findall(r'into\("app/assets/licenses"\)', body)), 13)
        # Every submodule deps.cmake pins is one the APK names the licence of.
        deps = (ANDROID / "app" / "deps.cmake").read_text(encoding="utf-8")
        for path in re.findall(r'"(external/[a-z]+)=[0-9a-f]{40}"', deps):
            self.assertIn(f'from(File(depsDir, "SDL_ttf/{path}/', body, path)

    def test_apk_ships_the_projects_own_licence_and_notices(self) -> None:
        """The APK conveys the program, so it carries the project's licence text (LICENSE, the GNU
        GPL version 3 the whole program is distributed under; the project's own files are
        GPL-3.0-or-later, NOTICE.md) and its notices and credits, as every Windows package does
        (#4541). The Gradle files read exactly as the source check knows them (apk_gradle_problems,
        fail-closed), and the staging it knows copies exactly the project's root documents a
        package must hold and the SDL3 and SDL3_ttf texts, each once. A built APK's check
        (AndroidApkLicenceTextTests) is the one that proves what a build ships."""
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        self.assertEqual(apk_gradle_problems(gradle, android_other_gradle_files()), [],
                         "a form the check does not know: add it to APK_STAGING_TASK, "
                         "APK_STAGING_WIRING or APK_ASSET_SETTING on purpose, once a built APK "
                         "passes AndroidApkLicenceTextTests")
        steps = apk_licence_steps()
        names = [name for _, _, name in steps]
        project = project_root_documents()
        self.assertLessEqual({"LICENSE", "NOTICE.md", "CREDITS.md"}, set(project))
        self.assertEqual(sorted(names), sorted([*project, *(name for _, name in DEPS_LICENCE_TEXTS)]))
        for name in project:
            self.assertGreater((ROOT / name).stat().st_size, 0, name)
            self.assertIn(("repoRoot", name, name), steps)
        for source, name in DEPS_LICENCE_TEXTS:
            self.assertIn(("depsDir", source, name), steps)
        # Every copy into the licence folder is one of those steps, or the generated notices.
        self.assertEqual(sum("app/assets/licenses" in line for line in APK_STAGING_TASK), len(steps) + 1)
        self.assertIn('    commandLine(pythonProgram, "tools/package_notices.py", projectNotices.path)\n', gradle)
        # They hold the text of each library linked into libmain.so (v0.1.0 review).
        self.assertLessEqual({f"THIRD_PARTY_NOTICES/{name}.txt" for name in (
            "libchdr", "libchdr-zstd", "libchdr-miniz", "rcheevos", "FFmpeg-ATRAC3P")}, set(generated_notice_texts()))
        # Nothing in the known task changes a staged file's name or bytes, or leaves one out.
        task = "\n".join(APK_STAGING_TASK)
        self.assertNotRegex(task, r"\b(filter|expand|filteringCharset|eachFile|filesMatching|exclude"
                                  r"|doFirst|doLast|delete|duplicatesStrategy|with)\b")
        self.assertEqual(re.findall(r"\brename\b(?! \{ \"[^\"]*\" \})", task), [])

    def test_the_gradle_check_fails_closed(self) -> None:
        """Any other spelling of the licence staging or the asset pattern fails the source check, at
        its line: the reviews' mutants (a copy commented out, in a string literal, under a block or
        a brace-free if or else, or in a continued expression; a pattern that names the licence
        texts, a bare file wildcard, a concatenated pattern) and spellings the earlier extractor
        took for the known pattern (a call on the literal, a raw string, the plural setting). A new
        form is added to the check on purpose (APK_STAGING_TASK, APK_ASSET_SETTING)."""
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        others = android_other_gradle_files()
        self.assertEqual(apk_gradle_problems(gradle, others), [])
        step = '    from(File(repoRoot, "NOTICE.md")) { into("app/assets/licenses") }\n'
        setting = f'        ignoreAssetsPattern = "{APK_ASSET_PATTERN}"\n'
        credits = '    from(File(repoRoot, "CREDITS.md")) { into("app/assets/licenses") }\n'
        self.assertEqual(gradle.count(step), 1)
        self.assertEqual(gradle.count(setting), 1)
        self.assertEqual(gradle.count(credits), 1)
        pattern_line = setting.rstrip("\n").rsplit('"', 1)[0]
        mutants = (
            ("commented out", step, "    // " + step.lstrip()),
            ("raw string", step, '    description = """\n' + step + '    """\n'),
            ("brace-free if", step, "    if (false)\n" + step),
            ("brace-free else", step, "    if (true) dependsOn(fetchNativeDeps) else\n" + step),
            ("block", step, "    if (false) {\n" + step + "    }\n"),
            ("continued expression", step, "    val unused = false &&\n" + step),
            ("deleted after the copy", credits,
             credits + '    doLast { delete(File(bundledAssets, "app/assets/licenses/NOTICE.md")) }\n'),
            ("the licence texts by name", setting, pattern_line + ':!LICENSE*"\n'),
            ("a bare file wildcard", setting, pattern_line + ':!<file>*"\n'),
            ("a concatenated pattern", setting, pattern_line + '" +\n            ":!LICENSE*"\n'),
            ("a call on the literal", setting, pattern_line + '".plus(":!LICENSE*")\n'),
            ("a raw string pattern", setting,
             setting.replace(f'"{APK_ASSET_PATTERN}"', f'"""{APK_ASSET_PATTERN}:!LICENSE*"""')),
            ("the plural setting", setting, setting + '        ignoreAssetsPatterns += "!LICENSE*"\n'))
        for label, old, new in mutants:
            mutated = gradle.replace(old, new)
            before = _gradle_code_lines(gradle)
            after = _gradle_code_lines(mutated)
            changed = next(number for (number, line), (_, was) in zip(after, before, strict=False)
                           if line != was)
            with self.subTest(label):
                problems = apk_gradle_problems(mutated, others)
                self.assertTrue(any(problem.startswith(f"{APK_GRADLE}:{changed}:")
                                    for problem in problems), (changed, problems))
        # Outside the task and the androidResources block, and in the other Gradle files.
        for label, addition in (
                ("the task configured again", 'tasks.named<Sync>("stageBundledAssets") { exclude("**/LICENSE") }'),
                ("the folder written again", 'tasks.register<Delete>("x") { delete(File(bundledAssets, "app")) }'),
                ("a second asset setting", 'android.androidResources.ignoreAssetsPattern = "!LICENSE*"'),
                ("the old setting", 'android.aaptOptions.ignoreAssets = "!LICENSE*"')):
            with self.subTest(label):
                number = len(gradle.rstrip("\n").splitlines()) + 1
                problems = apk_gradle_problems(gradle.rstrip("\n") + "\n" + addition + "\n", others)
                self.assertTrue(any(problem.startswith(f"{APK_GRADLE}:{number}:") for problem in problems),
                                problems)
                path = "android/build.gradle.kts"
                other = {**others, path: others[path] + addition + "\n"}
                self.assertTrue(any(problem.startswith(f"{path}:") for problem in apk_gradle_problems(gradle, other)))
        # A wiring line that goes is named too.
        wiring = APK_STAGING_WIRING[2] + "\n"
        self.assertEqual(gradle.count(wiring), 1)
        self.assertEqual(apk_gradle_problems(gradle.replace(wiring, ""), others),
                         [f"{APK_GRADLE}: missing {APK_STAGING_WIRING[2].strip()!r}"])

    def test_the_gradle_check_needs_the_wiring_to_run(self) -> None:
        """The asset source and the preBuild dependency the staging needs are checked as code that
        runs: either one inside a block comment (the APK then builds with no app asset, #4541
        review) is named missing, as one that is deleted is."""
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        others = android_other_gradle_files()
        self.assertEqual(apk_gradle_problems(gradle, others), [])
        for wiring in APK_STAGING_WIRING[1:]:
            line = wiring + "\n"
            self.assertEqual(gradle.count(line), 1)
            missing = [f"{APK_GRADLE}: missing {wiring.strip()!r}"]
            for label, commented in (
                    ("a block comment around the line", "/*\n" + line + "*/\n"),
                    ("a block comment on the line", "/* " + wiring.strip() + " */\n"),
                    ("a comment block over several lines", "/*\nthe wiring:\n" + line + "*/\n")):
                with self.subTest(wiring=wiring.strip(), form=label):
                    self.assertEqual(apk_gradle_problems(gradle.replace(line, commented), others),
                                     missing)

    def test_the_gradle_check_reads_comments_and_strings_in_order(self) -> None:
        """A '/*' inside a '//' comment or a string starts no block comment, and a '//' inside a
        string or a block comment starts no line comment (#4541 round 5 review: the code after
        '// ... /* ...' was taken as comment text). Code that follows is still checked, a real
        comment still hides what is in it, and line numbers hold."""
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        others = android_other_gradle_files()
        self.assertEqual(apk_gradle_problems(gradle, others), [])
        exclusion = 'tasks.named<Sync>("stageBundledAssets") { exclude("**/LICENSE") }'
        number = len(gradle.rstrip("\n").splitlines()) + 1
        for label, before, offset in (
                ("a line comment holding a block comment start",
                 "// Exclude the project licence from app/assets/licenses/*\n", 1),
                ("a line comment with a start and no end", "// the files in /* here\n", 1),
                ("a string holding a block comment start", 'val glob = "/*"\n', 1),
                ("a string holding a line comment start", 'val url = "http://example.test"\n', 1),
                ("a raw string holding both", 'val text = """\n// /*\n"""\n', 3),
                ("a character literal", "val slash = '/'\n", 1),
                ("a block comment holding a line comment start", "/* see // here */ ", 0),
                ("a block comment ended before the code", "/* a */ ", 0),
                ("a nested block comment", "/* a /* b */ c */ ", 0)):
            with self.subTest(label):
                problems = apk_gradle_problems(gradle.rstrip("\n") + "\n" + before + exclusion + "\n", others)
                self.assertTrue(any(problem.startswith(f"{APK_GRADLE}:{number + offset}:")
                                    for problem in problems), (number + offset, problems))
        # What a real comment holds does not run, in either style; a string holds no comment. The '*/'
        # in the glob would end a block comment early, so those hold an exclusion without one (#4770),
        # which is a problem when it does run.
        plain = 'tasks.named<Sync>("stageBundledAssets") { exclude("LICENSE") }'
        problems = apk_gradle_problems(gradle.rstrip("\n") + "\n" + plain + "\n", others)
        self.assertTrue(any(problem.startswith(f"{APK_GRADLE}:{number}:") for problem in problems), problems)
        for label, addition, code in (
                ("a line comment", "// " + exclusion + "\n", []),
                ("a block comment", "/* " + plain + " */\n", []),
                ("a block comment over lines", "/*\n" + plain + "\n*/\n", []),
                ("a block comment after a string", 'val a = "//" /* ' + plain + " */\n", ['val a = "//"']),
                ("a block comment after a line comment on an earlier line",
                 "// a /* b\n/* " + plain + " */\n", [])):
            with self.subTest(label):
                # One whole comment: nothing of the exclusion, nor a stray end, is left as code.
                self.assertEqual([line.strip() for _, line in _gradle_code_lines(addition)], code)
                self.assertEqual(apk_gradle_problems(gradle.rstrip("\n") + "\n" + addition, others), [])
        # The wiring commented out in either style is named missing; the same line is accepted
        # next to a comment or string that holds comment starts.
        for wiring in APK_STAGING_WIRING[1:]:
            line = wiring + "\n"
            missing = [f"{APK_GRADLE}: missing {wiring.strip()!r}"]
            for label, replacement in (
                    ("a line comment", "    // " + wiring.strip() + "\n"),
                    ("a block comment", "    /* " + wiring.strip() + " */\n")):
                with self.subTest(wiring=wiring.strip(), form=label):
                    self.assertEqual(apk_gradle_problems(gradle.replace(line, replacement), others), missing)
            for label, around in (("a line comment", "// a /* b\n"), ("a string", 'val a = "/*"\n')):
                with self.subTest(wiring=wiring.strip(), beside=label):
                    self.assertEqual(apk_gradle_problems(gradle.replace(line, around + line), others), [])
        lines = _gradle_code_lines('a // x /* y\n/* z\n// w */ b\nc "/*" d\n')
        self.assertEqual(lines, [(1, "a // x /* y"), (3, " " * 8 + "b"), (4, 'c "/*" d')])

    def test_the_asset_pattern_keeps_every_licence_text(self) -> None:
        """androidResources.ignoreAssetsPattern decides which staged files the asset merge keeps;
        one that matches a licence text, a font's OFL text or a folder above one leaves it out of
        every APK while the staging still copies it (#4541). build.gradle.kts sets exactly
        APK_ASSET_PATTERN (apk_gradle_problems); this second check, without the SDK, says that
        pattern keeps every licence text and font file the APK must carry, under their names now."""
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        self.assertIn(f'        ignoreAssetsPattern = "{APK_ASSET_PATTERN}"\n', gradle)
        pattern = APK_ASSET_PATTERN
        fonts = re.search(r"val projectFonts: List<String> = listOf\((.*?)\)", gradle, flags=re.S)
        assert fonts is not None
        notices = [APK_LICENCE_DIR.removeprefix("assets/") + name
                   for name in apk_expected_licence_texts(None)]
        licences = len(notices)
        notices += [f"app/font/{name}-OFL.txt" for name in re.findall(r'"([a-z0-9]+)"', fonts.group(1))]
        ui = ROOT / "assets" / "fonts" / "ui"
        notices += ["app/assets/fonts/ui/" + path.relative_to(ui).as_posix()
                    for path in sorted(ui.rglob("*")) if path.is_file()]
        # Beside each font, and among the third-party notices for those of the launcher.
        ofl = [path for path in notices if path.endswith("OFL.txt")]
        self.assertGreaterEqual(len(ofl), 26)
        self.assertEqual(aapt_ignored_paths(notices, pattern), [])
        # The model sees the patterns that would drop them (#4541 reviews): a folder above the
        # licence texts, the OFL texts by suffix, one file by name, files only, and a bare
        # wildcard, which matches every name.
        self.assertEqual(len(aapt_ignored_paths(notices, pattern + ":!LICENSE*")), licences)
        self.assertEqual(aapt_ignored_paths(notices, pattern + ":!*OFL.txt"), ofl)
        self.assertEqual(aapt_ignored_paths(notices, pattern + ":notice.MD"),
                         ["app/assets/licenses/NOTICE.md"])
        self.assertEqual(aapt_ignored_paths(notices, pattern + ":<dir>CREDITS.md"), [])
        self.assertEqual(aapt_ignored_paths(notices, pattern + ":<file>CREDITS.md"),
                         ["app/assets/licenses/CREDITS.md"])
        for wildcard in (":!<file>*", ":*", ":!<dir>*"):
            with self.subTest(wildcard):
                self.assertEqual(aapt_ignored_paths(notices, pattern + wildcard), notices)

    def test_the_apk_licence_check_refuses_a_missing_empty_truncated_or_changed_text(self) -> None:
        """apk_licence_problems on a constructed APK passes a complete one and names each defect of
        one text. AndroidApkLicenceTextTests runs the same check on a built APK, only when
        NK_ANDROID_EXPORT_APK names one (it skips otherwise; hosted CI's android_build job names the
        APK it builds); without NK_ANDROID_DEPS_DIR it checks the SDL3_ttf texts present and not
        empty only."""
        unpinned = apk_expected_licence_texts(None)
        # The inventory is the project's root documents, the generated notices and the pinned
        # SDL3 and SDL3_ttf texts, from their own
        # files: nothing the Gradle script stages adds to it or changes its bytes.
        self.assertEqual(set(unpinned), {*project_root_documents(), *generated_notice_texts(),
                                         *(name for _, name in DEPS_LICENCE_TEXTS)})
        for name in project_root_documents():
            self.assertEqual(unpinned[name], (ROOT / name).read_bytes(), name)
        with mock.patch(f"{__name__}.apk_licence_steps", side_effect=AssertionError("read Gradle")), \
                mock.patch(f"{__name__}.apk_gradle_problems", side_effect=AssertionError("read Gradle")):
            self.assertEqual(apk_expected_licence_texts(None), unpinned)
        # The SDL3_ttf texts stand in for the pinned checkout's (a deps_dir).
        complete = {name: text if text is not None else f"{name}: a pinned licence text\n".encode()
                    for name, text in unpinned.items()}
        temporary = tempfile.TemporaryDirectory(prefix="nk-apk-licences-")
        self.addCleanup(temporary.cleanup)
        work = Path(temporary.name)

        def apk(members: Mapping[str, bytes], *, extra: tuple[tuple[str, bytes], ...] = ()) -> Path:
            path = work / f"{len(list(work.iterdir()))}.apk"
            with zipfile.ZipFile(path, "w") as archive, warnings.catch_warnings():
                warnings.simplefilter("ignore", UserWarning)  # zipfile: a duplicate name
                archive.writestr("lib/arm64-v8a/libSDL3.so", b"\x7fELF")
                for name, data in [*members.items(), *extra]:
                    archive.writestr(APK_LICENCE_DIR + name, data)
            return path

        self.assertEqual(apk_licence_problems(apk(complete), complete), [])
        self.assertEqual(apk_licence_problems(apk(complete), unpinned), [])
        for name in (*project_root_documents(), "HarfBuzz-COPYING"):
            text = complete[name]
            changed = bytes([text[0] ^ 0x20]) + text[1:]
            for members, extra, problem in (
                    ({key: value for key, value in complete.items() if key != name}, (),
                     f"{name}: 0 entries"),
                    ({**complete, name: b""}, (), f"{name}: empty"),
                    ({**complete, name: text[:len(text) // 2]}, (),
                     f"{name}: truncated, {len(text) // 2} of {len(text)} bytes"),
                    ({**complete, name: changed}, (), f"{name}: not the expected text"),
                    (complete, ((name, text),), f"{name}: 2 entries")):
                with self.subTest(name=name, problem=problem):
                    self.assertEqual(apk_licence_problems(apk(members, extra=extra), complete), [problem])
        # Without the pinned checkout an SDL3_ttf text must still be there, once and not empty.
        harfbuzz = {key: value for key, value in complete.items() if key != "HarfBuzz-COPYING"}
        self.assertEqual(apk_licence_problems(apk(harfbuzz), unpinned), ["HarfBuzz-COPYING: 0 entries"])
        self.assertEqual(apk_licence_problems(apk(complete, extra=(("README", b"x"),)), complete),
                         ["README: not a licence text the build stages"])
        # A staging that copies CREDITS.md under NOTICE.md's name ships the wrong notice.
        swapped = {**complete, "NOTICE.md": complete["CREDITS.md"]}
        self.assertEqual(apk_licence_problems(apk(swapped), complete), ["NOTICE.md: not the expected text"])

    def test_the_apk_font_check_names_each_missing_ofl_text(self) -> None:
        """#4645: an APK without the OFL texts of the fonts it carries passed the APK check, and only
        the source check saw it. apk_font_licence_problems on a constructed APK passes a complete one
        and names the text that is missing, cut short or another font's, for the project fonts
        (build.gradle.kts's list and any other the APK holds) and the UI fonts."""
        fonts = apk_project_fonts()
        self.assertEqual(len(fonts), len(set(fonts)))
        self.assertTrue({"nkjpn", "nkkr", "nkltn"} <= set(fonts), fonts)
        texts = {name: (ROOT / name).read_text(encoding="utf-8") for name in (
            "tests/fixtures/fonts/liberation/OFL.txt", "assets/fonts/ui/geist/OFL.txt")}
        liberation, geist = texts.values()
        ui = ROOT / "assets" / "fonts" / "ui"
        complete: dict[str, bytes] = {}
        for font in fonts:
            # As make project-fonts writes them: nkltn is drawn from two sources, both licensed in one file.
            two = font == "nkltn"
            record: dict[str, Any] = {"license": {"family": "Geist" if two else "Liberation Serif",
                                                  "license_text": geist if two else liberation}}
            if two:
                record["fallback"] = {"license": {"family": "Liberation Sans", "license_text": liberation}}
            complete[f"{APK_FONT_DIR}{font}.pgf"] = b"a font"
            complete[f"{APK_FONT_DIR}{font}.json"] = json.dumps(record).encode()
            complete[f"{APK_FONT_DIR}{font}-OFL.txt"] = (
                f"Geist:\n\n{geist}\n\nLiberation Sans:\n\n{liberation}" if two else liberation).encode()
        for path in ui.rglob("*"):
            if path.is_file():
                complete[APK_UI_FONT_DIR + path.relative_to(ui).as_posix()] = (
                    path.read_bytes() if path.name == "OFL.txt" else b"a font")
        with tempfile.TemporaryDirectory(prefix="nk-apk-fonts-") as scratch:

            def problems(members: Mapping[str, bytes]) -> list[str]:
                path = Path(scratch) / "app.apk"
                with zipfile.ZipFile(path, "w") as archive:
                    for name, data in members.items():
                        archive.writestr(name, data)
                return apk_font_licence_problems(path, fonts)

            self.assertEqual(problems(complete), [])
            ofl = [name for name in complete if name.endswith("OFL.txt")]
            self.assertEqual(len(ofl), len(fonts) + len(list(ui.rglob("OFL.txt"))))
            for name in ofl:
                with self.subTest(missing=name):
                    self.assertEqual(problems({key: value for key, value in complete.items() if key != name}),
                                     [f"{name}: 0 entries"])
            # A listed font that is gone altogether is named too, not passed over with its .pgf.
            self.assertEqual(
                problems({key: value for key, value in complete.items()
                          if not re.fullmatch(re.escape(f"{APK_FONT_DIR}nkkr") + r"(\.pgf|\.json|-OFL\.txt)", key)}),
                [f"{APK_FONT_DIR}nkkr-OFL.txt: 0 entries", f"{APK_FONT_DIR}nkkr.json: 0 entries"])
            nkltn_ofl = f"{APK_FONT_DIR}nkltn-OFL.txt"
            geist_ui = f"{APK_UI_FONT_DIR}geist/OFL.txt"
            for changed, expected in (
                    ({nkltn_ofl: b""}, [f"{nkltn_ofl}: empty"]),
                    ({nkltn_ofl: geist.encode()}, [f"{nkltn_ofl}: not the whole licence of Liberation Sans"]),
                    ({nkltn_ofl: complete[nkltn_ofl].replace(b"\n", b"\r\n")}, []),
                    ({geist_ui: complete[geist_ui][:-9]}, [f"{geist_ui}: not the expected text"]),
                    # A font the Gradle list lacks, or a new UI font folder, needs its text too.
                    ({f"{APK_FONT_DIR}nknew.pgf": b"a font", f"{APK_FONT_DIR}nknew.json": complete[
                        f"{APK_FONT_DIR}nkkr.json"]}, [f"{APK_FONT_DIR}nknew-OFL.txt: 0 entries"]),
                    ({f"{APK_UI_FONT_DIR}new/New.ttf": b"a font"}, [f"{APK_UI_FONT_DIR}new/OFL.txt: 0 entries"])):
                with self.subTest(expected=expected):
                    self.assertEqual(problems({**complete, **changed}), expected)

    def test_the_export_route_and_the_apk_licence_check_never_pass_on_nothing_when_required(self) -> None:
        """#4644, #4977: hosted CI runs both on the APK it builds, with NK_ANDROID_EXPORT_REQUIRED=1, so a
        lost APK, NDK or SDL3_ttf checkout fails the step instead of reporting NOT_RUN. Without the
        variable each still reports NOT_RUN and why, as on a PC without an Android toolchain."""
        route = (AndroidPackageExportRouteTests,
                 "test_a_pc_build_for_android_writes_the_inbox_and_keeps_the_pc_package")
        licence = (AndroidApkLicenceTextTests, "test_the_apk_carries_every_licence_text_byte_for_byte")
        with tempfile.TemporaryDirectory(prefix="nk-android-export-") as scratch:
            empty = Path(scratch) / "no sdk"
            empty.mkdir()
            apk = Path(scratch) / "app-debug.apk"
            apk.write_bytes(b"")
            # No NDK anywhere the build looks for one.
            no_ndk = {"ANDROID_NDK_HOME": "", "ANDROID_NDK_ROOT": "", "ANDROID_HOME": "", "ANDROID_SDK_ROOT": "",
                      "LOCALAPPDATA": str(empty), "HOME": str(empty)}
            cases = (
                (route, {ANDROID_EXPORT_APK: ""}, f"{ANDROID_EXPORT_APK} names no arm64 Nakagawa APK"),
                (route, {ANDROID_EXPORT_APK: str(apk), **no_ndk}, "ANDROID_NDK_MISSING: "),
                (licence, {ANDROID_EXPORT_APK: ""}, f"{ANDROID_EXPORT_APK} names no Nakagawa APK"),
            )
            for (case_class, name), env, reason in cases:
                with self.subTest(test=case_class.__name__, reason=reason):
                    result, _ = _run_alignment_case(case_class, name, {**env, ANDROID_EXPORT_REQUIRED: ""})
                    self.assertEqual((result.failures, result.errors), ([], []))
                    self.assertEqual(len(result.skipped), 1)
                    self.assertTrue(result.skipped[0][1].startswith(f"NOT_RUN: {reason}"), result.skipped[0][1])
                    result, _ = _run_alignment_case(case_class, name, {**env, ANDROID_EXPORT_REQUIRED: "1"})
                    self.assertEqual((len(result.failures), result.errors, result.skipped), (1, [], []))
                    self.assertIn(f"{ANDROID_EXPORT_REQUIRED}=1: {reason}", result.failures[0][1])
            # Required, the licence check also needs the pinned checkout: without it the SDL3_ttf texts
            # would be checked present and not empty only. It fails before it reads the APK.
            result, _ = _run_alignment_case(*licence, {ANDROID_EXPORT_APK: str(apk), ANDROID_DEPS_DIR: "",
                                                       ANDROID_EXPORT_REQUIRED: "1"})
            self.assertEqual((len(result.failures), result.errors, result.skipped), (1, [], []))
            self.assertIn(f"{ANDROID_EXPORT_REQUIRED}=1: {ANDROID_DEPS_DIR} names no pinned SDL3_ttf checkout",
                          result.failures[0][1])
            # An APK with every licence text and no font's still fails, on the fonts (#4645).
            with zipfile.ZipFile(apk, "w") as archive:
                for name, text in apk_expected_licence_texts(None).items():
                    archive.writestr(APK_LICENCE_DIR + name, b"a text" if text is None else text)
            result, _ = _run_alignment_case(*licence, {ANDROID_EXPORT_APK: str(apk), ANDROID_DEPS_DIR: "",
                                                       ANDROID_EXPORT_REQUIRED: ""})
            self.assertEqual((len(result.failures), result.errors, result.skipped), (1, [], []))
            self.assertIn("nkjpn-OFL.txt: 0 entries", result.failures[0][1])

    @staticmethod
    def _sdl_orientation_request(hint: str, resizable: bool) -> str:
        """What SDL 3.4.20's SDLActivity.setOrientationBis asks the activity for, for the part that
        decides landscape against portrait (the hint's orientations; with none named, a resizable
        window may turn every way and a fixed one follows its own shape)."""
        landscape = "LandscapeLeft" in hint or "LandscapeRight" in hint
        portrait = "Portrait " in hint or hint.endswith("Portrait") or "PortraitUpsideDown" in hint
        if landscape and portrait:
            return "landscape-and-portrait"
        if landscape:
            return "landscape"
        if portrait:
            return "portrait"
        return "full-user" if resizable else "by-window-shape"

    def test_the_title_allows_portrait_when_sdl_requests_a_rotation(self) -> None:
        """#5862: SDL replaces the manifest request when it creates the resizable game window."""
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
                  / "TitleActivity.java").read_text(encoding="utf-8")
        override = re.search(r"@Override\s+public void setOrientationBis\(int w, int h, boolean resizable, "
                             r"String hint\)\s*\{(.*?)\n    \}", source, re.S)
        self.assertIsNotNone(override, "the title does not decide the orientations SDL may turn it to")
        assert override is not None
        self.assertEqual(re.sub(r"\s+", " ", override.group(1)).strip(),
                         "if (NakagawaHost.holdHandheldLandscape(this)) return; "
                         "super.setOrientationBis(w, h, resizable, TITLE_ORIENTATIONS);")
        orientations = re.search(r'static final String TITLE_ORIENTATIONS = "([^"]*)";', source)
        self.assertIsNotNone(orientations)
        assert orientations is not None
        hint = orientations.group(1)
        self.assertEqual(self._sdl_orientation_request(hint, True), "landscape-and-portrait")
        self.assertEqual(set(hint.split()), {"LandscapeLeft", "LandscapeRight", "Portrait", "PortraitUpsideDown"})
        self.assertEqual(self._sdl_orientation_request("", True), "full-user")

    def test_the_title_follows_user_rotation_and_handles_size_changes(self) -> None:
        manifest = (ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        title = re.search(r'<activity\s+android:name="\.TitleActivity"(.*?)/>', manifest, re.S)
        self.assertIsNotNone(title)
        assert title is not None
        self.assertIn('android:screenOrientation="fullUser"', title.group(1))
        self.assertIn("smallestScreenSize", title.group(1))
        # SDL, not an activity restart, sees the rotation, so the surface is the same one.
        self.assertRegex(title.group(1), r'android:configChanges="[^"]*orientation[^"]*screenSize')

    def test_no_font_or_display_setting_restarts_an_activity(self) -> None:
        """#5573: Android restarts an activity for a configuration change its manifest entry does
        not list. A font size, bold text or display size change, or a display of another density,
        touch screen or color mode, did so, and the running game was told to quit. No source set may take one away."""
        found = 0
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            for activity in ET.parse(manifest).getroot().iter("activity"):
                handled = activity.get(ANDROID_NS + "configChanges")
                if handled is None and manifest.parent.name != "main":
                    continue   # merged with the main manifest's entry, which names them
                found += 1
                with self.subTest(manifest=manifest.parent.name, activity=activity.get(ANDROID_NS + "name")):
                    self.assertLessEqual({"density", "fontScale", "fontWeightAdjustment", "orientation",
                                          "screenLayout", "screenSize", "smallestScreenSize", "touchscreen",
                                          "colorMode"},
                                         set((handled or "").split("|")))
        self.assertEqual(found, 4, "the launcher's activity and the title's three entries")

    def test_the_presenter_follows_a_rotated_surface(self) -> None:
        """Rotating a title showed its picture on its side and stretched: the swapchain was made
        with the surface's own rotated transform, which the presenter never pre-rotates for, and
        was not rebuilt when SDL reported the window's new size."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn("sci.preTransform     = (VkSurfaceTransformFlagBitsKHR)pre_xform;", source)
        self.assertNotIn("sci.preTransform     = caps.currentTransform;", source)
        self.assertIn("sdl3vk_swap_extent((int)caps.supportedTransforms", source)
        # The size event is every platform's (#5667), the turn of the display is Android's.
        events = re.search(r"(?<!#if defined\(__ANDROID__\))\n\s*case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:\n[^\n]*"
                           r"s_swapchain_resize_pending = 1;\n\s*break;\n#if defined\(__ANDROID__\)\n"
                           r"\s*case SDL_EVENT_DISPLAY_ORIENTATION:.*?#endif", source, re.S)
        self.assertIsNotNone(events, "the presenter does not follow SDL's window size events")
        # Android's surface can take its new size after the window (#6222). The capture selftest runs
        # that rule on a PC by setting the switch, which only Android has on by itself.
        self.assertIn("#if defined(__ANDROID__)\nstatic int s_surface_size_late = 1;\n#else\n"
                      "static int s_surface_size_late = 0;\n#endif\n", source)
        # The call each present makes, in present_common itself (the overlay query has its own,
        # which must not stand in for it). The decisions are the pure functions the host selftest
        # drives (tests/native/gpu_capture_selftest.c and the lifecycle legs in sdl3vk_selftest.inc).
        match = re.search(r"^static int present_common\(.*?\) \{\n(.*?)^\}$", source, re.S | re.M)
        self.assertIsNotNone(match)
        assert match is not None
        self.assertIn("apply_pending_resize()", match.group(1))
        self.assertIn("sdl3vk_resize_rebuild_due(", source.split("static int apply_pending_resize", 1)[1]
                      .split("\n}\n", 1)[0])
        self.assertIn("sdl3vk_suboptimal_needs_rebuild(", source.split("static int swap_suboptimal_needs_rebuild", 1)[1]
                      .split("\n}\n", 1)[0])

    def test_the_frame_rate_request_uses_the_surfaces_own_window(self) -> None:
        """The request read the window SDL holds now, which SDL can release before the call
        (#5089). Only Android compiles the caller, so the surface selftest's case (w) checks
        frame_rate_window() and this checks that the caller takes its window from there."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        match = re.search(r"^static void android_send_frame_rate\(void\) \{\n(.*?)^\}$", source, re.S | re.M)
        self.assertIsNotNone(match)
        assert match is not None
        self.assertEqual(re.findall(r"(?<!\.)\bwindow = ([^;]*);", match.group(1)),
                         ["(ANativeWindow *)frame_rate_window()"])
        self.assertIn("s_adr.set_rate(window, hz,", match.group(1))
        self.assertNotIn("SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER", match.group(1))

    def test_the_performance_hint_follows_the_games_own_rate(self) -> None:
        """#5939: with Ace off the hint always had a 60 FPS game's limit. ace-selftest checks the
        choice of the limit; only Android compiles the caller, so this checks that it asks for it,
        and that the frame rate request still follows Ace's detector alone."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        hint = re.search(r"^static void android_hint_frame\(void\) \{\n(.*?)^\}$", source, re.S | re.M)
        rate = re.search(r"^static float android_title_rate_hz\(void\) \{\n(.*?)^\}$", source, re.S | re.M)
        assert hint is not None and rate is not None
        self.assertIn("AceWorkLimit *limit = &s_adr.hint_limit;", hint.group(1))
        self.assertRegex(hint.group(1), r"work_ns = ace_work_limit_present\(limit, ace_title_rate\(\), [^;]*"
                                        r"ace_title_pictures\(\), SDL_GetTicksNS\(\),\s*android_thread_cpu_ns\(\)\);")
        self.assertIn("s_adr.hint_update(s_adr.hint_session, limit->ns)", hint.group(1))
        self.assertIn("if (work_ns > 0) (void)s_adr.hint_report(s_adr.hint_session, work_ns);", hint.group(1))
        # Android NDK ANativeWindow_setFrameRate: zero lets the display choose its rate.
        self.assertIn("cfg->smooth == ACE_SMOOTH_MATCH) return 0.0f;", rate.group(1))
        self.assertIn("ace_display_rate_hz(ace_rate_stable(),", rate.group(1))

    def test_the_surface_is_made_from_a_window_with_our_own_reference(self) -> None:
        """#5435: SDL can release its window while SDL_Vulkan_CreateSurface reads it, so on Android
        the presenter takes the window from the activity's Surface with a reference of its own.
        The surface selftest's cases (w) and (y) check who holds it and when; only Android compiles
        these calls, so this checks which ones they are."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        source = re.sub(r"/\*.*?\*/", "", source, flags=re.S)
        self.assertRegex(source, r"s_android_window_calls = \{\s*android_sdl_window, android_take_window, "
                                 r"android_give_window_back, android_create_surface,\s*\};\s*"
                                 r"static const SurfaceWindowCalls \*s_window_calls = &s_android_window_calls;\s*#else")
        self.assertIn('"getNativeSurface",', source)
        self.assertIn("if (!s_window_calls) return SDL_Vulkan_CreateSurface(s_win, s_inst, NULL, out);", source)
        # One place each: a surface is never destroyed past its window's reference.
        self.assertEqual(source.count("SDL_Vulkan_CreateSurface(s_win"), 1)
        self.assertEqual(source.count("vkDestroySurfaceKHR(s_inst"), 1)
        self.assertEqual(source.count("SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER"), 1)

    def test_the_swapchain_line_is_not_added_to_desktop_output(self) -> None:
        """Every desktop swapchain replacement printed a new line: it is now Android's, and a
        desktop surface's only when its transform is not the identity."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        line = re.search(r"#if defined\(__ANDROID__\)\n(?:[^\n]*\n){0,3}?\s*fprintf\(stderr, \"sdl3vk: swapchain %ux%u"
                         r".*?#else\n\s*if \(cur_xform != 1 \|\| pre_xform != cur_xform\)\n\s*fprintf\(stderr, "
                         r"\"sdl3vk: swapchain %ux%u.*?#endif", source, re.S)
        self.assertIsNotNone(line, "the swapchain line is printed on every desktop replacement")

    def test_manifest_requests_only_internet_for_online_play(self) -> None:
        manifests = sorted(ANDROID.glob("app/src/*/AndroidManifest.xml"))
        main = ANDROID / "app" / "src" / "main" / "AndroidManifest.xml"
        self.assertIn(main, manifests)
        for manifest in manifests:
            root = ET.parse(manifest).getroot()
            # Include SDK-specific declarations and reject a version cap on INTERNET.
            permissions = [(node.tag, node.attrib) for node in root if node.tag.startswith("uses-permission")
                           and node.get(ANDROID_NS + "name") not in _PERMISSIONS_5103]
            internet = ("uses-permission", {ANDROID_NS + "name": "android.permission.INTERNET"})
            # The update installer (#5102 part 5) hands a verified APK to the system installer,
            # which shows its own prompt; no other install permission is declared.
            install = ("uses-permission", {ANDROID_NS + "name": "android.permission.REQUEST_INSTALL_PACKAGES"})
            self.assertEqual(permissions, [internet, install] if manifest == main else [], manifest)
            app = root.find("application")
            if manifest == main:
                self.assertIsNotNone(app)
            if app is not None:
                self.assertEqual(app.get(ANDROID_NS + "usesCleartextTraffic"),
                                 "false" if manifest == main else None, manifest)
                self.assertNotIn(ANDROID_NS + "networkSecurityConfig", app.attrib, manifest)

    def test_a_tv_launcher_entry_comes_with_its_banner(self) -> None:
        """#3843 item 11, #3897: Android TV's home screen shows an app by its banner, 320 x 180 pixels in
        drawable-xhdpi with the name in the picture. The same single entry stays a phone's."""
        main = ANDROID / "app" / "src" / "main"
        entries = []
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            for launched in ET.parse(manifest).getroot().iterfind("application/activity/intent-filter/.."):
                for found in launched.iterfind("intent-filter"):
                    names = {node.get(ANDROID_NS + "name") for node in found}
                    if any(str(name).endswith("LAUNCHER") for name in names):
                        entries.append((manifest, launched.get(ANDROID_NS + "name"), names))
        self.assertEqual(entries, [(main / "AndroidManifest.xml", ".LauncherActivity",
                                    {"android.intent.action.MAIN", "android.intent.category.LAUNCHER",
                                     "android.intent.category.LEANBACK_LAUNCHER"})])
        root = ET.parse(main / "AndroidManifest.xml").getroot()
        application = root.find("application")
        assert application is not None
        self.assertEqual(application.get(ANDROID_NS + "banner"), "@drawable/tv_banner")
        data = (main / "res" / "drawable-xhdpi" / "tv_banner.png").read_bytes()
        self.assertEqual((data[:8], data[12:16]), (b"\x89PNG\r\n\x1a\n", b"IHDR"))
        # 8 bits a channel, colour type 2: a TV asks for a picture without transparency.
        self.assertEqual(struct.unpack(">IIBB", data[16:26]), (320, 180, 8, 2))
        # A TV has no touch screen and a phone no TV home screen: neither may be required.
        optional = {node.get(ANDROID_NS + "name"): node.get(ANDROID_NS + "required") for node in root.iterfind("uses-feature")}
        self.assertEqual(optional.get("android.hardware.touchscreen"), "false")
        self.assertEqual(optional.get("android.software.leanback"), "false")

    def test_the_activities_have_no_title_bar(self) -> None:
        """The activities show only SDL's surface: the default theme's ActionBar put a separate
        "Nakagawa" title bar, about 270 px tall on a phone, over the top of the player."""
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            text = manifest.read_text(encoding="utf-8")
            for activity in re.findall(r'<activity[^>]*android:theme=[^>]*>', text):
                if 'android:name=".LauncherActivity"' in activity:
                    self.assertIn('android:theme="@style/LauncherStart"', activity)
                else:
                    self.assertIn('android:name=".TitleActivity', activity)
                    self.assertIn('android:theme="@style/TitleStart"', activity)
        res = ANDROID / "app/src/main/res"
        style = ET.parse(res / "values/styles.xml").find("style[@name='LauncherStart']")
        assert style is not None
        self.assertEqual(style.get("parent"), "@android:style/Theme.DeviceDefault.NoActionBar")
        self.assertEqual(style.findtext("item[@name='android:windowBackground']"), "@drawable/launcher_start")
        text = (ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        application = re.search(r"<application\b([^>]*)>", text, re.S)
        self.assertIsNotNone(application)
        assert application is not None
        theme = re.search(r'android:theme="([^"]+)"', application.group(1))
        self.assertIsNotNone(theme, "the application names no theme, so it gets the ActionBar default")
        assert theme is not None
        self.assertRegex(theme.group(1), r"^@android:style/Theme\.[A-Za-z.]*\.NoActionBar(\.|$)")

    def test_no_accelerometer_request_on_a_device_without_one(self) -> None:
        """SDL asks for the accelerometer on every resume; on a device with none (a headset's
        panel) Android logged "sensor or listener is null" each time. Both activities use
        NakagawaHost's surface, which makes the request only when the sensor exists."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        for name in ("LauncherActivity.java", "TitleActivity.java"):
            source = (java / name).read_text(encoding="utf-8")
            self.assertRegex(source, r"protected SDLSurface createSDLSurface\(Context context\) \{\s*"
                                     r"return new NakagawaHost\.Surface\(context\);", name)
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        surface = re.search(r"protected void enableSensor\(int sensortype, boolean enabled\) \{(.*?)\n        \}",
                            host, re.S)
        self.assertIsNotNone(surface)
        assert surface is not None
        body = surface.group(1)
        self.assertLess(body.index("if (sensor == null) return;"),
                        body.index("super.enableSensor(sensortype, enabled);"))

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_android_touch_geometry(self) -> None:
        """Retroid Pocket Duo measurements in #6208 and #5861. Keep SDL's scale stale."""
        src = (ROOT / "src/rt/gpu_sdl3vk/sdl3vk.c").read_text(encoding="utf-8")
        probe = r"""
#include "nk_input_profile.h"
#include <assert.h>
#include <string.h>
#define SDL_clamp(x, lo, hi) ((x) < (lo) ? (lo) : (x) > (hi) ? (hi) : (x))
enum { SDL_EVENT_FINGER_DOWN, SDL_EVENT_FINGER_MOTION };
typedef struct { float x, y; int type; } SDL_TouchFingerEvent;
typedef struct { int x, y, w, h; } SDL_Rect;
typedef SDL_Rect Sdl3VkPresentPlan;
enum { SDL3VK_SCALING_BILINEAR, PSP_W, PSP_H };
static int s_win = 1, s_host_android = 1, s_touch_dpi = 280, s_retroid;
static struct { int left; } s_cutout;
static struct { float w, h; NkTouchArea area; } s_touch_test_window;
static NkTouchControls s_touch;
static NkInputProfile profile;
static const NkInputProfile *sdl3vk_get_input_profile(void) { return &profile; }
static int touch_pad_active(void) { return 1; }
static int padscript_active(void) { return 0; }
static int SDL_GetWindowSize(int win, int *w, int *h) { *w = 1920; *h = 1080; return 1; }
#define SDL_GetWindowSizeInPixels SDL_GetWindowSize
static float SDL_GetWindowDisplayScale(int win) { return 280 / 160.f; }
static int SDL_GetWindowSafeArea(int win, SDL_Rect *a) { *a = (SDL_Rect){64,0,1792,950}; return 1; }
static SDL_Rect window_picture(int mode, int pw, int ph, int w, int h) { return (SDL_Rect){0,0,w,610}; }
""" + src[src.index("static void touch_safe_area("):src.index("int sdl3vk_touch_routed(")] + (
            src[src.index("int sdl3vk_touch_pad_view("):src.index("/* One finger event for the touch controls")]
            + src[src.index("static int touch_edges("):src.index("#ifdef SDL_PLATFORM_ANDROID",
                                                                  src.index("static int touch_edges("))]) + r"""
static void zones(NkTouchZone *z) {
    NkTouchPadView view;
    assert(sdl3vk_touch_pad_view(1920, 1080, &view));
    nk_touch_layout_zones(&view.area, view.layout, z);
}
static bool land(float px, float py) {
    float x, y;
    float w = s_touch_test_window.w ? s_touch_test_window.w : 1920;
    float h = s_touch_test_window.h ? s_touch_test_window.h : 1080;
    NkTouchShape shape;
    SDL_TouchFingerEvent t = {px / w, py / h, SDL_EVENT_FINGER_DOWN};
    assert(touch_area_point(&t, &x, &y, &shape));
    nk_touch_controls_finger_up(&s_touch, 1);
    nk_touch_controls_finger_down(&s_touch, 1, x, y, shape);
    return s_touch.fingers[0].is_stick;
}
int main(int argc, char **argv) {
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    zones(z);
    if (!strcmp(argv[1], "density")) {
        assert((int)(z[NK_TOUCH_ZONE_SELECT].w + .5f) == 143);
        s_touch_dpi = 369;
        zones(z);
        assert((int)(z[NK_TOUCH_ZONE_SELECT].w + .5f) == 171);
        s_touch_dpi = 0;
        zones(z);
        assert((int)(z[NK_TOUCH_ZONE_SELECT].w + .5f) == 143);
    } else if (!strcmp(argv[1], "handle")) {
        s_touch_dpi = 369;
        zones(z);
        const NkTouchZone *c = &z[NK_TOUCH_ZONE_CIRCLE];
        assert(c->cy > 402 && c->cy < 678);
        s_retroid = 1;
        zones(z);
        assert(c->y > 678 && c->y + c->h <= 950);
        land(c->cx, c->cy);
        assert(s_touch.fingers[0].buttons == NK_PSP_BTN_CIRCLE_BIT);
        int edges[NK_TOUCH_EDGE_INTS], n = touch_edges(edges), found = 0;
        for (int i = 0; i < n; i += 4)
            if (edges[i+2] == 1920 && edges[i+1] <= c->cy && edges[i+3] > c->cy) found++;
        assert(found == 1);
        profile.touch[0].button[NK_TOUCH_ZONE_CIRCLE] = (NkTouchButton){700, 500, 100};
        zones(z);
        assert(c->cy == 475);
        assert(!profile.touch[1].button[NK_TOUCH_ZONE_CIRCLE].size);
        profile.touch[0].button[NK_TOUCH_ZONE_CIRCLE].size = 0;
        s_touch_test_window.area = (NkTouchArea){64,0,1792,950,0};
        s_touch_test_window.w = 1920;
        s_touch_test_window.h = 1200;
        zones(z);
        assert(c->cy < 678);
        s_touch_test_window.w = 1800;
        s_touch_test_window.h = 1080;
        zones(z);
        assert(c->cy < 678);
    } else {
        const NkTouchZone *stick = &z[NK_TOUCH_ZONE_STICK];
        int edges[NK_TOUCH_EDGE_INTS], n = touch_edges(edges);
        int top = edges[n-3], bottom = edges[n-1];
        assert(edges[n-4] == 0 && top <= stick->y && bottom >= stick->y + stick->h);
        assert(!land(0, top - 1) && !land(0, bottom));
        assert(!land(1900, stick->cy));
        profile.touch[0].button[NK_TOUCH_ZONE_L] = (NkTouchButton){0, 780, 100};
        assert(!land(64, stick->cy) && s_touch.fingers[0].buttons == NK_PSP_BTN_LTRIGGER_BIT);
        profile.touch[0].button[NK_TOUCH_ZONE_L].size = 0;
        assert(land(0, top) && land(60, bottom - 1) && land(0, stick->cy));
        NkTouchPadView view;
        assert(sdl3vk_touch_pad_view(1920, 1080, &view));
        assert(view.stick_down && view.stick_x > -0.01f && view.stick_x < 0.01f && view.lx == 128);
        float x, y;
        NkTouchShape shape;
        SDL_TouchFingerEvent drag = {0.1f, stick->cy / 1080, SDL_EVENT_FINGER_MOTION};
        assert(touch_area_point(&drag, &x, &y, &shape));
        nk_touch_controls_finger_motion(&s_touch, 1, x, y, shape);
        assert(s_touch.fingers[0].lx == 255);
        s_cutout.left = 40;
        assert(!land(39, stick->cy) && land(40, stick->cy));
        assert(!land(0, stick->cy));
        s_cutout.left = 0;
        s_host_android = 0;
        assert(!land(0, stick->cy));
        s_host_android = 1;
        profile.touch[0].button[NK_TOUCH_ZONE_STICK] = (NkTouchButton){500, 780, 100};
        assert(!land(0, stick->cy));
        s_touch_test_window.w = 1080;
        s_touch_test_window.h = 1920;
        s_touch_test_window.area = (NkTouchArea){64,0,952,1850,0};
        assert(!land(0, 600));
        assert(land(0, 1700));
    }
}
"""
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "touch"
            subprocess.run(["cc", "-Isrc/core", "-ffunction-sections", "-Wl,--gc-sections",
                            "src/core/nk_input_profile.c", "-x", "c", "-", "-o", str(exe)],
                           cwd=ROOT, input=probe, text=True, check=True)
            for case in ("density", "handle", "edge"):
                with self.subTest(case=case):
                    subprocess.run([str(exe), case], check=True)

    def test_launcher_music_focus(self) -> None:
        """#5861. Android AudioManager focus changes, including an old listener after pause."""
        launcher = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                    ).read_text(encoding="utf-8")
        host = (ROOT / "src/player/player_host.c").read_text(encoding="utf-8")
        self.assertIn('"musicFocus", "(Z)Z"', host)
        self.assertIn("player_host_music_focus", (ROOT / "src/player/ui/player_ui_nk.c").read_text(encoding="utf-8"))
        java = shutil.which("java")
        if not java:
            self.skipTest("needs Java")
        probe = """
class Probe extends Host {
    static class AudioManager {
        static final int AUDIOFOCUS_GAIN_TRANSIENT = 2, AUDIOFOCUS_GAIN = 1, AUDIOFOCUS_LOSS = -1;
        static final int AUDIOFOCUS_REQUEST_GRANTED = 1;
        interface OnAudioFocusChangeListener { void onAudioFocusChange(int change); }
        int asks, releases, grant = 1;
        AudioFocusRequest current;
        int requestAudioFocus(AudioFocusRequest r) { asks++; current = r; return grant; }
        int abandonAudioFocusRequest(AudioFocusRequest r) { assert r == current; releases++; return 1; }
    }
    static class AudioFocusRequest {
        AudioManager.OnAudioFocusChangeListener listener;
        static class Builder {
            AudioFocusRequest request = new AudioFocusRequest();
            Builder(int gain) { assert gain == 2; }
            Builder setOnAudioFocusChangeListener(AudioManager.OnAudioFocusChangeListener l) {
                request.listener = l;
                return this;
            }
            AudioFocusRequest build() { return request; }
        }
    }
    static class Log { static void w(String tag, String message) {} }
    static class NakagawaHost { static final String TAG = "test"; }
    final AudioManager audio = new AudioManager();
    AudioManager getSystemService(Class<?> type) { return audio; }
""" + launcher[launcher.index("    private boolean mMusicResumed"):launcher.index("    @Override\n    protected void onDestroy")] + """
    public static void main(String[] args) {
        Probe p = new Probe();
        assert !p.musicFocus(true);
        p.onResume();
        p.musicFocus(false);
        assert p.audio.asks == 0;
        assert p.musicFocus(true) && p.musicFocus(true) && p.audio.asks == 1;
        var old = p.audio.current.listener;
        old.onAudioFocusChange(-2);
        assert !p.musicFocus(true) && p.audio.asks == 1;
        old.onAudioFocusChange(1);
        assert p.musicFocus(true);
        p.onPause();
        assert p.audio.releases == 1 && !p.musicFocus(true);
        p.onResume();
        assert p.musicFocus(true) && p.audio.asks == 2;
        old.onAudioFocusChange(-1);
        assert p.musicFocus(true);
        p.musicFocus(false);
        p.musicFocus(false);
        assert p.audio.releases == 2;
        p.audio.grant = 0;
        assert !p.musicFocus(true) && !p.musicFocus(true) && p.audio.asks == 3;
        p.musicFocus(false);
        assert p.audio.releases == 2;
        p.audio.grant = 1;
        assert p.musicFocus(true);
        p.audio.current.listener.onAudioFocusChange(-1);
        assert !p.musicFocus(true) && p.audio.asks == 4;
    }
}
class Host {
    protected void onPause() {}
    protected void onResume() {}
}"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "Probe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([java, "-ea", str(source)], check=True, timeout=90)

    def test_touch_display_change(self) -> None:
        """#6208: View.onConfigurationChanged without a surface change."""
        host = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java").read_text()
        native = (ROOT / "src/rt/gpu_sdl3vk/sdl3vk.c").read_text()
        for field, kind in (("sDensityDpi", "I"), ("sRetroid", "Z")):
            self.assertIn(f'GetStaticFieldID(env, s_class, "{field}", "{kind}")', native)
        java = shutil.which("java")
        if not java:
            self.skipTest("needs Java")
        start = host.index("        static final boolean sRetroid")
        probe = """
class Probe {
    static class Build { static String BRAND, MANUFACTURER, MODEL; }
    static class Configuration { int densityDpi; }
    static class View { protected void onConfigurationChanged(Configuration c) {} }
    static class Surface extends View {
""" + host[start:host.index("\n        }", start) + 10] + """
    }
    public static void main(String[] args) {
        Build.BRAND = args[0];
        Build.MANUFACTURER = args[1];
        Build.MODEL = args[2];
        assert Surface.sRetroid == Boolean.parseBoolean(args[3]);
        Surface s = new Surface();
        Configuration c = new Configuration();
        for (int dpi : new int[] {280, 369}) {
            c.densityDpi = dpi;
            s.onConfigurationChanged(c);
            assert Surface.sDensityDpi == dpi;
        }
    }
}"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "Probe.java"
            source.write_text(probe, encoding="utf-8")
            for values in ("Other Other Duo false", "RETROID Other Duo true",
                           "Other Retroid Duo true", "Other Other Retroid_Pocket_Duo true"):
                subprocess.run([java, "-ea", str(source), *values.split()], check=True, timeout=90)

    def test_title_play_state(self) -> None:
        """#5861. Android AudioManager and View contracts, with a fake title surface."""
        title = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java"
                 ).read_text(encoding="utf-8")
        self.assertIn("void setPlayState(boolean playing, int[] edges)", title)
        native = (ROOT / "src/rt/gpu_sdl3vk/sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn('"setPlayState", "(Z[I)V"', native)
        self.assertIn("sdl3vk_touch_pending()", (ROOT / "src/rt/sched.c").read_text(encoding="utf-8"))
        java = shutil.which("java")
        if not java or not shutil.which("javac"):
            self.skipTest("a JDK is required")
        methods = title[title.index("    private boolean mResumed"):title.index("    /** SDL3 always")]
        probe = """import java.util.*;
class Probe extends Host {
    static class AudioManager {
        static final int AUDIOFOCUS_GAIN_TRANSIENT = 2, AUDIOFOCUS_REQUEST_GRANTED = 1;
        int asks, releases, grant = 1;
        int requestAudioFocus(AudioFocusRequest r) { asks++; return grant; }
        int abandonAudioFocusRequest(AudioFocusRequest r) { releases++; return 1; }
    }
    static class AudioFocusRequest {
        static class Builder {
            Builder(int gain) { assert gain == 2; }
            AudioFocusRequest build() { return new AudioFocusRequest(); }
        }
    }
    static class Log { static void w(String tag, String message) {} }
    static class NakagawaHost { static final String TAG = "test"; }
    final AudioManager audio = new AudioManager();
    AudioManager getSystemService(Class<?> type) { return audio; }
    void runOnUiThread(Runnable r) { r.run(); }
    final Probe mSurface = this;
    List<Rect> rects;
    int immediate;
    void requestUnbufferedDispatch(MotionEvent e) { immediate++; }
    void setSystemGestureExclusionRects(List<Rect> r) { rects = r; }
""" + methods + """
    public static void main(String[] args) {
        Probe p = new Probe();
        int[] pad = {0, 10, 60, 90, 900, 12, 960, 72};
        p.setPlayState(true, pad);
        assert p.audio.asks == 0;
        p.onResume();
        assert p.rects.equals(List.of(new Rect(0,10,60,90), new Rect(900,12,960,72)));
        assert p.dispatchTouchEvent(new MotionEvent(0)) && p.dispatchTouchEvent(new MotionEvent(2));
        assert p.immediate == 1;
        p.setPlayState(true, new int[0]);
        assert p.rects.isEmpty() && p.audio.asks == 1;
        p.setPlayState(false, pad);
        p.onPause();
        p.onResume();
        assert p.rects.isEmpty() && p.audio.releases == 1 && p.audio.asks == 1;
        p.setPlayState(true, pad);
        p.onPause();
        assert p.rects.isEmpty() && p.audio.releases == 2;
        p.audio.grant = 0;
        p.onResume();
        p.onPause();
        assert p.audio.asks == 3 && p.audio.releases == 2;
    }
}
record Rect(int l, int t, int r, int b) {}
record MotionEvent(int getActionMasked) { static final int ACTION_DOWN = 0; }
class Host {
    protected void onResume() {}
    protected void onPause() {}
    public boolean dispatchTouchEvent(MotionEvent e) { return true; }
}"""
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "Probe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([java, "-ea", str(source)], check=True, timeout=90)

    def test_the_surface_takes_the_keys_back_with_the_window_focus(self) -> None:
        """#4030: a touch on a handheld's second screen moves the system focus there, and once it
        came back the game's buttons stayed dead until the pause menu was opened. Keys reach SDL
        only through the focused view's key listener, and SDL requests the focus for its surface
        when it creates it, on a resume and when it hides its text field, never on a window focus
        change, and from Android 7 on a focus loss without a stop brings no resume. Both
        activities use NakagawaHost's surface (test_no_accelerometer_request_on_a_device_without_one),
        which takes the focus when its window gets the window focus back and no view holds it, and
        leaves it with a view that does (SDL's text field while the on-screen keyboard is open)."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        surface = host[host.index("    static final class Surface extends SDLSurface {"):]
        surface = surface[:surface.index("\n    }\n")]
        method = re.search(r"@Override\s+public void onWindowFocusChanged\(boolean hasWindowFocus\) \{(.*?)\n        \}",
                           surface, re.S)
        self.assertIsNotNone(method, "NakagawaHost.Surface does not take the focus back with the window's")
        assert method is not None
        body = re.sub(r"//[^\n]*", "", method.group(1))
        self.assertIn("super.onWindowFocusChanged(hasWindowFocus);", body)
        take = re.search(r"if \(hasWindowFocus && getRootView\(\)\.findFocus\(\) == null\) \{(.*?)\}", body, re.S)
        self.assertIsNotNone(take, "the surface must take the focus only on a regain with no view holding it")
        assert take is not None
        self.assertIn("requestFocus();", take.group(1))
        self.assertEqual(body.count("requestFocus()"), 1, "the focus is requested only inside that test")
        self.assertLess(body.index("super.onWindowFocusChanged(hasWindowFocus);"), body.index("requestFocus();"))

    def test_the_surface_has_no_default_focus_highlight(self) -> None:
        """#5342: after Back closed the on-screen keyboard, the player stayed gray until it was
        closed. Android tints a focused view gray while touch mode is off, and leaves the tint
        when touch mode returns; the surface fills the window, and takes the focus each time SDL
        hides its text field. SDL's content shows its own focus, so the surface turns it off."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        surface = host[host.index("    static final class Surface extends SDLSurface {"):]
        surface = surface[:surface.index("\n    }\n")]
        made = re.search(r"        Surface\(Context context\) \{\n(.*?)\n        \}", surface, re.S)
        self.assertIsNotNone(made, "NakagawaHost.Surface has no constructor")
        assert made is not None
        self.assertEqual([line.strip() for line in made.group(1).splitlines()],
                         ["super(context);", "setDefaultFocusHighlightEnabled(false);"])

    def test_back_reaches_sdl_on_android_16_and_newer(self) -> None:
        """On Android 16 and newer an app that targets API 36+ gets no KEYCODE_BACK and no
        onBackPressed. With no back callback registered, the system finished the activity
        itself, so Back ended a running title unsaved and never reached the launcher (#3220).
        Both activities register a callback once SDL's library is loaded, and it sends SDL the
        key. The manifest does not opt in on Android 13 to 15, so there the key still arrives
        as before and is never sent twice."""
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        target = re.search(r"targetSdk = (\d+)", gradle)
        self.assertIsNotNone(target)
        assert target is not None
        self.assertGreaterEqual(int(target.group(1)), 36, "predictive back is the default from API 36")
        manifest = (ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        self.assertNotIn("enableOnBackInvokedCallback", manifest)
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        start = host.index("    static void sendBackToSdl(Activity activity) {\n")
        body = host[start:host.index("\n    }\n", start)]
        self.assertIn("if (Build.VERSION.SDK_INT < Build.VERSION_CODES.BAKLAVA) return;", body)
        self.assertIn("registerOnBackInvokedCallback(\n                OnBackInvokedDispatcher.PRIORITY_DEFAULT", body)
        self.assertLess(body.index("SDLActivity.onNativeKeyDown(KeyEvent.KEYCODE_BACK);"),
                        body.index("SDLActivity.onNativeKeyUp(KeyEvent.KEYCODE_BACK);"))
        for name, call in (("LauncherActivity.java", "if (!mBrokenLibraries) NakagawaHost.sendBackToSdl(this);"),
                           ("TitleActivity.java", "NakagawaHost.sendBackToSdl(this);")):
            source = (java / name).read_text(encoding="utf-8")
            created = source[source.index("    protected void onCreate(Bundle savedInstanceState) {"):]
            created = created[:created.index("\n    }\n")]
            self.assertLess(created.index("super.onCreate(savedInstanceState);"), created.index(call), name)
        title = (java / "TitleActivity.java").read_text(encoding="utf-8")
        broken = title[title.index("        if (mBrokenLibraries) {"):]
        self.assertLess(broken.index("endProcess(EXIT_NOT_STARTED, TitleLibrary.StartFailure.LIBRARY);\n"
                                     "            return;\n        }"),
                        broken.index("NakagawaHost.sendBackToSdl(this);"))

    def test_the_title_runtime_traps_the_system_back(self) -> None:
        """A title runs in its own process with its own SDL. Untrapped, SDL's onBackPressed let
        the system finish TitleActivity on Back (#3220): the runtime traps it before SDL starts,
        and takes SDLK_AC_BACK as Esc (the pause selftest in sdl3vk_selftest.inc checks that)."""
        sdl3vk = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        init = sdl3vk[sdl3vk.index("int sdl3vk_init(const char *title) {"):]
        self.assertLess(init.index('SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");'),
                        init.index("SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)"))
        poll = sdl3vk[sdl3vk.index("static void poll_input_on_this_stack(void *arg) {"):]
        self.assertLess(poll.index("back_key_as_escape(&ev);"), poll.index("if (s_claim_sink) {"))

    def test_disc_document(self) -> None:
        """Android Storage Access Framework, Access documents > Persist permissions (#5867).
        Run the host method with fake document descriptors and removable storage."""
        if not shutil.which("javac"):
            self.skipTest("needs a JDK")
        host = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java").read_text()
        probe = """
import java.io.*;
import java.util.*;
class DiscProbe {
    static DiscProbe sContext = new DiscProbe();
    static class Context { static int MODE_PRIVATE = 0; }
    static class Intent { static int FLAG_GRANT_READ_URI_PERMISSION = 1; }
    static String saved, state = "phone";
    static boolean grant, closed;
    static class Uri {
        String name;
        static Uri parse(String s) { Uri u = new Uri(); u.name = s; return u; }
        String getAuthority() {
            return name.startsWith("cloud:") || name.startsWith("tree:") ? "cloud.test" : "com.android.externalstorage.documents";
        }
    }
    static class DocumentsContract {
        static String getDocumentId(Uri u) { return u.name; }
        static boolean isTreeUri(Uri u) { return u.name.startsWith("tree:"); }
    }
    static class StorageManager {}
    static class StorageVolume {
        String getUuid() { return "CARD"; }
        String getState() { return "mounted"; }
    }
    static class Environment { static String MEDIA_MOUNTED = "mounted", MEDIA_MOUNTED_READ_ONLY = "ro"; }
    DiscProbe getSystemService(Class<?> type) { return this; }
    List<StorageVolume> getStorageVolumes() {
        return state.equals("absent") ? List.of() : List.of(new StorageVolume());
    }
    DiscProbe getSharedPreferences(String name, int mode) { return this; }
    DiscProbe edit() { return this; }
    DiscProbe putString(String key, String value) { saved = value; return this; }
    boolean commit() { return true; }
    String getString(String key, String fallback) { return saved; }
    DiscProbe getContentResolver() { return this; }
    void takePersistableUriPermission(Uri uri, int flags) {
        assert flags == 1;
        if (state.equals("temporary")) throw new SecurityException();
        grant = true;
    }
    ParcelFileDescriptor openFileDescriptor(Uri uri, String mode) throws IOException {
        assert mode.equals("r");
        if (state.equals("revoked")) throw new SecurityException();
        if (state.equals("moved") || state.equals("absent")) throw new FileNotFoundException();
        closed = false;
        return new ParcelFileDescriptor();
    }
    static class ParcelFileDescriptor implements AutoCloseable {
        long getStatSize() { return 8192; }
        int getFileDescriptor() { return 7; }
        int detachFd() { return 7; }
        public void close() { closed = true; }
    }
    static class ErrnoException extends Exception {}
    static class OsConstants { static int SEEK_END = 2, SEEK_SET = 0; }
    static class Os {
        static long lseek(int fd, long offset, int whence) throws ErrnoException {
            if (state.equals("pipe")) throw new ErrnoException();
            return whence == 2 ? 8192 : offset;
        }
        static int pread(int fd, byte[] b, int at, int count, long pos) { return 1; }
    }
    public static void main(String[] args) {
        String key = "/nk-disc/id.iso", uri = "CARD:game.iso";
        state = "pipe";
        assert openDisc(key, "cloud:game.iso", -1) < 0 && closed && !grant;
        state = "cloud";
        assert openDisc(key, "cloud:game.iso", -1) == 7 && grant;
        assert openDisc(key, null, -1) == 7;
        grant = false;
        state = "temporary";
        assert openDisc(key, uri, -1) < 0 && closed && !grant;
        state = "phone";
        assert openDisc(key, "primary:game.iso", 99) < 0 && !grant;
        assert openDisc(key, "primary:game.iso", -1) == 7 && grant;
        grant = false;
        assert openDisc(key, "tree:child", -1) == 7 && !grant && saved.equals("tree:child");
        assert openDisc(key, null, -1) == 7 && !grant;
        grant = false;
        state = "card";
        assert openDisc(key, uri, 99) < 0 && !grant;
        assert openDisc(key, uri, 8192) == 7 && grant && saved.equals(uri);
        sContext = new DiscProbe();
        assert openDisc(key, null, -1) == 7;
        state = "moved";
        assert openDisc(key, null, -1) == -2;
        state = "revoked";
        assert openDisc(key, null, -1) == -3;
        state = "absent";
        assert openDisc(key, null, -1) == -4;
    }
"""
        probe += _java_method(host, "    static int openDisc(") + "\n}"
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "DiscProbe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run(["java", "-ea", str(source)], check=True)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_disc_document_runtime(self) -> None:
        """#5867: a synthetic disc from test_iso_parity, through the picker and PSP_ISO reader."""
        import test_iso_parity as fixtures  # noqa: PLC0415

        posix = (ROOT / "src/core/nk_platform_posix.c").read_text()
        host = (ROOT / "src/player/player_host.c").read_text()
        code = r"""
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "setup_staging.h"
#include "iso.h"
#include <assert.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>
static int failure;
static const char *source;
static char saved[256];
static char *player_host_document_metadata(const char *uri, int64_t *size, int *refused) {
    return strdup("Disc.ISO");
}
int nk_android_open_disc(const char *key, const char *uri, int64_t size) {
    if (failure) return failure;
    if (uri) strcpy(saved, key);
    assert(!strcmp(key, saved));
    return open(source, O_RDONLY);
}
"""
        for text, signature in ((host, "static bool player_host_keep_disc("),
                                (host, "bool player_host_disc_document("),
                                (posix, "FILE *nk_platform_open_regular_file("),
                                (posix, "const char *nk_android_disc_error(")):
            code += _between(text, signature, "\n}\n") + "\n}\n"
        code += r"""
int main(int argc, char **argv) {
    source = argv[1];
    char path[256], name[256];
    failure = -1;
    assert(!player_host_disc_document("content://test/id", path, sizeof(path), name, sizeof(name)));
    failure = 0;
    assert(player_host_disc_document("content://test/id", path, sizeof(path), name, sizeof(name)));
    assert(!strcmp(name, "Disc.ISO"));
    assert(nk_disc_document(path) && !strstr(path, "content:"));
    assert(!nk_fopen_utf8(path, "wb"));
    setenv("PSP_ISO", path, 1);
    uint32_t lba, size;
    assert(!iso_init() && !iso_lookup("disc0:/PSP_GAME/PARAM.SFO", &lba, &size) && size > 20);
    failure = -2;
    assert(strstr(nk_android_disc_error(path), "moved"));
    failure = -3;
    assert(strstr(nk_android_disc_error(path), "permission"));
    failure = -4;
    assert(strstr(nk_android_disc_error(path), "SD card"));
}
"""
        with tempfile.TemporaryDirectory() as folder:
            image = Path(folder) / "disc.iso"
            fixtures.create_test_iso(image)
            exe = Path(folder) / "probe"
            subprocess.run(["cc", "-D__ANDROID__", "-ffunction-sections", "-Wl,--gc-sections",
                            "-Isrc/core", "-Isrc/player", "-Isrc/rt", "-x", "c", "-",
                            "src/core/nk_shared_helpers.c", "src/core/nk_json.c", "src/player/setup_staging.c",
                            "src/rt/iso_public.c", "src/rt/iso_dir_walk.c", "src/rt/iso_mods.c", "src/rt/perf.c",
                            "-pthread", "-o", str(exe)],
                           cwd=ROOT, input=code, text=True, check=True)
            subprocess.run([str(exe), str(image)], check=True)

    def test_content_uri_copy_runs_on_the_launcher_worker(self) -> None:
        source = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        disc_route = source.split("static void player_take_picked_file(", 1)[1].split("\n}", 1)[0]
        font_route = source.split("static void player_take_font_pick(", 1)[1].split("\n}", 1)[0]
        self.assertIn("content_import_start(app, selected_path, NULL);", disc_route)
        # A font pick hands the worker every picked document (#4031).
        self.assertIn("content_import_start(app, NULL, pick);", font_route)
        starter = source.split("static void content_import_start(", 1)[1].split("\n}", 1)[0]
        worker = source.split("static int SDLCALL content_import_worker(", 1)[1].split("\n}", 1)[0]
        self.assertIn('SDL_CreateThread(content_import_worker, "content-import", job)', starter)
        document = source.split("static bool content_import_font_document(", 1)[1].split("\n}", 1)[0]
        self.assertLess(worker.index("player_host_disc_document("), worker.index("player_host_import_content_uri("))
        self.assertIn("player_host_import_content_uri(", worker)
        self.assertIn("player_font_import_documents(job->fonts, content_import_font_document,", worker)
        self.assertIn("player_host_import_content_uri(", document)
        # A texture pack's .zip (#4081) is copied by its own worker.
        pack_copy = source.split("static bool texpack_zip_copy(", 1)[1].split("\n}", 1)[0]
        pack_worker = source.split("static int SDLCALL texpack_zip_worker(", 1)[1].split("\n}", 1)[0]
        pack_start = source.split("static void texpack_zip_start(", 1)[1].split("\n}", 1)[0]
        self.assertIn("player_host_import_content_uri(", pack_copy)
        self.assertIn(".copy = texpack_zip_copy,", pack_worker)
        self.assertIn('SDL_CreateThread(texpack_zip_worker, "texpack-zip", work)', pack_start)
        # A pick of program files (#4871) is copied by the same worker, through this callback.
        program = source.split("static bool content_import_program_file(", 1)[1].split("\n}", 1)[0]
        self.assertIn("player_host_import_content_uri(", program)
        self.assertIn(".copy = content_import_program_file,", worker)
        self.assertEqual(source.count("content_import_program_file"), 2)
        # So is an exported file (#4212): one private copy, unpacked by the consume step.
        file_copy = source.split("static bool android_file_copy(", 1)[1].split("\n}", 1)[0]
        self.assertIn("player_host_import_content_uri(", file_copy)
        self.assertEqual(source.count("android_file_copy"), 2)
        self.assertIn(".copy = android_file_copy,", source)
        # The cheat database's Use my own file (#5924) has a worker too.
        cheat_import = source.split("static void player_cheat_db_import(", 1)[1].split("\n}", 1)[0]
        cheat_worker = source.split("static int SDLCALL player_cheat_db_thread(", 1)[1].split("\n}", 1)[0]
        self.assertIn("player_host_import_content_uri(", cheat_import)
        self.assertIn("player_cheat_db_import(job);", cheat_worker)
        self.assertEqual(source.count("player_cheat_db_import("), 2)
        # A disc, fonts, program files, an exported file, a texture pack and a cheat file: no other caller.
        self.assertEqual(source.count("player_host_import_content_uri("), 6)

    def test_the_launcher_opens_no_file_from_its_start(self) -> None:
        """SDLActivity.onCreate (SDL3 3.4.22) hands the path of the start intent's data to
        onNativeDropFile, and the player opens a dropped file. The launcher clears that data before
        SDL's onCreate runs; its pickers answer through onActivityResult with an intent of their own.
        An SDL update needs a new look at where SDLActivity reads an intent, so the version is
        pinned here too."""
        java = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                ).read_text(encoding="utf-8")
        create = java.split("protected void onCreate(Bundle savedInstanceState) {", 1)[1].split("\n    }\n", 1)[0]
        clear = "        Intent start = getIntent();\n        if (start != null) start.setData(null);\n"
        self.assertIn(clear, create)
        self.assertLess(create.index(clear), create.index("super.onCreate(savedInstanceState);"))
        self.assertNotIn("setIntent(", java)
        deps = (ANDROID / "app/deps.cmake").read_text(encoding="utf-8")
        self.assertRegex(deps, r"set\(NK_SDL3_COMMIT [0-9a-f]{40}\)\s+# release-3\.4\.22\n")

    def test_saves_use_a_transient_directory_grant(self) -> None:
        java = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                ).read_text(encoding="utf-8")
        for call in ("Intent.ACTION_OPEN_DOCUMENT_TREE", "DocumentsContract.getTreeDocumentId(",
                     "DocumentsContract.buildChildDocumentsUriUsingTree(", "DocumentsContract.EXTRA_LOADING",
                     "long length = file.getLength();", "new SaveTree.OpenFile(file.createInputStream(), length)",
                     "super.onActivityResult("):
            self.assertIn(call, java)
        self.assertNotIn("takePersistableUriPermission", java)
        host = (ROOT / "src/player/player_host.c").read_text(encoding="utf-8")
        self.assertIn('"saveFolder"', host)
        self.assertIn("NK_ZIP_MAX_TOTAL_BYTES", host)

    def test_android_failures_reach_the_log_and_the_player(self) -> None:
        """#4872: the data folder's failure is logged with its exception, the launcher asks Android
        for Vulkan 1.1 before the native library reads its variables, and the player knows every
        check Add a save can name and both exit codes of the title's process."""
        java = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        launcher = (java / "LauncherActivity.java").read_text(encoding="utf-8")
        title = (java / "TitleActivity.java").read_text(encoding="utf-8")
        state = (ROOT / "src/player/player_state.c").read_text(encoding="utf-8")
        self.assertIn('Log.e(TAG, "DATA_FOLDER_NOT_CREATED " + data, e);', host)
        manifest = (ANDROID / "app/src/main/AndroidManifest.xml").read_text(encoding="utf-8")
        version = re.search(r"VULKAN_1_1 = (0x[0-9a-f]+);", host)
        assert version is not None
        self.assertIn(f'android.hardware.vulkan.version" android:version="{version.group(1)}"', manifest)
        # "1" for a device that has it: the other way round tells every good device it can't run games.
        self.assertRegex(_java_method(host, "    static String vulkanAnswer(Context context)"),
                         r"return context\.getPackageManager\(\)\.hasSystemFeature\(\s*"
                         r"PackageManager\.FEATURE_VULKAN_HARDWARE_VERSION, VULKAN_1_1\) \? \"1\" : \"0\";")
        name = "NK_ANDROID_VULKAN_1_1"
        self.assertLess(launcher.index(f'NakagawaHost.setenv("{name}", NakagawaHost.vulkanAnswer(this));'),
                        launcher.index("super.onCreate(savedInstanceState);"))
        self.assertIn(f'getenv("{name}")', (ROOT / "src/player/main.c").read_text(encoding="utf-8"))
        # #5109: both processes pass the mode and TV home screen to the rule run in HandheldProbe.
        self.assertRegex(_java_method(host, "    static void prepare(Context context)"),
                         r'setenv\("NK_ANDROID_DEVICE_FORM", deviceForm\(\s*modes == null \? Configuration\.'
                         r"UI_MODE_TYPE_UNDEFINED : modes\.getCurrentModeType\(\),\s*context\.getPackageManager\(\)"
                         r"\.hasSystemFeature\(PackageManager\.FEATURE_LEANBACK\),\s*deviceLandscape\(context\) != "
                         r"ActivityInfo\.SCREEN_ORIENTATION_UNSPECIFIED,\s*context\.getPackageManager\(\)"
                         r"\.hasSystemFeature\(PackageManager\.FEATURE_TOUCHSCREEN\)\)\);")
        save_tree = launcher[launcher.index("    static final class SaveTree {"):
                             launcher.index("    static final class SaveCopy {")]
        checks = set(re.findall(r'Refused\("([a-z-]+)"', save_tree))
        checks |= set(re.findall(r'SaveTree\.Refused\("([a-z-]+)"', launcher))
        checks |= set(re.findall(r'failed\("unreadable:([a-z-]+)"\)', launcher)) - {"read"}
        body = state[state.index("void player_app_save_copy_failed("):]
        known = set(re.findall(r'\{"([a-z-]+)", NK_UI_STR\(', body[:body.index("\n}")]))
        self.assertEqual(checks, known)
        for constant, code in (("EXIT_REFUSED", "126"), ("EXIT_NOT_STARTED", "127")):
            self.assertIn(f"static final int {constant} = {code};", title)
            self.assertIn(f"host == NK_HOST_ANDROID && exit_code == {code}) {{\n"
                          "        meaning = NK_UI_STR(ERROR_EXIT_", state)

    def test_factory_reset_waits_for_exported_file_worker(self) -> None:
        """The UI reset guard includes the worker writing imports/android-file."""
        main = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        busy = main.split("static bool player_factory_reset_busy(", 1)[1].split("\n}", 1)[0]
        self.assertIn("s_android_file ||", busy)

    def test_save_tree_staging_and_cancellation(self) -> None:
        """Run the launcher's actual copy worker with an offline, opaque-ID document provider."""
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            self.skipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        assert java
        launcher = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                    ).read_text(encoding="utf-8")
        imports = re.findall(r"^import java\..*?;", launcher, re.MULTILINE)
        start = launcher.index("    static final class SaveTree {")
        worker = launcher[start:launcher.index("\n    }", start) + 6]
        entry_start = launcher.index("        private static SaveTree.Entry entry(")
        entry = launcher[entry_start:launcher.index("\n        }", entry_start) + 10]
        pool_start = launcher.index("    private static ExecutorService saveWorkers()")
        pool = launcher[pool_start:launcher.index("\n    }", pool_start) + 6]
        host = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java"
                ).read_text(encoding="utf-8")
        address = re.search(r"    private static final Pattern ADDRESS = .*;\n", host)
        assert address is not None
        stub = ("    static final class NakagawaHost {\n    static final String TAG = \"test\";\n" + address.group(0)
                + _java_method(host, "    static String reason(Throwable failure)") + "\n    }\n")
        imports += ["import java.nio.file.FileSystemException;", "import java.util.regex.Matcher;",
                    "import java.util.regex.Pattern;"]
        probe = "\n".join(imports) + "\nclass SaveProbe {\n" + worker + entry + pool + stub + _SAVE_TREE_PROBE
        with tempfile.TemporaryDirectory(prefix="save-tree-") as directory:
            source = Path(directory) / "SaveProbe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
            subprocess.run([java, "-ea", "-cp", directory, "SaveProbe", directory],
                           check=True, timeout=60)

    def test_save_copy_never_touches_what_it_did_not_make(self) -> None:
        """#4495, #4646: run the launcher's own Copy to a folder worker against documents in memory,
        with a second writer in the new folder, a full, slow or removed provider, and Stop."""
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            self.skipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        assert java
        launcher = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                    ).read_text(encoding="utf-8")
        imports = re.findall(r"^import java\..*?;", launcher, re.MULTILINE)
        workers = ""
        for name in ("SaveTree", "SaveCopy"):
            start = launcher.index(f"    static final class {name} {{")
            workers += launcher[start:launcher.index("\n    }", start) + 6] + "\n"
        self.assertNotIn("deleteDocument", launcher)
        self.assertNotIn('"wt"', launcher.replace('/** Not "wt":', ""))
        host = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java"
                ).read_text(encoding="utf-8")
        address = re.search(r"    private static final Pattern ADDRESS = .*;\n", host)
        assert address is not None
        stub = ("    static final class Log { static void w(String tag, String text) { } }\n"
                "    static final class NakagawaHost {\n    static final String TAG = \"test\";\n"
                + address.group(0)
                + _java_method(host, "    static String reason(Throwable failure)") + "\n    }\n")
        imports += ["import java.nio.file.FileSystemException;", "import java.util.regex.Matcher;",
                    "import java.util.regex.Pattern;"]
        probe = "\n".join(imports) + "\nclass CopyProbe {\n" + workers + stub + _SAVE_COPY_PROBE
        with tempfile.TemporaryDirectory(prefix="save-copy-") as directory:
            source = Path(directory) / "CopyProbe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
            subprocess.run([java, "-ea", "-cp", directory, "CopyProbe", directory],
                           check=True, timeout=60)

    def test_document_import_uses_the_provider_size_and_bounded_shutdown(self) -> None:
        java = (ROOT / "android/app/src/main/java/io/github/jstar269/nakagawa/"
                "LauncherActivity.java").read_text(encoding="utf-8")
        self.assertIn("OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE", java)
        self.assertIn("getContentResolver().query(Uri.parse(uri), columns", java)
        host = (ROOT / "src/player/player_host.c").read_text(encoding="utf-8")
        self.assertIn("player_stage_prepare_document(uri, name, size, font, &options,", host)
        self.assertIn("if (options.expected_bytes < 0) options.expected_bytes = SDL_GetIOSize(io);", host)
        main = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        shutdown = main.split("static void content_import_shutdown(PlayerApp *app) {", 1)[1].split("\n}", 1)[0]
        self.assertLess(shutdown.index("SDL_DetachThread(thread);"), shutdown.index("SDL_WaitThread("))
        self.assertIn("Closing without waiting for the document", shutdown)
        # A declined copy is read whole before it goes: closing waits for that only so long (#5531).
        discard = main.split("static void content_import_discard_shutdown(PlayerApp *app) {", 1)[1]
        self.assertIn("player_wait_done(&s_import_discard->done)", discard.split("\n}", 1)[0])
        self.assertIn("!player_worker_let_go(s_import_discard->thread, &s_import_discard->done)",
                      discard.split("\n}", 1)[0])
        # A copy holds the imports lock a removal needs, so no removal starts during one (#5531).
        start = main.split("static void content_import_start(PlayerApp *app,", 1)[1].split("\n}", 1)[0]
        self.assertIn("app->disc_copy_running = !font;", start)
        poll = main.split("static void content_import_poll(PlayerApp *app) {", 1)[1].split("\n}", 1)[0]
        for ended in (shutdown, poll):
            self.assertIn("s_content_import = NULL;\n    app->disc_copy_running = false;", ended)
        self.assertIn("player_queue_picked_disc((unsigned)(uintptr_t)userdata, filelist, false);", main)
        self.assertIn("memcpy(next, files[i], n);", main)
        # The font picker's whole list is queued, not its first path alone (#4031).
        self.assertIn("        pick = player_font_pick_from_list(filelist);\n", main)
        self.assertNotIn("player_queue_picked_path(&s_font_pick, filelist[0]);", main)
        # A document imported after its check is held to what the check found: the second
        # copy may carry other bytes or another name.
        consume = main.split("static bool content_import_font(", 1)[1].split("\n}", 1)[0]
        self.assertIn(
            "    if (job->font_checked) {\n"
            "        return nk_font_import_checked_file(job->data_root, job->dir, name, job->font_checked,",
            consume,
        )
        document = main.split("static bool content_import_font_document(", 1)[1].split("\n}", 1)[0]
        self.assertIn("    job->font_checked = checked;\n", document)

    def test_the_launcher_keeps_its_own_rotated_log(self) -> None:
        """On Android the player's output reached only the system log, which some devices'
        firmware filters down to warnings: the launcher (no run log named) now also writes
        player-output.txt in its logs folder, rotated, through the one line writer that both
        the system log and the file take every line from."""
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        setup = re.search(r"void nk_platform_setup_standard_streams\(const char \*fallback_log_name\) \{"
                          r"(.*?)\n\}", posix, re.S)
        self.assertIsNotNone(setup)
        assert setup is not None
        self.assertRegex(setup.group(1), r"#if defined\(__ANDROID__\)[^#]*android_open_own_log\(fallback_log_name\);")
        own = posix[posix.index("static void android_open_own_log(const char *name) {"):]
        own = own[:own.index("\n}\n")]
        self.assertIn("nk_platform_get_path(NK_PATH_LOGS, dir, sizeof(dir))", own)
        self.assertLess(own.index("nk_platform_rotate_log_files(path, NK_ANDROID_LOG_KEEP)"),
                        own.index('fopen(path, "we")'))
        self.assertIn("if (has_file) return;", own)   # a title's run log stays the launcher's
        pump = posix[posix.index("static void *android_log_pump(void *arg) {"):]
        pump = pump[:pump.index("\n}\n")]
        # Every line, the overlong and the unterminated last one included, goes to both.
        self.assertEqual(pump.count("android_log_line("), 3)
        self.assertNotIn("__android_log_write", pump)
        self.assertNotIn("fprintf(", pump)
        line = posix[posix.index("static void android_log_line(const char *line) {"):]
        line = line[:line.index("\n}\n")]
        self.assertIn("NK_ANDROID_LOG_MAX_BYTES", line)
        # A failed write (a full disk) is said by name, once until a write succeeds again
        # (AGENTS.md section 6: no hidden failures).
        self.assertIn("if (fflush(s_android_log_file) != 0) wrote = false;", line)
        failed = line[line.index("} else if (!s_android_log_write_failed) {"):]
        self.assertLess(failed.index("s_android_log_write_failed = true;"),
                        failed.index('"NK_LOG_WRITE_FAILED %s (%s)'))
        self.assertLess(line.index("s_android_log_write_failed = false;"),
                        line.index("} else if (!s_android_log_write_failed) {"))
        player = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertLess(player.index('nk_platform_host_startup("nakagawa");'),
                        player.index('nk_platform_setup_standard_streams("player-output.txt");'))

    def test_the_debug_title_activity_needs_a_permission_only_adb_holds(self) -> None:
        """A debug build exports TitleActivity so adb can start a title, and the CI artifact
        testers install is a debug build: the merged debug manifest asks every caller outside
        the app for android.permission.DUMP, which adb's shell holds and an ordinary app is never
        granted (#5129). A signature permission the app declared would keep adb out as well.
        The merge is the one the manifest merger makes: the debug attributes over the main
        ones, exported replaced by tools:replace."""
        android_ns = "{http://schemas.android.com/apk/res/android}"

        def title_activity(path: Path) -> dict[str, str]:
            root = ET.parse(path).getroot()
            for activity in root.iter("activity"):
                if activity.get(f"{android_ns}name") == ".TitleActivity":
                    return {key.removeprefix(android_ns): value for key, value in activity.attrib.items()
                            if key.startswith(android_ns)}
            self.fail(f"{path} declares no TitleActivity")

        main = title_activity(ANDROID / "app" / "src" / "main" / "AndroidManifest.xml")
        debug_path = ANDROID / "app" / "src" / "debug" / "AndroidManifest.xml"
        debug = title_activity(debug_path)
        self.assertEqual(main["exported"], "false")
        self.assertNotIn("permission", main)
        merged = {**main, **debug}
        self.assertEqual(merged["exported"], "true")
        self.assertEqual(merged.get("permission"), "android.permission.DUMP")
        debug_root = ET.parse(debug_path).getroot()
        # The app neither declares a permission an app could ask for nor requests DUMP itself.
        self.assertEqual(list(debug_root.iter("permission")), [])
        for manifest in (debug_path, ANDROID / "app" / "src" / "main" / "AndroidManifest.xml"):
            requested = {element.get(f"{android_ns}name")
                         for element in ET.parse(manifest).getroot().iter("uses-permission")}
            self.assertNotIn("android.permission.DUMP", requested)
        # No intent filter: only an explicit start by component reaches it.
        for manifest in (debug_path, ANDROID / "app" / "src" / "main" / "AndroidManifest.xml"):
            for activity in ET.parse(manifest).getroot().iter("activity"):
                if activity.get(f"{android_ns}name") == ".TitleActivity":
                    self.assertEqual(list(activity.iter("intent-filter")), [])

    def test_title_activity_runs_in_its_own_process(self) -> None:
        text = (ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        block = re.search(r'<activity\s+android:name="\.TitleActivity"(.*?)/>', text, re.S)
        self.assertIsNotNone(block)
        assert block is not None
        self.assertIn('android:process=":title"', block.group(1))
        assert block is not None
        self.assertIn('android:exported="false"', block.group(1))
        # One runtime per process: a second start must not run main() again in it.
        assert block is not None
        self.assertIn('android:launchMode="singleTask"', block.group(1))

    def test_a_title_without_the_stick_lock_loads_no_game_code(self) -> None:
        """#3919: the start of a title on the shared Memory Stick says so and carries the Binder that
        gives the lock. The title takes the lock before it loads its library, or records a status and
        ends. test_a_title_holds_the_shared_stick_until_it_ends covers the native half."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        launcher = (java / "LauncherActivity.java").read_text(encoding="utf-8")
        self.assertRegex(launcher, r"if \(launch != 0\) \{\s+Bundle lock = new Bundle\(\);\s+"
                                   r"lock\.putBinder\(StickLock\.KEY, new StickLock\(launch\)\);\s+"
                                   r"intent\.setAction\(StickLock\.KEY\)\.putExtras\(lock\);")
        title = (java / "TitleActivity.java").read_text(encoding="utf-8")
        check = re.search(r"if \(StickLock\.KEY\.equals\(getIntent\(\)\.getAction\(\)\) && sStickLock == null\s+"
                          r"&& !takeStickLock\(getIntent\(\)\)\) \{[^}]*"
                          r"endProcess\(EXIT_NOT_STARTED, TitleLibrary\.StartFailure\.STICK\);[^\n]*\n"
                          r"\s+return;", title)
        self.assertIsNotNone(check)
        assert check is not None
        self.assertLess(title.index("mExitFile = value;"), check.start())
        self.assertLess(check.end(), title.index("TitleLibrary.resolve("))
        self.assertLess(check.end(), title.index("super.onCreate(savedInstanceState);"))

    # The HTML elements a Javadoc comment may use; any other <word> is read as an unknown tag
    # (Android Studio's inspection and javadoc -Xdoclint both report it).
    JAVADOC_HTML_TAGS = frozenset((
        "a", "b", "big", "blockquote", "br", "caption", "cite", "code", "dd", "div", "dl", "dt",
        "em", "h1", "h2", "h3", "h4", "h5", "h6", "hr", "i", "img", "kbd", "li", "ol", "p", "pre",
        "s", "samp", "small", "span", "strong", "sub", "sup", "table", "tbody", "td", "tfoot", "th",
        "thead", "tr", "tt", "u", "ul", "var",
    ))

    def test_javadoc_writes_angle_bracket_text_as_code(self) -> None:
        """#3843 items 12-14: a placeholder such as <length> in a Javadoc comment is an unknown
        HTML tag, and the rendered text loses it; it belongs in {@code ...}."""
        java = ANDROID / "app" / "src" / "main" / "java"
        sources = sorted(java.rglob("*.java"))
        self.assertTrue(sources, "the app has Java sources")
        found = []
        for source in sources:
            text = source.read_text(encoding="utf-8")
            for comment in re.finditer(r"/\*\*.*?\*/", text, re.DOTALL):
                body = re.sub(r"\{@(?:code|literal)\s[^{}]*\}", "", comment.group(0))
                body = re.sub(r"@param\s+<\w+>", "", body)   # a type parameter's own tag
                for tag in re.finditer(r"</?([A-Za-z][A-Za-z0-9]*)\b[^<>]*>", body):
                    if tag.group(1).lower() not in self.JAVADOC_HTML_TAGS:
                        line = text.count("\n", 0, comment.start()) + body.count("\n", 0, tag.start()) + 1
                        found.append(f"{source.relative_to(ROOT).as_posix()}:{line}: {tag.group(0)}")
        self.assertEqual(found, [], "Javadoc text read as HTML tags; write it as {@code ...}")

    def test_native_and_java_names_agree(self) -> None:
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        launcher = (java / "LauncherActivity.java").read_text(encoding="utf-8")
        title = (java / "TitleActivity.java").read_text(encoding="utf-8")
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        shim = (ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c").read_text(encoding="utf-8")
        self.assertIn('FindClass(env, "io/github/jstar269/nakagawa/LauncherActivity")', posix)
        self.assertIn('"startTitle"', posix)
        self.assertRegex(launcher, r"public static boolean startTitle\(String library, String\[\] args, "
                                   r"String\[\] env, String cwd,\s+String logPath, int launch\)")
        # (String, String[], String[], String, String, int) -> boolean
        self.assertIn('"(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;"\n'
                      '        "Ljava/lang/String;I)Z"', posix)
        self.assertIn("private static native int takeStickLock(int launch);", launcher)
        self.assertIn("static native boolean childExitedWithoutReaping(int pid);", launcher)
        self.assertIn("jint JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_takeStickLock(\n"
                      "    JNIEnv *env, jclass cls, jint launch) {", posix)
        self.assertIn('return "nk_android_title_main";', title)
        self.assertIn("int nk_android_title_main(int argc, char **argv)", shim)
        self.assertIn("private static native void nativeImportEnvironment();", launcher)
        self.assertIn("JNICALL Java_io_github_jstar269_nakagawa_LauncherActivity_nativeImportEnvironment(\n"
                      "    JNIEnv *env, jclass cls) {\n    (void)cls;\n    (void)android_import_environment(env);",
                      posix)

    def test_the_cutout_insets_reach_the_presenter_by_name_and_order(self) -> None:
        """#4038: the title window covers the display cutout, so the presenter keeps the picture
        clear of it from the insets NakagawaHost.Surface records. Nothing but these strings joins
        the two halves: a renamed field or a changed bit order puts the picture back under the
        cutout with no error but a line in the log."""
        java = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
                / "NakagawaHost.java").read_text(encoding="utf-8")
        sdl3vk = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn("static final class Surface extends SDLSurface {", java)
        self.assertIn("static volatile long sCutoutInsets;", java)
        self.assertIn("return field(left) | field(top) << 16 | field(right) << 32 | field(bottom) << 48;",
                      java)
        self.assertIn("cutout.getSafeInsetLeft(),\n                    cutout.getSafeInsetTop(), "
                      "cutout.getSafeInsetRight(), cutout.getSafeInsetBottom())", java)
        reader = sdl3vk[sdl3vk.index("static Sdl3VkInsets sdl3vk_android_cutout(void) {"):]
        reader = reader[:reader.index("\n}\n")]
        self.assertIn('"io.github.jstar269.nakagawa.NakagawaHost$Surface"', reader)
        self.assertIn('GetStaticFieldID(env, found, "sCutoutInsets", "J")', reader)
        self.assertIn("{ (int)(packed & 0xFFFFu), (int)((packed >> 16) & 0xFFFFu),\n"
                      "                              (int)((packed >> 32) & 0xFFFFu), "
                      "(int)((packed >> 48) & 0xFFFFu) }", reader)
        # Sdl3VkInsets lists left, top, right, bottom, the order the reader fills it in.
        header = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.h").read_text(encoding="utf-8")
        self.assertIn("typedef struct {\n    int left, top, right, bottom;\n} Sdl3VkInsets;", header)
        # The pictures it reaches: the reader runs on every input poll, and the window present
        # and the pause menu's frame place the picture with the insets. The capture selftest
        # checks the first two on the production present; gui.c is not in that binary.
        poll = sdl3vk[sdl3vk.index("static void poll_input_on_this_stack(void *arg) {"):]
        poll = poll[:poll.index("\n}\n")]
        self.assertIn("sdl3vk_refresh_cutout();", poll)
        present = sdl3vk[sdl3vk.index("static int present_common(VkImage src, int srcw, int srch, "
                                      "const uint32_t *upload,\n"
                                      "                          const OskHitMap *cpu_keyboard) {"):]
        present = present[:present.index("\n}\n")]
        self.assertIn("Sdl3VkPresentPlan plan = sdl3vk_window_plan(showw, showh, dw, dh);", present)
        self.assertNotIn("sdl3vk_present_plan(", present)
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        # The pause base places the picture for the swapchain's w x h, also when it is composed
        # on the smaller canvas the presenter scales up (#4621).
        pause = gui[gui.index("static int gui_pause_compose_base(int cw, int ch, SDL_PixelFormat format, "
                              "int w, int h) {"):]
        pause = pause[:pause.index("\n}\n")]
        self.assertIn("sdl3vk_window_plan(PSP_W, PSP_H, w, h)", pause)
        self.assertIn("return window_picture(s_scaling, srcw, srch, dw, dh);", sdl3vk)
        plan = sdl3vk.split("static Sdl3VkPresentPlan window_picture(", 1)[1].split("\n}", 1)[0]
        self.assertIn("sdl3vk_present_inset(dw, dh)", plan)
        self.assertIn("sdl3vk_present_plan_inset(mode, srcw, srch, dw, dh, in,", plan)
        # A turned phone keeps its size, so the pause loop asks after each poll whether the cutout
        # moved (#5939). gui-present-selftest checks the answer and the picture, not this call.
        frame = gui[gui.index("SrPauseFrame gui_pause_frame(void) {"):]
        frame = frame[:frame.index("\n}\n")]
        self.assertRegex(frame, r"(?s)sdl3vk_poll\(\).*gui_pause_cutout_moved\(\)\) \{\s*s_pause_dirty = 1;"
                                r"\s*s_pause_base_dirty = 1;\s*s_pause_next_ns = 0;\s*\}.*now < s_pause_next_ns")

    def test_reduce_motion_follows_remove_animations(self) -> None:
        """#4027: on Android, Reduce motion "Automatic" follows the system's Remove animations.
        The setting puts the animator duration scale at 0, which ValueAnimator.areAnimatorsEnabled
        (API 26) reports for this process as it changes. Failing-before: the Android build used
        the POSIX answer, always false, so the waves played whatever the system asked."""
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        onload = posix[posix.index("JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {"):]
        onload = onload[:onload.index("\n}\n")]
        self.assertIn('FindClass(env, "android/animation/ValueAnimator")', onload)
        self.assertIn('GetStaticMethodID(env, animator, "areAnimatorsEnabled", "()Z")', onload)
        # Cached before the launcher's own lookups, which return early in a title's library.
        self.assertLess(onload.index("areAnimatorsEnabled"),
                        onload.index('FindClass(env, "io/github/jstar269/nakagawa/LauncherActivity")'))
        android = posix[posix.index("#if defined(__ANDROID__)\n/* \"Remove animations\""):]
        android, other = android.split("\n#else\n", 1)
        other = other[:other.index("\n#endif\n")]
        self.assertIn("bool nk_platform_prefers_reduced_motion(void) {", android)
        self.assertIn("CallStaticBooleanMethod(env, s_android_animator_class,\n"
                      "                                                       "
                      "s_android_animators_enabled);", android)
        self.assertIn("(*env)->ExceptionClear(env);\n        return false;", android)
        self.assertIn("return !enabled;", android)
        self.assertIn("bool nk_platform_prefers_reduced_motion(void) {\n    return false;\n}", other)
        min_sdk = re.search(r"minSdk = (\d+)", gradle)
        self.assertIsNotNone(min_sdk, "minSdk")
        assert min_sdk is not None
        self.assertGreaterEqual(int(min_sdk.group(1)), 26, "ValueAnimator.areAnimatorsEnabled")
        # Both overlays take the launcher's on/off choice before asking Java on Automatic.
        gui = (ROOT / "src/rt/gui.c").read_text(encoding="utf-8")
        overlay = (ROOT / "src/rt/overlay/overlay_host.c").read_text(encoding="utf-8")
        self.assertEqual(gui.count("= nk_overlay_reduced_motion();"), 2)
        self.assertIn("prefs.reduce_motion = nk_overlay_reduced_motion();", overlay)
        self.assertNotIn("nk_platform_prefers_reduced_motion()", gui)
        self.assertEqual(overlay.count("nk_platform_prefers_reduced_motion()"), 1)
        self.assertRegex(overlay, r'if \(nk_overlay_system_choice\(motion, false\)\) return true;\s*'
                         r'if \(!nk_overlay_system_choice\(motion, true\)\) return false;\s*'
                         r'bool reduce;\s*#ifdef SR_SDL3VK\s*'
                         r'sr_coro_call_on_thread_stack\(read_system_motion, &reduce\);')
        # The launcher decides that from the host it runs on; test_player_state tests each host.
        player = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        self.assertIn("void player_app_read_system_preferences(PlayerApp *app) {\n"
                      "    player_app_read_system_preferences_for_host(app, nk_platform_host_kind());\n}",
                      player)

    def test_the_player_starts_after_the_toolchain_variables_reach_native_code(self) -> None:
        """Under an ARM translation layer the player library has its own libc, which took the
        environment when it loaded; variables a toolchain unpack sets later reach it only through
        nativeImportEnvironment, which must run after they are set and before the player's main()."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        launcher = (java / "LauncherActivity.java").read_text(encoding="utf-8")
        main = launcher[launcher.index("    protected void main() {"):]
        main = main[:main.index("\n    }\n") + 6]
        ready = re.search(r"install\.awaitReady\(\(\) -> NakagawaHost\.setToolchainEnvironment\(this\),\s+"
                          r"LauncherActivity::nativeImportEnvironment\)", main)
        self.assertIsNotNone(ready, main)
        assert ready is not None
        self.assertLess(ready.end(), main.index("super.main();"))
        self.assertEqual(main.count("super.main();"), 1)

    def test_title_process_ends_without_the_framework_handlers(self) -> None:
        """exit() in the app process would run the framework's static destructors while its render
        threads still run (FORTIFY abort). The runtime's atexit() and exit() go through the shim,
        which runs only the runtime's handlers, drains the log copy and ends with _exit()."""
        cmake = (ANDROID / "app" / "CMakeLists.txt").read_text(encoding="utf-8")
        shim = (ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c").read_text(encoding="utf-8")
        for symbol in ("exit", "_exit", "_Exit", "atexit"):
            self.assertIn(f"-Wl,--wrap={symbol}", cmake)
        self.assertIn("int __wrap_atexit(void (*handler)(void))", shim)
        self.assertNotIn("__real_exit(", shim)
        self.assertIn("__wrap_exit(main(argc, argv));", shim)
        header = (ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8")
        self.assertIn("void nk_platform_host_shutdown(void);", header)
        for source in ("nk_platform_posix.c", "nk_platform_win32.c"):
            text = (ROOT / "src" / "core" / source).read_text(encoding="utf-8")
            self.assertIn("void nk_platform_host_shutdown(void)", text)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_the_title_shim_ends_the_process_as_exit_would(self) -> None:
        """The shim built for Linux with the Android link's --wrap flags, around a stub runtime:
        only the runtime's handlers run (one registered with the C library itself does not), last
        registered first and once, a handler's own exit() goes on with the rest,
        a second thread's exit() waits for the first, and the exit file is written after the log
        is drained, with the status the process ends with. The handlers run inside one
        thread-stack call ("[" to "]"): a guest coroutine's exit() closes the window and the
        audio device, which reach Java, and the JVM refuses a call from a coroutine's stack. A
        handler's own exit() is already on the thread stack and opens no second call."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            cases = {
                "order": (3, "[b a ] shutdown(no-exit-file) "),
                "nested": (5, "[b nested a shutdown(no-exit-file) "),
                "_exit": (4, "shutdown(no-exit-file) "),
                "race": (2, "[slow racer slow-done a ] shutdown(no-exit-file) "),
                "foreign": (6, "[a ] shutdown(no-exit-file) "),
            }
            for mode, (status, trace) in cases.items():
                with self.subTest(mode=mode):
                    env = dict(os.environ, NK_ANDROID_EXIT_FILE=str(work / f"exit-{mode}"),
                               NK_TEST_TRACE=str(work / f"trace-{mode}"))
                    env.pop("NK_ANDROID_PID_FILE", None)
                    ran = subprocess.run([str(program), mode], env=env, check=False, timeout=60)
                    self.assertEqual(ran.returncode, status)
                    self.assertEqual((work / f"exit-{mode}").read_text(encoding="utf-8"), f"{status}\n")
                    self.assertEqual((work / f"trace-{mode}").read_text(encoding="utf-8"), trace)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_the_title_shim_never_writes_a_status_through_a_link(self) -> None:
        """A link left at a status file's temporary name is removed, not written through: the
        file it points to keeps its bytes, and the pid and exit files get their numbers (#5129)."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            victim = work / "victim.txt"
            victim.write_text("keep\n", encoding="ascii")
            pid_file, exit_file = work / "title-launch-1-1.pid", work / "title-launch-1-1.exit"
            for status_file in (pid_file, exit_file):
                Path(f"{status_file}.tmp").symlink_to(victim)
            env = dict(os.environ, NK_ANDROID_EXIT_FILE=str(exit_file), NK_ANDROID_PID_FILE=str(pid_file),
                       NK_TEST_TRACE=str(work / "trace"))
            process = subprocess.Popen([str(program), "order"], env=env)
            self.assertEqual(process.wait(timeout=60), 3)
            self.assertEqual(victim.read_text(encoding="ascii"), "keep\n")
            self.assertEqual(pid_file.read_text(encoding="ascii"), f"{process.pid}\n")
            self.assertEqual(exit_file.read_text(encoding="ascii"), "3\n")
            self.assertFalse(pid_file.is_symlink() or exit_file.is_symlink())

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_reused_process_number_is_not_the_title(self) -> None:
        """#5574: a title that ended without its exit file, whose process number Android then gave
        to another process, read as still running, and Stop did nothing or ended that process.
        The launcher's own functions, cut from nk_platform_posix.c, run here against real
        processes. Linux fs/proc/base.c, proc_pid_permission: hidepid=2 can give ENOENT
        for a live title even though kill(pid, 0) succeeds (#6317)."""
        app = "io.example.app"
        manifest = ET.parse(ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").getroot()
        processes = {node.get(ANDROID_NS + "name"): node.get(ANDROID_NS + "process")
                     for node in manifest.iter("activity")}
        self.assertEqual(processes, {".LauncherActivity": None, ".TitleActivity": ":title",
                                     ".TitleActivity$Landscape": ":title",
                                     ".TitleActivity$ReverseLandscape": ":title"})
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        android = posix[posix.index("static bool android_read_int("):]
        android = android[:android.index("\nvoid nk_platform_close_process(")]
        android = "static void android_stick_withdraw(unsigned launch) { (void)launch; }\n" + android
        with tempfile.TemporaryDirectory(prefix="nk-title-process-") as tmp:
            work = Path(tmp)
            (work / "launcher.c").write_text(_TITLE_PROCESS_HARNESS + android + _TITLE_PROCESS_MAIN,
                                             encoding="utf-8")
            program = work / "launcher"
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "core"),
                            str(work / "launcher.c"), "-o", str(program)], check=True)

            def launcher(action: str, staged: str = "") -> str:
                ran = subprocess.run([app, action, str(work), staged], executable=program, check=True,
                                     timeout=60, stdout=subprocess.PIPE, text=True)
                return ran.stdout.strip()

            ended, running = "running=0 exit=-1", "running=1 exit=0"
            cases = {
                # name of the process that has the number, staged failure, what is said, who is stopped
                "the title": (f"{app}:title", "", running, True),
                "a hidden title": (f"{app}:title", "hidden", running, True),
                "a reused number and name": (f"{app}:title", "reused", ended, False),
                "the launcher's tool": (f"{app}:tool", "", ended, False),
                "a process named as the app": (app, "", ended, False),
                "a longer name": (f"{app}:title2", "", ended, False),
                "a title of another app": ("io.example.other:title", "", ended, False),
                "another app's process": (f"{app}:title", "foreign", ended, False),
                "identity check failed": (f"{app}:title", "unreadable", running, False),
            }
            lock = work / "title.lock"
            for case, (name, staged, said, stopped) in cases.items():
                with self.subTest(case=case):
                    lock.touch()
                    held = str(lock) if stopped else ""
                    process = subprocess.Popen([name, "sleep", held], executable=program, stdout=subprocess.PIPE)
                    assert process.stdout
                    try:
                        self.assertEqual(process.stdout.readline(), b"ready\n")
                        os.kill(process.pid, 0)
                        (work / "title.pid").write_text(f"{process.pid}\n", encoding="ascii")
                        if staged == "unreadable":
                            lock.unlink()
                        if staged == "reused":
                            import fcntl
                            with lock.open("wb") as other:
                                fcntl.lockf(other, fcntl.LOCK_EX)
                                self.assertEqual(launcher("query", "hidden"), ended)
                                self.assertEqual(launcher("stop", "hidden"), ended)
                                self.assertIsNone(process.poll())
                        self.assertEqual(launcher("query", staged), said)
                        after = launcher("stop", staged)
                        if stopped:
                            self.assertEqual(after, ended)
                            self.assertEqual(process.wait(timeout=60), -signal.SIGKILL)
                        else:
                            self.assertEqual(after.splitlines()[-1], said)
                            self.assertEqual("TITLE_STOP_REFUSED" in after, staged == "unreadable", after)
                            self.assertIsNone(process.poll(), "Stop ended a process that is not the title")
                        # A killed title is told to stay away too, should Android start it again;
                        # a process that is not the title leaves no such file behind.
                        self.assertEqual((work / "title.stop").is_file(), stopped)
                    finally:
                        process.kill()
                        process.wait(timeout=60)
                        process.stdout.close()
                        (work / "title.stop").unlink(missing_ok=True)
            # The number is free again, a status was recorded, and the title has not started yet.
            self.assertEqual(launcher("query"), ended)
            self.assertEqual(launcher("query", "late-exit"), "running=0 exit=0")
            (work / "title.exit").write_text("5\n", encoding="ascii")
            self.assertEqual(launcher("query"), "running=0 exit=5")
            for reason in ("LIBRARY", "ENTRY", "PROCESS", "STOPPED", "STICK"):
                (work / "title.exit").write_text(f"127 {reason}\n", encoding="ascii")
                self.assertEqual(launcher("query"), f"running=0 exit=127 {reason}")
            for bad in ("LIBRARY", "LIBRARY\0x\n", "LIBRARY" * 3 + "\n"):
                (work / "title.exit").write_bytes(b"127 " + bad.encode("ascii"))
                self.assertEqual(launcher("query"), "running=0 exit=127")
            (work / "title.exit").unlink()
            (work / "title.pid").unlink()
            self.assertEqual(launcher("query"), running)
            # #5952: a title that has not started yet is told not to start, and then counts as ended.
            self.assertEqual(launcher("stop"), ended)
            self.assertTrue((work / "title.stop").is_file(), "the title was not told to stay away")

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_title_holds_the_shared_stick_until_it_ends(self) -> None:
        """#3919: the shared stick's lock with the Android backend's own start, take and stop calls.
        The title of that launch gets the lock once, and it outlives the launcher's; a title that
        ends, is stopped or cannot start without it leaves the stick free."""
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")

        def cut(start: str, end: str) -> str:
            begin = posix.index(start)
            return posix[begin:posix.index(end, begin)]

        code = (cut("static long long posix_elapsed_ms(", "NkInstanceResult nk_platform_single_instance_acquire(")
                + cut("static JNIEnv *android_thread_env(", "\n}\n") + "\n}\n"
                + cut("void nk_platform_file_lock_drop(", "\n}\n") + "\n}\n"
                + cut("/* A duplicate of the launcher's locked", "static bool android_launch_file(")
                + cut("/* LauncherActivity.StickLock: the title of", "\nvoid nk_platform_close_process("))
        with tempfile.TemporaryDirectory(prefix="nk-title-stick-") as tmp:
            work = Path(tmp)
            (work / "stick.c").write_text(_TITLE_PROCESS_HARNESS + _TITLE_STICK_JNI + code + _TITLE_STICK_MAIN,
                                          encoding="utf-8")
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "core"),
                            str(work / "stick.c"), "-o", str(work / "stick")], check=True)
            ran = subprocess.run([str(work / "stick"), str(work)], check=True, timeout=60,
                                 stdout=subprocess.PIPE, text=True)
        self.assertEqual(ran.stdout.splitlines(), [
            "taken: started=1 another launch=0 title=1 again=0 launcher ended: held title ended: free",
            "stopped before it started: started=1 launcher let go: free late title=0",
            "ended without it: started=1 launcher let go: free late title=0",
            "refused by Java: started=0 launcher let go: free late title=0",
            "no shared stick: started=1 launch=0",
        ])

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_stop_ends_a_title_whose_process_starts_late(self) -> None:
        """#5952: nk_launch_stop with the Android backend's own process calls, built here around
        a stand-in title process that records its pid some time after the stop began. The title
        never plays on: it is killed, or finds the ".stop" file and ends itself, and the session
        does not stay in "still ending". Failing before: with a pid after 400 ms the session kept
        running beside a live title, and after 1500 ms it ended while the title played."""
        def part(name: str, start: str, end: str) -> str:
            text = (ROOT / "src" / "core" / name).read_text(encoding="utf-8")
            text = text[text.index(start):]
            return text[:text.index(end)]

        backend = part("nk_platform_posix.c", "static bool android_launch_file(",
                       "static bool android_array_put(")
        backend += part("nk_platform_posix.c", "static bool android_read_int(",
                        "/* stdout and stderr of an app process go nowhere")
        launch = part("nk_launch.c", "/* The child is gone: only now",
                      "static bool launch_run_log_disc_id_ok(")
        with tempfile.TemporaryDirectory(prefix="nk-title-stop-") as tmp:
            work = Path(tmp)
            harness = _TITLE_STOP_HARNESS.replace("// BACKEND", backend).replace("// LAUNCH", launch)
            (work / "stop.c").write_text(harness, encoding="utf-8")
            subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-I", str(ROOT / "src" / "core"),
                            str(work / "stop.c"), "-o", str(work / "stop")], check=True)
            for delay in ("-300", "0", "400", "1500", "never", "blocked", "race"):
                with self.subTest(pid_after_ms=delay):
                    cache = work / f"cache{delay}"
                    cache.mkdir()
                    ran = subprocess.run([str(work / "stop"), str(cache), delay], check=False,
                                         capture_output=True, text=True, timeout=60)
                    self.assertEqual((ran.returncode, ran.stdout), (0, "running=0 title=gone\n"), ran.stderr)
            # Two states in which nobody sent the kill. "restarted": the title ran and was killed,
            # and Android starts its activity again with the same launch; that process must end
            # itself before it loads the game. Failing before: no ".stop" file was left for a
            # title that ran, so the second process played, with no session to follow it.
            # "recorded": the title recorded its end and stayed; the stop ends it all the same.
            # Failing before: the recorded end closed the session, and the process ran on.
            for state in ("restarted", "recorded"):
                with self.subTest(state=state):
                    cache = work / f"cache-{state}"
                    cache.mkdir()
                    ran = subprocess.run([str(work / "stop"), str(cache), state], check=False,
                                         capture_output=True, text=True, timeout=60)
                    self.assertEqual((ran.returncode, ran.stdout), (0, "running=0 title=gone\n"), ran.stderr)

    @staticmethod
    def _build_title_shim(work: Path) -> Path:
        """nk_android_title.c built for Linux with the Android link's --wrap flags, around the
        stub runtime and platform in _TITLE_SHIM_HARNESS; returns the program."""
        shim = ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c"
        (work / "harness.c").write_text(_TITLE_SHIM_HARNESS, encoding="utf-8")
        program = work / "title"
        wraps = [f"-Wl,--wrap={symbol}" for symbol in ("exit", "_exit", "_Exit", "atexit")]
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-I", str(ROOT / "src" / "core"),
                        "-Dmain=nk_shim_runtime_main", "-c", str(shim), "-o", str(work / "shim.o")],
                       check=True)
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-c",
                        str(work / "harness.c"), "-o", str(work / "harness.o")], check=True)
        subprocess.run(["cc", str(work / "harness.o"), str(work / "shim.o"), "-pthread", *wraps,
                        "-o", str(program)], check=True)
        return program

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_the_title_takes_the_launchers_variables_through_the_import(self) -> None:
        """A title library SDL dlopen()s by path (a demo package in the files folder) gets no
        JNI_OnLoad, and under ARM translation its C library does not see what TitleActivity set
        with Os.setenv: the pid, exit and boot-event files and the app folder reach it only
        through nk_platform_android_import_environment, with SDL's JNI environment. The title's
        process start applies them before it writes the pid file or starts the host, so the
        launcher finds the pid and the exit status (#360, emulator run NK-360-EMU-A01)."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            pid_file, exit_file, app = work / "title.pid", work / "title.exit", work / "app"
            env = {name: value for name, value in os.environ.items()
                   if name not in ("NK_ANDROID_PID_FILE", "NK_ANDROID_EXIT_FILE", "NK_ANDROID_APP_DIR")}
            env["NK_TEST_TRACE"] = str(work / "trace")
            env["NK_TEST_IMPORTED_ENV"] = (f"NK_ANDROID_PID_FILE={pid_file}\nNK_ANDROID_EXIT_FILE={exit_file}\n"
                                           f"NK_ANDROID_APP_DIR={app}\n")
            process = subprocess.Popen([str(program), "import"], env=env)
            self.assertEqual(process.wait(timeout=60), 7)
            self.assertEqual((work / "trace").read_text(encoding="utf-8"),
                             f"import startup-app={app} [] shutdown(no-exit-file) ")
            self.assertEqual(pid_file.read_text(encoding="utf-8"), f"{process.pid}\n")
            self.assertEqual(exit_file.read_text(encoding="utf-8"), "7\n")

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_failed_import_is_named_and_the_game_goes_on(self) -> None:
        """#5130: the title ignored the import's result. On a device whose C library Os.setenv
        reaches, everything is set all the same, so the game goes on, and the log names it."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            env = {**os.environ, "NK_TEST_TRACE": str(work / "trace"), "NK_TEST_IMPORTED_ENV": "A=B",
                   "NK_TEST_IMPORT_FAILS": "1", "NK_ANDROID_EXIT_FILE": str(work / "title.exit")}
            env.pop("NK_ANDROID_PID_FILE", None)
            env.pop("NK_ANDROID_APP_DIR", None)
            ran = subprocess.run([str(program), "import"], env=env, timeout=60, stderr=subprocess.PIPE, text=True)
            self.assertEqual(ran.returncode, 7)
            self.assertIn("import(failed) startup-app=(unset)", (work / "trace").read_text(encoding="utf-8"))
            self.assertIn("TITLE_ENV_INCOMPLETE", ran.stderr)
            self.assertIn("(pid file missing, exit file known)", ran.stderr)
            env.pop("NK_TEST_IMPORT_FAILS")
            ran = subprocess.run([str(program), "import"], env=env, timeout=60, stderr=subprocess.PIPE, text=True)
            self.assertNotIn("TITLE_ENV_INCOMPLETE", ran.stderr)

    def test_no_outside_text_reaches_java_unchecked(self) -> None:
        """#5130: JNI's NewStringUTF and GetStringUTFChars speak Modified UTF-8, and a debug build
        stops on text that is not. Every value goes through nk_platform_android_new_string; what is
        left is a fixed ASCII class name, and an answer that is ASCII by its contract."""
        left = []
        # Every native file that calls Java: a new one that includes jni.h belongs here too.
        for name in ("src/core/nk_platform_posix.c", "src/player/player_host.c", "src/rt/gpu_sdl3vk/sdl3vk.c",
                     "android/app/src/main/cpp/nk_android_title.c"):
            text = re.sub(r"/\*.*?\*/", "", (ROOT / name).read_text(encoding="utf-8"), flags=re.S)
            for call in re.findall(r"->((?:NewStringUTF|GetStringUTFChars)\([^;]*);", text):
                left.append((name, call))
        self.assertEqual(sorted(left), [
            ("src/player/player_host.c", "GetStringUTFChars(env, answer, NULL)"),
            ("src/rt/gpu_sdl3vk/sdl3vk.c",
             'NewStringUTF(env, "io.github.jstar269.nakagawa.NakagawaHost$Surface")')])
        host = (ROOT / "src" / "player" / "player_host.c").read_text(encoding="utf-8")
        self.assertIn('nk_platform_android_new_string(env, uri, "the document address", true)', host)

    @staticmethod
    def _build_java_text(work: Path) -> Path:
        """The functions that give Java text, cut from their sources and built against _JAVA_TEXT_HARNESS."""
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        host = (ROOT / "src" / "player" / "player_host.c").read_text(encoding="utf-8")

        def cut(source: str, start: str, end: str) -> str:
            begin = source.index(start)
            return source[begin:source.index(end, begin)]

        code = (cut(posix, "void *nk_platform_android_new_string(", "/* The player's libmain.so is loaded")
                + cut(posix, "static bool android_import_environment(", "bool nk_platform_android_import_environment(")
                + cut(posix, "/* One element of android_string_array", "bool nk_platform_spawn_process(")
                + cut(host, "#if defined(__ANDROID__)\nstatic char *player_host_metadata_text(",
                      "#if defined(__ANDROID__)\n/* The launcher activity's method"))
        (work / "text.c").write_text(_JAVA_TEXT_HARNESS + code + _JAVA_TEXT_MAIN, encoding="utf-8")
        program = work / "text"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "core"),
                        "-I", str(ROOT / "src" / "player"), str(work / "text.c"),
                        str(ROOT / "src" / "core" / "nk_shared_helpers.c"), "-o", str(program)], check=True)
        return program

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_refused_document_address_ends_the_import(self) -> None:
        """#5130: SDL_IOFromFile gives Java the same address, so a refused one ends the import before
        it. The message says which of the two went wrong, and no earlier document's name is left."""
        with tempfile.TemporaryDirectory(prefix="nk-java-text-") as tmp:
            program = self._build_java_text(Path(tmp))

            def run(fail_at: int, uri: str | bytes, what: str = "document") -> list[str]:
                ran = subprocess.run([str(program), what, str(fail_at), uri], stdout=subprocess.PIPE,
                                     timeout=60, check=True)
                return ran.stdout.decode("utf-8", "replace").splitlines()

            self.assertEqual(run(0, "content://a/\U0001F3AE"), [
                "document(a.iso, 42)", "open(content://a/\U0001F3AE, rb)", "name=a.iso",
                "Nakagawa could not open the picked file (SDL opens nothing here).", "imported=0"])
            self.assertEqual(run(0, b"content://a/\xff"), [
                "NK_JAVA_TEXT_REFUSED the document address: not valid UTF-8", "name=",
                "Nakagawa could not open the picked file (its address is not valid text).", "imported=0"])
            # The second call that can fail makes the string; the first is the local frame.
            self.assertEqual(run(2, "content://a/b"), [
                "NK_JAVA_TEXT_REFUSED the document address: no memory for the Java string", "name=",
                "Nakagawa could not open the picked file (not enough memory).", "imported=0"])
            # #4972: do not pass a revoked grant on to SDL's openFileDescriptor.
            self.assertEqual(run(-1, "content://a/b"), [
                "name=", "Nakagawa could not open the picked file.", "imported=0"])
            # A picked game file's name is asked for first, with the same address (#4871).
            self.assertEqual(run(0, "content://a/b", "name"), ["document(a.iso, 42)", "named=1"])
            self.assertEqual(run(0, b"content://a/\xff", "name"), [
                "NK_JAVA_TEXT_REFUSED the document address: not valid UTF-8", "named=0"])

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_launch_reaches_java_whole_or_not_at_all(self) -> None:
        """#5130: the launcher's own functions, cut from nk_platform_posix.c, against a stand-in JNI
        that stops on a call made while an exception is pending. A character past U+FFFF arrives in a
        launch argument; text that is not UTF-8 starts nothing and is named without its content; and
        so does every single failure Java can report."""
        with tempfile.TemporaryDirectory(prefix="nk-java-text-") as tmp:
            program = self._build_java_text(Path(tmp))

            def run(*args: str | bytes) -> list[str]:
                ran = subprocess.run([str(program), *args], stdout=subprocess.PIPE, timeout=60, check=True)
                return ran.stdout.decode("utf-8").splitlines()

            game = "/games/\U0001F3AE/\u3042"
            whole = [f"library={game}/lib.so", f"arg={game}/image.bin", "arg=--gui", "env=A=1",
                     f"env=B={game}", "env=P=pid", "env=E=exit", f"cwd={game}", f"log={game}/log", "launch=7", "started=1"]
            values = [f"{game}/lib.so", f"{game}/image.bin", "--gui", "A=1", f"B={game}", game, f"{game}/log"]
            self.assertEqual(run("start", "0", *values), whole)
            self.assertEqual(run("start", "0", *values[:5], "", ""), [*whole[:7], "cwd=(null)", "log=(null)",
                                                                      *whole[-2:]])
            names = ["the library path", "argument 1", "argument 2", "environment entry 0 (A)",
                     "environment entry 1 (B)", "the package folder", "the log path"]
            for index, name in enumerate(names):
                for bad in (b"\xff", b"\xed\xa0\xbc\xed\xbe\xae", b"\xf0\x9f\x8e"):
                    given: list[str | bytes] = list(values)
                    given[index] = (b"" if index not in (3, 4) else b"A=" if index == 3 else b"B=") + b"secret" + bad
                    with self.subTest(value=name, bad=bad):
                        self.assertEqual(run("start", "0", *given),
                                         [f"NK_JAVA_TEXT_REFUSED {name}: not valid UTF-8", "started=0"])
            # The local frame, the class and array of each list (4) and the nine strings.
            for call in range(1, 15):
                with self.subTest(failed_call=call):
                    said = run("start", str(call), *values)
                    self.assertEqual(said[-1], "started=0")
                    self.assertNotIn("library=", "".join(said))
            self.assertEqual(run("start", "15", *values), whole)

            # The other way: the activity's variables, as Java's UTF-16.
            self.assertEqual(run("import", f"A={game}", "EMPTY=", "X" * 300 + "=1"),
                             [f"A={game}", "EMPTY=", "X" * 300 + "=1", "applied=1"])
            self.assertEqual(run("import", "secret", "=secret", "A=1", "LONE=secret\\u", "\\u=secret", "(null)"),
                             ["NK_ENV_IMPORT_FAILED entry=0: no name before '='",
                              "NK_ENV_IMPORT_FAILED entry=1: no name before '='",
                              "NK_ENV_IMPORT_FAILED entry=3 name=LONE: its value is not valid text",
                              "NK_ENV_IMPORT_FAILED entry=4: its name is not valid text",
                              "NK_ENV_IMPORT_FAILED entry=5: no name before '='",
                              "A=1", "applied=0"])

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_direct_launch_gets_the_gpu_ge_unless_it_names_one(self) -> None:
        """In-app Play sets SR_GPU_GE to NK_PLAY_GPU_GE, 1 (nk_launch_start); a title started
        straight through TitleActivity had none, so the runtime took its software default. The
        title's process start now supplies 1 when the launch named no GE, and keeps a value it
        named, whether the process had it or the import brought it: 0 and the empty value, which
        the runtime reads as the software GE (src/rt/gui.c), included."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            # The thread-stack stub adds a pair of markers around the empty exit-handler list.
            handler_trace = "[] " if "void sr_coro_call_on_thread_stack(" in _TITLE_SHIM_HARNESS else ""
            cases = {
                "unset": ({}, None, "ge=1 "),
                "process-zero": ({"SR_GPU_GE": "0"}, None, "ge=0 "),
                "imported-zero": ({}, "SR_GPU_GE=0\n", "ge=0 "),
                "imported-one": ({}, "SR_GPU_GE=1\n", "ge=1 "),
                "process-empty": ({"SR_GPU_GE": ""}, None, "ge= "),
                "imported-empty": ({}, "SR_GPU_GE=\n", "ge= "),
            }
            for name, (extra, imported, trace) in cases.items():
                with self.subTest(case=name):
                    env = {key: value for key, value in os.environ.items()
                           if key not in ("SR_GPU_GE", "NK_TEST_IMPORTED_ENV", "NK_ANDROID_PID_FILE",
                                          "NK_ANDROID_EXIT_FILE")}
                    env.update(extra)
                    env["NK_TEST_TRACE"] = str(work / f"trace-{name}")
                    if imported is not None:
                        env["NK_TEST_IMPORTED_ENV"] = imported
                    ran = subprocess.run([str(program), "gpu-ge"], env=env, check=False, timeout=60)
                    self.assertEqual(ran.returncode, 8)
                    traced = (work / f"trace-{name}").read_text(encoding="utf-8")
                    import_trace = "import " if imported is not None else ""
                    self.assertEqual(traced, f"{import_trace}{trace}{handler_trace}shutdown(no-exit-file) ")

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_direct_launch_never_asks_the_system_for_reduced_motion(self) -> None:
        """#5951: the game may not ask Java from a guest's stack, so the launcher sends its answer
        in SR_REDUCE_MOTION, which reaches the runtime as sent. A title started without one gets
        off, not the unset value that asks the system."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            for name, imported, motion in (("unset", None, "off"), ("on", "on", "on"), ("off", "off", "off")):
                with self.subTest(case=name):
                    env = {key: value for key, value in os.environ.items()
                           if key not in ("SR_REDUCE_MOTION", "NK_TEST_IMPORTED_ENV",
                                          "NK_ANDROID_PID_FILE", "NK_ANDROID_EXIT_FILE")}
                    env["NK_TEST_TRACE"] = str(work / f"trace-{name}")
                    if imported is not None:
                        env["NK_TEST_IMPORTED_ENV"] = f"SR_REDUCE_MOTION={imported}\n"
                    ran = subprocess.run([str(program), "reduce-motion"], env=env, check=False, timeout=60)
                    self.assertEqual(ran.returncode, 12)
                    traced = (work / f"trace-{name}").read_text(encoding="utf-8")
                    self.assertIn(f"motion={motion} ", traced)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_direct_launch_gets_the_bundled_project_fonts(self) -> None:
        """#4012: a title started straight through TitleActivity had no SR_FONTDIR, and its
        runtime looked for the project fonts beside its library, where there are none, so text
        drawn in a PSP system font was blank. The title's process start now names the folder the
        APK unpacks them to, <app files>/font, as in-app Play does; a value the launch or the
        process named is kept, and a folder that is not there is never named."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            handler_trace = "[] " if "void sr_coro_call_on_thread_stack(" in _TITLE_SHIM_HARNESS else ""
            with_fonts, without_fonts = work / "files", work / "empty-files"
            (with_fonts / "font").mkdir(parents=True)
            without_fonts.mkdir()
            cases = {
                "unpacked": ({}, f"NK_ANDROID_APP_DIR={with_fonts}\n", f"fontdir={with_fonts}/font "),
                "not-unpacked": ({}, f"NK_ANDROID_APP_DIR={without_fonts}\n", "fontdir=(unset) "),
                "no-app-dir": ({}, None, "fontdir=(unset) "),
                "launch-named": ({}, f"NK_ANDROID_APP_DIR={with_fonts}\nSR_FONTDIR=/launch/font\n",
                                 "fontdir=/launch/font "),
                "process-named": ({"SR_FONTDIR": "/process/font"}, f"NK_ANDROID_APP_DIR={with_fonts}\n",
                                  "fontdir=/process/font "),
            }
            for name, (extra, imported, trace) in cases.items():
                with self.subTest(case=name):
                    env = {key: value for key, value in os.environ.items()
                           if key not in ("SR_FONTDIR", "NK_ANDROID_APP_DIR", "NK_TEST_IMPORTED_ENV",
                                          "NK_ANDROID_PID_FILE", "NK_ANDROID_EXIT_FILE")}
                    env.update(extra)
                    env["NK_TEST_TRACE"] = str(work / f"trace-{name}")
                    if imported is not None:
                        env["NK_TEST_IMPORTED_ENV"] = imported
                    ran = subprocess.run([str(program), "font-dir"], env=env, check=False, timeout=60)
                    self.assertEqual(ran.returncode, 10)
                    traced = (work / f"trace-{name}").read_text(encoding="utf-8")
                    import_trace = "import " if imported is not None else ""
                    self.assertEqual(traced, f"{import_trace}{trace}{handler_trace}shutdown(no-exit-file) ")

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_the_perf_counters_file_turns_the_counters_on_for_a_title_from_the_app(self) -> None:
        """#5088: in-app Play names a fixed set of variables (nk_launch.c), so a title started from
        the app could not turn on SR_PERF, and only an adb start printed the PERF lines. A file
        named perf-counters in the app's data folder (NK_ANDROID_DATA_DIR) now turns them on for
        every title started while it is there, and the run log says why. Off without the file; a
        value the launch or the process named, 0 included, is kept."""
        with tempfile.TemporaryDirectory(prefix="nk-title-shim-") as tmp:
            work = Path(tmp)
            program = self._build_title_shim(work)
            handler_trace = "[] " if "void sr_coro_call_on_thread_stack(" in _TITLE_SHIM_HARNESS else ""
            with_file, without_file = work / "data-on", work / "data-off"
            with_file.mkdir()
            without_file.mkdir()
            (with_file / "perf-counters").write_text("", encoding="utf-8")
            on_line = f"performance counters on (SR_PERF=1): {with_file}/perf-counters is there"
            cases = {
                "file": ({}, f"NK_ANDROID_DATA_DIR={with_file}\n", "perf=1 ", True),
                "no-file": ({}, f"NK_ANDROID_DATA_DIR={without_file}\n", "perf=(unset) ", False),
                "no-data-dir": ({}, None, "perf=(unset) ", False),
                "launch-zero": ({}, f"NK_ANDROID_DATA_DIR={with_file}\nSR_PERF=0\n", "perf=0 ", False),
                "launch-empty": ({}, f"NK_ANDROID_DATA_DIR={with_file}\nSR_PERF=\n", "perf= ", False),
                "process-zero": ({"SR_PERF": "0"}, f"NK_ANDROID_DATA_DIR={with_file}\n", "perf=0 ", False),
            }
            for name, (extra, imported, trace, says_on) in cases.items():
                with self.subTest(case=name):
                    env = {key: value for key, value in os.environ.items()
                           if key not in ("SR_PERF", "NK_ANDROID_DATA_DIR", "NK_TEST_IMPORTED_ENV",
                                          "NK_ANDROID_PID_FILE", "NK_ANDROID_EXIT_FILE")}
                    env.update(extra)
                    env["NK_TEST_TRACE"] = str(work / f"trace-{name}")
                    if imported is not None:
                        env["NK_TEST_IMPORTED_ENV"] = imported
                    ran = subprocess.run([str(program), "perf"], env=env, check=False, timeout=60,
                                         stderr=subprocess.PIPE, text=True)
                    self.assertEqual(ran.returncode, 11)
                    traced = (work / f"trace-{name}").read_text(encoding="utf-8")
                    import_trace = "import " if imported is not None else ""
                    self.assertEqual(traced, f"{import_trace}{trace}{handler_trace}shutdown(no-exit-file) ")
                    self.assertEqual(on_line in ran.stderr, says_on, ran.stderr)
                    self.assertEqual("performance counters" in ran.stderr, says_on, ran.stderr)

    def test_the_apk_ships_the_project_fonts_where_the_launch_reads_them(self) -> None:
        """#4012: on Android no project font reached a game, so text drawn in a PSP system font
        was blank while the title page claimed stand-in fonts. The APK now carries the 18 PGFs
        `make project-fonts` generates, each with its licence text and manifest, in its "app"
        tree under font/, which NakagawaHost unpacks to <app files>/font; the launch names that
        folder as SR_FONTDIR when the asset root has none (nk_launch_project_font_root, with the
        platform's bundled-files folder, NK_ANDROID_APP_DIR), and the player's font status reads
        the same folder. A Gradle Sync skips a missing source, so the generation step checks
        every file."""
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        script = re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", gradle, flags=re.S))

        # The Gradle list is exactly the set the Makefile generates.
        listed = re.search(r"val projectFonts: List<String> = listOf\((.*?)\)", script, flags=re.S)
        self.assertIsNotNone(listed, "build.gradle.kts must name the project fonts it ships")
        assert listed is not None
        gradle_fonts = set(re.findall(r'"(nk[a-z0-9]+)"', listed.group(1)))
        makefile = (ROOT / "mk" / "housekeeping.mk").read_text(encoding="utf-8")
        make_fonts = set(re.findall(r"\$\(PROJECT_FONT_GENERATED_DIR\)/(nk[a-z0-9]+)\.pgf:", makefile))
        make_fonts |= set(re.findall(r"\$\(eval \$\(call PROJECT_(?:LATIN_FACE|FONT)_RULE,[^,]*,[^,]*,(nk[a-z0-9]+)\.pgf",
                                     makefile))
        make_fonts |= set(re.findall(r"\$\(eval \$\(call PROJECT_FONT_RULE,[^,]*,(nk[a-z0-9]+)\.pgf", makefile))
        self.assertEqual(len(make_fonts), 18, sorted(make_fonts))
        self.assertEqual(gradle_fonts, make_fonts)

        # Generated by the Makefile's own target, checked, then staged under app/font.
        self.assertRegex(script, r'tasks\.register<Exec>\("generateProjectFonts"\)')
        self.assertIn('makeProgram, "--no-print-directory", "project-fonts",', script)
        self.assertIn('"BUILD_ROOT=${projectFontBuildRoot.invariantSeparatorsPath}", "PYTHON=$pythonProgram",',
                      script)
        # The Makefile refuses a BUILD_ROOT inside the checkout but outside its build/ tree.
        self.assertIn('val projectFontBuildRoot: File = File(repoRoot, "build/android-project-fonts")', script)
        self.assertIn("inside the checkout but outside its build tree",(ROOT / "Makefile").read_text(encoding="utf-8"))
        self.assertIn('val projectFontDir = File(projectFontBuildRoot, "project-font")', script)
        self.assertIn("PROJECT_FONT_GENERATED_DIR := $(BUILD_ROOT)/project-font", makefile)
        self.assertIn('for (file in listOf("$name.pgf", "$name.json", "$name-OFL.txt"))', script)
        self.assertIn("throw GradleException(", script)
        stage = script[script.index('tasks.register<Sync>("stageBundledAssets")'):]
        stage = stage[:stage.index("\n}\n")]
        self.assertIn("dependsOn(generateProjectFonts)", stage)
        self.assertRegex(stage, r'from\(projectFontDir\) \{\s*include\(projectFonts\.flatMap \{ '
                                r'listOf\("\$it\.pgf", "\$it\.json", "\$it-OFL\.txt"\) \}\)\s*into\("app/font"\)\s*\}')

        # The "app" tree is unpacked to the files folder, child by child.
        host = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
                / "NakagawaHost.java").read_text(encoding="utf-8")
        self.assertIn('copyAssetTree(context.getAssets(), "app/" + child, new File(app, child));', host)
        self.assertIn('setenv("NK_ANDROID_APP_DIR", app.getAbsolutePath());', host)
        self.assertIn('#define NK_FONT_PROJECT_SUBDIR "font"',
                      (ROOT / "src" / "core" / "nk_font_slots.h").read_text(encoding="utf-8"))

        # The platform names that folder on Android only.
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        bundled = posix[posix.index("bool nk_platform_get_bundled_files_dir("):]
        bundled = bundled[:bundled.index("\n}\n")]
        self.assertIn("#if defined(__ANDROID__)", bundled)
        self.assertIn('getenv("NK_ANDROID_APP_DIR")', bundled)

        # The launch and both font-status readers resolve the folder through the same call.
        launch = (ROOT / "src" / "core" / "nk_launch.c").read_text(encoding="utf-8")
        step5 = launch[launch.index("/* 5. Resolve the project font directory"):launch.index("/* 5b.")]
        self.assertIn("nk_platform_get_bundled_files_dir(bundled_root, sizeof(bundled_root))", step5)
        self.assertIn("nk_launch_project_font_root(asset_root, bundled_root, font_root, sizeof(font_root))",
                      step5)
        player = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        helper = player[player.index("static void player_project_font_root("):]
        helper = helper[:helper.index("\n}\n")]
        self.assertIn("nk_platform_get_bundled_files_dir(bundled_root, sizeof(bundled_root))", helper)
        self.assertIn("nk_launch_project_font_root(data_root, bundled_root, out, out_size)", helper)
        self.assertEqual(player.count("player_project_font_root(data_root, project_root, sizeof(project_root));"), 1)
        self.assertEqual(player.count("player_project_font_root(runtime_root, project_root, sizeof(project_root));"), 1)
        self.assertNotRegex(player, r"nk_font_slot_states\([^,]+, (runtime_root|data_root),")

    def test_the_title_applies_the_launchers_variables_first(self) -> None:
        shim = (ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c").read_text(encoding="utf-8")
        body = shim[shim.index("int nk_android_title_main(int argc, char **argv) {"):]
        body = re.sub(r"/\*.*?\*/", "", body, flags=re.S)
        statements = [line.strip() for line in body.splitlines()[1:] if line.strip()]
        self.assertEqual(statements[0],
                         "const bool imported = nk_platform_android_import_environment(SDL_GetAndroidJNIEnv());")
        self.assertEqual(statements[1], 'write_number_file("NK_ANDROID_PID_FILE", (long)getpid());')
        # A direct launch (start-title.py, adb am start) gets the GE in-app Play asks for: one
        # constant for both paths, filled in only when the process and the import set none.
        self.assertEqual(statements[2], 'set_env_default("SR_GPU_GE", NK_PLAY_GPU_GE);')
        self.assertIn("(void)setenv(name, value, 0);", shim)
        launch = (ROOT / "src" / "core" / "nk_launch.c").read_text(encoding="utf-8")
        self.assertIn('snprintf(env_ge, sizeof(env_ge), "SR_GPU_GE=%s", NK_PLAY_GPU_GE);', launch)
        self.assertNotRegex(launch, r'"SR_GPU_GE=[0-9]')
        self.assertIn('#define NK_PLAY_GPU_GE "1"',
                      (ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8"))
        # Reduced motion is never left for the runtime to ask Java (#5951).
        self.assertEqual(statements[3], 'set_env_default("SR_REDUCE_MOTION", "off");')
        # The project fonts the APK unpacks to <files>/font, for a direct launch (#4012).
        self.assertEqual(statements[4], "set_project_font_default();")
        self.assertEqual(statements[5], '(void)nk_platform_host_startup("nakagawa-title");')
        self.assertEqual(statements[6], "if (!imported) report_failed_import();")
        # The perf-counters file (#5088), read once the log is open so the run log says why.
        self.assertEqual(statements[7], "set_perf_counters_default();")
        self.assertEqual(statements[8:12], [
            "#if defined(__ANDROID__)",
            'if (nk_disc_document(getenv("PSP_ISO")) && iso_init() != 0) __wrap_exit(1);',
            "#endif", "__wrap_exit(main(argc, argv));"])
        self.assertIn("#include <SDL3/SDL_system.h>", shim)
        header = (ROOT / "src" / "core" / "nk_platform.h").read_text(encoding="utf-8")
        self.assertIn("bool nk_platform_android_import_environment(void *jni_env);", header)
        for source in ("nk_platform_posix.c", "nk_platform_win32.c"):
            text = (ROOT / "src" / "core" / source).read_text(encoding="utf-8")
            self.assertIn("bool nk_platform_android_import_environment(void *jni_env)", text)

    def test_data_folder_has_the_name_every_host_uses(self) -> None:
        """The user data folder is called Nakagawa on every host; on Android it is in the
        app-private files folder and reaches the native layer as NK_ANDROID_DATA_DIR."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        self.assertIn('return new File(context.getFilesDir(), "Nakagawa");', host)
        self.assertIn('setenv("NK_ANDROID_DATA_DIR", data.getAbsolutePath());', host)

    def test_local_android_state_is_ignored(self) -> None:
        ignore = (ROOT / ".gitignore").read_text(encoding="utf-8")
        for entry in ("/android/local.properties", "/android/.gradle/", "/android/app/.cxx/",
                      "/android/.idea/", "/android/app/build/"):
            self.assertIn(entry, ignore.splitlines())


# Add a save, joined end to end (#4508). The class below is LauncherActivity's own route from
# SaveTree to onActivityResult over stand-ins for the Android classes it names; the scenarios in
# main() are the person, the system picker and a document provider with invented files.
_SAVE_ROUTE_JAVA = r"""
class Log { static void w(String tag, String text) { } }
class NakagawaHost {
    static final String TAG = "";
    static Uri kept;
    static void keepGameFolder(Uri tree) { kept = tree; }
// REASON
}
class CancellationSignal { void cancel() { } }

class Bundle {
    boolean getBoolean(String key) { return false; }
    boolean containsKey(String key) { return false; }
}

/** A tree, and in it one document or one folder's children. */
class Uri {
    final String tree, id;
    final boolean children;
    static Uri parse(String tree) { return new Uri(tree, "root", false); }
    public String toString() { return tree + "/" + id; }
    Uri(String tree, String id, boolean children) { this.tree = tree; this.id = id; this.children = children; }
}

class Intent {
    static final String ACTION_OPEN_DOCUMENT_TREE = "open tree";
    static final int FLAG_GRANT_READ_URI_PERMISSION = 1;
    static final int FLAG_GRANT_WRITE_URI_PERMISSION = 2;
    static final int FLAG_GRANT_PERSISTABLE_URI_PERMISSION = 64;
    final String action;
    Uri data;
    Intent(String action) { this.action = action; }
    void addFlags(int flags) { }
    Uri getData() { return data; }
}

class Document {
    static final String COLUMN_DOCUMENT_ID = "id", COLUMN_DISPLAY_NAME = "name", COLUMN_MIME_TYPE = "mime",
                        COLUMN_SIZE = "size", COLUMN_FLAGS = "flags", COLUMN_LAST_MODIFIED = "modified",
                        MIME_TYPE_DIR = "folder";
    static final int FLAG_PARTIAL = 8192;
}

class DocumentsContract {
    static Uri createDocument(ContentResolver r, Uri p, String t, String n) { throw new AssertionError(); }
    static String getDocumentId(Uri u) { throw new AssertionError(); }
    static final String EXTRA_LOADING = "loading", EXTRA_ERROR = "error";
    static boolean isTreeUri(Uri tree) { return true; }
    static String getTreeDocumentId(Uri tree) { return "root"; }
    static Uri buildDocumentUriUsingTree(Uri tree, String id) { return new Uri(tree.tree, id, false); }
    static Uri buildChildDocumentsUriUsingTree(Uri tree, String id) { return new Uri(tree.tree, id, true); }
}

class Cursor implements AutoCloseable {
    private final String[] columns;
    private final String[][] rows;
    private int row = -1;
    Runnable closing = () -> { };
    Cursor(String[] columns, String[]... rows) { this.columns = columns; this.rows = rows; }
    int getCount() { return rows.length; }
    boolean moveToFirst() { row = 0; return rows.length > 0; }
    boolean moveToNext() { return ++row < rows.length; }
    int getColumnIndex(String name) { return java.util.Arrays.asList(columns).indexOf(name); }
    int getColumnIndexOrThrow(String name) {
        int index = getColumnIndex(name);
        if (index < 0) throw new IllegalArgumentException(name);
        return index;
    }
    String getString(int column) { return rows[row][column]; }
    boolean isNull(int column) { return rows[row][column] == null; }
    int getInt(int column) { return Integer.parseInt(rows[row][column]); }
    long getLong(int column) { return Long.parseLong(rows[row][column]); }
    Bundle getExtras() { return new Bundle(); }
    public void close() { closing.run(); }
}

class AssetFileDescriptor {
    OutputStream createOutputStream() throws IOException { throw new AssertionError(); }
    static int closed;
    private final byte[] bytes;
    AssetFileDescriptor(byte[] bytes) { this.bytes = bytes; }
    java.io.FileDescriptor getFileDescriptor() { return new java.io.FileDescriptor(); }
    long getLength() { return bytes.length; }
    InputStream createInputStream() throws IOException { return new ContentResolver.Pipe(bytes); }
    void close() throws IOException { closed++; }
}

/** The document provider. A tree is one save folder, named for the tree, whose files say its name. */
class ContentResolver {
    static java.util.concurrent.CountDownLatch blockedRead;
    /** Runs on the copy's worker once the save's own folder, its last, is copied. */
    static Runnable folderCopied = () -> { };

    static void hold(java.util.concurrent.CountDownLatch until) {
        try {
            if (!until.await(30, TimeUnit.SECONDS)) throw new IllegalStateException("never let go");
        } catch (InterruptedException e) {
            throw new IllegalStateException(e);
        }
    }

    /** A PARAM.SFO's header with no entry: an unencrypted save, which games can load (#2577). */
    private static final String SFO = "\0PSF\1\1\0\0\24\0\0\0\24\0\0\0\0\0\0\0";

    static byte[] contents(String tree, String id) {
        return ((id.equals("param") ? SFO : "") + tree + " " + id).getBytes(StandardCharsets.UTF_8);
    }

    /** The date of PARAM.SFO; no other document names one. */
    static final long MODIFIED = 1_600_000_000_000L;

    private static String[] row(String tree, String id) {
        return switch (id) {
            case "root" -> new String[] { id, tree, Document.MIME_TYPE_DIR, null, "0", null };
            case "nested" -> new String[] { id, "nested", Document.MIME_TYPE_DIR, null, "0", null };
            case "param" -> new String[] { id, "PARAM.SFO", "file", "" + contents(tree, id).length, "0", "" + MODIFIED };
            default -> new String[] { id, "data.bin", "file", null, "0", null };
        };
    }

    Cursor query(Uri uri, String[] columns, String a, String[] b, String c, CancellationSignal signal) {
        if (!uri.children) return new Cursor(columns, row(uri.tree, uri.id));
        if (uri.tree.equals("games") && uri.id.equals("nested"))
            return new Cursor(columns, row(uri.tree, "root"), row(uri.tree, "data"));
        if (uri.tree.equals("broken") && uri.id.equals("root"))
            return new Cursor(columns,
                    new String[] {"nested", null, Document.MIME_TYPE_DIR, null, "0", null},
                    new String[] {"a", null, "file", null, "0", null},
                    new String[] {"b", "", "file", null, "0", null},
                    new String[] {"c", "Partial.iso", "file", null, "8192", null},
                    new String[] {"d", "Bad size.iso", "file", "bad", "0", null},
                    new String[] {"e", "Good.iso", "file", null, "0", null});
        if (!uri.id.equals("root")) return new Cursor(columns, row(uri.tree, "data"));
        Cursor files = new Cursor(columns, row(uri.tree, "param"), row(uri.tree, "nested"));
        files.closing = folderCopied;
        return files;
    }

    AssetFileDescriptor openAssetFileDescriptor(Uri uri, String mode, CancellationSignal signal) {
        return new AssetFileDescriptor(contents(uri.tree, uri.id));
    }

    /** A file's bytes. While blockedRead is set, a read says it began and waits for the close. */
    static final class Pipe extends java.io.ByteArrayInputStream {
        private final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
        Pipe(byte[] bytes) { super(bytes); }
        @Override public int read(byte[] out, int offset, int length) {
            java.util.concurrent.CountDownLatch began = blockedRead;
            if (began != null) {
                began.countDown();
                hold(closed);
            }
            return super.read(out, offset, length);
        }
        @Override public void close() { closed.countDown(); }
    }
}

/** SDL's activity: what the launcher calls on it, with the UI thread's work run when asked. */
class SDLActivity {
    static final int RESULT_CANCELED = 0, RESULT_OK = -1;
    final java.util.ArrayDeque<Runnable> posted = new java.util.ArrayDeque<>();
    final List<Integer> pickers = new ArrayList<>(), passedToSdl = new ArrayList<>();
    void runOnUiThread(Runnable work) { posted.add(work); }
    void startActivityForResult(Intent intent, int code) {
        if (!intent.action.equals(Intent.ACTION_OPEN_DOCUMENT_TREE)) throw new AssertionError(intent.action);
        pickers.add(code);
    }
    boolean isFinishing() { return false; }
    boolean isDestroyed() { return false; }
    SDLActivity getApplicationContext() { return this; }
    ContentResolver getContentResolver() { return new ContentResolver(); }
    protected void onActivityResult(int code, int result, Intent data) { passedToSdl.add(code); }
}

public class SaveRoute extends SDLActivity {
    private static volatile SaveRoute sCurrent;
    private static final List<String> found = new ArrayList<>();
    private static boolean stop;
    private static boolean gameDocument(byte[][] row) {
        if (row != null) found.add(row[0] == null ? new String(row[1], StandardCharsets.UTF_8)
                                                  : new String(row[0], StandardCharsets.UTF_8));
        return !stop;
    }
    private byte[][] queryImportMetadata(String address) { throw new AssertionError(address); }
// ROUTE
    /** The native half (_SAVE_ROUTE_C). A state is: question, its save, its folder, waiting, error code. */
    private static native void openLibrary(String... discs);
    private static native String saveFolder(int game);
    private static native void openCard(int game);
    private static native void leaveCard();
    private static native void chooseAddSave();
    private static native void frame(SaveRoute activity);
    private static native String[] state();

    private static final String SLOT = "TEST00005_SLOT", LATE = "TEST00005_LATE";
    private static final List<String> IDLE = List.of("none", "", "", "idle", "");

    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what + ": " + List.of(state()));
    }

    private interface Condition { boolean met() throws Exception; }

    /** Another thread's work: waits for its result, not for a time. */
    private static void await(Condition condition, String what) throws Exception {
        long end = System.nanoTime() + TimeUnit.SECONDS.toNanos(30);
        while (!condition.met()) {
            check(System.nanoTime() < end, "timed out: " + what);
            Thread.sleep(1);
        }
    }

    private String[] staged() {
        String[] names = mSaveInbox.list();
        return names == null ? new String[0] : names;
    }

    /** Chooses Add a save on the open card; returns the request code of the picker it opened. */
    private int openPicker() {
        int before = pickers.size();
        chooseAddSave();
        frame(this);
        while (!posted.isEmpty()) posted.remove().run();
        check(pickers.size() == before + 1, "Add a save opens one picker");
        frame(this);
        check(state()[3].equals("waiting"), "the card waits for the pick");
        return pickers.get(before);
    }

    private void answer(int code, String tree) {
        Intent data = new Intent("");
        data.data = new Uri(tree, "", false);
        onActivityResult(code, RESULT_OK, data);
    }

    /** Frames until the card stops waiting, then the question for SLOT over its whole staged copy. */
    private void expectQuestion() throws Exception {
        await(() -> { frame(this); return !state()[3].equals("waiting"); }, "the pick's result");
        String[] state = state();
        check(state[1].equals(SLOT), "the question names the save this card's picker answered with");
        check(state[0].equals("replace") && state[4].isEmpty(), "the add-a-save question");
        File copy = new File(state[2]);
        check(copy.getName().equals(SLOT) && copy.getParentFile().getParentFile().equals(mSaveInbox),
              "the question holds the staged copy");
        check(staged().length == 1, "one staged copy");
        check(java.util.Arrays.equals(Files.readAllBytes(new File(copy, "PARAM.SFO").toPath()),
                                      ContentResolver.contents(SLOT, "param"))
              && java.util.Arrays.equals(Files.readAllBytes(new File(copy, "nested/data.bin").toPath()),
                                         ContentResolver.contents(SLOT, "data")), "the staged copy is whole");
        check(new File(copy, "PARAM.SFO").lastModified() == ContentResolver.MODIFIED, "the staged copy keeps the save's date");
        frame(this);
        check(copy.isDirectory(), "the staged copy stays while the question is open");
    }

    private void expectDropped() throws Exception {
        frame(this);
        check(List.of(state()).equals(IDLE), "no question and no error");
        await(() -> staged().length == 0, "the staged copy's removal");
    }

    public static void main(String[] args) {
        try {
            run(args);
        } catch (Throwable failure) {
            failure.printStackTrace();
            System.exit(1);   // not after the idle workers' 30 seconds
        }
    }

    private static void need(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    /** Copies the folder a person picked as the launcher does; the result it hands over. */
    private static String copied(File inbox, String tree, StructStat stat) {
        Os.stat = stat;
        Os.asked = AssetFileDescriptor.closed = 0;
        SaveTree copy = new SaveTree(16, 100, 1 << 20);
        copy.prepare(new SaveDocuments(new ContentResolver(), new Uri(tree, "", false), new CancellationSignal()), inbox);
        return copy.poll();
    }

    /** A disc's EXDATA folder: each file is asked about before a byte of it is read. */
    private static void hd(File inbox) throws Exception {
        final int file = 0100600;
        for (long size : new long[] { 1, 0xffffffffL }) {
            File save = new File(copied(inbox, "ULJM05170", new StructStat(file, 1, size)));
            need(Os.asked == 2 && java.util.Arrays.equals(Files.readAllBytes(new File(save, "nested/data.bin").toPath()),
                                                          ContentResolver.contents("ULJM05170", "data")), "a plain file is copied");
        }
        int kept = inbox.list().length;
        StructStat[] refused = { new StructStat(file, 2, 1), new StructStat(0010600, 1, 1),
                                 new StructStat(file, 1, 0x100000000L), null };
        for (StructStat stat : refused) {
            String why = stat != null && stat.st_size > 0xffffffffL ? "file-size" : "read";
            need(("unreadable:" + why).equals(copied(inbox, "ULJM05170", stat)), "no second name, pipe or 4 GiB file");
            need(Os.asked == 1 && AssetFileDescriptor.closed == 1, "the refused file is closed unread");
            need(inbox.list().length == kept, "a refused copy leaves nothing");
        }
        need(!copied(inbox, SLOT, null).startsWith("unreadable") && Os.asked == 0, "an ordinary save is not asked");
        System.out.println("SAVE_ROUTE_OK hd");
    }

    private static void run(String[] args) throws Exception {
        if (args[0].equals("hd")) {
            hd(new File(args[1]));
            return;
        }
        System.load(args[0]);
        SaveRoute activity = new SaveRoute();
        sCurrent = activity;
        if (!activity.walkGames("games") || !NakagawaHost.kept.tree.equals("games")
                || !found.equals(List.of("games/param", "games/data"))) throw new AssertionError(found);
        stop = true;
        if (activity.walkGames("games") || found.size() != 2) throw new AssertionError("Cancel");
        stop = false;
        found.clear();
        if (!activity.walkGames("broken")
                || !found.equals(List.of("?", "?", "Partial.iso", "Bad size.iso", "broken/e", "broken/data")))
            throw new AssertionError(found);
        activity.mSaveInbox = new File(args[1], "save-import");
        // Only the second game has saves of the picked names, so a question is about that game.
        openLibrary("TEST00006", "TEST00005");
        File kept = new File(saveFolder(1), "PSP/SAVEDATA");
        for (String name : List.of(SLOT, LATE)) {
            Files.createDirectories(new File(kept, name).toPath());
            Files.writeString(new File(kept, name + "/PARAM.SFO").toPath(), "kept");
        }
        openCard(1);
        activity.scenario(args[2]);
        // Every worker has ended: what is left is what the route leaves.
        for (ExecutorService workers : List.of(sSaveCopies, sSaveCancels, sSaveCleanup)) {
            workers.shutdown();
            check(workers.awaitTermination(30, TimeUnit.SECONDS), "the workers end");
        }
        check(activity.staged().length == 0, "nothing stays staged");
        check(kept.list().length == 2, "no save was added");
        for (File save : kept.listFiles()) {
            check(Files.readString(new File(save, "PARAM.SFO").toPath()).equals("kept") && save.list().length == 1,
                  "the saves are untouched");
        }
        check(!new File(saveFolder(0)).exists(), "the other game has no save");
        System.out.println("SAVE_ROUTE_OK " + args[2]);
    }

    private void scenario(String name) throws Exception {
        switch (name) {
            case "pick" -> {
                answer(openPicker(), SLOT);
                expectQuestion();
                leaveCard();
                expectDropped();
            }
            case "cancel" -> {
                onActivityResult(openPicker(), RESULT_CANCELED, null);
                expectDropped();
                check(passedToSdl.isEmpty(), "the cancel was this request's");
            }
            case "late" -> {
                // Answered after the card closed, and again after it opened a picker of its own.
                int old = openPicker();
                leaveCard();
                expectDropped();
                answer(old, LATE);
                check(passedToSdl.equals(List.of(old)), "a pick no card waits for is not the launcher's");
                expectDropped();
                openCard(1);
                int current = openPicker();
                answer(old, LATE);
                answer(current, SLOT);
                expectQuestion();
                check(passedToSdl.equals(List.of(old, old)), "only the late answers are passed on");
                leaveCard();
                expectDropped();
            }
            case "copying" -> {
                // The card changes to another game's while the provider still reads.
                ContentResolver.blockedRead = new java.util.concurrent.CountDownLatch(1);
                answer(openPicker(), SLOT);
                check(ContentResolver.blockedRead.await(30, TimeUnit.SECONDS), "the copy began");
                check(staged().length == 1, "the copy is under way");
                openCard(0);
                expectDropped();
            }
            case "finishing" -> {
                // The card changes after the last file is copied and before the copy is handed over.
                java.util.concurrent.CountDownLatch last = new java.util.concurrent.CountDownLatch(1),
                        changed = new java.util.concurrent.CountDownLatch(1);
                ContentResolver.folderCopied = () -> { last.countDown(); ContentResolver.hold(changed); };
                answer(openPicker(), SLOT);
                check(last.await(30, TimeUnit.SECONDS), "the last file's copy");
                openCard(0);
                frame(this);
                changed.countDown();
                expectDropped();
            }
            case "copied" -> {
                // The card changes after the copy is complete and before a frame takes it.
                answer(openPicker(), SLOT);
                await(() -> mSave.copy.poll() != null, "the copy");
                check(staged().length == 1, "the copy is complete");
                openCard(0);
                expectDropped();
            }
            default -> throw new AssertionError(name);
        }
    }
}
"""

# The native half: the launcher's own functions, taken from their files at the markers, over the
# real player state and save writer. PlayerUiNk has only the fields the Saves card's pick uses.
_SAVE_ROUTE_C = r"""
#include "nk_platform.h"
#include "nk_ui_text.h"
#include "nk_zip.h"
#include "player_state.h"
#include "player_ui_nk.h"

#include <jni.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* player_host.h's types; the header itself needs SDL. */
// TYPES

static JNIEnv *s_env;
static jobject s_activity;
static void *SDL_GetAndroidJNIEnv(void) { return s_env; }
static void *SDL_GetAndroidActivity(void) { return (*s_env)->NewLocalRef(s_env, s_activity); }

static PlayerApp *s_app;
#define player_ui_saves_job_step NULL
typedef struct {
    bool bring_in;
    PlayerSavesWork saves;
    char name[NK_MAX_PATH];
} PlayerUiSavesJob;

struct PlayerUiNk {
    NkUiRouter *router;
    PlayerGameIdentity title_game;
    NkUiId saves_focus;
    bool saves_waiting_pick;
    size_t saves_first;
    PlayerUiSavesAsk saves_ask;
    char saves_ask_path[NK_MAX_PATH];
    char saves_ask_name[72];
    bool saves_ask_other_name;
    PlayerSavesPlace saves_place;
    PlayerUiSavesJob *saves_job;
    bool saves_unsure, saves_list_due, saves_room_due;
    char saves_status[PLAYER_SAVES_STATUS_LEAD_MAX + PLAYER_ERROR_DETAILS_MAX];
    char saves_status_now[PLAYER_SAVES_STATUS_LEAD_MAX + PLAYER_ERROR_DETAILS_MAX];
    PlayerUiNoteKind saves_status_kind;
};

/* No drawing or background page reads in the host JVM. */
void player_ui_nk_request_present(PlayerUiNk *player) { (void)player; }
static void player_ui_saves_look_forget(PlayerUiNk *player) { (void)player; }
static void player_ui_saves_list_read(PlayerUiNk *player, PlayerApp *app) {
    (void)player;
    (void)app;
}

/* No scenario starts the search for older saves, so there is none to stop. */
void player_ui_nk_stop_older_saves(PlayerUiNk *player) {
    (void)player;
}

/* From here the units are the Android build's. */
#define __ANDROID__ 1
#define nk_platform_host_kind() NK_HOST_ANDROID
// LAUNCHER

typedef struct {
    bool running;
    PlayerUiNk *next_ui;
} PlayerRun;

/* Where the route goes on a PC or in a scripted UI run: never here. */
#define player_ui_test_active(test) false
#define trigger_save_folder_picker(window, app, serial) abort()
#define player_begin_save_pick(app, ui) (abort(), 0u)
#define player_ui_test_answer_picker(callback, pick) (abort(), false)
#define player_take_save_folder_pick(ui, app) ((void)0)

static PlayerUiNk s_ui;

static void frame(void) {
    PlayerRun context = { true, &s_ui }, *run = &context;
    PlayerApp *app = s_app;
    PlayerUiNk *player = &s_ui;
    // REQUESTS
    // COMPLETION
}

JNIEXPORT void JNICALL Java_SaveRoute_openLibrary(JNIEnv *env, jclass cls, jobjectArray discs) {
    (void)cls;
    s_app = (PlayerApp *)calloc(1u, sizeof(*s_app));
    s_ui.router = nk_ui_router_create();
    if (!s_app || !s_ui.router) abort();
    s_app->active_view = VIEW_LIBRARY;
    s_app->selected_game_index = -1;
    s_app->game_count = (int)(*env)->GetArrayLength(env, discs);
    for (int i = 0; i < s_app->game_count; ++i) {
        GameRecord *game = &s_app->games[i];
        jstring disc = (jstring)(*env)->GetObjectArrayElement(env, discs, i);
        (*env)->GetStringUTFRegion(env, disc, 0, (*env)->GetStringUTFLength(env, disc), game->disc_id);
        (void)snprintf(game->iso_path, sizeof(game->iso_path), "/synthetic/%d.iso", i);
    }
}

JNIEXPORT jstring JNICALL Java_SaveRoute_saveFolder(JNIEnv *env, jclass cls, jint game) {
    char folder[NK_MAX_PATH];
    (void)cls;
    if (!player_app_save_folder(&s_app->games[game], folder, sizeof(folder))) abort();
    return (*env)->NewStringUTF(env, folder);
}

JNIEXPORT void JNICALL Java_SaveRoute_openCard(JNIEnv *env, jclass cls, jint game) {
    (void)env;
    (void)cls;
    s_ui.title_game = player_game_identity(&s_app->games[game]);
    (void)nk_ui_router_replace(s_ui.router, PLAYER_UI_ROUTE_SAVES);
}

JNIEXPORT void JNICALL Java_SaveRoute_leaveCard(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    (void)nk_ui_router_replace(s_ui.router, PLAYER_UI_ROUTE_LIBRARY);
}

JNIEXPORT void JNICALL Java_SaveRoute_chooseAddSave(JNIEnv *env, jclass cls) {
    PlayerApp *app = s_app;
    PlayerUiNk *player = &s_ui;
    (void)env;
    (void)cls;
    // ADD
}

JNIEXPORT void JNICALL Java_SaveRoute_frame(JNIEnv *env, jclass cls, jobject activity) {
    (void)cls;
    s_env = env;
    s_activity = activity;
    frame();
}

JNIEXPORT jobjectArray JNICALL Java_SaveRoute_state(JNIEnv *env, jclass cls) {
    const char *const words[] = {
        s_ui.saves_ask == PLAYER_UI_SAVES_ASK_NONE ? "none"
            : s_ui.saves_ask == PLAYER_UI_SAVES_ASK_REPLACE ? "replace" : "another question",
        s_ui.saves_ask == PLAYER_UI_SAVES_ASK_NONE ? "" : s_ui.saves_ask_name,
        s_ui.saves_ask_path, s_ui.saves_waiting_pick ? "waiting" : "idle", s_app->last_error.error_code
    };
    const jsize count = (jsize)(sizeof(words) / sizeof(words[0]));
    jobjectArray state = (*env)->NewObjectArray(env, count, (*env)->FindClass(env, "java/lang/String"), NULL);
    (void)cls;
    for (jsize i = 0; i < count; ++i) {
        (*env)->SetObjectArrayElement(env, state, i, (*env)->NewStringUTF(env, words[i]));
    }
    return state;
}
"""


def _between(source: str, start: str, end: str) -> str:
    """The text from the one `start` up to the next `end`; neither may be missing."""
    if source.count(start) != 1:
        raise AssertionError(f"expected one {start!r}, found {source.count(start)}")
    begin = source.index(start)
    return source[begin:source.index(end, begin + len(start))]


class _SaveRouteJava:
    """LauncherActivity's save route and its stand-ins, compiled by the host's JDK."""

    work: Path
    javac: str
    java: str

    @classmethod
    def _find_jdk(cls) -> None:
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        cls.javac = javac
        cls.java = cast_str(shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java"))

    def _classes(self, name: str, mutate: tuple[str, str] | None = None) -> Path:
        launcher = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
                    ).read_text(encoding="utf-8")
        route = _between(launcher, "    /** A single, complete copy of the selected tree.",
                         "    /** Android 13 (API 33) asks the user for notifications")
        route += _java_method(launcher, "    private boolean walkGames(")
        route += _SAVE_COPY_PROBE.split("    /** Documents in memory", 1)[0]
        if mutate:
            assert route.count(mutate[0]) == 1
            route = route.replace(*mutate)
        imports = "\n".join(re.findall(r"^import java\..*?;", launcher, re.MULTILINE))
        host = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/NakagawaHost.java").read_text(encoding="utf-8")
        address = re.search(r"    private static final Pattern ADDRESS = .*;\n", host)
        assert address is not None
        reason = address.group(0) + _java_method(host, "    static String reason(Throwable failure)")
        classes = self.work / name
        classes.mkdir()
        source = classes / "SaveRoute.java"
        source.write_text(f"{imports}\nimport java.nio.file.FileSystemException;\nimport java.util.ArrayList;\n"
                          "import java.util.List;\nimport java.util.regex.Matcher;\nimport java.util.regex.Pattern;\n"
                          + _SAVE_ROUTE_JAVA.replace("// REASON", reason).replace("// ROUTE", route), encoding="utf-8")
        subprocess.run([self.javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
        return classes


class AndroidExdataDocumentTests(_SaveRouteJava, unittest.TestCase):
    """The files of a disc's EXDATA folder that Add a save copies (#6286), on any host with a JDK."""

    def setUp(self) -> None:
        self._find_jdk()
        scratch = tempfile.TemporaryDirectory(prefix="nk-exdata-")
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name).resolve()

    def _hd(self, classes: Path) -> subprocess.CompletedProcess[str]:
        inbox = Path(tempfile.mkdtemp(prefix="inbox-", dir=self.work))
        return subprocess.run([self.java, "-cp", str(classes), "SaveRoute", "hd", str(inbox)],
                              check=False, capture_output=True, text=True, timeout=120)

    def test_each_file_is_asked_about_before_it_is_read(self) -> None:
        """A file with a second name, one that is no regular file and one of 4 GiB end the copy."""
        ran = self._hd(self._classes("shipped"))
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("SAVE_ROUTE_OK hd", ran.stdout)

    def test_a_dropped_check_is_caught(self) -> None:
        for name, change in {
            "links": (" || stat.st_nlink != 1", ""),
            "kind": ("!OsConstants.S_ISREG(stat.st_mode) || ", ""),
            "size": ("if (stat.st_size > SaveTree.MAX_FILE) throw SaveTree.fileSize();", ""),
        }.items():
            with self.subTest(dropped=name):
                ran = self._hd(self._classes(name, change))
                self.assertNotEqual(ran.returncode, 0)
                self.assertIn("no second name, pipe or 4 GiB file", ran.stderr)


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
class AndroidAddSaveRouteTests(_SaveRouteJava, unittest.TestCase):
    """Add a save on Android as one route (#4508): the launcher activity's folder pick, the JNI
    hand-off in player_host.c, the player's polling and the Saves card's question, each the
    shipped source, in one host JVM. Only Android itself and the drawn card are stand-ins."""

    REQUEST_CHECK = "request != null && request.awaitingResult && requestCode == request.code"

    library: Path

    @classmethod
    def setUpClass(cls) -> None:
        cls._find_jdk()
        headers = Path(cls.javac).resolve().parents[1] / "include"
        if not (headers / "jni.h").is_file():
            raise unittest.SkipTest("the JDK's jni.h is required")
        scratch = tempfile.TemporaryDirectory(prefix="nk-save-route-")
        cls.addClassCleanup(scratch.cleanup)
        cls.work = Path(scratch.name).resolve()
        cls.library = cls._build_native(headers)

    @classmethod
    def _build_native(cls, headers: Path) -> Path:
        def function(source: str, signature: str) -> str:
            return _between(source, signature, "\n}\n") + "\n}\n"

        header = (ROOT / "src/player/player_host.h").read_text(encoding="utf-8")
        host = (ROOT / "src/player/player_host.c").read_text(encoding="utf-8")
        main = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        ui = (ROOT / "src/player/ui/player_ui_nk.c").read_text(encoding="utf-8")
        router = (ROOT / "src/player/ui/ui_router.c").read_text(encoding="utf-8")
        launcher = "\n".join((
            _between(router, "#define PLAYER_UI_ROUTE_DEPTH_MAX", "\nbool nk_ui_router_handle_event("),
            function(router, "PlayerUiRoute nk_ui_router_current("),
            function(host, "PlayerSaveSelection player_host_save_folder("),
            function(ui, "static bool player_ui_disc_view("),
            function(ui, "static bool player_ui_settings_view("),
            function(ui, "static bool player_ui_nk_flow_view("),
            function(ui, "static void player_ui_saves_status("),
            function(ui, "static bool player_ui_saves_page_has_pick("),
            function(ui, "bool player_ui_nk_holds_save_pick("),
            function(ui, "bool player_ui_nk_save_pick_waits("),
            function(ui, "void player_ui_nk_cancel_save_pick("),
            function(ui, "static int player_ui_saves_page_of("),
            function(ui, "static void player_ui_saves_done_line("),
            function(ui, "static void player_ui_saves_work_show("),
            # Run the real add and completion on this thread before Java takes its snapshot.
            """static void player_ui_saves_job_start(PlayerUiNk *player, PlayerUiSavesJob *job,
                                                       const char *name) {
                PlayerApp *app = s_app;
                player_saves_work_run(&job->saves);
                player_ui_saves_work_show(player, app, &job->saves, name,
                                          player_app_saves_work_finish(app, &job->saves));
                free(job);
            }""",
            function(ui, "static void player_ui_saves_work("),
            function(ui, "static void player_ui_saves_add("),
            _between(main, "static uint64_t s_save_sequence;", "/* A title's Enhanced page"),
            function(main, "static void player_release_save_folder("),
            function(main, "static void player_poll_save_tree("),
        ))
        code = _SAVE_ROUTE_C
        for marker, text in {
            "// TYPES": _between(header, "typedef enum {\n    PLAYER_SAVE_POLL", "\n\n"),
            "// LAUNCHER": launcher,
            "// REQUESTS": _between(main, "    static unsigned s_test_save_serial;\n", "\n    player_poll_save_copy("),
            "// COMPLETION": _between(
                ui, "if (app->saves_pick_ready && !player_ui_nk_save_pick_waits(player, app)) {", "\n#ifdef"),
            "// ADD": _between(ui, "op == PLAYER_UI_SAVES_ADD) {\n", "    } else if").split("\n", 1)[1],
        }.items():
            code = code.replace(marker, text)
        (cls.work / "save_route.c").write_text(code, encoding="utf-8")
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        state = _between(cmake, "add_executable(test_player_state\n", ")\ntarget_include")
        sources = [name for name in dict.fromkeys(
            _cmake_list(cmake, "CORE_SOURCES") + re.findall(r"^    (src/\S+\.c)$", state, re.M)
            + ["src/core/nk_platform_posix.c"]) if name.endswith(".c")]
        includes = [f"-I{ROOT / folder}" for folder in (
            "src/core", "src/core/generated", "src/player", "src/player/ui", "src/ui", "src/rt")]
        library = cls.work / "libsave_route.so"
        subprocess.run(["cc", "-std=gnu99", "-fPIC", "-Wall", "-Wextra", "-Werror", "-DSR_PUBLIC_SAFE", *includes,
                        f"-I{headers}", f"-I{headers / 'linux'}", "-c", str(cls.work / "save_route.c"),
                        "-o", str(cls.work / "save_route.o")], check=True, timeout=300)
        subprocess.run(["cc", "-std=gnu99", "-fPIC", "-shared", "-w", "-DSR_PUBLIC_SAFE", *includes,
                        str(cls.work / "save_route.o"), *(str(ROOT / name) for name in sources),
                        "-Wl,-z,defs", "-pthread", "-ldl", "-lm", "-o", str(library)], check=True, timeout=300)
        return library

    def _run(self, classes: Path, scenario: str) -> subprocess.CompletedProcess[str]:
        data = Path(tempfile.mkdtemp(prefix=f"{scenario}-", dir=self.work))
        env = {key: value for key, value in os.environ.items() if not key.startswith(("NK_", "SR_", "XDG_"))}
        env["HOME"] = str(data)
        return subprocess.run([self.java, "-cp", str(classes), "SaveRoute", str(self.library), str(data), scenario],
                              cwd=data, env=env, check=False, capture_output=True, text=True, timeout=120)

    def test_a_pick_reaches_the_card_that_asked_for_it(self) -> None:
        """A picked folder ends in the question for that game over its staged copy. A cancelled one,
        and one answered or copied after the card changed, ask nothing and leave nothing staged."""
        classes = self._classes("shipped")
        for scenario in ("pick", "cancel", "late", "copying", "finishing", "copied"):
            with self.subTest(scenario=scenario):
                ran = self._run(classes, scenario)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn(f"SAVE_ROUTE_OK {scenario}", ran.stdout)

    def test_a_result_delivered_without_the_request_check_is_caught(self) -> None:
        """The mutant #4508 names: without the check, the late pick becomes the open card's."""
        classes = self._classes("mutant", (self.REQUEST_CHECK, "request != null && request.awaitingResult"))
        ran = self._run(classes, "late")
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("the question names the save this card's picker answered with: [replace, TEST00005_LATE,",
                      ran.stderr)


ANDROID_NS = "{http://schemas.android.com/apk/res/android}"


class AndroidDeviceMetadataTests(unittest.TestCase):
    """What a device, its launcher, Settings and the package installer read from the APK (the
    device-metadata audit): the version, the game category and the application's description.

    A device run showed versionName change from 0.1.0-dev to 0.0.4 with versionCode 1 both times:
    both were typed into the Gradle file at each release freeze, apart from the player's version."""

    GRADLE = ANDROID / "app" / "build.gradle.kts"
    MANIFEST = ANDROID / "app" / "src" / "main" / "AndroidManifest.xml"
    STRINGS = ANDROID / "app" / "src" / "main" / "res" / "values" / "strings.xml"

    def _application(self) -> Any:
        application = ET.parse(self.MANIFEST).getroot().find("application")
        self.assertIsNotNone(application)
        return application

    def _strings(self) -> dict[str, str]:
        return {node.attrib["name"]: node.text or "" for node in ET.parse(self.STRINGS).getroot().iter("string")}

    def _gradle(self) -> str:
        return self.GRADLE.read_text(encoding="utf-8")

    def test_the_app_needs_android_11(self) -> None:
        """#5129: the minimum is Android 11 (API 30). Lowering it is a decision, not an edit."""
        min_sdk = re.findall(r"(?m)^\s*minSdk = (\d+)$", self._gradle())
        self.assertEqual(min_sdk, ["30"], "the app's minSdk is Android 11 (API 30)")
        manifests = sorted((ANDROID / "app" / "src").rglob("AndroidManifest.xml"))
        self.assertIn(self.MANIFEST, manifests)
        for manifest in manifests:
            for attribute in ("requestLegacyExternalStorage", "preserveLegacyExternalStorage"):
                with self.subTest(manifest=manifest.relative_to(ROOT).as_posix(), attribute=attribute):
                    self.assertNotIn(attribute, manifest.read_text(encoding="utf-8"))
        # No version check at or below the minimum is left in the app's own Java: it would be dead code.
        below = re.compile(r"VERSION_CODES\.(?:R|Q|P|O_MR1|O|N_MR1|N|M|LOLLIPOP_MR1|LOLLIPOP|KITKAT)\b|SDK_INT\s*(?:<|>|<=|>=|==)\s*(?:1\d|2\d|30)\b")
        for source in sorted((ANDROID / "app" / "src").rglob("*.java")):
            with self.subTest(source=source.relative_to(ROOT).as_posix()):
                self.assertIsNone(below.search(source.read_text(encoding="utf-8")))

    def test_every_minimum_a_reader_sees_is_android_11(self) -> None:
        """The store text, README and docs name the Gradle build's minimum. The v0.1.0 release
        notes belong to another change and are left out here."""
        fastlane = ROOT / "fastlane" / "metadata" / "android"
        texts = sorted(fastlane.rglob("*.txt")) + [ROOT / "README.md"]
        # The v0.1.0 notes are corrected in their own release-notes lane (#4369).
        texts += [path for path in sorted((ROOT / "docs").glob("*.md")) if path.name != "RELEASE_NOTES_v0.1.0.md"]
        old = re.compile(r"Android (?:10|Q)(?: or later| or newer| and later|\+)", re.IGNORECASE)
        for path in texts:
            with self.subTest(path=path.relative_to(ROOT).as_posix()):
                self.assertIsNone(old.search(path.read_text(encoding="utf-8")))
        description = (fastlane / "en-US" / "full_description.txt").read_text(encoding="utf-8")
        self.assertIn("Android 11 or later", description)

    def _kotlin_function(self, name: str) -> str:
        match = re.search(rf"(?ms)^fun {name}\(.*?^\}}$", self._gradle())
        self.assertIsNotNone(match, name)
        assert match is not None
        return match.group(0)

    @staticmethod
    def _kotlin_strings(text: str) -> list[str]:
        """The Kotlin string literals in text, their escapes read."""
        escapes = {"n": "\n", "r": "\r", "t": "\t", '"': '"', "\\": "\\", "$": "$"}
        return [re.sub(r"\\(.)", lambda m: escapes[m.group(1)], literal)
                for literal in re.findall(r'"((?:[^"\\]|\\.)*)"', text)]

    def _gradle_version_reader(self, header: str) -> str:
        """Gradle's playerVersionFrom, run with the two patterns the Gradle file itself holds (Kotlin
        raw strings, the same syntax in Python's re), so a change to either pattern is what is tested
        here, not a copy of it."""
        function = self._kotlin_function("playerVersionFrom")
        self.assertIn("require(definitions.size == 1)", function)
        self.assertIn(".matchEntire(definitions[0])", function)
        definitions_pattern, definition_pattern = re.findall(r'Regex\("""(.*?)"""\)', function)
        definitions = [m.group(0) for m in re.finditer(definitions_pattern, header.replace("\r\n", "\n"))]
        if len(definitions) != 1:
            raise ValueError(f"{len(definitions)} definitions")
        match = re.fullmatch(definition_pattern, definitions[0])
        if match is None:
            raise ValueError(f"{definitions[0]!r} is not one literal")
        return match.group(1)

    def test_nightly_uses_the_build_name_and_its_own_app_and_test_ids(self) -> None:
        gradle = self._gradle()
        self.assertIn('providers.gradleProperty("nk.nightly.versionName").orNull', gradle)
        self.assertIn('if (nightly == null) "io.github.jstar269.nakagawa" else "io.github.jstar269.nakagawa.nightly"', gradle)
        self.assertIn("require(nightly == null || releaseSigning == null)", gradle)
        code = self._kotlin_function("nightlyVersionCode")
        pattern, = re.findall(r'Regex\("""(.*?)"""\)', code)
        self.assertIn("LocalDate.parse(date, DateTimeFormatter.BASIC_ISO_DATE)", code)
        self.assertIn("return date.toInt()", code)
        for date in ("20261231", "20270101"):
            match = re.fullmatch(pattern, f"nightly-{date}-abcdef0")
            assert match is not None
            self.assertEqual(match[1], date)
        for bad in ("nightly", "nightly-20270101", "nightly-2027011-abcdef0", "nightly-20270101-gabcdef"):
            self.assertIsNone(re.fullmatch(pattern, bad))
        tests = self.MANIFEST.parent.parent / "androidTest"
        self.assertIn('android:authorities="${applicationId}.exports"', (tests / "AndroidManifest.xml").read_text())
        for name in ("PickerTest.java", "ExportProvider.java"):
            self.assertIn('getContext().getPackageName() + ".exports"', next(tests.rglob(name)).read_text())

    def test_the_app_version_is_the_players(self) -> None:
        gradle = self._gradle()
        self.assertIn('val playerVersionHeader = File(repoRoot, "src/player/ui/player_ui_nk.h")', gradle)
        self.assertRegex(gradle, r"(?m)^val playerVersion: String = playerVersionFrom\(playerVersionHeader\.readText\(\), ")
        self.assertRegex(gradle, r"(?m)^\s*versionName = nightly \?: playerVersion$")
        self.assertRegex(gradle, r"(?m)^\s*versionCode = nightly\?\.let \{ nightlyVersionCode\(it\) \} \?: androidVersionCode\(playerVersion\)$")
        # No other assignment anywhere, a build type's or a flavour's, puts a typed number back.
        self.assertEqual(len(re.findall(r"\bversionName\s*=", gradle)), 1)
        self.assertEqual(len(re.findall(r"\bversionCode\s*=", gradle)), 1)
        # The header as it stands reads, and its version is of a form the scheme has a code for.
        header = (ROOT / "src" / "player" / "ui" / "player_ui_nk.h").read_text(encoding="utf-8")
        version = self._gradle_version_reader(header)
        self.assertIn(f'\n#define NK_PLAYER_VERSION "{version}"\n', header)
        scheme = re.findall(r'Regex\("""(.*?)"""\)', self._kotlin_function("androidVersionCode"))
        self.assertEqual(len(scheme), 1)
        self.assertIsNotNone(re.fullmatch(scheme[0], version), version)

    def test_the_version_reader_refuses_what_it_does_not_understand(self) -> None:
        """C joins adjacent string literals, so `"0.1.0" "-dev"` is the player's 0.1.0-dev. A reader
        that took the first literal gave that dev build the release's versionCode (review of #4019).
        The expectations are written here by hand; the patterns are the Gradle file's."""
        taken = {
            '#define NK_PLAYER_VERSION "0.1.0"\n': "0.1.0",
            '#define NK_PLAYER_VERSION "0.1.0-dev" /* the next release */\r\n': "0.1.0-dev",
            '/* a */\n#define NK_PLAYER_VERSION\t"0.1.0-rc.2"  // a candidate\n': "0.1.0-rc.2",
        }
        for header, version in taken.items():
            with self.subTest(header=header):
                self.assertEqual(self._gradle_version_reader(header), version)
        refused = [
            '#define NK_PLAYER_VERSION "0.1.0" "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0""-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" NK_SUFFIX\n',
            '#define NK_PLAYER_VERSION "0.1.0" /* a */ "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" /* a */ "-dev" /* b */\n',
            '#define NK_PLAYER_VERSION "0.1.0" \\\n    "-dev"\n',
            '#define NK_PLAYER_VERSION "0.1.0" /* to be\n   continued */\n',
            '#define NK_PLAYER_VERSION "0.1\\x2e0"\n',
            '#define NK_PLAYER_VERSION ("0.1.0")\n',
            '#define NK_PLAYER_VERSION "0.1.0"\n#define NK_PLAYER_VERSION "0.2.0"\n',
            '#  define NK_PLAYER_VERSION "0.1.0"\n#define NK_PLAYER_VERSION "0.2.0"\n',
            '#define NK_PLAYER_VERSION_MAJOR 0\n',
            "",
        ]
        for header in refused:
            with self.subTest(header=header), self.assertRaises(ValueError):
                self._gradle_version_reader(header)
        # Gradle checks the same on every build: the two-literal form is among its refusals.
        gradle = self._gradle()
        check = re.search(r"(?s)\nlistOf\((.*?)\)\.forEach \{ header ->", gradle)
        self.assertIsNotNone(check)
        assert check is not None
        gradle_refused = self._kotlin_strings(check.group(1))
        self.assertIn('#define NK_PLAYER_VERSION "0.1.0" "-dev"\n', gradle_refused)
        for header in gradle_refused:
            with self.subTest(gradle_refuses=header), self.assertRaises(ValueError):
                self._gradle_version_reader(header)

    def test_version_codes_increase_in_release_order(self) -> None:
        """Android refuses an update with a lower versionCode, so the code must follow the order
        the update check gives the project's versions (tests/native/test_update_check.c). Gradle
        checks its own formula on every build against the lists read here; the codes and the
        order below are written by hand, not computed by a copy of the formula."""
        gradle = self._gradle()
        order = re.search(r"(?s)\nlistOf\(([^)]*)\)\s*\.map \{ androidVersionCode\(it\) \}\.zipWithNext\(\)", gradle)
        self.assertIsNotNone(order)
        assert order is not None
        # The edges a broken stage survives elsewhere: the release stage 999 made 998, or rc.N made
        # N + 1, gives rc.998 the release's code; rc.10 sorts after rc.2 only by number.
        self.assertEqual(self._kotlin_strings(order.group(1)),
                         ["0.0.3", "0.0.4", "0.1.0-dev", "0.1.0-rc.1", "0.1.0-rc.2", "0.1.0-rc.10", "0.1.0-rc.998",
                          "0.1.0", "0.1.1-dev", "0.2.0-dev", "1.0.0", "209.99.99"])
        codes = re.search(r"(?s)\nmapOf\(([^)]*)\)\.forEach \{ \(version, code\) ->", gradle)
        self.assertIsNotNone(codes)
        assert codes is not None
        expected = {"0.0.4": 4999, "0.1.0-dev": 100000, "0.1.0-rc.1": 100001, "0.1.0-rc.998": 100998,
                    "0.1.0": 100999, "209.99.99": 2_099_999_999}
        self.assertEqual({v: int(c) for v, c in re.findall(r'"([^"]+)" to (\d+)', codes.group(1))}, expected)
        self.assertLess(max(expected.values()), 2_100_000_000)  # the highest versionCode Google Play takes
        refused = re.search(r"(?s)\nlistOf\(([^)]*)\)\s*\.forEach \{ version ->", gradle)
        self.assertIsNotNone(refused)
        assert refused is not None
        self.assertLessEqual({"0.1.0-rc.0", "0.1.0-rc.999", "0.100.0", "210.0.0", "0.1.0-beta.1"},
                             set(self._kotlin_strings(refused.group(1))))
        # The examples the Gradle comment and the Android page give are those codes.
        documentation = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        for text in (gradle, documentation):
            examples = re.findall(r"`?(\d+\.\d+\.\d+(?:-[a-z0-9.]+)?)`?\s+(?:is\s+)?(\d{4,})\b", text)
            self.assertGreaterEqual(len(examples), 3, examples)
            for version, code in examples:
                self.assertEqual(expected[version], int(code), version)

    def test_the_app_is_declared_a_game(self) -> None:
        """appCategory="game" is the flag the system reads (isGame is the older one): it groups the
        app with games and preserves its orientation request on large screens, where Android 16
        and later ignore the orientation of an app that targets API 36 or later."""
        application = self._application()
        self.assertEqual(application.get(f"{ANDROID_NS}appCategory"), "game")
        self.assertEqual(application.get(f"{ANDROID_NS}isGame"), "true")
        gradle = self.GRADLE.read_text(encoding="utf-8")
        target = re.search(r"(?m)^\s*targetSdk = (\d+)$", gradle)
        assert target is not None
        self.assertGreaterEqual(int(target.group(1)), 36)  # the reason the flag is needed

    def test_the_application_says_what_it_is(self) -> None:
        application = self._application()
        self.assertEqual(application.get(f"{ANDROID_NS}label"), "${appLabel}")
        self.assertEqual(application.get(f"{ANDROID_NS}description"), "@string/app_description")
        strings = self._strings()
        description = strings.get("app_description", "")
        self.assertRegex(description, r"^[^.!?]+\.$", "Use one sentence for the app description")
        # Row 188 (#4307): the app, its Android status and what it does with a game you own.
        for fact in ("Nakagawa Recomp", "Experimental on Android", "PSP games you own", "recompiled"):
            self.assertIn(fact, description)
        for name, text in strings.items():
            self.assertNotRegex(text, r"(?i)\b(sony|playstation)\b", name)

    def test_settings_name_the_app_in_full_and_the_launcher_shortly(self) -> None:
        """Owner decision 2026-12-08: Settings > Apps and the package installer, which read the
        application's label, say "Nakagawa Recomp"; the launcher, which reads the launcher
        activity's label, keeps "Nakagawa" under the icon."""
        strings = self._strings()

        def label(element: Any, key: str) -> str:
            reference = element.get(f"{ANDROID_NS}label")
            self.assertEqual(reference, "${" + key + "}")
            pattern = rf'manifestPlaceholders\["{key}"\] = if \(nightly == null\) "@string/([a-z_]+)" else "Nakagawa Nightly"'
            match = re.search(pattern, self._gradle())
            self.assertIsNotNone(match, reference)
            assert match is not None
            return strings[match.group(1)]

        application = self._application()
        self.assertEqual(label(application, "appLabel"), "Nakagawa Recomp")
        launchers = [activity for activity in application.findall("activity")
                     if any(category.get(f"{ANDROID_NS}name") == "android.intent.category.LAUNCHER"
                            for category in activity.iter("category"))]
        self.assertEqual(len(launchers), 1)
        self.assertEqual(label(launchers[0], "launcherLabel"), "Nakagawa")

    def test_uninstall_offers_to_keep_the_users_data_and_nothing_is_backed_up(self) -> None:
        application = self._application()
        self.assertEqual(application.get(f"{ANDROID_NS}hasFragileUserData"), "true")
        self.assertEqual(application.get(f"{ANDROID_NS}allowBackup"), "false")


class AndroidReleaseSigningTests(unittest.TestCase):
    """The release APK (#4004): unsigned unless the builder names a keystore from outside the
    repository, with the passwords only in the environment, and never with a local-only bundle.

    Gradle runs the decision's own cases (the run { } block after releaseSigningFrom) on every build,
    hosted CI's Android build included; these checks keep that function, its wiring and the guides in
    step, and keep every signing setting out of the repository and CI."""

    GRADLE = ANDROID / "app" / "build.gradle.kts"
    SETTINGS = {"nk.signing.storeFile", "nk.signing.keyAlias", "NK_ANDROID_SIGNING_STORE_FILE",
                "NK_ANDROID_SIGNING_KEY_ALIAS", "NK_ANDROID_SIGNING_STORE_PASSWORD", "NK_ANDROID_SIGNING_KEY_PASSWORD"}

    def _gradle(self) -> str:
        return self.GRADLE.read_text(encoding="utf-8")

    def _function(self) -> str:
        match = re.search(r"(?ms)^fun releaseSigningFrom\(.*?^\}$", self._gradle())
        self.assertIsNotNone(match, "build.gradle.kts has no releaseSigningFrom")
        assert match is not None
        return match.group(0)

    def test_the_release_apk_is_signed_only_by_the_settings(self) -> None:
        gradle = self._gradle()
        # One signing configuration, made only when the settings name one, and the release build
        # type's only signing comes from it: no settings, no signingConfig, an unsigned APK.
        self.assertEqual(re.findall(r"\bsigningConfig\s*=.*", gradle),
                         ['signingConfig = releaseSigning?.let { signingConfigs.getByName("nkRelease") }'])
        self.assertEqual(gradle.count("create(\"nkRelease\")"), 1)
        self.assertRegex(gradle, r"(?s)signingConfigs \{\s*releaseSigning\?\.let \{ signing ->\s*create\(\"nkRelease\"\) \{")
        for field in ("storeFile", "storePassword", "keyAlias", "keyPassword"):
            self.assertEqual(re.findall(rf"(?m)^\s*{field} = (.*)$", gradle), [f"signing.{field}"], field)
        # No build type but release is touched: debug keeps the throwaway debug key.
        self.assertNotRegex(gradle, r'getByName\("debug"\)')
        self.assertRegex(gradle, r"(?m)^val releaseSigning: ReleaseSigning\? = releaseSigningFrom\(\n"
                                 r"\s*\{ name -> findProperty\(name\) as String\? \},\n"
                                 r"\s*\{ name -> System\.getenv\(name\) \},\n\s*repoRoot,")

    def test_passwords_are_read_only_from_the_environment(self) -> None:
        function = self._function()
        self.assertIn('setting(null, "NK_ANDROID_SIGNING_STORE_PASSWORD")', function)
        self.assertIn('setting(null, "NK_ANDROID_SIGNING_KEY_PASSWORD")', function)
        self.assertIn('setting("nk.signing.storeFile", "NK_ANDROID_SIGNING_STORE_FILE")', function)
        self.assertIn('setting("nk.signing.keyAlias", "NK_ANDROID_SIGNING_KEY_ALIAS")', function)
        # The four values are taken in the order the map names them: a destructuring in another
        # order hands the alias to the store password (Gradle's own check caught that once).
        order = [function.index(f'"{name}" to setting(') for name in (
            "nk.signing.storeFile or NK_ANDROID_SIGNING_STORE_FILE", "nk.signing.keyAlias or NK_ANDROID_SIGNING_KEY_ALIAS",
            "NK_ANDROID_SIGNING_STORE_PASSWORD", "NK_ANDROID_SIGNING_KEY_PASSWORD")]
        self.assertEqual(order, sorted(order))
        self.assertIn("val (store, alias, storePassword, keyPassword) = named.values.map { it!! }", function)
        # A password given as a property is refused, not ignored, so it is never silently on a
        # command line or in a properties file.
        self.assertRegex(function, r'for \(name in listOf\("nk\.signing\.storePassword", "nk\.signing\.keyPassword"\)\) \{\s*'
                                   r"require\(propertyOf\(name\) == null\)")
        # The record never prints a password or the alias.
        record = re.search(r"(?s)data class ReleaseSigning\(.*?\n\}", self._gradle())
        self.assertIsNotNone(record)
        assert record is not None
        self.assertIn('override fun toString(): String = "ReleaseSigning(storeFile=$storeFile, keyAlias=<set>, passwords=<set>)"',
                      record.group(0))

    def test_the_keystore_stays_outside_the_checkout_and_local_bundles_are_never_signed(self) -> None:
        function = self._function()
        self.assertIn("require(storeFile.isAbsolute)", function)
        self.assertIn("require(!storeFile.canonicalFile.toPath().startsWith(checkout.canonicalFile.toPath()))", function)
        self.assertIn("require(isFile(storeFile))", function)
        # No refusal prints a value it was given, the keystore's path included (review of #4213):
        # every message names settings only, so none interpolates a setting's value.
        messages = re.findall(r"(?s)require\(.*?\) \{(.*?)\n?\s*\}\n", function)
        self.assertEqual(len(messages), 6, messages)
        for message in messages:
            for value in ("store", "storeFile", "alias", "storePassword", "keyPassword", "checkout", "named", "it"):
                self.assertNotRegex(message, r"\$\{?" + value + r"\b", message)
        self.assertIn("require(localBundles.isEmpty())", function)
        self.assertIn("require(missing.isEmpty())", function)
        call = re.search(r"(?s)\nval releaseSigning: ReleaseSigning\? = releaseSigningFrom\((.*?)\n\) \{ it\.isFile \}", self._gradle())
        self.assertIsNotNone(call)
        assert call is not None
        self.assertIn('"nk.demos".takeIf { findProperty("nk.demos") != null }', call.group(1))
        self.assertIn('"nk.titles".takeIf { !(findProperty("nk.titles") as String?).isNullOrBlank() }', call.group(1))

    def test_gradle_checks_every_refusal_on_every_build(self) -> None:
        gradle = self._gradle()
        block = re.search(r"(?s)\n// Checked on every build, as the version scheme is\..*?\nrun \{\n(.*?)\n\}\n", gradle)
        self.assertIsNotNone(block, "the release signing self-check is gone")
        assert block is not None
        checks = block.group(1)
        # Off by default, on with all four, from the environment alone.
        self.assertIn("check(signing(emptyMap()).getOrThrow() == null)", checks)
        self.assertIn("check(signing(all).getOrThrow() == ReleaseSigning(", checks)
        self.assertIn("check(signing(environmentOnly).getOrNull()?.keyAlias == \"check-alias\")", checks)
        # Each refusal: one setting missing in turn, a password as a property, a keystore inside the
        # checkout, a relative path, a missing file and a local bundle; none repeats a secret.
        for case in ("all.keys.map { name -> all - name }",
                     'all + ("nk.signing.storePassword" to "check-store-secret")',
                     'all + ("nk.signing.keyPassword" to "check-key-secret")',
                     'all + ("nk.signing.storeFile" to File(repoRoot, "android/nk-release-check.keystore").path)',
                     'all + ("nk.signing.storeFile" to "nk-release-check.keystore")',
                     "signing(all, isFile = false)",
                     'signing(all, bundles = listOf("nk.demos"))',
                     "check((settings.values + repoRoot.path).none { message.contains(it) })"):
            self.assertIn(case, checks)

    def test_the_guides_name_the_settings_gradle_reads(self) -> None:
        gradle_names = set(re.findall(r"\b(nk\.signing\.[A-Za-z]+|NK_ANDROID_SIGNING_[A-Z_]+)\b", self._gradle()))
        refused = {"nk.signing.storePassword", "nk.signing.keyPassword"}
        self.assertEqual(gradle_names - refused, self.SETTINGS)
        for page in ("ANDROID_DEVELOPMENT.md", "RELEASE_SIGNING.md"):
            text = (ROOT / "docs" / page).read_text(encoding="utf-8")
            named = set(re.findall(r"\b(nk\.signing\.[A-Za-z]+|NK_ANDROID_SIGNING_[A-Z_]+)\b", text))
            with self.subTest(page=page):
                self.assertLessEqual(named, gradle_names, "the guide names a setting Gradle does not read")
            self.assertIn("app-release-unsigned.apk", text, page)
        guide = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        self.assertEqual(set(re.findall(r"\b(nk\.signing\.[A-Za-z]+|NK_ANDROID_SIGNING_[A-Z_]+)\b", guide)) - refused,
                         self.SETTINGS)
        self.assertIn("gradle -p android assembleRelease -Pnk.abis=arm64-v8a", guide)

    def test_no_workflow_holds_a_release_signing_setting(self) -> None:
        """The release key stays offline (#4004). Only the nightly signer has its own key."""
        for workflow in sorted((ROOT / ".github" / "workflows").glob("*.yml")):
            text = workflow.read_text(encoding="utf-8")
            with self.subTest(workflow=workflow.name):
                self.assertNotRegex(text, r"nk\.signing\.|NK_ANDROID_SIGNING_")
                if workflow.name == "nightly.yml":
                    text = re.sub(r"(?ms)^  sign_android:.*?(?=^  \w+:)", "", text)
                self.assertNotRegex(text, r"(?i:keystore)|apksigner\s+sign")

    @staticmethod
    def _section(text: str, heading: str) -> str:
        """The body of the Markdown section under `heading` (a whole heading line), up to the next
        heading of the same or a higher level."""
        level = len(heading) - len(heading.lstrip("#"))
        match = re.search(rf"(?ms)^{re.escape(heading)}\n(.*?)(?=^#{{1,{level}}} |\Z)", text)
        if match is None:
            raise AssertionError(f"no section {heading!r}")
        return match.group(1)

    @staticmethod
    def _asset_check_names(step: str, variables: Mapping[str, str]) -> list[str]:
        """The file names the one `--check-assets` command of a step passes, its PowerShell variables
        read from `variables` and its continuation lines joined."""
        commands = re.findall(r"(?m)^ *python tools/stage_install\.py --check-assets ((?:.*`\n)*.*)$", step)
        if len(commands) != 1:
            raise AssertionError(f"{len(commands)} --check-assets commands in the step, not 1")
        names = []
        for argument in commands[0].replace("`\n", " ").split():
            match = re.fullmatch(r'"?(\$[A-Za-z]+)([^"$]*)"?', argument)
            if match is None or match.group(1) not in variables:
                raise AssertionError(f"{argument!r} is not one of the release's files")
            names.append(variables[match.group(1)] + match.group(2))
        return names

    def _sign_the_apk(self) -> tuple[str, re.Match[str], re.Match[str]]:
        """'Sign the APK', its checksum recipe block (the whole block, the APK's name and the
        recipe's last two lines) and the guard block (whole) that checks the file the recipe wrote."""
        steps = self._section((ROOT / "docs" / "RELEASE_SIGNING.md").read_text(encoding="utf-8"), "### Sign the APK")
        block = re.search(r"(?m)^   ```powershell\n(   \$Apk = '([^']+)'\n   \$ApkHash = (.+)\n   (.+)\n)   ```$", steps)
        self.assertIsNotNone(block, "Sign the APK gives no command that writes the APK's checksum file")
        guards = [found for found in re.finditer(r"(?ms)^   ```powershell\n(.*?)^   ```$", steps)
                  if "Test-Path" in found.group(1) and "-cnotmatch" in found.group(1)]
        self.assertEqual(len(guards), 1, "Sign the APK has no guard after the checksum recipe")
        assert block is not None
        return steps, block, guards[0]

    def test_the_apk_checksum_guard_stops_in_powershell_7(self) -> None:
        """#4004: step 3's recipe and guard, run unchanged in PowerShell 7 on files made here. The
        guard passes the recipe's own file and stops, with its own message, on each file the
        owner must not sign: an APK missing under $Apk (step 2's --out mistyped, where the recipe
        writes a line with no hash), a line with no hash, a missing or empty checksum file, and
        another file's hash. Without pwsh this test is a visible skip, never a pass."""
        shell, reason = find_shell(*POWERSHELL_7)
        if shell is None:
            self.skipTest(reason)
        _, block, guard = self._sign_the_apk()
        name = block.group(2).replace("<version>", "0.1.0")
        recipe = textwrap.dedent(block.group(1)).replace("<version>", "0.1.0")
        # The guard runs whole inside try, so its message comes back on one line; the recipe runs
        # outside, as pasted, so its failures do not stop it before it writes the file.
        checked = f"try {{\n{textwrap.dedent(guard.group(1))}'GUARD PASSED'\n}} catch {{ 'GUARD STOPPED: ' + $_.Exception.Message }}\n"
        data = b"release apk bytes"
        digest = hashlib.sha256(data).hexdigest()
        missing, form = f"There is no file named {name} here.", (
            f"{name}.sha256 is not one line of a lower-case SHA-256, two spaces and the APK's name.")
        cases = (
            # (case, files made first, run the recipe before the guard, the guard's last line)
            ("the recipe's own file", {name: data}, True, "GUARD PASSED"),
            ("step 2's --out mistyped", {name.replace("0.1.0", "0.1.O"): data}, True, f"GUARD STOPPED: {missing}"),
            ("a line with no hash", {name: data, f"{name}.sha256": f"  {name}\r\n".encode()}, False, f"GUARD STOPPED: {form}"),
            ("no checksum file", {name: data}, False, f"GUARD STOPPED: There is no file named {name}.sha256 here."),
            ("an empty checksum file", {name: data, f"{name}.sha256": b""}, False, f"GUARD STOPPED: {form}"),
            ("another file's hash", {name: data, f"{name}.sha256": f"{hashlib.sha256(b'other').hexdigest()}  {name}\r\n".encode()},
             False, f"GUARD STOPPED: {name}.sha256 does not hold the SHA-256 of {name}."),
        )
        with tempfile.TemporaryDirectory() as temp:
            for index, (case, files, run_recipe, expected) in enumerate(cases):
                with self.subTest(case=case):
                    folder = Path(temp) / f"case{index}"
                    folder.mkdir()
                    for file, content in files.items():
                        (folder / file).write_bytes(content)
                    script = (recipe if run_recipe else f"$Apk = '{name}'\n") + checked
                    done = subprocess.run([shell, "-NoProfile", "-NonInteractive", "-Command", script], cwd=folder,
                                          env=shell_env(os.environ, Path(temp) / "home"), capture_output=True,
                                          encoding="utf-8", errors="replace", timeout=120)
                    printed = [line for line in done.stdout.splitlines() if line.strip()]
                    self.assertEqual(printed[-1:], [expected], done.stdout + done.stderr)
                    if expected == "GUARD PASSED":
                        self.assertEqual(done.stderr.strip(), "")
                        written = (folder / f"{name}.sha256").read_text(encoding="utf-8")
                        self.assertRegex(written, rf"\A{digest}  {re.escape(name)}\r?\n\Z")

    def test_the_owners_apk_steps_check_the_build_and_write_the_checksum_as_the_zips(self) -> None:
        """#4004: the owner's APK steps run the release build's own checks, write the APK's checksum
        file with the ZIP recipe's two lines (one lower-case SHA-256, two spaces, the file name alone),
        under the asset name the release contract and the player's updater use, and check the names
        of the release's whole list twice: before the checksum file is signed, and with the
        signatures before anything is attached."""
        steps, block, guard = self._sign_the_apk()
        self.assertIn("(ANDROID_DEVELOPMENT.md#the-release-apk), run its 16 KB check", steps)
        self.assertIn("(ANDROID_DEVELOPMENT.md#check-that-the-release-apk-is-reproducible)", steps)
        preview = (ROOT / "docs" / "PREVIEW_RELEASE.md").read_text(encoding="utf-8")
        recipe = re.search(r"(?m)^    \$AssetHash = (.+)\n    (\"\$AssetHash  .+)$", preview)
        self.assertIsNotNone(recipe, "PREVIEW_RELEASE.md no longer writes the ZIP's checksum file as this test reads it")
        assert recipe is not None
        # "$Asset" -> "$Apk" also turns the recipe's "$AssetHash" into "$ApkHash".
        self.assertEqual(block.group(3), recipe.group(1).replace("$Asset", "$Apk"))
        self.assertEqual(block.group(4), recipe.group(2).replace("$Asset", "$Apk"))
        self.assertIn("-Encoding utf8NoBOM", block.group(4))
        apk = block.group(2)

        # A guard runs after the recipe and before anything is checked or signed: when step 2's
        # --out name differs from $Apk, Get-FileHash fails and the recipe still writes a checksum
        # file with no hash, which both name checks pass. Its line pattern is applied here as
        # PowerShell's case-sensitive -cnotmatch applies it; test_the_apk_checksum_guard_stops_in_powershell_7
        # runs the block itself.
        self.assertLess(block.end(), guard.start())
        self.assertLess(guard.end(), steps.index("python tools/stage_install.py --check-assets"))
        self.assertLess(guard.end(), steps.index("Then sign"))
        self.assertIn("sign nothing", " ".join(steps[block.end():guard.start()].split()))
        name = apk.replace("<version>", "0.1.0")
        parts = re.search(r"-cnotmatch \('([^']+)' \+ \[regex\]::Escape\(\(Split-Path -Leaf \$Apk\)\) \+ '([^']+)'\)",
                          guard.group(1))
        self.assertIsNotNone(parts, "the guard no longer matches the checksum line as this test reads it")
        assert parts is not None
        pattern = parts.group(1) + re.escape(name) + parts.group(2)
        digest = hashlib.sha256(b"apk").hexdigest()
        for written in (f"{digest}  {name}\r\n", f"{digest}  {name}\n"):
            self.assertIsNotNone(re.search(pattern, written), repr(written))
        for wrong in (f"  {name}\r\n", f"{digest.upper()}  {name}\r\n", f"{digest} {name}\r\n",
                      f"{digest}  dist/{name}\r\n", f"{digest}  {name}\r\n{digest}  {name}\r\n", ""):
            self.assertIsNone(re.search(pattern, wrong), repr(wrong))
        self.assertIn(f"`{apk}`", self._section(preview, "## Release asset names"))
        updater = (ROOT / "src" / "player" / "update_check.c").read_text(encoding="utf-8")
        self.assertIn(f'"{apk.replace("<version>", "%s")}"', updater)
        self.assertIn("`nakagawa-recomp <version> android-arm64 apk checksum`", steps)
        self.assertIn("(PREVIEW_RELEASE.md#release-asset-names)", steps)

        # The release's other files, as the package step in PREVIEW_RELEASE.md names them.
        version = "0.1.0"
        defined = dict(re.findall(r'(?m)^\$(Zip|SourceZip) = Join-Path \$ArtifactRoot "([^"]+)"$', preview))
        self.assertEqual(sorted(defined), ["SourceZip", "Zip"])
        variables = {f"${name}": path.replace("$Version", version) for name, path in defined.items()}
        variables["$Apk"] = apk.replace("<version>", version)
        step3, step4 = (re.search(rf"(?ms)^{n}\. (.*?)(?=^{n + 1}\. |\Z)", steps) for n in (3, 4))
        self.assertIsNotNone(step3)
        self.assertIsNotNone(step4)
        assert step3 is not None and step4 is not None
        step3_text, step4_text = step3.group(1), step4.group(1)

        def codes(names: list[str]) -> set[str]:
            return {problem.split(":", 1)[0] for problem in stage_install.check_release_assets(names)}

        # Step 3 checks the whole list before the checksum file is signed: the list without any
        # signature passes, so a mistyped APK name is caught before an offline session, and the
        # step names the codes such a name gets.
        unsigned = self._asset_check_names(step3_text, variables)
        flat3 = " ".join(step3_text.split())
        self.assertLess(flat3.index("--check-assets"), flat3.index(f"Then sign `{apk}.sha256` twice"))
        self.assertEqual(stage_install.check_release_assets(unsigned), [])
        self.assertIn(f"{variables['$Apk']}.sha256", unsigned)
        self.assertEqual([name for name in unsigned if ".minisig" in name], [])
        for typo, code in ((apk.replace("<version>", "0.1.O"), "ASSET_NAME_UNKNOWN"),
                           (apk.replace("<version>", "0.1.1"), "ASSET_VERSION_MIXED")):
            mistyped = [name.replace(variables["$Apk"], typo) for name in unsigned]
            self.assertIn(code, codes(mistyped), typo)
            self.assertIn(f"`{code}`", step3_text)

        # Step 4 checks the same whole list with the signatures, and says what a run on the APK's
        # files alone reports: exactly the codes the asset check gives for them.
        signed = self._asset_check_names(step4_text, variables)
        self.assertEqual(stage_install.check_release_assets(signed), [])
        self.assertLessEqual(set(unsigned), set(signed))
        added = set(signed) - set(unsigned)
        self.assertTrue(all(name.endswith((".minisig", ".minisig2")) for name in added), added)
        apk_files = [f"{variables['$Apk']}{suffix}" for suffix in ("", ".sha256", ".sha256.minisig", ".sha256.minisig2")]
        self.assertLessEqual(set(apk_files), set(signed))
        alone = codes(apk_files)
        self.assertEqual(alone, {"ASSET_PLAYER_MISSING", "ASSET_SOURCE_MISSING"})
        for code in alone:
            self.assertIn(f"`{code}`", step4_text)
        self.assertIn("Then attach the APK", " ".join(step4_text.split()))


# The device scratch folder, kept out of literals: the publication audit reads a literal
# temporary-folder path as a local path.
SCRATCH = runner.DEVICE_SCRATCH_ROOT
DEVICE = f"{SCRATCH}/nk-test"


class FakeEmulator:
    """adb and an emulator with the app, as far as app-smoke asks (#4972). It answers in the forms adb
    and Android print, and its launcher follows the player's own steps, seen on the desktop player:
    Enter opens the only game, Enter asks to add its build with Cancel in focus, Tab moves to Add. A
    page that offers no build has Saves in focus: Enter opens the saves, and the next Enter Android's
    folder picker, as in the first hosted run. It assumes that a folder which adb made before the
    app's first start is closed to the app; whether Android does that is not known."""

    DISC = "ULUS99998"
    DATA_ROOT = "tests/fixtures/display_smoke"   # as assets/titles/display-smoke.json names it

    def __init__(self, *, boots: bool = True, abis: str = "x86_64,arm64-v8a", installed: bool = False,
                 tar_loses: str = "", tar_fails: bool = False, launcher: str = "", title: str = "", deaf_presses: int = 0,
                 test_left: bool = False,
                 covered: bool = False, adb_hangs: bool = False, picture_fails: int = 0, early_tabs: int = 0) -> None:
        self.boots, self.abis, self.installed, self.tar_loses = boots, abis, installed, tar_loses
        self.launcher, self.title, self.deaf_presses, self.covered = launcher, title, deaf_presses, covered
        self.adb_hangs, self.tar_fails, self.test_left = adb_hangs, tar_fails, test_left
        self.picture_fails, self.early_tabs = picture_fails, early_tabs
        self.late: tuple[float, dict[str, bytes]] = (0.0, {})  # what exec-in was fed, and when it is written
        self.now = 0.0
        self.private: dict[str, bytes] = {}
        self.pushed: list[str] = []
        self.keys: list[str] = []
        self.cases: list[str] = []
        self.test_installed = self.export_staged = False
        self.log: list[tuple[str, str, str]] = []  # (buffer, tag, text)
        self.page = "library"
        self.focus = "cancel"
        self.launcher_runs = False
        self.starts = 0
        self.app_folder = self.shell_folder = False  # who made the app's folder on the shared storage

    def pause(self, seconds: float) -> None:
        self.now += seconds

    @staticmethod
    def picture(*, drawn: bool) -> bytes:
        width, height = 8, 8
        pixels = [bytes((20, 24, 32, 255))] * (width * height)
        if drawn:
            pixels[4 * width + 4] = b"\xff" * 4
        return struct.pack("<IIII", width, height, 1, 1) + b"".join(pixels)

    def say(self, text: str, tag: str = "nakagawa", buffer: str = "main") -> None:
        self.log.append((buffer, tag, text))

    def start(self) -> str:
        if self.launcher == "crash":
            self.say(f"pid: 4242, tid: 4260, name: SDLThread  >>> {runner.APP_ID} <<<", "DEBUG", "crash")
        elif self.launcher == "hang":
            self.say(f"ANR in {runner.APP_ID} ({runner.LAUNCHER})", "ActivityManager", "system")
        elif self.launcher != "silent":
            self.launcher_runs, self.page = True, "library"
            self.starts += 1
            if self.launcher == "logs what the second start clears":
                self.say(f"no folder rights at start {self.starts}", "vold", "system")
            self.app_folder = self.app_folder or (not self.shell_folder and self.launcher != "no folder")
            self.say("[PLAYER] Log file: player-output.txt (earlier ones beside it, up to 4)")
            if self.launcher == "no frame":
                return "Status: ok\n"
            opens = {"setup": "setup", "nickname": "nickname_question"}.get(self.launcher, "library")
            self.say(f"[PLAYER] ANDROID_START page={opens} games=1 installed=0")
            if self.launcher != "no game":
                self.say(f"[PLAYER] ANDROID_GAME disc_id={self.DISC} build={self.build()}")
        return f"Starting: Intent {{ cmp={runner.LAUNCHER} }}\nStatus: ok\nWaitTime: 9000\nComplete\n"

    def build(self) -> str:
        """What the app finds of the export."""
        if self.launcher == "half a copy":
            return "missing_manifest"
        if self.launcher in ("no folder", "unreadable"):
            return self.launcher.replace(" ", "_")
        return "ready" if self.app_folder and len(self.pushed) == 2 else "empty"

    def press(self, key: str) -> None:
        self.keys.append(key)
        if self.covered:
            self.covered = key != "BACK"
        elif self.launcher == "deaf" or not self.launcher_runs:
            return
        elif self.deaf_presses:
            self.deaf_presses -= 1
        elif self.page == "question" and key == "TAB":
            self.early_tabs -= 1
            if self.early_tabs < 0:
                self.focus = "add"
        elif key == "ENTER":
            if self.page == "library":
                offered = self.build() == "ready" and self.launcher != "no offer"
                self.page = "title" if offered else "title, on Saves"
                self.say(f"[PLAYER] ANDROID_GAME_PAGE disc_id={self.DISC} build=checking")
                self.say(f"[PLAYER] ANDROID_GAME_PAGE disc_id={self.DISC} build={'offered' if offered else 'none'}")
            elif self.page == "title, on Saves":
                self.page = "saves"
            elif self.page == "saves":
                self.covered, self.page = True, "library"
            elif self.page == "title":
                if self.launcher == "never asks":
                    return
                self.page, self.focus = "question", "cancel"
                self.say(f"[PLAYER] ADD_BUILD_ASKED disc_id={self.DISC} replace=0")
            elif self.focus == "cancel" or self.launcher == "refuses":
                self.say("[PLAYER] ADD_BUILD_ANSWERED add=0")
                self.page = "title"
            else:
                self.say("[PLAYER] ADD_BUILD_ANSWERED add=1")
                data = f"Nakagawa/{self.DATA_ROOT}/"
                if self.launcher == "no data" or not any(name.startswith(data) for name in self.private):
                    self.page = "game data missing"   # the launcher's card, which no log line names
                    return
                self.page = "playing"
                self.play()

    def play(self) -> None:
        title = "nakagawa-title"
        self.say("TITLE_START library=/data/user/0/app/files/Nakagawa/packages/ULUS99998/libgame.so args=7")
        if self.title == "not loaded":
            return self.say("TITLE_LIBRARY_LOAD_FAILED library=libgame.so: the runtime did not start")
        self.say("BOOT_EVENT phase=guest_start mode=scheduler entry=0x08810000", title)
        if self.title == "crash":
            return self.say(f"name: SDLThread  >>> {runner.APP_ID}:title <<<", "DEBUG", "crash")
        if self.title == "no window":
            return self.say("BOOT_EVENT phase=stop reason=semantic-boundary boundary=window-unavailable", title)
        if self.title == "black":
            return None
        drawn = {"black by the processor": "cpu nonzero_pixels=0 total_pixels=130560",
                 "drawn by the processor": "cpu nonzero_pixels=9 total_pixels=130560"}
        self.say("BOOT_EVENT phase=first_frame source=" + drawn.get(self.title, "gpu presented=1"), title)
        if self.title == "endless":
            return None
        code = 3 if self.title == "code 3" else 0
        self.say(f"[PLAYER] Game process exited with code {code} (ran for 434 ms)")
        if self.title == "takes the launcher along":
            self.launcher_runs = False
        return None

    def run(self, command: list[str], **kwargs: Any) -> subprocess.CompletedProcess[bytes]:
        assert command[0] == "adb-test" and kwargs["timeout"] > 0, command  # no adb call without a bound
        status, answer = self.answer(command[1:], kwargs)
        return subprocess.CompletedProcess(command, status, answer.encode() if isinstance(answer, str) else answer, b"")

    def unpacked(self, data: bytes) -> dict[str, bytes]:
        files = {}
        with tarfile.open(fileobj=io.BytesIO(data)) as tar:
            for member in tar.getmembers():
                stream = tar.extractfile(member)
                assert stream is not None, member.name
                if member.name != self.tar_loses:
                    files[member.name] = stream.read()
        return files

    def answer(self, args: list[str], kwargs: dict[str, Any]) -> tuple[int, str | bytes]:
        if args[0] == "logcat":
            if "-c" in args:
                buffer = args[args.index("-b") + 1]
                self.log = [entry for entry in self.log if entry[0] != buffer]
                return 0, ""
            buffers = args[args.index("-b") + 1].split(",")
            tags = [tag.split(":")[0] for tag in args[args.index("-s") + 1:]] if "-s" in args else None
            return 0, "".join(f"12-24 03:20:00.000  4242  4260 I {tag}: {text}\n" for buffer, tag, text in self.log
                              if buffer in buffers and (tags is None or tag in tags))
        if args[0] == "install":
            if "-t" in args:
                self.test_installed = True
            if self.adb_hangs:
                raise subprocess.TimeoutExpired(args, kwargs["timeout"])
            return 0, "Success\n"
        if args[0] == "push":
            if "smokeprobe" not in args[2]:
                self.pushed.append(args[2])
            return 0, ""
        if args[0] == "exec-in":
            # adb ends once the input is sent; the device's command goes on and its status is lost.
            self.late = (self.now + 3, self.unpacked(kwargs["input"]))
            return 0, ""
        if args[0] == "exec-out" and "-p" in args and self.picture_fails:
            self.picture_fails -= 1
            return 1, "screencap: no picture"
        if args[0] == "exec-out":
            return 0, b"\x89PNG" if "-p" in args else self.picture(drawn=self.launcher != "flat")
        assert args[0] == "shell" and len(args) == 2, args
        words = args[1].split()
        if words[:2] == ["run-as", runner.APP_ID + ".test"]:
            assert self.test_installed
            if words[2] == "mkdir":
                return 0, ""
            assert words[2] == "tar"
            assert self.unpacked(kwargs["input"]) == {"game.nkandroid": b"one export"}
            self.export_staged = True
            return 0, ""
        if words[:3] == ["run-as", runner.APP_ID, "tar"]:
            if self.tar_fails:
                return 1, "tar: write error: No space left on device"
            self.private.update(self.unpacked(kwargs["input"]))
            return 0, ""
        if words[0] == "getprop":
            return 0, {"sys.boot_completed": "1" if self.boots else "", "ro.product.cpu.abilist": self.abis}.get(
                words[1], "17") + "\n"
        if words[0] == "pm":
            listed = (["package:android"] + [f"package:{runner.APP_ID}"] * self.installed
                      + [f"package:{runner.APP_ID}.test"] * self.test_left)
            return 0, "\n".join(name for name in listed if words[-1] in name) + "\n"
        if words[:3] == ["run-as", runner.APP_ID, "sha256sum"]:
            if self.now >= self.late[0]:
                self.private.update(self.late[1])
            data = self.private.get(words[3].removeprefix("files/"))
            return (1, "") if data is None else (0, f"{hashlib.sha256(data).hexdigest()}  {words[3]}\n")
        if words[:2] == ["am", "instrument"]:
            assert self.export_staged and not self.pushed
            assert words[2:5] == ["-w", "-e", "scenario"]
            assert words[-1] == f"{runner.APP_ID}.test/{runner.APP_NAMESPACE}.PickerTest"
            case = words[5]
            self.cases.append(case)
            if self.launcher == "instrument timeout":
                raise subprocess.TimeoutExpired(args, kwargs["timeout"])
            if self.launcher == "instrument crash":
                return 0, "INSTRUMENTATION_FAILED: process crashed"
            if self.launcher == "no verdict":
                return 0, "INSTRUMENTATION_CODE: -1"
            if self.launcher == "ended early":   # a verdict, but another code than Activity.RESULT_OK
                return 0, f"INSTRUMENTATION_RESULT: passed={case}\nINSTRUMENTATION_CODE: 0\n"
            if case == "add" and self.launcher != "no unpack":
                self.pushed = ["packages", "title-input-identities"]
            return 0, f"INSTRUMENTATION_RESULT: passed={case}\nINSTRUMENTATION_CODE: -1\n"
        if words[:2] == ["am", "force-stop"]:
            self.launcher_runs = self.launcher == "stays"
            return 0, ""
        if words[0] == "am":
            return 0, self.start()
        if words[0] == "ls":
            return (0, f"{words[2]}\n") if self.app_folder and words[1] == "-d" else (1, "")
        if words[0] == "pidof":
            return (0, "4242\n") if self.launcher_runs else (1, "")
        if words[0] == "input":
            self.press(words[2].removeprefix("KEYCODE_"))
            return 0, ""
        if words[0] == "dumpsys":
            window = "com.android.documentsui/.picker.PickActivity" if self.covered else runner.LAUNCHER
            return 0, f"  mCurrentFocus=Window{{1a2b3c u0 {window}}}\n"
        assert "mkdir" in words, words
        self.shell_folder = self.shell_folder or (
            "run-as" not in words and "smokeprobe" not in args[1] and not self.app_folder)
        return 0, ""


class AndroidDeviceTestRunnerTests(unittest.TestCase):
    """tools/android_test_runner.py, the CTest emulator that runs the native tests on a device."""

    def test_device_omissions_reach_ctest(self):
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        for name in ("package_builder_test", "data_migrate_test"):
            with self.subTest(name=name):
                self.assertRegex(cmake, rf"set_tests_properties\({name} PROPERTIES [^)]*SKIP_RETURN_CODE 77")
        builder = (ROOT / "tests/native/test_package_builder.c").read_text(encoding="utf-8")
        cc = shutil.which("gcc") or shutil.which("clang")
        if not cc:
            self.skipTest("TOOLCHAIN_MISSING: needs a C compiler")
        # Run the Android branches of main with the platform-specific tests left out.
        helper = builder[builder.index("static int s_not_run_checks;"):builder.index("static char *copy_env_value")]
        calls = builder[builder.index("    test_progress_line_parsing();"):]
        calls = re.sub(r"^    (?:test_\w+|native_test_assert_real_config_untouched)\(\);$", "", calls, flags=re.M)
        exe = self.tmp / "omissions.exe"
        # MinGW's own headers refuse to work without _WIN32, so they come first.
        android = "#include <stdio.h>\n#undef _WIN32\n#undef _WIN64\n#undef __ANDROID__\n#define __ANDROID__ 1\n"
        subprocess.run([cc, "-xc", "-", "-o", exe], input=android + helper + "int main(void) {\n" + calls,
                       check=True, text=True)
        result = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(result.returncode, 77, result.stdout)
        self.assertIn("18 checks NOT_RUN", result.stdout)
        self.assertEqual(len(set(result.stdout.splitlines())), 19)
        self.assertNotIn("ALL PACKAGE BUILDER TESTS PASSED", result.stdout)

        # Both Windows-only build checks are also absent under adb.
        player = (ROOT / "tests/native/test_player_state.c").read_text(encoding="utf-8")
        helper = player.split("static int s_cases_not_run = 0;", 1)[1].split("\n}", 1)[0]
        calls = "\n".join(player.split("static void " + name + "(", 1)[1].split("\n}", 1)[0]
                          .rsplit("#else", 1)[1].split("#endif", 1)[0] for name in (
                              "test_release_install_build_starts_no_outside_python",
                              "test_semicolon_data_folder_downloaded_tools_refused"))
        summary = player[player.index("    if (s_cases_not_run > 0) {"):].split("\n}", 1)[0]
        probe = ('#include <stdio.h>\n#define CASE_NOT_RUN_MARK "NOT_RUN: "\n'
                 'static int s_cases_not_run, s_cases_left_out;\n' + helper + '\n}\n'
                 'int main(void) { const char *self_executable = "player";\n' + calls + summary + '\n}\n')
        subprocess.run([cc, "-xc", "-", "-o", exe], input=probe, check=True, text=True)
        result = subprocess.run([exe], capture_output=True, text=True)
        self.assertEqual(result.returncode, 77, result.stdout)
        self.assertIn("2 case(s) did not run", result.stdout)
        self.assertIn("release-install Python", result.stdout)
        self.assertIn("semicolon data folder", result.stdout)

    def setUp(self) -> None:
        self.tmp = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.source = self.tmp / "src"
        self.binary = self.source / "build" / "android-arm64-ctest"
        self.binary.mkdir(parents=True)
        self.device = runner.checked_device_dir(DEVICE)
        self.paths = runner.PathMap(self.device, str(self.source), str(self.binary))

    def test_device_dir_must_be_under_the_shell_scratch_area(self) -> None:
        self.assertEqual(str(self.device), DEVICE)
        for bad in (str(SCRATCH), f"{SCRATCH}/../app", "/sdcard/nk", f"{SCRATCH}/nk"[1:],
                    # What Git Bash makes of a device path without MSYS_NO_PATHCONV=1.
                    f"C:/Program Files/Git{SCRATCH}/nk"):
            with self.subTest(bad=bad), self.assertRaises(runner.RunnerError):
                runner.checked_device_dir(bad)

    def test_trees_map_to_their_device_copies_binary_tree_first(self) -> None:
        self.assertEqual(str(self.paths.map(str(self.binary))), f"{DEVICE}/work")
        self.assertEqual(str(self.paths.map(str(self.binary / "build" / "x.bin"))),
                         f"{DEVICE}/work/build/x.bin")
        self.assertEqual(str(self.paths.map(str(self.source / "assets" / "fonts"))),
                         f"{DEVICE}/src/assets/fonts")
        self.assertIsNone(self.paths.map(str(self.tmp / "elsewhere")))
        self.assertIsNone(self.paths.map(str(self.tmp / "src-other" / "a")))
        self.assertEqual(self.paths.map_value("--check"), "--check")

    def test_the_part_below_a_tree_keeps_its_case(self) -> None:
        # The device's file system is case-sensitive; the files are synced under their real names.
        font = self.source / "assets" / "fonts" / "UI" / "NotoSans-Regular.ttf"
        self.assertEqual(str(self.paths.map(str(font))),
                         f"{DEVICE}/src/assets/fonts/UI/NotoSans-Regular.ttf")
        self.assertEqual(self.paths.map_value(str(self.binary / "build" / "Out.bin")),
                         f"{DEVICE}/work/build/Out.bin")
        if os.name == "nt":
            # Windows paths are case-insensitive: a root spelled in another case is still the tree.
            self.assertEqual(str(self.paths.map(os.path.join(str(self.source).upper(), "assets", "Fonts"))),
                             f"{DEVICE}/src/assets/Fonts")

    def test_remote_script_maps_cwd_args_and_test_environment(self) -> None:
        env = {"NK_TEST_SCRATCH_DIR": str(self.binary / "build"), "SR_GESTAT": "1",
               "NK_ADB": "C:/sdk/adb.exe", "PATH": "C:/Windows"}
        script = runner.remote_run_script(self.device, self.paths, str(self.source), "test_x",
                                          ["--input", str(self.source / "fixtures" / "a b")], env)
        self.assertEqual(
            script,
            f"mkdir -p {DEVICE}/src && cd {DEVICE}/src && "
            f"env TMPDIR={DEVICE}/tmp NK_TEST_SCRATCH_DIR={DEVICE}/work/build SR_GESTAT=1 "
            f"{DEVICE}/bin/test_x --input '{DEVICE}/src/fixtures/a b'")

    def test_a_working_directory_outside_both_trees_is_refused(self) -> None:
        with self.assertRaises(runner.RunnerError):
            runner.remote_run_script(self.device, self.paths, str(self.tmp), "test_x", [], {})

    def test_run_pushes_runs_and_returns_the_device_exit_status(self) -> None:
        exe = self.binary / "test_x"
        exe.write_bytes(b"\x7fELF")
        calls: list[list[str]] = []

        def fake_run(cmd, check=False, **kwargs):  # noqa: ANN001
            calls.append(list(cmd))
            rc = 77 if cmd[1] == "shell" and "cd " in cmd[2] else 0
            return subprocess.CompletedProcess(cmd, rc, stdout="", stderr="")

        cwd = os.getcwd()
        os.chdir(self.binary)
        try:
            with mock.patch.dict(os.environ, {"NK_ADB": "adb-test"}), \
                    mock.patch.object(runner.subprocess, "run", fake_run):
                rc = runner.main(["run", "--device-dir", str(self.device), "--source-root",
                                  str(self.source), "--binary-root", str(self.binary), "--",
                                  str(exe), "--check"])
        finally:
            os.chdir(cwd)
        self.assertEqual(rc, 77)  # a device SKIP stays a SKIP; nothing is turned into a pass
        self.assertEqual(calls[0], ["adb-test", "push", str(exe), f"{DEVICE}/bin/test_x"])
        self.assertEqual(calls[1], ["adb-test", "shell", f"chmod 755 {DEVICE}/bin/test_x"])
        self.assertTrue(calls[2][2].endswith(f"{DEVICE}/bin/test_x --check"))
        self.assertIn(f"cd {DEVICE}/work &&", calls[2][2])

    # -- app-smoke (#4972): the app itself on an emulator, here on a fake one -------------------

    def _payload(self) -> Path:
        """A payload as the export route's test writes one, from a small PC data folder and export."""
        user, export = self.tmp / "user", self.tmp / "export"
        (user / "experimental" / FakeEmulator.DISC).mkdir(parents=True)
        (user / "experimental" / FakeEmulator.DISC / "profile.json").write_text("{}", encoding="utf-8")
        (user / "library.json").write_text(json.dumps({"schema_version": 1, "games": [
            {"disc_id": FakeEmulator.DISC, "iso_path": "/pc/game.iso", "is_experimental": True},
            {"disc_id": "TEST00001", "iso_path": "/pc/other.iso"}]}), encoding="utf-8")
        for folder, name in (("packages", "package.json"), ("title-input-identities", "title-input-identity.json")):
            (export / folder / FakeEmulator.DISC).mkdir(parents=True)
            (export / folder / FakeEmulator.DISC / name).write_text("{}", encoding="utf-8")
        (export / "packages" / FakeEmulator.DISC / "title-manifest.json").write_text(
            json.dumps({"filesystem": {"data_root": FakeEmulator.DATA_ROOT}}), encoding="utf-8")
        (export / f"{FakeEmulator.DISC}.nkandroid").write_bytes(b"one export")
        (self.tmp / "pc.iso").write_bytes(b"a disc image")
        payload = self.tmp / "payload"
        runner.write_smoke_payload(payload, user, export, self.tmp / "pc.iso", FakeEmulator.DISC)
        return payload

    def _smoke(self, device: FakeEmulator, payload: Path, *, picker: bool = False) -> tuple[int, str, str]:
        """app-smoke's exit status and output against the fake emulator, on its clock."""
        apk = self.tmp / "app-debug.apk"
        apk.write_bytes(b"an apk")
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.dict(os.environ, {"NK_ADB": "adb-test"}), \
                mock.patch.object(runner.subprocess, "run", device.run), \
                mock.patch.object(runner, "time", types.SimpleNamespace(
                    monotonic=lambda: device.now, sleep=device.pause)), \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            command = ["app-smoke"]
            if picker:
                test = self.tmp / "app-debug-androidTest.apk"
                test.write_bytes(b"test APK")
                command = ["picker-smoke", "--test-apk", str(test)]
            status = runner.main([*command, "--apk", str(apk), "--payload", str(payload),
                                  "--artifacts", str(self.tmp / "artifacts")])
        return status, out.getvalue(), err.getvalue()

    def test_the_payload_puts_one_game_and_its_export_where_the_app_reads_them(self) -> None:
        payload = self._payload()
        self.assertEqual(sorted(path.relative_to(payload).as_posix() for path in payload.rglob("*") if path.is_file()),
                         ["Nakagawa/config/settings.json", "Nakagawa/experimental/ULUS99998/profile.json",
                          "Nakagawa/game.iso", "Nakagawa/library.json",
                          "Nakagawa/tests/fixtures/display_smoke/README.txt",
                          "ULUS99998.nkandroid", "package-import/packages/ULUS99998/package.json",
                          "package-import/packages/ULUS99998/title-manifest.json",
                          "package-import/title-input-identities/ULUS99998/title-input-identity.json", "smoke.json"])
        library = json.loads((payload / "Nakagawa" / "library.json").read_text(encoding="utf-8"))
        self.assertEqual(library["games"], [{"disc_id": "ULUS99998", "is_experimental": True, "iso_path":
                                             f"/data/user/0/{runner.APP_ID}/files/Nakagawa/game.iso"}])
        # A question of the first start would take the smoke's Enter, and some begin on Yes. The launcher
        # keeps each answer as <name>_asked, so a new question fails here until the payload answers it.
        settings = json.loads((payload / "Nakagawa" / "config" / "settings.json").read_text(encoding="utf-8"))
        kept = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        questions = set(re.findall(r'\\"(\w+_asked)\\": %s', kept))
        self.assertLessEqual({"nickname_asked", "update_question_asked"}, questions)
        self.assertEqual({name: settings.get(name) for name in questions}, dict.fromkeys(questions, True))
        self.assertNotIn("check_updates_at_start", settings)

    def test_app_smoke_imports_plays_and_sees_the_first_frame(self) -> None:
        """The whole route, with a launcher that is slow to take the first presses, a file picker that
        came up over it, and the build's question, which starts on Cancel."""
        for name, options in (("as expected", {}), ("slow launcher", {"deaf_presses": 2}),
                              ("another window over the launcher", {"covered": True}),
                              ("pictures that fail", {"picture_fails": 3}), ("a Tab that came too early", {"early_tabs": 1}),
                              ("a log that the second start clears", {"launcher": "logs what the second start clears"}),
                              ("a picture without a graphics card", {"title": "drawn by the processor"})):
            with self.subTest(name):
                shutil.rmtree(self.tmp / "payload", True)
                for folder in ("user", "export"):
                    shutil.rmtree(self.tmp / folder, True)
                device = FakeEmulator(**options)
                payload = self._payload()
                status, out, err = self._smoke(device, payload)
                self.assertEqual((status, err), (0, ""), out)
                self.assertIn("the game drew its first frame", out)
                self.assertIn("PASS: the game ended by itself with code 0", out)
                # The game reached the private folder as the app's user, the export the inbox.
                self.assertEqual(device.private["Nakagawa/game.iso"], b"a disc image")
                self.assertEqual(device.pushed, [
                    f"/sdcard/Android/data/{runner.APP_ID}/files/package-import/packages/",
                    f"/sdcard/Android/data/{runner.APP_ID}/files/package-import/title-input-identities/"])
                self.assertEqual(device.keys[-2:], ["TAB", "ENTER"])
                self.assertEqual("BACK" in device.keys, "covered" in options)
                self.assertEqual(device.starts, 2, "the app makes its own folder before the build is copied")
                pictures = sorted(path.name for path in (self.tmp / "artifacts").iterdir())
                if "picture_fails" in options:
                    self.assertEqual(out.count("no picture 0"), 3)
                    self.assertEqual(pictures[0][:2], "04")
                else:
                    self.assertEqual(pictures[:3], [
                        "01-first-start.png", "02-library.png",
                        "03-closed-a-window.png" if "covered" in options else "03-game-page.png"])
                self.assertLess({"last-screen.png", "logcat.txt", "logcat-first.txt", "folders.txt", "folders-first.txt",
                                 "folders-copied.txt"}, set(pictures))
                if name.startswith("a log"):
                    first = (self.tmp / "artifacts" / "logcat-first.txt").read_text(encoding="utf-8")
                    self.assertIn("no folder rights at start 1", first)
                shutil.rmtree(self.tmp / "artifacts")

    def test_app_smoke_fails_by_name_and_shows_the_last_log_lines(self) -> None:
        """Each way the app can fail ends the smoke with exit status 2, the reason last, and the log's
        last lines before it; a wait ends at its bound."""
        cases: tuple[tuple[dict[str, Any], str], ...] = (
            ({"boots": False}, "no started Android within 600 s"),
            ({"abis": "x86_64"}, "this device runs x86_64, not the APK's arm64-v8a"),
            ({"installed": True}, "is already installed"),
            ({"test_left": True}, "is already installed"),
            ({"tar_loses": "Nakagawa/game.iso"}, "Nakagawa/game.iso did not reach the app's folder whole"),
            ({"tar_fails": True}, "failed (1): tar: write error: No space left on device"),
            ({"launcher": "silent"}, "no line of the launcher within 180 s"),
            ({"launcher": "no frame"}, "no first frame of the launcher within 180 s"),
            ({"launcher": "setup"}, "the first-run setup is open"),
            ({"launcher": "nickname"}, "the nickname question is open"),
            ({"launcher": "no game"}, "the game isn't in the library"),
            ({"launcher": "stays"}, "no end of the launcher within 15 s"),
            ({"launcher": "no folder"}, "the app did not make its folder /sdcard/Android/data/"),
            ({"launcher": "unreadable"}, "the app cannot use the build that was copied to it: unreadable"),
            ({"launcher": "half a copy"}, "the app cannot use the build that was copied to it: missing_manifest"),
            ({"launcher": "no offer"}, "the game's page does not offer the build (none)"),
            ({"launcher": "never asks"}, "the launcher never asked to add the build"),
            ({"launcher": "crash"}, "the app crashed:"),
            ({"launcher": "hang"}, "the app stopped answering:"),
            ({"launcher": "deaf"}, "the game's page did not open"),
            ({"launcher": "flat"}, "no drawn launcher (the screen has one colour) within 15 s"),
            ({"launcher": "refuses"}, "the build was not added"),
            ({"launcher": "no data"}, "Add was chosen, and its last screen says why"),
            ({"title": "crash"}, "the app crashed:"),
            ({"title": "not loaded"}, "the app stopped by name: "),
            ({"title": "no window"}, "boundary=window-unavailable"),
            ({"title": "black"}, "no first frame of the game within 180 s"),
            ({"title": "black by the processor"}, "no first frame of the game within 180 s"),
            ({"title": "endless"}, "no end of the game in the launcher's log within 120 s"),
            ({"title": "code 3"}, "the game ended with code 3"),
            ({"title": "takes the launcher along"}, "the launcher process 4242 ended"),
            ({"adb_hangs": True}, "gave no answer in 300 s"),
        )
        payload = self._payload()
        for options, reason in cases:
            with self.subTest(**options):
                device = FakeEmulator(**options)
                status, out, err = self._smoke(device, payload)
                self.assertEqual(status, 2, out + err)
                self.assertNotIn("PASS", out)
                self.assertIn(reason, err)
                self.assertIn("the last log lines about the app:", err)
                self.assertGreater(err.rindex(reason), err.index("the last log lines about the app:"))
                if "title" in options:
                    self.assertIn("TITLE_START library=", err)
                if options.get("launcher") in ("setup", "nickname", "no game", "half a copy"):
                    self.assertEqual(device.keys, [], "no key before the library, the game and its build are there")

    def test_picker_smoke_requires_every_answer_and_a_playable_import(self) -> None:
        payload = self._payload()
        device = FakeEmulator()
        status, out, err = self._smoke(device, payload, picker=True)
        self.assertEqual((status, err), (0, ""), out)
        self.assertEqual(device.cases, ["cancel", "unreadable", "revoked", "add"])
        self.assertIn("the game drew its first frame", out)
        self.assertEqual(device.starts, 1)
        self.assertTrue((self.tmp / "artifacts" / "revoked.txt").is_file())
        for failure, reason in (("instrument crash", "process crashed"), ("instrument timeout", "gave no answer"),
                                ("no verdict", "picker cancel failed"), ("ended early", "picker cancel failed"),
                                ("no unpack", "empty")):
            with self.subTest(failure):
                status, _, err = self._smoke(FakeEmulator(launcher=failure), payload, picker=True)
                self.assertEqual(status, 2)
                self.assertIn(reason, err)

    def test_the_smokes_waits_fit_the_limits_of_their_steps(self) -> None:
        """A step of ci.yml ends its smoke at a limit, and would take the reason and the pictures with it."""
        both = (runner.BOOT_SECONDS + runner.INSTALL_SECONDS + runner.START_SECONDS + 4 * runner.PRESS_SECONDS
                + 3 * runner.PAGE_SECONDS + runner.IMPORT_SECONDS + runner.FRAME_SECONDS + runner.END_SECONDS)
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        for name, more in (
                ("Import and play the test game in the app", runner.START_SECONDS + 2 * runner.PRESS_SECONDS),
                ("Add the build through Android's file picker",
                 runner.INSTALL_SECONDS + 4 * (runner.START_SECONDS + runner.IMPORT_SECONDS))):
            with self.subTest(step=name):
                limit = re.match(r"\s+timeout-minutes: (\d+)\n", workflow.split(f"- name: {name}\n", 1)[1])
                assert limit is not None
                self.assertLessEqual(both + more, (int(limit[1]) - 1) * 60)

    def test_a_flat_or_malformed_screen_is_no_picture(self) -> None:
        self.assertTrue(runner.flat_picture(FakeEmulator.picture(drawn=False)))
        self.assertFalse(runner.flat_picture(FakeEmulator.picture(drawn=True)))
        for raw in (b"", b"\x00" * 16, FakeEmulator.picture(drawn=True)[:-1]):
            with self.subTest(size=len(raw)), self.assertRaises(runner.RunnerError):
                runner.flat_picture(raw)

    def test_the_lines_app_smoke_waits_for_are_the_apps_own(self) -> None:
        """A line the smoke reads that the app no longer writes would only show as a bound reached on a
        nightly run, so each is held to its source here, with the names of the folders it writes."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        sources = {
            java / "LauncherActivity.java": (f'"{runner.TITLE_START_LINE}"', f'getExternalFilesDir("{runner.INBOX_FOLDER}")'),
            java / "NakagawaHost.java": (f'TAG = "{runner.LOG_TAGS[0]}"', '"BUNDLED_FILES_UNPACK_FAILED ',
                                         f'"{runner.PLAYER_FOLDER}"'),
            java / "TitleActivity.java": ('"TITLE_LIBRARY_LOAD_FAILED ', '"TITLE_ACTIVITY refused ', '"TITLE_MAIN_NOT_RUN '),
            ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c": (f'"{runner.LOG_TAGS[1]}"',),
            ROOT / "src" / "core" / "nk_platform_posix.c": (f'"{runner.PLAYER_LINE}Log file: ',),
            ROOT / "src" / "player" / "player_state.c": (
                f'"{runner.QUESTION_LINE}%s', f'"{runner.EXIT_LINE}%d', f'"{runner.START_LINE}%s games=%d', f'"{runner.ANSWER_LINE}%d',
                f'"{runner.GAME_LINE}%s build=%s', '] = "ready"', ': "library";',
                *(f'"{page}"' for page in runner.START_PAGES)),
            ROOT / "src" / "player" / "ui" / "player_ui_nk.c": ('"[PLAYER] ANDROID_GAME_PAGE %s', '"disc_id=%s build=%s"', '"offered"'),
            ROOT / "src" / "player" / "player_state.h": ("#define NK_PLAYER_SETTINGS_SCHEMA_VERSION 2\n",),
            ROOT / "src" / "rt" / "gui.c": ('"BOOT_EVENT phase=stop ',),
        }
        for path, texts in sources.items():
            text = path.read_text(encoding="utf-8")
            for wanted in texts:
                with self.subTest(source=path.name, text=wanted):
                    self.assertIn(wanted, text)
        gradle = (ROOT / APK_GRADLE).read_text(encoding="utf-8")
        self.assertIn(f'namespace = "{runner.APP_NAMESPACE}"', gradle)
        self.assertIn(f'applicationId = if (nightly == null) "{runner.APP_NAMESPACE}" else "{runner.APP_NAMESPACE}.nightly"',
                      gradle)
        self.assertEqual(runner.LAUNCHER, f"{runner.APP_ID}/{runner.APP_NAMESPACE}.LauncherActivity")
        # The first-frame record is the one the app itself takes for a frame (TitleLibrary.Startup), but for
        # a black picture drawn by the processor, which the app takes and the smoke doesn't.
        library = (java / "TitleLibrary.java").read_text(encoding="utf-8")
        self.assertIn("phase=first_frame source=(gpu presented=1|cpu nonzero_pixels=[0-9]+ total_pixels=[0-9]+)", library)
        self.assertEqual(runner.FIRST_FRAME.pattern.replace("(?:", "(").replace("=[1-9][0-9]*", "=[0-9]+"),
                         "BOOT_EVENT phase=first_frame source=(gpu presented=1|cpu nonzero_pixels=[0-9]+ total_pixels=[0-9]+)")

    def test_cmake_wires_the_runner_as_the_cross_compiling_emulator(self) -> None:
        cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.assertIn('"${CMAKE_CURRENT_SOURCE_DIR}/tools/android_test_runner.py" run', cmake)
        self.assertIn('set(NK_TEST_BUILD_ROOT "${NK_ANDROID_TEST_DIR}/work/build")', cmake)
        self.assertIn("FIXTURES_SETUP nk_android_device", cmake)
        self.assertIn("FIXTURES_REQUIRED nk_android_device", cmake)
        # Compiled-in scratch paths follow the device copy instead of naming the host tree.
        self.assertNotIn('SR_SELFTEST_BUILD_ROOT="${CMAKE_CURRENT_BINARY_DIR}/build"', cmake)
        # Linking the core on Android needs liblog (nk_platform_posix.c's log redirection).
        self.assertRegex(cmake, r"elseif\(ANDROID\)\s*\n(?:\s*#.*\n)*\s*target_link_libraries\("
                                r"nakagawa_core PUBLIC log\)")
        # Release-type configurations would otherwise compile every assert() away.
        self.assertIn("target_compile_options(${nk_target} PRIVATE -UNDEBUG)", cmake)
        for test in ("sr_coro_test", "fp_convert_test", "ge_float24_test", "ge_raster_ref_test"):
            self.assertIn(f"add_test(NAME {test} ", cmake)
        # macOS uses the stack-switch backend by default, so its coroutine test is defined
        # everywhere. The separate assembly test stays off macOS.
        self.assertRegex(cmake, r"(?m)^add_executable\(test_sr_coro ")
        self.assertRegex(cmake, r"if\(NOT WIN32 AND NOT ANDROID AND NOT APPLE\n"
                                r"\s*AND CMAKE_SYSTEM_PROCESSOR [^\n]*\n"
                                r"(?:\s*#.*\n)*\s*add_executable\(test_sr_coro_asm ")


class AndroidMakeTargetTests(unittest.TestCase):
    """NK_TARGET=android: the package route's Make build links a title as the library
    TitleActivity loads, on the device or cross from a PC (#360). A dry run (make -n) of the
    compile goal over an empty pregenerated title needs no compiler or SDK."""

    make: str | None
    root: Path
    sdl: Path
    ttf_include: Path
    build_dir: Path
    android_out: str

    @classmethod
    def setUpClass(cls) -> None:
        cls.make = shutil.which("mingw32-make") or shutil.which("make")
        if not cls.make:
            raise unittest.SkipTest("GNU Make is required")
        scratch = tempfile.TemporaryDirectory(prefix="nk-android-make-")
        cls.addClassCleanup(scratch.cleanup)
        cls.root = Path(scratch.name)
        cls.sdl = cls.root / "sdl"
        (cls.sdl / "include" / "SDL3").mkdir(parents=True)
        (cls.sdl / "include" / "SDL3" / "SDL_version.h").write_text(
            "#define SDL_MAJOR_VERSION   3\n#define SDL_MINOR_VERSION   4\n"
            "#define SDL_MICRO_VERSION   18\n", encoding="ascii")
        (cls.sdl / "lib").mkdir()
        (cls.sdl / "lib" / "libSDL3.so").write_bytes(b"")
        # The pinned checkouts sit side by side (<deps>/SDL/include, <deps>/SDL_ttf/include).
        cls.ttf_include = cls.root / "SDL_ttf" / "include"
        (cls.ttf_include / "SDL3_ttf").mkdir(parents=True)
        for header in ("SDL_ttf.h", "SDL_textengine.h"):
            (cls.ttf_include / "SDL3_ttf" / header).write_bytes(b"")
        cls.build_dir = cls.root / "build" / "demo"
        cls.build_dir.mkdir(parents=True)
        for name in ("demo_recomp.c", "demo_recomp_0.c", "demo_recomp_funcs.h"):
            (cls.build_dir / name).write_bytes(b"")
        # One Android dry run serves every test that reads it (each run parses the whole
        # Makefile, about 15 s).
        proc = cls._dry_run("compile", *cls._android_overrides())
        if proc.returncode != 0:
            raise AssertionError(proc.stdout[-2000:] + proc.stderr[-2000:])
        cls.android_out = proc.stdout

    @classmethod
    def _android_overrides(cls) -> tuple[str, ...]:
        return ("NK_TARGET=android", "CC=aarch64-linux-android29-clang",
                f"ANDROID_SDL3_INCLUDE={(cls.sdl / 'include').as_posix()}",
                f"ANDROID_SDL3_LIBDIR={(cls.sdl / 'lib').as_posix()}")

    @classmethod
    def _dry_run(cls, goal: str, *overrides: str) -> subprocess.CompletedProcess[str]:
        env = _isolated_make_environment(os.environ)
        return subprocess.run(
            [cast_str(cls.make), "-n", "--no-print-directory", goal,
             f"PYTHON={Path(sys.executable).as_posix()}", "GAME_NAME=demo",
             "NK_AOT_PREGENERATED=1", f"BUILD_ROOT={(cls.root / 'build').as_posix()}",
             f"LOG_DIR={(cls.root / 'logs').as_posix()}",
             f"BUILD_DIR={cls.build_dir.as_posix()}", *overrides],
            cwd=ROOT, env=env, capture_output=True, text=True, timeout=300, check=False)

    def _android_dry_run(self) -> str:
        return self.android_out

    def test_the_title_links_as_the_library_title_activity_loads(self) -> None:
        out = self._android_dry_run()
        library = f"{self.build_dir.as_posix()}/libdemo.so"
        link = next((line for line in out.splitlines() if f"-o {library}" in line), None)
        self.assertIsNotNone(link, "the compile goal links no libdemo.so")
        link_words = str(link).split()
        # The same four wraps as android/app/CMakeLists.txt: without atexit, the runtime's handlers
        # would register with the C library, and the shim's _exit() would drop every one.
        for flag in ("-shared", "-Wl,--wrap=exit", "-Wl,--wrap=_exit", "-Wl,--wrap=_Exit", "-Wl,--wrap=atexit"):
            self.assertIn(flag, link_words)
        # The library binds its own references (#3968), as nk_add_title_runtime links it.
        self.assertIn("-Wl,-Bsymbolic", link_words)
        rsp = (out.split(f"-o {library}", 1)[1]).split("\n", 3)[:3]
        self.assertIn("-lSDL3 -lvulkan", " ".join(rsp))
        self.assertIn("-lm -llog -landroid", " ".join(rsp))
        self.assertIn(f'-L"{(self.sdl / "lib").as_posix()}"', link_words)
        # The entry point TitleActivity calls is compiled and linked.
        self.assertRegex(out, r"-c android/app/src/main/cpp/nk_android_title\.c -o \S+/nk_android_title\.o")

    def test_a_windows_pc_needs_no_vulkan_sdk_for_an_android_title(self) -> None:
        proc = self._dry_run("compile", *self._android_overrides(), "OS=Windows_NT", "VULKAN_SDK=")
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        self.assertIn(f"-o {self.build_dir.as_posix()}/libdemo.so", proc.stdout)

    def test_the_in_game_ui_text_is_built_in_with_the_pinned_sdl3_ttf_headers(self) -> None:
        """A title built without the SDL3_ttf headers logged "this runtime was built without the
        SDL3_ttf headers" and its pause menu and message dialogs had no text. The Android build
        finds the headers of the pinned SDL_ttf checkout beside SDL's (the APK carries
        libSDL3_ttf.so, which the title loads by name), or where ANDROID_SDL3_TTF_INCLUDE says."""
        commands = self._android_dry_run().replace("\\\n", " ").splitlines()
        overlay = next((c for c in commands if " -c src/rt/overlay/overlay_host.c " in c), None)
        self.assertIsNotNone(overlay, "the overlay host is not compiled")
        assert overlay is not None
        self.assertIn("-DNK_UI_WITH_SDL_TTF", overlay.split())
        self.assertIn(f'-I"{self.ttf_include.as_posix()}"', overlay)
        self.assertTrue(any(" -c src/ui/nk_ui_ttf.c " in c and "-DNK_UI_WITH_SDL_TTF" in c
                            for c in commands), "the text engine is built without SDL3_ttf")
        # Without the headers the text engine stays out, and the run says why at run time.
        proc = self._dry_run("compile", *self._android_overrides(),
                             f"ANDROID_SDL3_TTF_INCLUDE={(self.root / 'missing').as_posix()}")
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        bare = next((c for c in proc.stdout.replace("\\\n", " ").splitlines()
                     if " -c src/rt/overlay/overlay_host.c " in c), None)
        self.assertIsNotNone(bare)
        assert bare is not None
        self.assertNotIn("-DNK_UI_WITH_SDL_TTF", bare.split())

    def test_the_text_engine_needs_both_sdl3_ttf_headers(self) -> None:
        """The runtime includes SDL_ttf.h and SDL_textengine.h: a checkout with only one of them
        is no checkout the text engine can be built against."""
        for present in ("SDL_ttf.h", "SDL_textengine.h"):
            include = self.root / ("one-header-" + present.replace(".", "-")) / "include"
            (include / "SDL3_ttf").mkdir(parents=True)
            (include / "SDL3_ttf" / present).write_bytes(b"")
            proc = self._dry_run("compile", *self._android_overrides(),
                                 f"ANDROID_SDL3_TTF_INCLUDE={include.as_posix()}")
            self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
            overlay = next((c for c in proc.stdout.replace("\\\n", " ").splitlines()
                            if " -c src/rt/overlay/overlay_host.c " in c), None)
            self.assertIsNotNone(overlay, f"the overlay host is not compiled with only {present}")
            assert overlay is not None
            self.assertNotIn("-DNK_UI_WITH_SDL_TTF", overlay.split(), f"built with only {present}")

    def test_the_title_loads_the_apks_unversioned_sdl3_ttf(self) -> None:
        host = (ROOT / "src" / "rt" / "overlay" / "overlay_host.c").read_text(encoding="utf-8")
        self.assertRegex(host, r'#elif defined\(__ANDROID__\)\n(?:/\*[^\n]*\*/\n)?'
                               r'#define OVERLAY_TTF_LIBRARY "libSDL3_ttf\.so"\n')

    def test_the_title_and_the_text_engine_search_the_same_folders_for_sdl3_ttf(self) -> None:
        """nk_ui_ttf.c skips Android's relative base path ("./") in its default search, and the
        overlay host's own candidate list must too: a relative ./libSDL3_ttf.so named a library
        that is never there."""
        host = (ROOT / "src" / "rt" / "overlay" / "overlay_host.c").read_text(encoding="utf-8")
        usable = re.search(r"static bool library_root_usable\(const char \*root\) \{\n"
                           r"#if defined\(__ANDROID__\)\n\s*return root != NULL && root\[0\] == '/';\n"
                           r"#else\n\s*return root != NULL;\n#endif\n\}", host)
        self.assertIsNotNone(usable, "an Android relative folder may hold SDL3_ttf")
        opening = host.split("static NkUiTtf *open_fonts", 1)[1]
        self.assertRegex(opening, r"if \(library_root_usable\(roots\[r\]\) &&\s+join\(roots\[r\], "
                                  r"OVERLAY_TTF_LIBRARY")
        engine = (ROOT / "src" / "ui" / "nk_ui_ttf.c").read_text(encoding="utf-8")
        self.assertRegex(engine, r"if \(base != NULL && base\[0\] == '/'\) \{")

    def test_every_object_is_position_independent_and_posix(self) -> None:
        out = self._android_dry_run()
        # A recipe may span lines; join each command before reading its flags.
        commands = out.replace("\\\n", " ").splitlines()
        compiles = [c for c in commands if re.search(r" -c \S+\.c -o \S+\.o\b", c)]
        self.assertGreater(len(compiles), 150)
        self.assertEqual([c for c in compiles if "-fPIC" not in c.split()], [])
        # #3968: and hidden, so the title library exports only its declared entry points.
        self.assertEqual([c for c in compiles if "-fvisibility=hidden" not in c.split()], [])
        # #4665: and with atomic operations inline, not a helper call each.
        self.assertEqual([c for c in compiles if "-mno-outline-atomics" not in c.split()], [])
        # #5863: and rounds after each operation, as the x86-64 build does.
        self.assertEqual([c for c in compiles if "-ffp-contract=off" not in c.split()], [])
        generated = [c for c in compiles if re.search(r" -c \S+/demo_recomp_0\.c ", c)]
        self.assertEqual(len(generated), 1)
        self.assertIn("-fno-strict-aliasing", generated[0].split())
        sources = {m.group(1) for c in compiles for m in [re.search(r" -c (\S+\.c) ", c)] if m}
        self.assertIn("src/core/nk_platform_posix.c", sources)
        self.assertNotIn("src/core/nk_platform_win32.c", sources)
        self.assertIn("src/rt/h264_ffmpeg.c", sources)
        self.assertFalse([c for c in commands if "windres" in c or "copy_build_assets" in c])

    def test_the_plan_ignores_what_an_outer_make_exports(self) -> None:
        # Run from inside a Windows make, this process inherits H264_FFMPEG=0 (Makefile's
        # `export H264_FFMPEG`) and MAKEFLAGS; the Android plan must not change with them.
        self.assertIn("H264_FFMPEG", _make_exported_names(read_makefile()))
        outer = {"H264_FFMPEG": "0", "MAKEFLAGS": "-- H264_FFMPEG=0", "MAKELEVEL": "1"}
        with mock.patch.dict(os.environ, outer):
            proc = self._dry_run("compile", *self._android_overrides())
        self.assertEqual(proc.returncode, 0, proc.stdout[-2000:] + proc.stderr[-2000:])
        # The first plan wrote its profile stamps, so the text differs; what it compiles may not.
        compiled = _compiled_sources(proc.stdout)
        self.assertIn("src/rt/h264_ffmpeg.c", compiled)
        self.assertEqual(compiled, _compiled_sources(self.android_out))

    def test_the_host_build_is_unchanged(self) -> None:
        proc = self._dry_run("compile", "CC=gcc", "SDL3_DIR=", "VULKAN_SDK=")
        out = proc.stdout + proc.stderr
        if proc.returncode != 0 and "SDL3 discovery failed" in proc.stderr:
            self.skipTest("this host's SDL3 cannot be discovered, so its compile goal cannot be planned: "
                          + proc.stderr.strip()[-500:])
        # A dry run that stopped (a parse error, any $(error)) prints none of the Android names
        # either, so the host plan must be there before their absence means anything.
        self.assertEqual(proc.returncode, 0, out[-2000:])
        self.assertRegex(proc.stdout, rf"-o {re.escape(self.build_dir.as_posix())}/demo(?:\.exe)?(?:\s|$)",
                         "the host compile goal links no title executable")
        self.assertNotIn("libdemo.so", out)
        self.assertNotIn("nk_android_title", out)
        self.assertNotIn("-shared", out.split())

    def test_an_unknown_target_or_missing_sdl3_is_refused(self) -> None:
        proc = self._dry_run("compile", "NK_TARGET=ios")
        self.assertNotEqual(proc.returncode, 0)
        self.assertIn("NK_TARGET 'ios' is not a target this Makefile builds", proc.stderr)
        for missing in ("ANDROID_SDL3_INCLUDE", "ANDROID_SDL3_LIBDIR"):
            overrides = [o for o in self._android_overrides() if not o.startswith(missing)]
            proc = self._dry_run("sdl3-check", *overrides, f"{missing}={(self.root / 'missing').as_posix()}")
            self.assertIn(f"NK_TARGET=android needs {missing}", proc.stdout)


class AndroidPackageTargetTests(unittest.TestCase):
    """The package route's target choice (tools/title_codegen_plan.py, nk_cli build-package)."""

    def test_the_package_names_the_file_make_links(self) -> None:
        import title_codegen_plan as plan
        self.assertEqual(plan.package_executable_name("demo", "android"), "libdemo.so")
        self.assertEqual(plan.package_executable_name("demo", "host"),
                         "demo.exe" if os.name == "nt" else "demo")
        self.assertEqual(plan.PACKAGE_TARGETS, ("host", "android"))

    def test_android_is_the_default_only_on_android(self) -> None:
        import title_codegen_plan as plan
        with mock.patch.object(plan.sys, "platform", "android"):
            self.assertEqual(plan.default_package_target(), "android")
        with mock.patch.object(plan.sys, "platform", "linux"):
            self.assertEqual(plan.default_package_target(), "host")

    def test_an_unknown_target_is_refused(self) -> None:
        import title_codegen_plan as plan
        with self.assertRaises(plan.PackageRouteError) as caught:
            plan.build_package({}, manifest_path=Path("m.json"), game_elf=Path("e.elf"),
                               output_dir=Path("out"), target="ios")
        self.assertEqual(caught.exception.code, "PACKAGE_INVALID_TARGET")

    def test_the_cli_passes_the_target_to_the_planner(self) -> None:
        help_text = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "build-package", "--help"],
            cwd=ROOT, capture_output=True, text=True, timeout=120, check=True).stdout
        self.assertRegex(help_text, r"--target \{host,android,n3ds\}")
        source = (ROOT / "tools" / "nk_cli.py").read_text(encoding="utf-8")
        self.assertIn('planner.extend(("--target", package_target))', source)

    def test_the_command_line_parses_the_target_and_its_default(self) -> None:
        """The argument layer accepts exactly host and android, and leaves the target unset
        without the flag, so the planner's default (android on Android) still applies."""
        import nk_cli  # noqa: PLC0415

        seen: list[Any] = []

        def record(args: Any) -> int:
            seen.append(args)
            return 0

        with mock.patch.object(nk_cli, "cmd_build_package", side_effect=record):
            for argument, expected in (([], None), (["--target", "android"], "android"),
                                       (["--target", "host"], "host")):
                with self.subTest(target=expected), \
                        mock.patch.object(sys, "argv",
                                          ["nk_cli.py", "build-package", "ULUS99998", *argument]):
                    self.assertEqual(nk_cli.main(), 0)
                self.assertEqual(seen[-1].target, expected)
            stderr = io.StringIO()
            with mock.patch.object(sys, "argv", ["nk_cli.py", "build-package", "ULUS99998",
                                                  "--target", "ios"]), \
                    contextlib.redirect_stderr(stderr), \
                    self.assertRaises(SystemExit) as caught:
                nk_cli.main()
        self.assertEqual(caught.exception.code, 2)
        self.assertIn("--target", stderr.getvalue())

    def test_the_apk_sdl3_member_is_the_apps_arm64_abi(self) -> None:
        """The package links the APK's libSDL3.so, so the member names the ABI the app
        Gradle build ships (android/app/build.gradle.kts, `nk.abis`: arm64-v8a first)."""
        import nk_cli  # noqa: PLC0415

        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        line = next(text for text in gradle.splitlines()
                    if "nk.abis" in text and "?:" in text)
        abis = re.findall(r'"([^"]+)"', line)[-1].split(",")
        self.assertEqual(abis[0], "arm64-v8a")
        self.assertEqual(nk_cli.ANDROID_APK_SDL3_MEMBER, f"lib/{abis[0]}/libSDL3.so")


def _elf_header(machine: int, elf_type: int = 3, elf_class: int = 2) -> bytes:
    """A bare 64-byte ELF header, for the cases the header alone refuses."""
    header = bytearray(64)
    header[:4] = b"\x7fELF"
    header[4] = elf_class
    header[5] = 1
    struct.pack_into("<HH", header, 16, elf_type, machine)
    return bytes(header)


def _arm64_library(**options: Any) -> bytes:
    """A whole synthetic AArch64 shared library (`_synthetic_elf` below), as bytes."""
    with tempfile.TemporaryDirectory(prefix="nk-android-elf-") as scratch:
        return _synthetic_elf(Path(scratch) / "libSDL3.so", **options).read_bytes()


def _patched(data: bytes, offset: int, fmt: str, value: int) -> bytes:
    patched = bytearray(data)
    struct.pack_into(fmt, patched, offset, value)
    return bytes(patched)


def _fake_apk(path: Path, members: Mapping[str, bytes]) -> Path:
    import zipfile  # noqa: PLC0415

    with zipfile.ZipFile(path, "w") as archive:
        for name, data in members.items():
            archive.writestr(name, data)
    return path


def _fake_ndk(root: Path) -> Path:
    """Install the host's NDK drivers and return the one Make should run."""
    import nk_cli  # noqa: PLC0415

    bin_dir: Path = root / "toolchains" / "llvm" / "prebuilt" / nk_cli._android_ndk_host_tag() / "bin"
    bin_dir.mkdir(parents=True)
    driver = bin_dir / f"aarch64-linux-android{nk_cli.ANDROID_TITLE_API}-clang"
    driver.write_text("#!/usr/bin/env bash\n", encoding="ascii")
    if sys.platform == "win32":
        driver = driver.with_suffix(".cmd")
        driver.touch()
    return driver


# Starts one build through the player's package builder with this program in Python's place, and
# prints the two names that child sees.
_RENAMED_BUILDER_HARNESS = """
#include <stdlib.h>
#include "nk_launch.h"
#include "package_builder.h"

bool nk_launch_describe_spawn_block(int os_error, const char *program, const char *title,
                                    const char *path, NkSpawnBlockReport *out) {
    (void)os_error; (void)program; (void)title; (void)path; (void)out;
    return false;
}

int main(int argc, char **argv) {
    if (argc > 2 && strcmp(argv[2], "build-package") == 0) {
        const char *name = getenv("NK_APP_NAME"), *id = getenv("NK_APP_ID");
        printf("name=%s id=%s\\n", name ? name : "(unset)", id ? id : "(unset)");
        return 0;
    }
    static PackageBuildSession session;
    package_builder_init_session(&session, "ULUS99998", "Renamed");
    snprintf(session.android_apk_path, sizeof(session.android_apk_path), "%s", argv[2]);
    if (package_builder_start(&session, argv[0], "cli", argv[1], argv[1]) != NK_OK) return 2;
    if (nk_platform_wait_process(&session.process, 30000) != 0) return 3;
    FILE *log = fopen(session.log_file_path, "rb");
    if (!log) return 4;
    for (int c; (c = fgetc(log)) != EOF;) putchar(c);
    fclose(log);
    return 0;
}
"""


class AndroidPackageExportTests(unittest.TestCase):
    """`nk_cli build-package --target android` on a PC (#3956, Experimental): the package is an
    export laid out as the app's package inbox, beside the PC's own package and never over it,
    built with the NDK the user installed and the SDL3 of the APK the user installs."""

    def setUp(self) -> None:
        import nk_cli  # noqa: PLC0415

        self.nk_cli = nk_cli
        temporary = tempfile.TemporaryDirectory(prefix="nk-android-export-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.user = self.root / "user"
        self.user.mkdir()

    def test_the_export_is_laid_out_as_the_app_inbox(self) -> None:
        export = self.nk_cli.android_export_root(self.user, "ULUS99998")
        package = export / "packages" / "ULUS99998"
        self.assertEqual(export, self.user / "exports" / "android" / "ULUS99998")
        self.assertTrue(self.nk_cli._is_android_export_package(package))
        self.assertFalse(self.nk_cli._is_android_export_package(self.user / "packages" / "ULUS99998"))
        # The app's import reads exactly these two folders from its inbox.
        source = (ROOT / "src" / "core" / "nk_title_manifest.c").read_text(encoding="utf-8")
        self.assertIn('"packages/%s", disc', source)
        self.assertIn('"title-input-identities/%s", disc', source)

    def test_the_pinned_ndk_is_the_gradle_builds(self) -> None:
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn(f'ndkVersion = "{self.nk_cli.ANDROID_NDK_VERSION}"', gradle)
        min_sdk = re.search(r"(?m)^\s*minSdk = (\d+)$", gradle)
        self.assertIsNotNone(min_sdk, "minSdk")
        assert min_sdk is not None
        # A title library links for an API level every device the app installs on provides.
        self.assertLessEqual(self.nk_cli.ANDROID_TITLE_API, int(min_sdk.group(1)))

    def test_the_player_knows_every_refusal_and_names_the_pinned_ndk(self) -> None:
        # The player's Build for Android dialog reads the code a refusal starts with: its
        # table is exactly the ANDROID_* codes nk_cli.py refuses an export with, and its NDK
        # screen names the version discovery accepts.
        cli = (ROOT / "tools" / "nk_cli.py").read_text(encoding="utf-8")
        refusals = set(re.findall(r'f?"(ANDROID_[A-Z0-9_]+): ', cli))
        refusals.discard("ANDROID_EXPORT")  # the success line, not a refusal
        refusals.discard("ANDROID_EXPORT_ENV")
        refusals.discard("ANDROID_FILE_SKIPPED")  # a warning: the two folders are still the export
        state = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        table = re.search(r"k_android_export_codes\[\] = \{(.*?)\};", state, re.S)
        self.assertIsNotNone(table)
        assert table is not None
        self.assertEqual(set(re.findall(r'"(ANDROID_[A-Z0-9_]+)"', table.group(1))), refusals)
        text = (ROOT / "src" / "ui" / "nk_ui_text.h").read_text(encoding="utf-8")
        for name in ("NK_UI_EN_REMOVE_ANDROID_NDK_NOTE", "NK_UI_EN_REMOVE_ANDROID_NDK_STEPS"):
            line = re.search(rf"#define {name} (.*)", text)
            self.assertIsNotNone(line, name)
            assert line is not None
            self.assertIn(self.nk_cli.ANDROID_NDK_VERSION, line.group(1), name)
        # The app's launcher imports from this folder.
        launcher = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                    "nakagawa" / "LauncherActivity.java").read_text(encoding="utf-8")
        self.assertIn('getExternalFilesDir("package-import")', launcher)
        self.assertIn('setenv("NK_ANDROID_ENHANCEMENTS"', launcher)
        self.assertIn('new File(NakagawaHost.appDir(this), "assets/enhancements")', launcher)
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn('applicationId = if (nightly == null) "io.github.jstar269.nakagawa"', gradle)
        self.assertIn('into("app/assets/enhancements")', gradle)
        self.assertIn('include("*-60hz.json", "*-cull.json")', gradle)
        steps = re.findall(r"#define NK_UI_EN_REMOVE_ANDROID_STEP_\w+ (.*)", text)
        self.assertEqual(len(steps), 3)
        # Over USB only the one file: the app cannot read folders copied that way (#5535).
        self.assertIn(".nkandroid", steps[0])
        self.assertNotIn("folder", " ".join(steps))

    def test_android_versions_keep_separate_exports_and_backups(self) -> None:
        disc = "ULUS99998"
        for variant in ("timing", "wide", "timing+wide"):
            name = f"{disc}-enhanced-{variant}"
            package = self.nk_cli.android_export_root(self.user, name) / "packages" / disc
            self.assertTrue(self.nk_cli._is_android_export_package(package))
            self.assertEqual(self.nk_cli._swap_backup_prefix(package), f"previous-android-{name}-")
        for variant in ("", "+", "bad+bad", "a+b+c", "x" * 65, ".."):
            name = f"{disc}-enhanced-{variant}"
            package = self.nk_cli.android_export_root(self.user, name) / "packages" / disc
            self.assertFalse(self.nk_cli._is_android_export_package(package))

    def test_only_an_android_target_on_another_host_is_an_export(self) -> None:
        import title_codegen_plan as plan  # noqa: PLC0415

        cases = (("linux", "android", True), ("linux", None, False), ("linux", "host", False),
                 ("android", "android", False), ("android", None, False))
        for platform, target, export in cases:
            with self.subTest(platform=platform, target=target), \
                    mock.patch.object(plan.sys, "platform", platform):
                self.assertEqual(self.nk_cli._android_export_build(mock.Mock(target=target)), export)

    def test_an_export_backup_is_never_restored_as_the_pc_package(self) -> None:
        cache = self.user / "cache" / "packages" / "ULUS99998"
        cache.mkdir(parents=True)
        host = self.user / "packages" / "ULUS99998"
        export = self.nk_cli.android_export_root(self.user, "ULUS99998") / "packages" / "ULUS99998"
        # An export swap that stopped between its two renames left its old package aside.
        from test_package_cache import PackageCacheTests

        fixture = PackageCacheTests()
        fixture.setUp()
        self.addCleanup(fixture.tearDown)
        fixture.installed_package(export.parents[1], export, "android", disc=export.name)
        backup = self.nk_cli._swap_in_package_folder(self._staging("android-new"), export, cache)
        self.assertIsNotNone(backup)
        self.assertNotEqual(self.nk_cli._swap_backup_prefix(host),
                            self.nk_cli._swap_backup_prefix(export))
        self.assertIsNone(self.nk_cli._restore_interrupted_swap(host, cache))
        self.assertFalse(host.exists())
        # The PC's own interrupted swap is restored, and only into the PC's folder.
        fixture.installed_package(self.user, host, "pc", disc=host.name)
        self.nk_cli._swap_in_package_folder(self._staging("pc-new"), host, cache)
        shutil.rmtree(host)
        shutil.rmtree(export)
        restored = self.nk_cli._restore_interrupted_swap(host, cache)
        self.assertIsNotNone(restored)
        self.assertEqual((host / "marker").read_text(encoding="ascii"), "pc")
        self.assertIsNotNone(self.nk_cli._restore_interrupted_swap(export, cache))
        self.assertEqual((export / "marker").read_text(encoding="ascii"), "android")

    def _staging(self, name: str) -> Path:
        staging = self.root / name
        staging.mkdir()
        return staging

    def test_an_android_package_carries_no_windows_runtime(self) -> None:
        package = self.root / "package"
        package.mkdir()
        with mock.patch.object(self.nk_cli, "_windows_host", return_value=True), \
                mock.patch.object(self.nk_cli, "_find_sdl3_runtime_dll", return_value=None):
            self.nk_cli._stage_runtime_assets(package, target="android")
            self.assertFalse(any(path.suffix == ".dll" for path in package.rglob("*")))
            # The same host still needs them for its own package.
            with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "SDL3.dll"):
                self.nk_cli._stage_runtime_assets(package, target="host")

    def test_the_export_carries_its_identity_record(self) -> None:
        identity = {"disc": {"id": "ULUS99998"}}
        export = self.nk_cli.android_export_root(self.user, "ULUS99998") / "packages" / "ULUS99998"
        reporter = mock.Mock(is_json_stdout=True)
        written: list[Path] = []
        with mock.patch.object(self.nk_cli.package_cache, "write_local_title_input_identity",
                               side_effect=lambda root, _identity: written.append(Path(root))):
            self.nk_cli._record_title_input_identity(self.user, identity,
                                                     self.user / "packages" / "ULUS99998", reporter)
            self.assertEqual(written, [self.user])
            written.clear()
            self.nk_cli._record_title_input_identity(self.user, identity, export, reporter)
        # Never the PC's own record, which the PC's package is held to (#5956).
        self.assertEqual(written, [self.nk_cli.android_export_root(self.user, "ULUS99998")])
        self.assertIn("ANDROID_EXPORT:", reporter.log.call_args.args[0])

    def _two_images(self, disc: str, modules: tuple[str, str] = ("game.prx", "game.prx"),
                    ) -> tuple[Path, Path]:
        """A library with two images of one disc ID that differ in their module (a disc and its
        translation, say), and the generic profile the player writes for them."""
        import test_iso_parity as fixtures  # noqa: PLC0415

        images = []
        for name, module, size in (("disc", modules[0], 0x1000), ("translated", modules[1], 0x2000)):
            image = self.root / f"{name}.iso"
            fixtures.create_test_iso_with_modules(
                image, fixtures.build_plain_mips_elf(e_type=2, memsz=0x40000), sysdir_modules={},
                usrdir_modules={module: fixtures.build_plain_mips_elf(
                    e_type=0xFFA0, vaddr=0, memsz=size)},
                disc_id=disc, title="Two Images")
            images.append(image)
        profile_path = fixtures.write_experimental_profile(images[0], self.user)
        title = json.loads(profile_path.read_text(encoding="utf-8"))["manifest"]["id"]
        (self.user / "library.json").write_text(json.dumps({"schema_version": 1, "games": [
            {"disc_id": disc, "title_id": title, "iso_path": str(image),
             "selected_executable": "EBOOT.BIN", "is_experimental": True} for image in images
        ]}), encoding="utf-8")
        return images[0], images[1]

    def _build_to_its_record(self, disc: str, image: Path, target: str) -> dict[str, Any]:
        """Run build-package with everything after the title's identity stubbed: the package is
        "built" and its record written. Returns the identity the package carries."""
        built: list[dict[str, Any]] = []

        def package(st: Any) -> int:
            root = (self.nk_cli.android_export_root(st.user_root, disc) if target == "android"
                    else st.user_root)
            built.append(st.title_input_identity)
            self.nk_cli._record_title_input_identity(
                st.user_root, st.title_input_identity, root / "packages" / disc, st.reporter)
            return 0

        args = self._command_args(disc_id=disc, target=target, iso_path=image, module_dir=None,
                                  psp_header=None, code_captures=None)
        output = io.StringIO()
        with mock.patch.object(self.nk_cli, "_run_package_build_stages", side_effect=package), \
                mock.patch.object(self.nk_cli, "_android_export_environment", return_value={}), \
                contextlib.redirect_stderr(output), contextlib.redirect_stdout(output):
            self.assertEqual(self.nk_cli.cmd_build_package(args), 0, output.getvalue())
        return built[0]

    @unittest.skipUnless(hasattr(os, "pread"), "Android uses POSIX descriptors")
    def test_build_from_disc_document(self) -> None:
        """#5867: the on-device builder has a library key and the inherited image only."""
        disc = "ULUS99998"
        image, _ = self._two_images(disc)
        expected = self._build_to_its_record(disc, image, "host")
        key = Path("/nk-disc/" + "a" * 64 + ".iso")
        library = self.user / "library.json"
        library.write_text(library.read_text().replace(str(image), str(key)))
        with image.open("rb") as source, mock.patch.dict(
                os.environ, NK_ANDROID_DISC=f"{source.fileno()}:{key}"):
            image.unlink()
            self.assertEqual(self._build_to_its_record(disc, key, "host"), expected)
            path = self.nk_cli.disc_path(key)
            with path.open("rb") as first, path.open("rb") as second:
                first.seek(16 * 2048 + 1)
                second.seek(0, os.SEEK_END)
                self.assertEqual(first.read(5), b"CD001")

    def test_an_export_of_another_image_leaves_the_pc_package_accepted(self) -> None:
        """#5956: the player starts the PC's package only while the PC's record is the package's
        identity (package_validate_current_identity). An export of the disc's other image keeps
        its own record and leaves the PC's alone."""
        read = self.nk_cli.package_cache.read_local_title_input_identity
        disc = "ULUS99998"
        first, second = self._two_images(disc)
        pc_package = self._build_to_its_record(disc, first, "host")
        self.assertEqual(read(self.user, disc), pc_package)
        exported = self._build_to_its_record(disc, second, "android")
        self.assertNotEqual(exported, pc_package)
        self.assertEqual(read(self.user, disc), pc_package)
        self.assertEqual(read(self.nk_cli.android_export_root(self.user, disc), disc), exported)

    def test_an_export_does_not_declare_its_modules_for_the_pc_build(self) -> None:
        """#5956: a generic title's modules are declared in the PC's profile. An export that
        comes first uses its own list, so the PC's build of the other image still finds its
        modules."""
        disc = "ULUS99998"
        first, second = self._two_images(disc, ("disc.prx", "translated.prx"))
        profile = self.user / "experimental" / disc / "profile.json"
        before = profile.read_bytes()
        exported = self._build_to_its_record(disc, second, "android")
        self.assertEqual([module["name"] for module in exported["modules"]], ["translated.prx"])
        self.assertEqual(profile.read_bytes(), before)
        built = self._build_to_its_record(disc, first, "host")
        self.assertEqual([module["name"] for module in built["modules"]], ["disc.prx"])
        self.assertIn(b"disc.prx", profile.read_bytes())

    def test_an_export_accepts_its_own_record_or_the_pcs(self) -> None:
        """A title that needs a local compatibility record: an export may match the one it wrote
        or the PC's, and a PC build only the PC's."""
        disc = "ULUS99998"
        first, second = self._two_images(disc)
        pc = self._build_to_its_record(disc, first, "host")
        records = self.nk_cli._recorded_title_input_identities
        self.assertEqual(records(self.user, disc, True), [pc])
        export = self._build_to_its_record(disc, second, "android")
        self.assertEqual(records(self.user, disc, True), [export, pc])
        self.assertEqual(records(self.user, disc, False), [pc])

        # Only the Ace export has a record (#6315).
        root = self.nk_cli.android_export_root(self.user, disc + "-enhanced-timing")
        self.nk_cli._write_title_input_identity(self.user, export, root / "packages" / disc)
        for folder in (self.user, self.nk_cli.android_export_root(self.user, disc)):
            (folder / "title-input-identities" / disc / "title-input-identity.json").unlink()
        self.assertEqual(records(self.user, disc, True), [export])
        self.assertEqual(records(self.user, disc, False), [])

    def test_a_pc_build_keeps_the_exports_cache_entry(self) -> None:
        import nk_core.package_cache as package_cache  # noqa: PLC0415

        cache = self.user / "cache" / "packages" / "ULUS99998"
        cache.mkdir(parents=True)
        export = self.nk_cli.android_export_root(self.user, "ULUS99998") / "packages" / "ULUS99998"
        export.mkdir(parents=True)
        (export / "package.json").write_text('{"schema_version": 3}', encoding="utf-8")
        key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
        entry = package_cache.cache_entry_root(cache, key)
        entry.mkdir(parents=True)
        with mock.patch.object(package_cache, "package_cache_key", return_value=key), \
                mock.patch.object(package_cache, "aot_stage_cache_key", return_value="stage"):
            references = self.nk_cli._installed_package_cache_references(cache)
        self.assertIsNotNone(references)
        entries, stages = references
        self.assertIn(entry.resolve(), {path.resolve() for path in entries})
        self.assertEqual(stages, {"stage"})

    def test_the_ndk_is_found_where_the_sdk_manager_installs_it(self) -> None:
        sdk = self.root / "sdk"
        driver = _fake_ndk(sdk / "ndk" / self.nk_cli.ANDROID_NDK_VERSION)
        clang = self.nk_cli._resolve_android_ndk_clang(None, {"ANDROID_HOME": str(sdk)})
        self.assertEqual(clang, driver)
        # ANDROID_NDK_HOME comes first; an explicit folder is used as it is, any version.
        other = self.root / "ndk-other"
        other_driver = _fake_ndk(other)
        self.assertEqual(self.nk_cli._resolve_android_ndk_clang(
            None, {"ANDROID_HOME": str(sdk), "ANDROID_NDK_HOME": str(other)}), other_driver)
        self.assertEqual(self.nk_cli._resolve_android_ndk_clang(other, {}), other_driver)

    def test_windows_requires_only_the_cmd_driver(self) -> None:
        with mock.patch.object(sys, "platform", "win32"):
            ndk = self.root / "ndk"
            wrapper = _fake_ndk(ndk)
            wrapper.unlink()
            with self.assertRaisesRegex(self.nk_cli.PackageBuildError, r"ANDROID_NDK_UNUSABLE: .*clang\.cmd"):
                self.nk_cli._resolve_android_ndk_clang(ndk, {})
            wrapper.with_suffix("").unlink()
            wrapper.touch()
            self.assertEqual(self.nk_cli._resolve_android_ndk_clang(ndk, {}), wrapper)

    def test_a_missing_or_unusable_ndk_stops_by_name(self) -> None:
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_NDK_MISSING"):
            self.nk_cli._resolve_android_ndk_clang(None, {"ANDROID_HOME": str(self.root / "none")})
        # Another NDK version in the SDK is not taken on its own.
        _fake_ndk(self.root / "sdk" / "ndk" / "27.0.1")
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_NDK_MISSING"):
            self.nk_cli._resolve_android_ndk_clang(None, {"ANDROID_HOME": str(self.root / "sdk")})
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_NDK_UNUSABLE"):
            self.nk_cli._resolve_android_ndk_clang(self.root, {})

    def test_the_apk_sdl3_is_taken_only_when_it_is_an_arm64_library(self) -> None:
        library = _arm64_library(exports=("SDL_Init",))
        apk = _fake_apk(self.root / "app.apk", {self.nk_cli.ANDROID_APK_SDL3_MEMBER: library})
        folder = self.nk_cli._android_sdl3_from_apk(apk, self.user)
        self.assertEqual((folder / "libSDL3.so").read_bytes(), library)
        self.assertTrue(folder.is_relative_to(self.user / "cache" / "android-sdl3"))
        self.assertEqual(self.nk_cli._android_sdl3_from_apk(apk, self.user), folder)
        # A cached copy is used only while its bytes still have the name's digest.
        (folder / "libSDL3.so").write_bytes(b"changed in the cache")
        self.assertEqual(self.nk_cli._android_sdl3_from_apk(apk, self.user), folder)
        self.assertEqual((folder / "libSDL3.so").read_bytes(), library)
        refusals = {
            "x86_64": {self.nk_cli.ANDROID_APK_SDL3_MEMBER: _elf_header(62)},
            "32-bit": {self.nk_cli.ANDROID_APK_SDL3_MEMBER: _elf_header(183, elf_class=1)},
            "executable": {self.nk_cli.ANDROID_APK_SDL3_MEMBER: _elf_header(183, elf_type=2)},
            "not elf": {self.nk_cli.ANDROID_APK_SDL3_MEMBER: b"\0" * 64},
            "no member": {"lib/x86_64/libSDL3.so": library},
        }
        for name, members in refusals.items():
            bad = _fake_apk(self.root / f"{name}.apk", members)
            with self.subTest(apk=name), \
                    self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_APK_UNUSABLE"):
                self.nk_cli._android_sdl3_from_apk(bad, self.user)
        not_zip = self.root / "not.apk"
        not_zip.write_bytes(b"not a zip")
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_APK_UNREADABLE"):
            self.nk_cli._android_sdl3_from_apk(not_zip, self.user)

    def test_a_damaged_apk_could_not_be_read(self) -> None:
        """#5956: whatever is wrong in the APK, the build says that it could not be read. Before,
        damaged packed data ended in zlib's own error."""
        import zipfile  # noqa: PLC0415

        member = self.nk_cli.ANDROID_APK_SDL3_MEMBER
        whole = self.root / "whole.apk"
        with zipfile.ZipFile(whole, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr(member, _arm64_library(exports=("SDL_Init",)))
        self.nk_cli._android_sdl3_from_apk(whole, self.user)
        data = whole.read_bytes()
        packed = 30 + len(member)  # the local header, then the name, then the packed bytes
        central = data.index(b"PK\x01\x02")
        damaged = {
            "packed bytes": data[:packed] + b"\xff" * 16 + data[packed + 16:],
            "checksum": _patched(data, central + 16, "<I", 0),
            "encrypted flag": _patched(data, central + 8, "<H", 1),
            "compression method": _patched(data, central + 10, "<H", 14),
            "cut short": data[:-30],
            "local header": b"XX" + data[2:],
        }
        for name, content in damaged.items():
            apk = self.root / "damaged.apk"
            apk.write_bytes(content)
            with self.subTest(damage=name), self.assertRaisesRegex(
                    self.nk_cli.PackageBuildError, r"^ANDROID_APK_UNREADABLE: .* could not be read"):
                self.nk_cli._android_sdl3_from_apk(apk, self.user)

    def test_a_relative_ndk_folder_works_from_any_folder(self) -> None:
        """#5956: Make runs in the source folder, so the compiler it gets is a full path."""
        driver = _fake_ndk(self.root / "ndk")
        with contextlib.chdir(self.root):
            for explicit, environ in ((Path("ndk"), {}), (None, {"ANDROID_NDK_HOME": "ndk"})):
                with self.subTest(explicit=explicit):
                    self.assertEqual(self.nk_cli._resolve_android_ndk_clang(explicit, environ), driver)

    def test_android_options_without_the_android_target_are_named_as_ignored(self) -> None:
        for target, ignored in (("host", True), ("android", False)):
            with self.subTest(target=target):
                output = io.StringIO()
                log = self.root / f"{target}.log"
                args = self._command_args(target=target, android_apk=self.root / "app.apk", log_file=log)
                with contextlib.redirect_stderr(output), \
                        mock.patch.object(self.nk_cli, "_android_export_environment", return_value={}), \
                        mock.patch.object(self.nk_cli, "_run_package_stages", return_value=0):
                    self.assertEqual(self.nk_cli.cmd_build_package(args), 0)
                for text in (output.getvalue(), log.read_text(encoding="utf-8")):
                    self.assertEqual("--android-apk is ignored" in text, ignored)
                    self.assertNotIn("--android-ndk", text)

    def test_an_encrypted_game_is_decrypted_with_a_compiler_for_this_pc(self) -> None:
        """#5956: the disc check builds and runs a small tool here. During an export CC is the
        NDK's Clang, whose program this PC cannot run, so an encrypted game could be exported
        only after a PC build had decrypted it."""
        import test_iso_parity as fixtures  # noqa: PLC0415

        disc = "ULUS99998"
        image = self.root / "encrypted.iso"
        fixtures.create_test_iso_with_executables(image, fixtures.build_psp_container(), disc_id=disc)
        (self.user / "library.json").write_text(json.dumps({"schema_version": 1, "games": [
            {"disc_id": disc, "title_id": f"experimental-{disc.lower()}", "iso_path": str(image),
             "selected_executable": "EBOOT.BIN", "is_experimental": True}]}), encoding="utf-8")
        ndk = _fake_ndk(self.root / "ndk")
        decrypt_tool = self.nk_cli.decrypt_tool
        for target in ("android", "host"):
            seen: list[str | None] = []

            def decrypt(*_args: Any, seen: list[str | None] = seen) -> list[dict[str, Any]]:
                seen.append(os.environ.get("CC"))
                return []

            args = self._command_args(disc_id=disc, target=target, iso_path=image, no_decrypt=False)
            output = io.StringIO()
            with self.subTest(target=target), \
                    mock.patch.dict(os.environ, {"CC": "the-users-own-cc"}), \
                    mock.patch.object(self.nk_cli, "_android_export_environment",
                                      return_value={"CC": ndk.as_posix()}), \
                    mock.patch.object(decrypt_tool, "decrypt_disc", side_effect=decrypt), \
                    contextlib.redirect_stderr(output), contextlib.redirect_stdout(output):
                self.assertEqual(self.nk_cli.cmd_build_package(args), 1)
                self.assertIn("ENCRYPTED_EXECUTABLE", output.getvalue())
                self.assertEqual(seen, [None if target == "android" else "the-users-own-cc"])
                self.assertEqual(os.environ["CC"], "the-users-own-cc")

    def test_a_cut_short_or_malformed_apk_sdl3_is_refused_before_the_build(self) -> None:
        """A libSDL3.so stored whole in the APK (its CRC holds) but short or malformed stops by
        name here, before the build, instead of inside ld.lld (#3963 review)."""
        library = _arm64_library(exports=("SDL_Init",), needed=("libc.so",))
        self.assertIsNone(self.nk_cli._android_elf_refusal(library))
        e_phoff, e_shoff = struct.unpack_from("<QQ", library, 32)
        e_phnum, _shentsize, e_shnum = struct.unpack_from("<HHH", library, 56)
        size = len(library)
        load = e_phoff  # the PT_LOAD over the whole file is the first program header
        name_table = e_shoff + 64  # section 1, the string table
        # A SHT_NOBITS section (.bss) has no file bytes, so its size may run past the end.
        bss = e_shoff + 3 * 64
        self.assertIsNone(self.nk_cli._android_elf_refusal(
            _patched(_patched(library, bss + 4, "<I", 8), bss + 32, "<Q", size * 2)))
        cases = {
            "cut short": (library[:-1], "past the end"),
            "cut inside the program header table": (library[:e_phoff + 56 * e_phnum - 1], "past the end"),
            "program header table past the end": (
                _patched(library, 32, "<Q", size - 56 * e_phnum + 1), "program header table"),
            "section header table past the end": (
                _patched(library, 40, "<Q", size - 64 * e_shnum + 1), "section header table"),
            "segment past the end": (
                _patched(_patched(library, load + 32, "<Q", size + 1), load + 40, "<Q", size + 1),
                "segment 0"),
            "segment file bytes over its memory bytes": (
                _patched(library, load + 40, "<Q", size - 1), "more file bytes than memory bytes"),
            "section bytes past the end": (_patched(library, name_table + 32, "<Q", size), "section 1"),
            "offset that wraps": (_patched(library, name_table + 24, "<Q", 2**64 - 1), "section 1"),
            "no program header table": (_patched(library, 56, "<H", 0), "no program header table"),
            "no section header table": (_patched(library, 60, "<H", 0), "no section header table"),
            "name table index": (_patched(library, 62, "<H", e_shnum), "section name table index"),
            "header size": (_patched(library, 52, "<H", 52), "header size"),
            "no loadable segment": (_arm64_library(load_segment=False), "no loadable segment"),
            "no dynamic segment": (_arm64_library(dynamic_segments=0), "0 dynamic segments"),
        }
        for index, (name, (data, reason)) in enumerate(cases.items()):
            with self.subTest(case=name):
                self.assertIn(reason, self.nk_cli._android_elf_refusal(data) or "accepted")
                user = self.root / f"user-{index}"
                apk = _fake_apk(self.root / "short.apk", {self.nk_cli.ANDROID_APK_SDL3_MEMBER: data})
                with self.assertRaisesRegex(self.nk_cli.PackageBuildError,
                                            f"ANDROID_APK_UNUSABLE: .*{re.escape(reason)}"):
                    self.nk_cli._android_sdl3_from_apk(apk, user)
                self.assertFalse((user / "cache").exists(), "a refused library is never cached")

    def test_an_android_package_is_staged_without_the_windows_runtime(self) -> None:
        """The validate stage stages an export's runtime assets for Android, so no Windows DLL
        reaches it (a stubbed build: the stage stops at the package metadata it never wrote)."""
        build = self.root / "build"
        build.mkdir()
        state = types.SimpleNamespace(
            actual_hash="0" * 64, build_dir=build, cache_key={}, entry={}, manifest={},
            module_dir=None, reporter=mock.Mock(), stage_observer=None, title_input_identity={},
            args=types.SimpleNamespace(target="android"))
        with mock.patch.object(self.nk_cli, "_windows_host", return_value=True), \
                mock.patch.object(self.nk_cli, "_find_sdl3_runtime_dll", return_value=None), \
                self.assertRaisesRegex(self.nk_cli.PackageBuildError, "metadata is unreadable"):
            self.nk_cli._package_validate(state)
        self.assertEqual([path.name for path in build.rglob("*.dll")], [])

    def test_an_export_is_staged_and_promoted_beside_the_pc_package(self) -> None:
        """The promote stage stages an export inside the export's own packages/ folder and never
        touches the PC's (a stubbed build: the copy into staging stops the stage)."""
        build = self.root / "build"
        build.mkdir()
        (build / "package.json").write_text("{}", encoding="utf-8")
        target = self.nk_cli.android_export_root(self.user, "ULUS99998") / "packages" / "ULUS99998"
        state = types.SimpleNamespace(
            args=types.SimpleNamespace(target="android"), build_dir=build,
            cache_dir=self.user / "cache" / "packages" / "ULUS99998", cache_key={},
            disc_id="ULUS99998", entry_root=None, native_only=False, package_started=0.0,
            reporter=mock.Mock(is_json_stdout=True), stage_observer=None, target_dir=target,
            title_input_identity={}, user_root=self.user)
        staged: list[Path] = []

        def stop(_build: Path, staging: Path, *_rest: object) -> None:
            staged.append(staging)
            raise self.nk_cli.PackageBuildError("stopped after staging")

        with mock.patch.object(self.nk_cli, "_copy_package_tree_with_space_diagnostics",
                               side_effect=stop), \
                self.assertRaisesRegex(self.nk_cli.PackageBuildError, "stopped after staging"):
            self.nk_cli._package_promote(state)
        self.assertEqual(len(staged), 1)
        self.assertEqual(staged[0].parent, target.parent)
        self.assertFalse((self.user / "packages").exists())

    def _host_include(self) -> Path:
        include = self.root / "ucrt64" / "include"
        (include / "SDL3").mkdir(parents=True)
        (include / "SDL3" / "SDL_version.h").write_text("#define SDL_MAJOR_VERSION 3\n", encoding="ascii")
        (include / "SDL3_ttf").mkdir()
        (include / "SDL3_ttf" / "SDL_ttf.h").write_text("/* ttf */\n", encoding="ascii")
        (include / "SDL3" / "SDL3Config.cmake").write_text("# not a header\n", encoding="ascii")
        (include / "stdio.h").write_text("#error the host C library\n", encoding="ascii")
        return include

    def test_the_export_sets_cc_to_the_host_ndk_driver(self) -> None:
        (self.root / "libSDL3.so").touch()
        environ = {"ANDROID_SDL3_INCLUDE": str(self._host_include()), "ANDROID_SDL3_LIBDIR": str(self.root)}
        for platform in ("win32", "linux", "darwin"):
            with self.subTest(platform=platform), mock.patch.object(sys, "platform", platform):
                ndk = self.root / "ndk"
                driver = _fake_ndk(ndk)
                args = mock.Mock(android_ndk=ndk, android_apk=None)
                overrides = self.nk_cli._android_export_environment(args, self.user, environ)
                self.assertEqual(overrides["CC"], driver.as_posix())

    def test_the_environment_names_the_ndk_the_apk_sdl3_and_only_sdl_headers(self) -> None:
        sdk = self.root / "sdk"
        driver = _fake_ndk(sdk / "ndk" / self.nk_cli.ANDROID_NDK_VERSION)
        include = self._host_include()
        apk = _fake_apk(self.root / "app.apk", {self.nk_cli.ANDROID_APK_SDL3_MEMBER: _arm64_library()})
        environ = {"ANDROID_HOME": str(sdk), "SDL3_DIR": str(include.parent), "PATH": ""}
        args = mock.Mock(android_ndk=None, android_apk=apk)
        overrides = self.nk_cli._android_export_environment(args, self.user, environ)
        self.assertEqual(overrides["CC"], driver.as_posix())
        self.assertTrue((Path(overrides["ANDROID_SDL3_LIBDIR"]) / "libSDL3.so").is_file())
        headers = Path(overrides["ANDROID_SDL3_INCLUDE"])
        self.assertEqual(overrides["ANDROID_SDL3_TTF_INCLUDE"], overrides["ANDROID_SDL3_INCLUDE"])
        # The copy holds SDL's headers alone: the host's C library must not shadow the NDK's.
        self.assertTrue((headers / "SDL3" / "SDL_version.h").is_file())
        self.assertTrue((headers / "SDL3_ttf" / "SDL_ttf.h").is_file())
        self.assertFalse((headers / "stdio.h").exists())
        self.assertEqual(sorted(path.relative_to(headers).as_posix() for path in headers.rglob("*")
                                if path.is_file() and path.name != ".complete"),
                         ["SDL3/SDL_version.h", "SDL3_ttf/SDL_ttf.h"])
        self.assertNotEqual(headers.resolve(), include.resolve())
        # Without the APK, nothing names the SDL3 the title must link.
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_APK_REQUIRED"):
            self.nk_cli._android_export_environment(mock.Mock(android_ndk=None, android_apk=None),
                                                    self.user, environ)
        # Without SDL3 headers it stops by name.
        with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_SDL3_HEADERS_MISSING"), \
                mock.patch.object(self.nk_cli, "_SYSTEM_INCLUDE_DIRS", ()), \
                mock.patch.object(self.nk_cli, "_pc_build_sdl3_include", return_value=None):
            self.nk_cli._android_export_environment(args, self.user, {"ANDROID_HOME": str(sdk), "PATH": ""})

    def test_an_export_finds_the_sdl3_headers_a_pc_build_uses(self) -> None:
        """#5956: with no SDL3 beside a gcc on PATH, an export asks the PC build's own discovery,
        and in an unpacked Linux release it takes the headers beside the player."""
        import nk_doctor_checks  # noqa: PLC0415

        missing = nk_doctor_checks.Sdl3ProviderError("SDL3 dependency is missing.")
        include = self._host_include()
        release = self.root / "release" / "bin"
        (release / "include" / "SDL3").mkdir(parents=True)
        (release / "include" / "SDL3" / "SDL_version.h").touch()
        for name, linux, provider, expected in (
            ("MSYS2 off PATH", False, mock.Mock(include_dir=include), include),
            ("a Linux release", True, missing, release / "include"),
            ("a Linux PC with its own SDL3", True, mock.Mock(include_dir=include), include),
            ("a Windows PC without MSYS2", False, missing, None),
        ):
            with self.subTest(case=name), \
                    mock.patch.object(self.nk_cli, "_SYSTEM_INCLUDE_DIRS", ()), \
                    mock.patch.object(self.nk_cli, "_linux_host", return_value=linux), \
                    mock.patch.object(self.nk_cli, "_linux_install_bin", return_value=release), \
                    mock.patch.object(nk_doctor_checks, "discover_sdl3_provider",
                                      side_effect=[provider]):
                self.assertEqual(self.nk_cli._android_sdl3_include({"PATH": ""}), expected)

    def test_msys2_is_found_without_being_on_the_path(self) -> None:
        import nk_doctor_checks  # noqa: PLC0415

        include = self._host_include()
        root = include.parent
        (include / "SDL3" / "SDL.h").touch()
        for name in ("lib/libSDL3.dll.a", "bin/SDL3.dll"):
            (root / name).parent.mkdir()
            (root / name).touch()
        with mock.patch.dict(os.environ, {"PATH": "", "MSYS_PATH": str(root / "bin"),
                                          "SDL3_DIR": "", "SDL3_PATH": ""}), \
                mock.patch.object(nk_doctor_checks.platform, "system", return_value="Windows"), \
                mock.patch.object(self.nk_cli, "_SYSTEM_INCLUDE_DIRS", ()), \
                mock.patch.object(nk_doctor_checks, "_validate_pe_x64", return_value=(True, "")):
            self.assertEqual(self.nk_cli._android_sdl3_include(os.environ), include)

    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_a_renamed_player_builds_for_android_without_its_names(self) -> None:
        """#5956: a player built with APP_NAME and APP_ID hands them to a build for this PC. Make
        refuses them for Android, so there the build gets neither, not even inherited ones."""
        import build_profile  # noqa: PLC0415

        (self.root / "harness.c").write_text(_RENAMED_BUILDER_HARNESS, encoding="utf-8")
        program = self.root / "harness"
        identity = build_profile.app_identity("Example Port", "Example.Port")
        core = ROOT / "src" / "core"
        subprocess.run(
            ["cc", "-std=c11", "-D_GNU_SOURCE", f"-I{core}", f"-I{ROOT / 'src' / 'player'}",
             *shlex.split(build_profile.app_identity_make_flags(identity)),
             str(self.root / "harness.c"), str(ROOT / "src" / "player" / "package_builder.c"),
             *(str(core / name) for name in ("nk_platform_posix.c", "nk_json.c", "nk_shared_helpers.c", "nk_zip.c",
                                             "nk_psp_inflate.c")),
             "-ldl", "-lm", "-pthread", "-o", str(program)], check=True)
        environment = dict(os.environ, NK_APP_NAME="Inherited", NK_APP_ID="Inherited.Id")
        for apk, expected in (("", "name=Example Port id=Example.Port"),
                              ("nakagawa.apk", "name=(unset) id=(unset)")):
            with self.subTest(apk=apk):
                ran = subprocess.run([str(program), str(self.user), apk], env=environment, check=False,
                                     capture_output=True, text=True, timeout=60)
                self.assertEqual(ran.returncode, 0, ran.stderr)
                self.assertEqual(ran.stdout.strip(), expected)

    def test_both_package_routes_key_the_apk_sdl3_alike(self) -> None:
        """#3967: nk_cli and the planner derive one cache key for an Android build, and it
        names the libSDL3.so ANDROID_SDL3_LIBDIR holds; a host build's key names none."""
        import title_codegen_plan as plan  # noqa: PLC0415

        package_cache = self.nk_cli.package_cache
        manifest = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(encoding="utf-8"))
        manifest_path = self.root / "manifest.json"
        manifest_path.write_text(plan.canonical_json(manifest), encoding="utf-8")
        elf_path = self.root / "synthetic.elf"
        elf_path.write_bytes(b"synthetic elf")
        executable_hash = package_cache.sha256_file(elf_path)
        built_plan = plan.build_plan(manifest, game_name="synthetic", game_elf=elf_path,
                                     build_dir=self.root / "build", codegen_profile="none")
        input_hashes = plan._hash_package_inputs(manifest_path, elf_path, [], {}, None)
        identity = package_cache.build_title_input_identity(
            manifest=manifest, executable_name="synthetic.elf",
            executable_sha256=executable_hash, modules=[])
        sdl3 = self.root / "sdl3"
        sdl3.mkdir()
        (sdl3 / "libSDL3.so").write_bytes(b"\x7fELF synthetic APK SDL3")
        keys: dict[str, Any] = {}
        with mock.patch.dict(os.environ, {"ANDROID_SDL3_LIBDIR": str(sdl3)}), \
                mock.patch.object(package_cache, "compiler_identity", return_value="clang:fixture"), \
                mock.patch.object(package_cache, "compiler_target",
                                  return_value="aarch64-unknown-linux-android29"):
            environment = dict(os.environ)
            for target in ("android", "host"):
                with mock.patch.object(self.nk_cli, "_runtime_build_environment",
                                       return_value=dict(environment)):
                    cli_key = self.nk_cli._current_package_cache_key(
                        manifest, manifest_path, executable_hash, None, None, identity,
                        target=target)
                planner_key, _options, _digests = plan._cache_key_for_build(
                    input_hashes=input_hashes, title_input_identity=identity, plan=built_plan,
                    selected_optional=set(), funcs_per_chunk=2000, compiler_name="clang",
                    target=target)
                with self.subTest(target=target):
                    self.assertEqual(cli_key, planner_key)
                keys[target] = cli_key
        self.assertEqual(keys["android"]["native"]["components"]["sdl3_library_sha256"],
                         package_cache.sha256_file(sdl3 / "libSDL3.so"))
        self.assertNotIn("sdl3_library_sha256", keys["host"]["native"]["components"])
        self.assertEqual(keys["android"]["aot"], keys["host"]["aot"])

    def test_two_ndks_with_the_same_starter_file_get_different_keys(self) -> None:
        """#5956: the file that starts the NDK's Clang is the same in two NDKs, so the version
        that Clang gives itself tells them apart. An NDK that only moved keeps its key."""
        package_cache = self.nk_cli.package_cache
        builds = {"old": "clang version 20.0.0 (build 1)", "new": "clang version 21.0.0 (build 2)",
                  "moved": "clang version 21.0.0 (build 2)"}
        drivers = {_fake_ndk(self.root / name).as_posix(): name for name in builds}

        def run(argv: list[str], **_kwargs: Any) -> subprocess.CompletedProcess[str]:
            driver = Path(argv[0])
            if argv[1] == "--version":
                answer = f"{builds[drivers[driver.as_posix()]]}\nInstalledDir: {driver.parent}\n"
                return subprocess.CompletedProcess(argv, 0, stdout=answer, stderr="")
            # As Clang answers: it has no -dumpfullversion, and a program it lacks is a bare name.
            return subprocess.CompletedProcess(argv, 1, stdout="", stderr="no input files")

        with mock.patch.object(package_cache.subprocess, "run", side_effect=run):
            keys = {name: package_cache.compiler_identity(
                driver, repository_root=self.root, environment={"PATH": ""})
                for driver, name in drivers.items()}
        self.assertNotEqual(keys["old"], keys["new"])
        self.assertIn("|version=clang version 21.0.0 (build 2)|", keys["new"])
        self.assertEqual(keys["new"], keys["moved"])

    def test_the_overrides_last_only_for_the_build(self) -> None:
        name = "NK_ANDROID_EXPORT_TEST_VALUE"
        with mock.patch.dict(os.environ, {name: "before"}):
            with self.nk_cli._environment_overrides({name: "during", name + "_NEW": "x"}):
                self.assertEqual(os.environ[name], "during")
            self.assertEqual(os.environ[name], "before")
            self.assertNotIn(name + "_NEW", os.environ)
            with self.nk_cli._environment_overrides({name: None}):
                self.assertNotIn(name, os.environ)
            self.assertEqual(os.environ[name], "before")

    def _command_args(self, **overrides: Any) -> types.SimpleNamespace:
        """A build-package command line, as argparse hands it to cmd_build_package."""
        args = types.SimpleNamespace(
            disc_id="ULUS99998", user_data_root=self.user, target="android",
            enhancement_package=None, experimental_60hz=False, code_hook_package=None,
            ace_cull=False, build_speed=None, progress_json=None, log_file=None,
            register_local_compatibility_record=False, android_ndk=None, android_apk=None,
            aot_stage_dir=None, no_decrypt=False)
        for name, value in overrides.items():
            setattr(args, name, value)
        return args

    def test_an_export_checks_the_android_toolchain_for_every_variant(self) -> None:
        import title_codegen_plan as plan  # noqa: PLC0415

        with mock.patch.object(plan.sys, "platform", "linux"), \
                mock.patch.object(self.nk_cli, "_android_export_environment",
                                  side_effect=self.nk_cli.PackageBuildError("ANDROID_APK_REQUIRED")):
            for name, value in (("enhancement_package", Path("package.json")),
                                ("experimental_60hz", True),
                                ("code_hook_package", Path("hook.json")),
                                ("ace_cull", True)):
                with self.subTest(option=name):
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr):
                        status = self.nk_cli.cmd_build_package(self._command_args(**{name: value}))
                    self.assertNotEqual(status, 0)
                    self.assertIn("ANDROID_APK_REQUIRED", stderr.getvalue())
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                status = self.nk_cli.cmd_build_package(
                    self._command_args(target="host", ace_cull=True))
        # The PC's own route keeps its variants: no Android refusal or requirement reaches it.
        self.assertNotEqual(status, 0)
        self.assertNotIn("ANDROID_APK_REQUIRED", stderr.getvalue())

    def test_an_export_package_is_recognized_only_in_the_app_inbox_layout(self) -> None:
        """Only exports/android/<disc>/packages/<disc> is an export package: that check names
        where the title-input-identities/ copy and the swap backups go."""
        export = self.nk_cli.android_export_root(self.user, "ULUS99998")
        self.assertTrue(self.nk_cli._is_android_export_package(export / "packages" / "ULUS99998"))
        for other in (export / "packages" / "ULUS99997",
                      self.user / "data" / "android" / "ULUS99998" / "packages" / "ULUS99998",
                      self.user / "exports" / "ULUS99998" / "packages" / "ULUS99998",
                      self.user / "exports" / "ios" / "ULUS99998" / "packages" / "ULUS99998",
                      self.user / "packages" / "ULUS99998",
                      export / "packages"):
            with self.subTest(path=other.relative_to(self.user).as_posix()):
                self.assertFalse(self.nk_cli._is_android_export_package(other))

    def test_a_configured_ndk_driver_uses_its_cmd_sibling_only_on_windows(self) -> None:
        driver = self.root / "aarch64-linux-android29-clang"
        driver.touch()
        wrapper = driver.with_suffix(".cmd")
        wrapper.touch()
        (self.root / "libSDL3.so").touch()
        environ = {"CC": str(driver), "CC_TARGET": "aarch64-unknown-linux-android29",
                   "ANDROID_SDL3_INCLUDE": str(self._host_include()), "ANDROID_SDL3_LIBDIR": str(self.root)}
        args = mock.Mock(android_ndk=None, android_apk=None)
        for platform in ("win32", "linux", "darwin"):
            with self.subTest(platform=platform), mock.patch.object(sys, "platform", platform):
                overrides = self.nk_cli._android_export_environment(args, self.user, environ)
                self.assertEqual(overrides.get("CC"), wrapper.as_posix() if platform == "win32" else None)
        with mock.patch.object(self.nk_cli, "sys", mock.Mock(platform="win32")):
            environ.update(CC=driver.name, PATH=str(driver.parent))
            self.assertEqual(self.nk_cli._android_export_environment(args, self.user, environ).get("CC"),
                             wrapper.as_posix())
            environ["CC"] = str(wrapper)
            self.assertNotIn("CC", self.nk_cli._android_export_environment(args, self.user, environ))

    def test_windows_refuses_a_configured_ndk_driver_without_its_cmd_sibling(self) -> None:
        with mock.patch.object(sys, "platform", "win32"):
            wrapper = _fake_ndk(self.root / "configured")
            wrapper.unlink()
            other_ndk = self.root / "other"
            other = _fake_ndk(other_ndk)
        (self.root / "libSDL3.so").touch()
        environ = {"ANDROID_NDK_HOME": str(other_ndk), "PATH": f"{wrapper.parent}{os.pathsep}{other.parent}",
                   "ANDROID_SDL3_INCLUDE": str(self._host_include()), "ANDROID_SDL3_LIBDIR": str(self.root)}
        args = mock.Mock(android_ndk=None, android_apk=None)
        driver = wrapper.with_suffix("")
        for cc in (str(driver), driver.name):
            environ["CC"] = cc
            with self.subTest(cc=cc), mock.patch.object(self.nk_cli, "sys", mock.Mock(platform="win32")), \
                    mock.patch.object(self.nk_cli.package_cache, "compiler_target", return_value="unavailable"):
                with self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_NDK_UNUSABLE") as error:
                    self.nk_cli._android_export_environment(args, self.user, environ)
                self.assertIn(str(wrapper), str(error.exception))

    def test_a_custom_android_compiler_and_sdl3_are_used_as_given(self) -> None:
        headers = self.root / "android-headers"
        (headers / "SDL3").mkdir(parents=True)
        (headers / "SDL3" / "SDL_version.h").write_text("#define SDL_MAJOR_VERSION 3\n",
                                                         encoding="ascii")
        libdir = self.root / "apk-libs"
        libdir.mkdir()
        (libdir / "libSDL3.so").write_bytes(b"\x7fELF synthetic")
        environ = {"CC": str(self.root / "custom-android-clang"),
                   "ANDROID_SDL3_INCLUDE": str(headers),
                   "ANDROID_SDL3_LIBDIR": str(libdir)}
        with mock.patch.object(sys, "platform", "win32"), \
                mock.patch.object(self.nk_cli.package_cache, "compiler_target",
                                  return_value="aarch64-unknown-linux-android29"):
            overrides = self.nk_cli._android_export_environment(
                mock.Mock(android_ndk=None, android_apk=None), self.user, environ)
        self.assertEqual(overrides, {})
        # A folder named for SDL3 that holds no libSDL3.so is not the SDL3 the title links.
        environ["ANDROID_SDL3_LIBDIR"] = str(self.root / "no-library")
        (self.root / "no-library").mkdir()
        with mock.patch.object(self.nk_cli.package_cache, "compiler_target",
                               return_value="aarch64-unknown-linux-android29"), \
                self.assertRaisesRegex(self.nk_cli.PackageBuildError, "ANDROID_APK_REQUIRED"):
            self.nk_cli._android_export_environment(
                mock.Mock(android_ndk=None, android_apk=None), self.user, environ)

    def test_the_export_destination_is_its_own_inbox_folder(self) -> None:
        """The cache check chooses the export's package folder, not the PC's, before any
        build (a stubbed check: it stops once the destination and the cache key are set)."""
        import title_codegen_plan as plan  # noqa: PLC0415

        manifest = json.loads((ROOT / "assets" / "titles" / "synthetic.json").read_text(
            encoding="utf-8"))
        state = types.SimpleNamespace(
            actual_hash="a" * 64,
            args=mock.Mock(target="android", enhancement_package=None, experimental_60hz=False,
                           code_hook_package=None, ace_cull=False, instruction_trace=False,
                           aot_stage_dir=None),
            cache_dir=self.user / "cache" / "packages" / "ULUS99998",
            cached_header=None, disc_id="ULUS99998",
            entry={"title_id": "synthetic-allegrex-v1"}, manifest=manifest,
            manifest_cache_path=self.root / "manifest.json", module_dir=None,
            reporter=mock.Mock(is_json_stdout=True), stage_observer=None,
            title_input_identity={"disc": {"id": "ULUS99998", "disc_version": None}},
            user_root=self.user,
        )
        key = {"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}}
        with mock.patch.object(plan.sys, "platform", "linux"), \
                mock.patch.object(self.nk_cli, "_select_enhancement_package",
                                  return_value=(None, self.user / "packages" / "ULUS99998")), \
                mock.patch.object(self.nk_cli, "_current_package_cache_key", return_value=key), \
                mock.patch.object(self.nk_cli.package_cache, "package_cache_key",
                                  return_value=None), \
                mock.patch.object(self.nk_cli.package_cache, "compare_cache_keys",
                                  return_value=mock.Mock(action="rebuild", reasons=[])), \
                mock.patch.object(self.nk_cli.package_cache, "validate_package_cache",
                                  return_value=(False, "package is missing")), \
                mock.patch.object(self.nk_cli.package_cache, "aot_stage_root",
                                  return_value=self.user / "cache" / "aot-stages" / "stage"), \
                mock.patch.object(self.nk_cli.package_cache, "evaluate_aot_stage",
                                  return_value=mock.Mock(accepted=False)):
            self.nk_cli._package_cache_check(state)
        self.assertEqual(state.target_dir, self.nk_cli.android_export_root(
            self.user, "ULUS99998") / "packages" / "ULUS99998")

    def test_an_export_never_lands_in_the_checkout(self) -> None:
        """The export is written under the per-user data root; one inside the checkout is
        refused before anything is read or built (AGENTS.md section 5)."""
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            status = self.nk_cli.cmd_build_package(
                self._command_args(user_data_root=ROOT / "exports"))
        self.assertNotEqual(status, 0)
        self.assertIn("must stay in per-user data", stderr.getvalue())
        # The same command with a per-user root gets past that refusal to its own checks.
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            status = self.nk_cli.cmd_build_package(self._command_args())
        self.assertNotEqual(status, 0)
        self.assertNotIn("must stay in per-user data", stderr.getvalue())


# A local run of the whole export route: the arm64 Nakagawa APK whose libSDL3.so the package
# links, and the NDK (found as the build finds it). Without them the route reports NOT_RUN. Hosted
# CI's android_build job names the APK it built and sets NK_ANDROID_EXPORT_REQUIRED=1 (#4644,
# #4977), which turns a missing input of this route or of the APK licence check into a failure.
ANDROID_EXPORT_APK = "NK_ANDROID_EXPORT_APK"
ANDROID_EXPORT_REQUIRED = "NK_ANDROID_EXPORT_REQUIRED"
# Where the export route leaves its game and first export for tools/android_test_runner.py app-smoke.
ANDROID_SMOKE_DIR = "NK_ANDROID_SMOKE_DIR"


def _export_not_run(case: unittest.TestCase, reason: str) -> NoReturn:
    """Report an export route or APK licence check that cannot run: a skip that says NOT_RUN and
    why, or with NK_ANDROID_EXPORT_REQUIRED=1 a failure, so a required check never passes by
    checking nothing."""
    if os.environ.get(ANDROID_EXPORT_REQUIRED) == "1":
        case.fail(f"{ANDROID_EXPORT_REQUIRED}=1: {reason}")
    case.skipTest(f"NOT_RUN: {reason}")


class AndroidPackageExportRouteTests(unittest.TestCase):
    """The export route end to end (#3956): a source-owned title built for Android on this PC."""

    def test_a_pc_build_for_android_writes_the_inbox_and_keeps_the_pc_package(self) -> None:
        import nk_cli  # noqa: PLC0415

        apk = os.environ.get(ANDROID_EXPORT_APK)
        if not apk:
            _export_not_run(self, f"{ANDROID_EXPORT_APK} names no arm64 Nakagawa APK")
        try:
            clang = nk_cli._resolve_android_ndk_clang(None, os.environ)
        except nk_cli.PackageBuildError as exc:
            _export_not_run(self, str(exc))
        import test_player_package_route as route  # noqa: PLC0415

        temporary = tempfile.TemporaryDirectory(prefix="nk-android-export-route-")
        self.addCleanup(temporary.cleanup)
        work = Path(temporary.name)
        fixture = mock.Mock(root=work, fixture_dir=work / "fixture", user_root=work / "user",
                            assertEqual=self.assertEqual)
        fixture.user_root.mkdir()
        fixture.stage_library = lambda *a: route.TestPlayerPackageRoute.stage_library(fixture, *a)
        route.TestPlayerPackageRoute.generate_fixture(fixture)
        host_package = fixture.user_root / "packages" / route.DISC_ID
        host_package.mkdir(parents=True)
        (host_package / "pc-package").write_text("kept", encoding="ascii")
        environment = dict(os.environ, NK_BUILD_ROOT=str(work / "make"), BUILD_ROOT=str(work / "make"))
        environment.pop("CC", None)

        def export_with(apk_path: str | Path, log_name: str) -> subprocess.CompletedProcess[str]:
            return subprocess.run(
                [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "build-package", route.DISC_ID,
                 "--user-data-root", str(fixture.user_root), "--target", "android",
                 "--android-apk", str(apk_path), "--log-file", str(work / log_name)],
                cwd=ROOT, env=environment, capture_output=True, text=True, timeout=3600)

        built = export_with(apk, "build.log")
        self.assertEqual(built.returncode, 0, (built.stdout + built.stderr)[-4000:])
        self.assertEqual((host_package / "pc-package").read_text(encoding="ascii"), "kept")
        export = nk_cli.android_export_root(fixture.user_root, route.DISC_ID)
        package = export / "packages" / route.DISC_ID
        self.assertTrue((export / "title-input-identities" / route.DISC_ID /
                         "title-input-identity.json").is_file())
        self.assertEqual(android_package_manifest_problems(package), [])
        # #5428: the whole export in one file, which a dot file left in the package prevents.
        self.assertTrue((export / f"{route.DISC_ID}{nk_cli.ANDROID_FILE_SUFFIX}").is_file(),
                        (built.stdout + built.stderr)[-4000:])
        self.assertEqual([path.name for path in package.rglob("*.dll")], [])
        # The emulator smoke plays this export (#4972): the nightly job passes it on.
        if smoke := os.environ.get(ANDROID_SMOKE_DIR):
            runner.write_smoke_payload(Path(smoke), fixture.user_root, export, fixture.iso_path, route.DISC_ID)
        document = json.loads((package / "package.json").read_text(encoding="utf-8"))
        library = package / document["executable"]["path"]
        with zipfile.ZipFile(apk) as archive:
            first_sdl3 = archive.read(nk_cli.ANDROID_APK_SDL3_MEMBER)
        sdl3_cache = fixture.user_root / "cache" / "android-sdl3"
        sdl3 = sdl3_cache / hashlib.sha256(first_sdl3).hexdigest()[:32]
        self.assertEqual((sdl3 / "libSDL3.so").read_bytes(), first_sdl3)
        stubs = (clang.parents[1] / "sysroot" / "usr" / "lib" / "aarch64-linux-android" /
                 str(nk_cli.ANDROID_TITLE_API))
        self.assertEqual(android_title_library_problems(library, sdl3, stubs), [])
        native = document["cache"]["key"]["native"]["components"]
        self.assertEqual(native["sdl3_library_sha256"], hashlib.sha256(first_sdl3).hexdigest())

        # #3967: the same disc exported for another APK, whose libSDL3.so differs, is relinked
        # against that library, never reused. The second library is the first with bytes after
        # its last section: the same ELF to the linker, another file to the cache key.
        second_apk = work / "second.apk"
        second_sdl3 = first_sdl3 + b"\0" * 64
        with zipfile.ZipFile(apk) as source, zipfile.ZipFile(second_apk, "w") as target:
            for info in source.infolist():
                data = source.read(info)
                target.writestr(info, second_sdl3 if info.filename ==
                                nk_cli.ANDROID_APK_SDL3_MEMBER else data)
        rebuilt = export_with(second_apk, "rebuild.log")
        output = rebuilt.stdout + rebuilt.stderr
        self.assertEqual(rebuilt.returncode, 0, output[-4000:])
        self.assertNotIn("PACKAGE_REUSED", output)
        self.assertNotIn("PACKAGE_REUSED", (work / "rebuild.log").read_text(encoding="utf-8"))
        self.assertIn("native:sdl3_library_sha256", output)
        document = json.loads((package / "package.json").read_text(encoding="utf-8"))
        self.assertEqual(document["cache"]["key"]["native"]["components"]["sdl3_library_sha256"],
                         hashlib.sha256(second_sdl3).hexdigest())
        self.assertEqual(android_package_manifest_problems(package), [])
        second_folder = sdl3_cache / hashlib.sha256(second_sdl3).hexdigest()[:32]
        self.assertEqual((second_folder / "libSDL3.so").read_bytes(), second_sdl3)
        self.assertEqual(android_title_library_problems(
            package / document["executable"]["path"], second_folder, stubs), [])


# The pinned SDL3 and SDL3_ttf checkout the APK was built from (Gradle's nk.depsDir), which makes
# the SDL3_ttf texts byte-checked too; without it they are checked present and not empty.
ANDROID_DEPS_DIR = "NK_ANDROID_DEPS_DIR"


class AndroidApkLicenceTextTests(unittest.TestCase):
    """A built APK carries every licence text, byte for byte (#4541), and the OFL text of every font it
    carries (#4645). It runs only when
    NK_ANDROID_EXPORT_APK names an APK built from this checkout (`gradle -p android assembleDebug
    -Pnk.abis=arm64-v8a`) and skips otherwise; hosted CI's android_build job runs it on the APK it
    builds (#4644). It needs only the APK, so a host without the NDK still runs it. The SDL3_ttf
    texts are checked byte for byte when NK_ANDROID_DEPS_DIR names the pinned checkout, and present
    and not empty without it; NK_ANDROID_EXPORT_REQUIRED=1 requires that checkout too."""

    def test_the_apk_carries_every_licence_text_byte_for_byte(self) -> None:
        apk = os.environ.get(ANDROID_EXPORT_APK)
        if not apk:
            _export_not_run(self, f"{ANDROID_EXPORT_APK} names no Nakagawa APK")
        deps = os.environ.get(ANDROID_DEPS_DIR)
        if not deps and os.environ.get(ANDROID_EXPORT_REQUIRED) == "1":
            self.fail(f"{ANDROID_EXPORT_REQUIRED}=1: {ANDROID_DEPS_DIR} names no pinned SDL3_ttf checkout, so its "
                      "texts would be checked present and not empty only")
        expected = apk_expected_licence_texts(Path(deps) if deps else None)
        self.assertEqual(apk_licence_problems(Path(apk), expected), [])
        self.assertEqual(apk_font_licence_problems(Path(apk), apk_project_fonts()), [])


# Compile the real activity callbacks with a controllable UI queue and a real run file.
_STARTUP_ACTIVITY = r"""package io.github.jstar269.nakagawa;
import java.io.*;
import java.nio.file.*;
import java.util.function.BooleanSupplier;

class Host {
    void onWindowFocusChanged(boolean focused) {}
    protected void main() {}
    static class Intent {
        static final int FLAG_ACTIVITY_REORDER_TO_FRONT = 1;
        Intent(Object owner, Class<?> target) {}
        Intent addFlags(int flags) { return this; }
    }
    static class LauncherActivity {}
    static class NakagawaHost {
        static final String TAG = "test";
        static File dataDir(TitleActivity activity) { return activity.data; }
    }
    static class Log {
        static void w(String tag, String text, Throwable error) { throw new AssertionError(error); }
        static void e(String tag, String text, Throwable... error) { System.err.println(text); }
    }
    abstract static class FileObserver {
        static final int MODIFY = 2;
        FileObserver(File file, int mask) {}
        void startWatching() {}
        void stopWatching() {}
        abstract void onEvent(int event, String path);
    }
}

class TitleActivity extends Host {
    static final int EXIT_NOT_STARTED = 127;
    String mLibraryPath, mLibraryName = "";
    void endProcess(int code, TitleLibrary.StartFailure reason) {
        System.out.println(code + " " + reason);
    }
    File data;
    boolean focus;
    int requests;
    Runnable queued;
    void runOnUiThread(Runnable task) { queued = task; }
    boolean hasWindowFocus() { return focus; }
    boolean isFinishing() { return false; }
    boolean isDestroyed() { return false; }
    void startActivity(Intent intent) { requests++; }

    // ACTIVITY
    public static void main(String[] args) throws IOException {
        TitleActivity a = new TitleActivity();
        if (args[1].equals("load")) {
            a.mLibraryPath = args[0];
            a.main();
            return;
        }
        a.data = new File(args[0]);
        File log = new File(a.data, "cache/player-boot-1-2.events");
        Files.createDirectories(log.getParentFile().toPath());
        Files.writeString(log.toPath(), "BOOT_EVENT phase=stop reason=semantic-boundary boundary=unsupported-interpreter-form\n");
        a.watchStartup(log);
        a.mStartupObserver.onEvent(FileObserver.MODIFY, log.getName());
        a.focus = args[1].equals("queued");
        if (!a.focus) a.queued.run();
        if (!args[1].equals("live")) {
            Files.writeString(log.toPath(), "BOOT_EVENT phase=first_frame source=gpu presented=1\n",
                              StandardOpenOption.APPEND);
        }
        if (a.focus) a.queued.run();
        a.focus = true;
        a.onWindowFocusChanged(true);
        a.onWindowFocusChanged(true);
        System.out.println(a.requests);
    }
}
"""


_TITLE_LIBRARY_PROBE ="""package io.github.jstar269.nakagawa;

public final class TitleLibraryProbe {
    public static void main(String[] args) throws java.io.IOException {
        if (args[0].equals("--startup")) {
            TitleLibrary.Startup startup = new TitleLibrary.Startup();
            for (int i = 1; i < args.length; i++) {
                for (char c : args[i].toCharArray()) startup.accept(c);
                System.out.println(startup.frame ? "FRAME" : startup.stop ? "STOP" : "WAIT");
            }
            return;
        }
        if (args[0].equals("--launch-file")) {
            for (int i = 3; i < args.length; i++) {
                System.out.println(TitleLibrary.launchFile(args[i], args[1], args[2]) == null ? "REFUSED" : "OK");
            }
            return;
        }
        if (args[0].equals("--boot-events")) {
            for (int i = 2; i < args.length; i++) {
                System.out.println(TitleLibrary.bootEventsFile(args[i], args[1]) == null ? "REFUSED" : "OK");
            }
            return;
        }
        if (args[0].equals("--variable")) {
            for (int i = 2; i < args.length; i++) {
                int eq = args[i].indexOf('=');
                boolean taken = TitleLibrary.launchVariable(args[i].substring(0, eq), args[i].substring(eq + 1), args[1]);
                System.out.println(taken ? "OK" : "REFUSED");
            }
            return;
        }
        if (args[0].equals("--launch-variables")) {
            for (String name : new java.util.TreeSet<>(TitleLibrary.launchVariables())) System.out.println(name);
            return;
        }
        if (args[0].equals("--arguments")) {
            // Each list as am start's --esa gives it: its arguments joined by commas.
            for (int i = 2; i < args.length; i++) {
                String[] list = args[i].isEmpty() ? new String[0] : args[i].split(",", -1);
                System.out.println(TitleLibrary.launchArguments(list, args[1]) ? "OK" : "REFUSED");
            }
            return;
        }
        if (args[0].equals("--write-status")) {
            boolean recorded = TitleLibrary.writeStatus(args[1], Integer.parseInt(args[2]),
                args.length > 3 ? TitleLibrary.StartFailure.valueOf(args[3]) : null,
                e -> System.out.println(e.getClass().getSimpleName()));
            System.out.println(recorded ? "RECORDED" : "FAILED");
            return;
        }
        if (args[0].equals("--record-start")) {
            TitleLibrary.StartFailure reason = TitleLibrary.recordStart(args[1], Integer.parseInt(args[2]),
                e -> System.err.println("FAILURE " + e.getClass().getSimpleName()));
            if (args.length == 4 && reason == null &&
                    !TitleLibrary.writeStatus(args[1], Integer.parseInt(args[2]), null, e -> {}))
                throw new AssertionError();
            System.out.println(reason == null ? "START" : reason.name());
            if (args.length == 4) System.in.read();
            return;
        }
        for (int i = 2; i < args.length; i++) {
            TitleLibrary.Choice choice = TitleLibrary.resolve(args[i], args[0], args[1],
                e -> System.err.println("FAILURE " + e.getClass().getSimpleName() + " " + e.getMessage()));
            System.out.println(choice == null ? "REFUSED" : choice.path + "|" + choice.bundledName);
        }
    }
}
"""


_HTTPS_GET_PROBE = """package io.github.jstar269.nakagawa;

import java.io.*;
import java.net.*;
import java.util.*;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CountDownLatch;

public final class HttpsGetProbe {
    static final List<String> log = Collections.synchronizedList(new ArrayList<>());
    static final CountDownLatch asked = new CountDownLatch(1);

    /** Waits for the request's own thread to end, as close() does not. */
    static void ended() throws InterruptedException {
        for (Thread thread : Thread.getAllStackTraces().keySet()) {
            if (thread.getName().equals("nakagawa-https")) thread.join(10000);
        }
    }

    /** A connection that answers from the test's script and records what it was asked. */
    static final class Fake extends HttpURLConnection {
        final int status;
        final String location;
        final long length;
        final byte[] body;
        final boolean failConnect;
        final boolean failRead;
        /** Set: the answer comes only when the connection is told to stop, and before that call is back. */
        CountDownLatch stopped;
        Fake(URL url, int status, String location, long length, byte[] body,
             boolean failConnect, boolean failRead) {
            super(url);
            this.status = status; this.location = location; this.length = length;
            this.body = body; this.failConnect = failConnect; this.failRead = failRead;
        }
        @Override public void connect() {}
        @Override public void disconnect() {
            log.add("disconnect");
            if (stopped == null || stopped.getCount() == 0) return;
            stopped.countDown();
            try { ended(); } catch (InterruptedException e) { throw new AssertionError(e); }
        }
        @Override public boolean usingProxy() { return false; }
        @Override public void setRequestProperty(String key, String value) { log.add("header " + key + "=" + value); }
        @Override public int getResponseCode() throws IOException {
            log.add("getResponseCode");
            log.add("follow=" + getInstanceFollowRedirects() + " cache=" + getUseCaches()
                    + " connect=" + getConnectTimeout() + " read=" + getReadTimeout()
                    + " method=" + getRequestMethod());
            if (stopped != null) {
                asked.countDown();
                try { stopped.await(); } catch (InterruptedException e) { throw new AssertionError(e); }
                throw new SocketException("Socket closed");
            }
            if (failConnect) throw new IOException("no route");
            return status;
        }
        @Override public String getHeaderField(String name) { return name.equals("Location") ? location : null; }
        @Override public String getContentType() { return null; }
        @Override public long getContentLengthLong() { return length; }
        private InputStream stream() {
            return new ByteArrayInputStream(body) {
                @Override public synchronized int read(byte[] b, int off, int len) {
                    if (failRead) throw new UncheckedIOException(new IOException("reset"));
                    return super.read(b, off, len);
                }
            };
        }
        @Override public InputStream getInputStream() { log.add("body"); return stream(); }
        @Override public InputStream getErrorStream() { log.add("error-body"); return stream(); }
    }

    public static void main(String[] args) throws Exception {
        // args: url status location length body failConnect failRead readSize closeEarly
        int[] opened = {0};
        boolean interrupt = args[7].equals("-1");   // the waiting thread is interrupted meanwhile
        boolean cancel = interrupt || args[7].equals("0");   // given up while the server is silent
        boolean closeEarly = args[8].equals("1");
        CompletableFuture<HttpsGet> request = new CompletableFuture<>();
        HttpsGet get = HttpsGet.open(args[0], "NakagawaRecomp/Test", url -> {
            opened[0]++;
            if (closeEarly) request.join().close();
            Fake fake = new Fake(url, Integer.parseInt(args[1]), args[2].isEmpty() ? null : args[2],
                                 Long.parseLong(args[3]), args[4].getBytes("UTF-8"),
                                 args[5].equals("1"), args[6].equals("1"));
            if (cancel) fake.stopped = new CountDownLatch(1);
            return fake;
        });
        request.complete(get);
        if (cancel) {
            asked.await();
            if (interrupt) {
                Thread.currentThread().interrupt();
                boolean answered = get.answered(10000);
                System.out.println("answered=" + answered + " status=" + get.status
                                   + " interrupted=" + Thread.interrupted());
                Thread.currentThread().interrupt();
                int count = get.read(new byte[8], 8, 10000);
                System.out.println("read=" + count + " interrupted=" + Thread.interrupted());
            }
            get.close();
            ended();
            for (Thread thread : Thread.getAllStackTraces().keySet()) {
                if (thread.getName().equals("nakagawa-https-stop")) thread.join(10000);
            }
            for (String line : log) System.out.println(line);
            return;
        }
        boolean answered = get != null && get.answered(10000) && get.status != HttpsGet.NO_ANSWER;
        System.out.println("opened=" + opened[0]);
        if (!answered) {
            System.out.println("answer=none");
        } else {
            System.out.println("status=" + get.status + " location=" + get.location + " length=" + get.contentLength);
            byte[] buffer = new byte[8];
            StringBuilder text = new StringBuilder();
            int size = Integer.parseInt(args[7]);
            for (int n; (n = get.read(buffer, size, 10000)) > 0; ) text.append(new String(buffer, 0, n, "UTF-8")).append('|');
            System.out.println("read=" + text + " last=" + get.read(buffer, size, 10000));
        }
        if (get != null && !closeEarly) get.close();
        ended();
        for (String line : log) System.out.println(line);
    }
}
"""


class AndroidNativeHttpsTests(unittest.TestCase):
    @unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
    def test_worker_token_serves_news_and_cheat_db(self) -> None:
        """Exercise the Android native request with the same token both player jobs require."""
        with tempfile.TemporaryDirectory(prefix="nk-android-native-https-") as tmp:
            work = Path(tmp)
            harness = work / "probe.c"
            harness.write_text(r'''
#include "package_builder.c"
#include "cheat_db.h"
#include "news.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

struct NkAndroidHttps { bool read; };
static NkAndroidHttps answer;
static int opened, closed;
static const char payload[] = "synthetic response";

bool nk_platform_android_https_get(const char *url, const char *agent, NkAndroidHttpsGoOn go_on,
                                   void *go_on_context, NkAndroidHttpsHead *head,
                                   NkAndroidHttps **out) {
    assert(go_on && go_on(go_on_context) && "the wait must be able to see a cancel");
    assert((strcmp(url, NK_NEWS_URL) == 0 && strcmp(agent, NK_NEWS_USER_AGENT) == 0) ||
           (strcmp(url, NK_CHEAT_DB_SOURCES_URL) == 0 && strcmp(agent, NK_CHEAT_DB_USER_AGENT) == 0));
    ++opened;
    answer.read = false;
    memset(head, 0, sizeof(*head));
    head->status = 200;
    snprintf(head->media_type, sizeof(head->media_type), "text/plain; charset=utf-8");
    head->has_length = true;
    head->length = sizeof(payload) - 1;
    *out = &answer;
    return true;
}

bool nk_platform_android_https_read(NkAndroidHttps *hop, unsigned char *buf, size_t capacity,
                                    size_t *size) {
    assert(hop == &answer && capacity >= sizeof(payload));
    *size = hop->read ? 0 : sizeof(payload) - 1;
    memcpy(buf, payload, *size);
    hop->read = true;
    return true;
}

void nk_platform_android_https_close(NkAndroidHttps *hop) {
    assert(hop == &answer);
    ++closed;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    bool news = strcmp(argv[1], "news") == 0;
    const char *url = news ? NK_NEWS_URL : NK_CHEAT_DB_SOURCES_URL;
    const char *host = news ? NK_NEWS_HOST : NK_CHEAT_DB_HOST;
    PackageHttpOptions options = {news ? NK_NEWS_USER_AGENT : NK_CHEAT_DB_USER_AGENT,
                                  package_http_cancel_create()};
    assert(options.cancel && "Android native worker requires a cancellation token");
    PackageHttpResponse response;
    assert(package_builder_native_transport_request(&options, url, host, "GET", NULL, NULL, 0,
                                                     &response));
    assert(opened == 1 && response.http_status == 200 && strcmp(response.final_url, url) == 0);
    assert(package_http_type_matches(&response, "text/plain"));
    assert(!package_http_type_matches(&response, "application/json"));
    unsigned char bytes[sizeof(payload)];
    size_t size;
    assert(response.read(response.context, bytes, sizeof(bytes), &size));
    assert(size == sizeof(payload) - 1 && memcmp(bytes, payload, size) == 0);
    assert(response.read(response.context, bytes, sizeof(bytes), &size) && size == 0);
    package_http_cancel(options.cancel);
    assert(!response.read(response.context, bytes, sizeof(bytes), &size) && size == 0);
    response.close(response.context);
    assert(!package_builder_native_transport_request(&options, url, host, "GET", NULL, NULL, 0,
                                                      &response));
    assert(opened == 1 && closed == 1);
    assert(response.refused && strstr(response.refused, "canceled"));
    /* Only the feature's own host is asked, and no key leaves on this client. */
    package_http_cancel_destroy(options.cancel);
    options.cancel = NULL;
    /* Go offline refuses it by its own name, also when the switch went on after the first look. */
    nk_offline_force_for_test(true);
    assert(!package_builder_native_transport_request(&options, url, host, "GET", NULL, NULL, 0,
                                                      &response));
    assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    PackageHttpHop hop;
    assert(!android_get_once(NULL, url, options.user_agent, &hop) && opened == 1);
    assert(hop.refused && strcmp(hop.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    nk_offline_force_for_test(false);
    assert(!package_builder_native_transport_request(&options, url, "other.example", "GET", NULL,
                                                      NULL, 0, &response));
    assert(!package_builder_native_transport_get_following(&options, url, "other.example", &response));
    assert(!package_builder_native_transport_get_with_key(&options, url, host, "key", &response));
    assert(opened == 1 && closed == 1);
    return 0;
}
''', encoding="utf-8")
            player = ROOT / "src" / "player"
            program = work / "probe"
            subprocess.run(["cc", "-std=gnu11", "-Werror=incompatible-pointer-types", "-D__ANDROID__",
                            "-ffunction-sections", "-fdata-sections", "-I", str(ROOT / "src" / "core"),
                            "-I", str(player), str(ROOT / "src" / "core" / "nk_shared_helpers.c"), str(harness),
                            "-Wl,--gc-sections", "-o", str(program)], check=True, timeout=60)
            for feature in ("news", "cheat-db"):
                with self.subTest(feature=feature):
                    ran = subprocess.run([str(program), feature], cwd=work, check=False,
                                         capture_output=True, text=True, timeout=10)
                    self.assertEqual(ran.returncode, 0, ran.stderr)


_HTTPS_CANCEL_JAVA = r"""package io.github.jstar269.nakagawa;

import java.io.*;
import java.net.*;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/** The player's native request over HttpsGet, with a server that stops answering. */
public final class HttpsCancelProbe {
    static final CountDownLatch blocked = new CountDownLatch(1);
    static final CountDownLatch never = new CountDownLatch(1);
    static final CountDownLatch disconnected = new CountDownLatch(1);

    /** Holds its caller as a stalled network does. disconnect() does not end it, and waits for
        the network itself: the player must get away whatever the system's client makes of that
        call. */
    static int stall() {
        blocked.countDown();
        boolean interrupted = false;
        while (true) {
            try { never.await(); return -1; } catch (InterruptedException e) { interrupted = true; }
        }
    }

    static final class Stalled extends HttpURLConnection {
        final String where;
        Stalled(URL url, String where) { super(url); this.where = where; }
        @Override public void connect() {}
        @Override public void disconnect() { disconnected.countDown(); stall(); }
        @Override public boolean usingProxy() { return false; }
        @Override public int getResponseCode() { return where.equals("answer") ? stall() : 200; }
        @Override public String getHeaderField(String name) { return null; }
        @Override public String getContentType() { return "text/plain"; }
        @Override public long getContentLengthLong() { return 64; }
        @Override public InputStream getInputStream() {
            return new InputStream() {
                int given;
                @Override public int read() { throw new AssertionError(); }
                @Override public int read(byte[] b, int off, int len) {
                    if (given == 0) { b[off] = 'x'; given = 1; return 1; }
                    return where.equals("read") ? stall() : -1;
                }
            };
        }
    }

    static native void begin(String url, String host);
    static native void stop(boolean offline);
    static native String end();

    public static void main(String[] args) throws Exception {
        // args: library, where it stalls (answer, read, nowhere), how it ends (cancel, offline)
        URL.setURLStreamHandlerFactory(protocol -> !protocol.equals("https") ? null : new URLStreamHandler() {
            @Override protected URLConnection openConnection(URL url) { return new Stalled(url, args[1]); }
        });
        System.load(args[0]);
        begin("https://news.example/feed", "news.example");
        if (!args[1].equals("nowhere")) {
            blocked.await();
            stop(args[2].equals("offline"));
        }
        String said = end();
        // The request has ended by now; its connection is told so from a thread of its own.
        boolean told = !args[1].equals("nowhere") && disconnected.await(10, TimeUnit.SECONDS);
        System.out.println(said + " disconnected=" + told);
        System.out.flush();
    }
}
"""

_HTTPS_CANCEL_C = r"""
#include "nk_shared_helpers.h"
#include "package_builder.h"
#include <jni.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static char s_url[128], s_host[64], s_said[256];
static PackageHttpOptions s_options = {"NakagawaRecomp/Test", NULL};
static pthread_t s_thread;
static struct timespec s_stopped, s_left;

/* The player's worker: a native thread Java does not know. */
static void *work(void *unused) {
    PackageHttpResponse response;
    unsigned char byte[16];
    size_t size = 0, total = 0;
    (void)unused;
    bool opened = package_builder_native_transport_request(&s_options, s_url, s_host, "GET", NULL,
                                                           NULL, 0, &response);
    bool read = opened;
    while (read && (read = response.read(response.context, byte, sizeof(byte), &size)) && size) total += size;
    /* After a read that failed no other one starts. */
    bool again = opened && !read && response.read(response.context, byte, sizeof(byte), &size);
    if (opened) response.close(response.context);
    clock_gettime(CLOCK_MONOTONIC, &s_left);
    snprintf(s_said, sizeof(s_said), "opened=%d total=%zu whole=%d again=%d refused=%s failure=%s", opened,
             total, read, again, opened || !response.refused ? "-" : response.refused,
             opened || !response.failure ? "-" : response.failure);
    return NULL;
}

JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_begin(
    JNIEnv *env, jclass cls, jstring url, jstring host) {
    (void)cls;
    (*env)->GetStringUTFRegion(env, url, 0, (*env)->GetStringLength(env, url), s_url);
    (*env)->GetStringUTFRegion(env, host, 0, (*env)->GetStringLength(env, host), s_host);
    s_options.cancel = package_http_cancel_create();
    pthread_create(&s_thread, NULL, work, NULL);
}

JNIEXPORT void JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_stop(
    JNIEnv *env, jclass cls, jboolean offline) {
    (void)env;
    (void)cls;
    clock_gettime(CLOCK_MONOTONIC, &s_stopped);
    if (offline) nk_offline_force_for_test(true);
    else package_http_cancel(s_options.cancel);
}

JNIEXPORT jstring JNICALL Java_io_github_jstar269_nakagawa_HttpsCancelProbe_end(JNIEnv *env, jclass cls) {
    char line[320];
    (void)cls;
    pthread_join(s_thread, NULL);
    long ms = s_stopped.tv_sec == 0 ? 0 : (s_left.tv_sec - s_stopped.tv_sec) * 1000 +
                                          (s_left.tv_nsec - s_stopped.tv_nsec) / 1000000;
    snprintf(line, sizeof(line), "%s ms=%ld", s_said, ms);
    return (*env)->NewStringUTF(env, line);
}
"""


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
class AndroidHttpsCancelTests(unittest.TestCase):
    """Cancel, and Go offline, while the network holds a request (#5211): the player's native
    transport, its JNI side and HttpsGet as shipped, in one host JVM. Only the connection is a
    stand-in: it never comes back from the call it stalls in, nor from disconnect()."""

    work: Path
    command: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        headers = Path(javac).resolve().parents[1] / "include"
        if not (headers / "jni.h").is_file():
            raise unittest.SkipTest("the JDK's jni.h is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        scratch = tempfile.TemporaryDirectory(prefix="nk-https-cancel-")
        cls.addClassCleanup(scratch.cleanup)
        cls.work = Path(scratch.name)
        (cls.work / "android").mkdir()
        (cls.work / "android" / "log.h").write_text(
            "#pragma once\n#include <stdio.h>\n"
            "enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN, ANDROID_LOG_ERROR };\n"
            "#define __android_log_print(level, tag, ...) (fprintf(stderr, __VA_ARGS__), fputc('\\n', stderr))\n"
            '#define __android_log_write(level, tag, text) fprintf(stderr, "%s\\n", text)\n', encoding="utf-8")
        (cls.work / "probe.c").write_text(_HTTPS_CANCEL_C, encoding="utf-8")
        probe = cls.work / "HttpsCancelProbe.java"
        probe.write_text(_HTTPS_CANCEL_JAVA, encoding="utf-8")
        library, classes = cls.work / "libprobe.so", cls.work / "classes"
        core, player = ROOT / "src" / "core", ROOT / "src" / "player"
        # Hidden and collected: what the request does not reach (the launcher, processes) is dropped.
        # The NDK's AttachCurrentThread takes a JNIEnv **, the JDK's a void **.
        subprocess.run(["cc", "-std=gnu11", "-D_GNU_SOURCE", "-D__ANDROID__", "-w", "-Wno-incompatible-pointer-types",
                        "-fPIC", "-shared", "-fvisibility=hidden", "-ffunction-sections", "-fdata-sections",
                        f"-I{cls.work}", f"-I{headers}", f"-I{headers / 'linux'}", f"-I{core}",
                        f"-I{core / 'generated'}", f"-I{player}", f"-I{ROOT / 'src' / 'rt'}",
                        str(cls.work / "probe.c"), str(core / "nk_platform_posix.c"),
                        str(core / "nk_shared_helpers.c"), str(player / "package_builder.c"),
                        "-Wl,--gc-sections", "-Wl,-z,defs", "-pthread", "-ldl", "-lm", "-o", str(library)],
                       check=True, timeout=300)
        subprocess.run([javac, "-d", str(classes), "-encoding", "UTF-8",
                        str(ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java"), str(probe)],
                       check=True, capture_output=True, text=True, timeout=300)
        cls.command = [cast_str(java), "-Xcheck:jni", "-cp", str(classes),
                       "io.github.jstar269.nakagawa.HttpsCancelProbe", str(library)]

    def _ends(self, stalls: str, how: str) -> dict[str, str]:
        ran = subprocess.run([*self.command, stalls, how], check=False, capture_output=True, text=True, timeout=20)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertNotIn("WARNING in native method", ran.stdout)
        self.assertNotIn("FATAL ERROR in native method", ran.stdout + ran.stderr)
        line = next(line for line in ran.stdout.splitlines() if line.startswith("opened="))
        return dict(re.findall(r"(\w+)=(.*?)(?= \w+=|$)", line))

    def test_a_request_that_nothing_stops_is_read_whole(self) -> None:
        said = self._ends("nowhere", "cancel")
        self.assertEqual((said["opened"], said["total"], said["whole"]), ("1", "1", "1"))

    def test_a_stall_before_the_answer_ends_at_once(self) -> None:
        for how in ("cancel", "offline"):
            with self.subTest(how=how):
                said = self._ends("answer", how)
                self.assertEqual((said["opened"], said["refused"], said["failure"]),
                                 ("0", "-", "the request was cancelled"))
                self.assertLess(int(said["ms"]), 2000)
                self.assertEqual(said["disconnected"], "true")

    def test_a_stall_inside_a_read_ends_at_once(self) -> None:
        for how in ("cancel", "offline"):
            with self.subTest(how=how):
                said = self._ends("read", how)
                self.assertEqual((said["opened"], said["total"], said["whole"], said["again"]),
                                 ("1", "1", "0", "0"))
                self.assertLess(int(said["ms"]), 2000)
                self.assertEqual(said["disconnected"], "true")


_UPDATE_FILE_C = r"""
#include "update_check.h"
#include "nk_platform.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void put(const char *path, const char *text) {
    FILE *file = fopen(path, "wb");
    assert(file && fputs(text, file) >= 0 && fclose(file) == 0);
}

int main(void) {
    static const char apk[] = "nakagawa-recomp-1.2.0-android-arm64.apk";
    static const char newer[] = "nakagawa-recomp-1.3.0-android-arm64.apk";
    NkUpdateArchiveIdentity identity = {
        /* SHA-256 of "abc" */
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 3};
    put(apk, "abc");
    put(newer, "abc");
    /* The page opened again finds the file it checked, and no other one. */
    assert(nk_update_download_unchanged(apk, &identity));
    put(apk, "abd");
    assert(!nk_update_download_unchanged(apk, &identity));
    put(apk, "abcd");
    assert(!nk_update_download_unchanged(apk, &identity));
    assert(!nk_update_download_unchanged("gone.apk", &identity));
    assert(!nk_update_download_unchanged(apk, NULL));
    /* The new version removes the APK it came from, and keeps one that is still to be installed. */
    assert(nk_update_remove_installed_apks(".", "1.2.0") == 1);
    assert(!nk_platform_file_exists(apk) && nk_platform_file_exists(newer));
    return 0;
}
"""


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
class AndroidUpdateFileTests(unittest.TestCase):
    def test_a_download_survives_a_new_check_and_goes_after_its_install(self) -> None:
        """#5102: the updater as Android compiles it knows its own download again, so opening
        Settings > Updates a second time keeps Install, and the version that was installed from
        an APK removes it."""
        with tempfile.TemporaryDirectory(prefix="nk-update-file-") as tmp:
            work = Path(tmp)
            (work / "probe.c").write_text(_UPDATE_FILE_C, encoding="utf-8")
            core = ROOT / "src" / "core"
            flags = ["-std=gnu11", "-D_GNU_SOURCE", "-ffunction-sections", "-fdata-sections",
                     *(f"-I{ROOT / 'src' / part}" for part in ("core", "player", "ui", "rt")),
                     f"-I{core / 'generated'}"]
            subprocess.run(["cc", *flags, "-D__ANDROID__", "-Wall", "-Wextra", "-Werror", "-c",
                            str(ROOT / "src" / "player" / "update_check.c"), "-o", str(work / "update.o")],
                           check=True, timeout=120)
            subprocess.run(["cc", *flags, "-w", str(work / "probe.c"), str(work / "update.o"),
                            str(core / "nk_platform_posix.c"), str(core / "nk_shared_helpers.c"),
                            "-Wl,--gc-sections", "-pthread", "-ldl", "-lm", "-o", str(work / "probe")],
                           check=True, timeout=120)
            files = work / "files"
            files.mkdir()
            ran = subprocess.run([str(work / "probe")], cwd=files, check=False, capture_output=True,
                                 text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stderr)


_RUN_LOG_C = r"""
#include <unistd.h>
#include <sys/syscall.h>
#include <errno.h>
static int g_refuse;
/* Only the call that gives blocks back can be refused; every other one goes through. */
#define syscall(number, ...) \
    ((number) == SYS_fallocate && g_refuse ? (errno = EOPNOTSUPP, -1L) : (syscall)(number, __VA_ARGS__))
#include "nk_platform_posix.c"
#undef syscall

/* Whether the run's folder is on a file system that gives blocks back at all, asked with a file
   of its own: a run log that stopped for any other reason is a failure. */
static int gives_blocks_back(void) {
    char path[4096], block[8192] = {1};
    snprintf(path, sizeof(path), "%s/punch", getenv("NK_ANDROID_APP_DIR"));
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    int given = fd >= 0 && write(fd, block, sizeof(block)) == (ssize_t)sizeof(block) &&
                syscall(SYS_fallocate, fd, NK_FALLOC_FL_PUNCH_HOLE | NK_FALLOC_FL_KEEP_SIZE, (off_t)0,
                        (off_t)4096) == 0;
    int why = errno;
    if (fd >= 0) close(fd);
    unlink(path);
    return given || why != EOPNOTSUPP;
}

/* probe <refuse 0|1> <lines> <every n-th line is an event>: a title's output through the pump.
   77: this file system gives no blocks back. */
int main(int argc, char **argv) {
    (void)argc;
    g_refuse = atoi(argv[1]);
    if (!g_refuse && !gives_blocks_back()) return 77;
    const long lines = atol(argv[2]), every = atol(argv[3]);
    if (!nk_platform_host_startup("nakagawa-title")) return 2;
    if (!lines) {
        char line[1024];
        while (fgets(line, sizeof(line), stdin)) fputs(line, stdout);
    }
    for (long i = 0; i < lines; ++i) {
        if (i % every == 0) printf("BOOT_EVENT phase=probe n=%ld\n", i);
        else if (i % every == every / 2) printf("[hle] %0600d SEMANTIC_BOUNDARY: n=%ld\n", 0, i);
        else if (i % every == every / 3) printf("SR_MARK: problem=other n=%ld\n", i);
        else printf("line %09ld .....................................................\n", i);
    }
    printf("the last line");
    nk_platform_host_shutdown();
    return 0;
}
"""


class MissingJdkSkipTests(unittest.TestCase):
    """The self-hosted pool has no JDK, and its full runs pass only when each class says so as the list expects."""

    def test_a_class_that_finds_no_jdk_says_so_in_the_words_the_pool_may_skip_for(self) -> None:
        """Failing before: AndroidRunLogBoundTests named jni.h instead, which failed every full run on the pool,
        while the runs on GitHub's machines, which have a JDK, stayed green (#6424)."""
        which = shutil.which
        said: list[tuple[str, str]] = []
        with mock.patch.dict(os.environ), mock.patch.object(
                shutil, "which", lambda name, *args, **more: None if name == "javac" else which(name, *args, **more)):
            os.environ.pop("JAVA_HOME", None)
            for name, case in list(globals().items()):
                if (isinstance(case, type) and issubclass(case, unittest.TestCase) and "setUpClass" in vars(case)
                        and "javac" in inspect.getsource(case.setUpClass)):
                    with self.assertRaises(unittest.SkipTest, msg=name) as skipped:
                        case.setUpClass()
                    said.append((f"test_android_build.{name}", str(skipped.exception)))
        self.assertIn("test_android_build.AndroidRunLogBoundTests", dict(said))
        self.assertEqual(ci_test_shards.unexpected_skips(
            said, ci_test_shards.load_weight_data().allowed_skips, job="python_tools", runner="self-hosted"), [])


@unittest.skipUnless(sys.platform.startswith("linux") and shutil.which("cc"), "needs a Linux C compiler")
class AndroidRunLogBoundTests(unittest.TestCase):
    """A title's run log takes a bounded part of the disk (#3750): the output pump as shipped,
    in a host process, with a file system that gives blocks back and one that refuses to."""

    probe: Path

    @classmethod
    def setUpClass(cls) -> None:
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        headers = Path(javac).resolve().parents[1] / "include"
        if not (headers / "jni.h").is_file():
            raise unittest.SkipTest("the JDK's jni.h is required")
        scratch = tempfile.TemporaryDirectory(prefix="nk-run-log-")
        cls.addClassCleanup(scratch.cleanup)
        work = Path(scratch.name)
        (work / "android").mkdir()
        # The system log is a file here: the pump holds the process's own streams.
        (work / "android" / "log.h").write_text(
            "#pragma once\n#include <stdio.h>\n#include <stdlib.h>\n"
            "enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN, ANDROID_LOG_ERROR };\n"
            '#define __android_log_print(level, tag, ...) do { FILE *f_ = fopen(getenv("PROBE_SYSTEM_LOG"), "a"); '
            "if (f_) { fprintf(f_, __VA_ARGS__); fputc('\\n', f_); fclose(f_); } } while (0)\n"
            "#define __android_log_write(level, tag, text) ((void)(text))\n", encoding="utf-8")
        (work / "probe.c").write_text(_RUN_LOG_C, encoding="utf-8")
        core = ROOT / "src" / "core"
        cls.probe = work / "probe"
        subprocess.run(["cc", "-std=gnu11", "-D_GNU_SOURCE", "-D__ANDROID__", "-O1", "-w",
                        "-Wno-incompatible-pointer-types", "-ffunction-sections", "-fdata-sections",
                        f"-I{work}", f"-I{headers}", f"-I{headers / 'linux'}", f"-I{core}",
                        f"-I{core / 'generated'}", f"-I{ROOT / 'src' / 'rt'}", str(work / "probe.c"),
                        str(core / "nk_shared_helpers.c"), "-Wl,--gc-sections", "-pthread", "-ldl", "-lm",
                        "-o", str(cls.probe)], check=True, timeout=300)

    def _run(self, *arguments: int, stream: bytes = b"") -> tuple[bytes, int, str]:
        """The run log's bytes, what it takes on the disk, and the system log's warnings."""
        with tempfile.TemporaryDirectory(prefix="nk-run-log-", dir=self.probe.parent) as folder:
            log, system = Path(folder) / "player-boot-1-1.events", Path(folder) / "system.log"
            environment = {**os.environ, "NK_ANDROID_LOG_FILE": str(log), "NK_ANDROID_APP_DIR": folder,
                           "PROBE_SYSTEM_LOG": str(system)}
            ran = subprocess.run([str(self.probe), *map(str, arguments)], env=environment, check=False,
                                 input=stream, capture_output=True, timeout=120)
            if ran.returncode == 77:
                self.skipTest("this file system gives no blocks back")
            self.assertEqual(ran.returncode, 0, ran.stderr)
            said = system.read_text(encoding="utf-8") if system.exists() else ""
            return log.read_bytes(), log.stat().st_blocks * 512, said

    @staticmethod
    def _whole(lines: int, every: int) -> bytes:
        def line(i: int) -> str:
            if i % every == 0:
                return f"BOOT_EVENT phase=probe n={i}\n"
            if i % every == every // 2:
                return f"[hle] {0:0600d} SEMANTIC_BOUNDARY: n={i}\n"
            if i % every == every // 3:
                return f"SR_MARK: problem=other n={i}\n"
            return f"line {i:09d} " + "." * 53 + "\n"
        return "".join(map(line, range(lines))).encode() + b"the last line\n"

    @staticmethod
    def _taken(data: bytes) -> list[bytes]:
        """The event and mark lines the launcher's reader takes: a line with a zero byte is none."""
        return [line for line in data.split(b"\n")
                if b"\0" not in line and (b"BOOT_EVENT" in line or b"SEMANTIC_BOUNDARY: " in line
                                          or line.startswith(b"SR_MARK: "))]

    def test_a_short_run_is_kept_byte_for_byte(self) -> None:
        data, _, said = self._run(0, 200000, 5000)
        self.assertEqual(data, self._whole(200000, 5000))
        self.assertEqual(said, "")

    def test_a_long_run_gives_its_middle_back_but_no_event(self) -> None:
        whole = self._whole(1000000, 4001)
        data, on_disk, said = self._run(0, 1000000, 4001)
        self.assertEqual(said, "")
        # Offsets stay what they were: the launcher reads this file by offset while it grows.
        self.assertEqual(len(data), len(whole))
        kept = 16 << 20
        self.assertEqual(data[-kept:], whole[-kept:])
        self.assertEqual(data[:1 << 20], whole[:1 << 20])
        self.assertEqual(self._taken(data), self._taken(whole))
        self.assertGreater(len(whole), 60 << 20)
        self.assertLess(on_disk, 20 << 20)
        # Nothing is changed, only given back.
        for at in range(0, len(data), 4096):
            block = data[at:at + 4096]
            self.assertTrue(block == whole[at:at + 4096] or not block.strip(b"\0"), at)

    def test_a_flood_of_events_is_bounded_too(self) -> None:
        data, on_disk, said = self._run(0, 1000000, 20)
        self.assertEqual(len(data), len(self._whole(1000000, 20)))
        self.assertLess(on_disk, 23 << 20)
        self.assertEqual(said.count("NK_RUN_LOG_EVENTS_DROPPED"), 1)

    def test_marks_have_their_own_limit_after_an_event_flood(self) -> None:
        # #6197: launch_run_log_read_marks takes whole lines of at most 160 bytes.
        def block(text: bytes = b".\n") -> bytes:
            return text.ljust(511, b".") + b"\n" + (b"." * 511 + b"\n") * 7

        mixed = block(b".\nBOOT_EVENT mixed\nSR_MARK: first\n")
        event = block(b".\nBOOT_EVENT ordinary\n")
        # Split even the prefix at a 64 KiB trim step. Both blocks must stay.
        split = block()[:-5] + b"\nSR_M" + block(b"ARK: across\n")
        fake = block(b"prefix SR_MARK: inside\nSR_MARK: " + b"x" * 151 + b"\n")
        mark = block(b".\nSR_MARK: late\n")
        stream = (block() * 256 + mixed + event * 1038 + split + fake +
                  mark * 255 + block() * (17 * 256))
        data, on_disk, said = self._run(0, 0, 1, stream=stream)
        taken = self._taken(data)
        self.assertIn(b"SR_MARK: across", taken)
        self.assertEqual(taken.count(b"BOOT_EVENT ordinary"), 1024)
        self.assertIn(b"SR_MARK: first", taken)
        self.assertNotIn(b"prefix SR_MARK: inside", data)
        self.assertEqual(taken.count(b"SR_MARK: late"), 254)
        self.assertEqual(said.count("NK_RUN_LOG_MARKS_DROPPED"), 1)
        self.assertLess(on_disk, 23 << 20)

    def test_a_file_system_that_refuses_stops_the_file(self) -> None:
        data, _, said = self._run(1, 1000000, 4001)
        whole = self._whole(1000000, 4001)
        self.assertLess(len(data), 18 << 20)
        self.assertEqual(said.count("NK_RUN_LOG_STOPPED"), 1)
        head, _, last = data.rstrip(b"\n").rpartition(b"\n")
        self.assertTrue(whole.startswith(head))
        self.assertTrue(last.startswith(b"[nakagawa] OUTPUT_STOPPED: "), last)

    def test_the_tail_is_what_the_launcher_keeps(self) -> None:
        posix = (ROOT / "src/core/nk_platform_posix.c").read_text(encoding="utf-8")
        launch = (ROOT / "src/core/nk_launch.h").read_text(encoding="utf-8")
        tail = re.search(r"#define NK_ANDROID_RUN_LOG_TAIL_BYTES \(\(int64_t\)(\d+) << 20\)", posix)
        kept = re.search(r"#define NK_LAUNCH_RUN_LOG_MAX_BYTES \((\d+)u \* 1024u \* 1024u\)", launch)
        assert tail is not None and kept is not None
        self.assertEqual(tail.group(1), kept.group(1))


class AndroidHttpsGetTests(unittest.TestCase):
    """HttpsGet, the Android player's one-request HTTPS client (#5102), run with the host JDK
    against a scripted connection: nothing touches the network."""

    java: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        scratch = tempfile.TemporaryDirectory(prefix="nk-https-get-")
        cls.addClassCleanup(scratch.cleanup)
        work = Path(scratch.name)
        package = work / "src" / "io" / "github" / "jstar269" / "nakagawa"
        package.mkdir(parents=True)
        (package / "HttpsGetProbe.java").write_text(_HTTPS_GET_PROBE, encoding="utf-8")
        source = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java"
        classes = work / "classes"
        subprocess.run([javac, "-d", str(classes), "-encoding", "UTF-8", str(source),
                        str(package / "HttpsGetProbe.java")],
                       check=True, capture_output=True, text=True, timeout=300)
        cls.java = [cast_str(java), "-cp", str(classes), "io.github.jstar269.nakagawa.HttpsGetProbe"]

    def _get(self, url: str, status: int = 200, location: str = "", length: int = -1,
             body: str = "", fail_connect: bool = False, fail_read: bool = False,
             read_size: int = 8, close_early: bool = False) -> list[str]:
        run = subprocess.run([*self.java, url, str(status), location, str(length), body,
                              "1" if fail_connect else "0", "1" if fail_read else "0", str(read_size),
                              "1" if close_early else "0"],
                             check=True, capture_output=True, text=True, timeout=120)
        return run.stdout.splitlines()

    def test_a_get_sends_only_the_agent_and_follows_no_redirect(self) -> None:
        out = self._get("https://api.github.com/repos/x/y/releases", length=11, body="hello world")
        self.assertEqual(out[0], "opened=1")
        self.assertEqual(out[1], "status=200 location=null length=11")
        self.assertEqual(out[2], "read=hello wo|rld| last=0")
        self.assertIn("header User-Agent=NakagawaRecomp/Test", out)
        self.assertIn("header Accept-Encoding=identity", out)
        self.assertIn("follow=false cache=false connect=15000 read=30000 method=GET", out)
        self.assertEqual([line for line in out if line.startswith("header ")],
                         ["header User-Agent=NakagawaRecomp/Test", "header Accept-Encoding=identity"])
        self.assertEqual(out[-1], "disconnect")

    def test_closed_before_send(self) -> None:
        out = self._get("https://api.github.com/r", close_early=True)
        self.assertIn("opened=1", out)
        self.assertNotIn("getResponseCode", out)
        self.assertIn("answer=none", out)
        self.assertIn("disconnect", out)

    def test_a_redirect_comes_back_with_its_location(self) -> None:
        out = self._get("https://github.com/x/y/releases/download/v1/a.apk", status=302,
                        location="https://objects.githubusercontent.com/a")
        self.assertEqual(out[1], "status=302 location=https://objects.githubusercontent.com/a length=-1")

    def test_a_read_takes_no_more_than_the_caller_asks_for(self) -> None:
        out = self._get("https://api.github.com/r", body="abcdef", read_size=1)
        self.assertEqual(out[2], "read=a|b|c|d|e|f| last=0")
        self.assertEqual(self._get("https://api.github.com/r", body="abc", read_size=9)[2],
                         "read= last=-1")   # more than the buffer holds is refused

    def test_an_error_status_reads_the_error_body(self) -> None:
        out = self._get("https://api.github.com/r", status=404, body="missing")
        self.assertEqual(out[1], "status=404 location=null length=-1")
        self.assertIn("error-body", out)
        self.assertNotIn("body", out)

    def test_no_answer_and_a_failed_read(self) -> None:
        self.assertEqual(self._get("https://api.github.com/r", fail_connect=True)[:2],
                         ["opened=1", "answer=none"])
        self.assertIn("disconnect", self._get("https://api.github.com/r", fail_connect=True))
        self.assertEqual(self._get("https://api.github.com/r", body="x", fail_read=True)[2],
                         "read= last=-1")

    def test_a_cancelled_request_is_disconnected_once(self) -> None:
        """The connection is told to stop while the network thread waits in it. That thread is then
        free before disconnect() is back. Failing before: it disconnected the same connection too."""
        out = self._get("https://api.github.com/r", read_size=0)
        self.assertEqual(out.count("disconnect"), 1, out)

    def test_an_interrupted_wait_keeps_the_threads_mark(self) -> None:
        """A wait that an interrupt ends still counts as no answer or a failed read, and the thread
        stays marked as interrupted (#5211). Failing before: both waits took the mark away."""
        out = self._get("https://api.github.com/r", read_size=-1)
        self.assertEqual(out[:2], ["answered=true status=-1 interrupted=true", "read=-1 interrupted=true"])

    def test_only_https_is_asked_for(self) -> None:
        for url in ("http://api.github.com/r", "ftp://api.github.com/r", "not a url"):
            with self.subTest(url=url):
                self.assertEqual(self._get(url)[:2], ["opened=0", "answer=none"])

    def test_the_native_side_calls_what_https_get_declares(self) -> None:
        """nk_platform_posix.c looks HttpsGet's members up by name and signature in JNI_OnLoad."""
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        source = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/HttpsGet.java").read_text(
            encoding="utf-8")
        self.assertIn('FindClass(env, "io/github/jstar269/nakagawa/HttpsGet")', posix)
        self.assertIn('"open", "(Ljava/lang/String;Ljava/lang/String;)Lio/github/jstar269/nakagawa/HttpsGet;"', posix)
        self.assertIn("static HttpsGet open(String url, String userAgent) {", source)
        self.assertIn('"answered", "(I)Z"', posix)
        self.assertIn("boolean answered(int waitMs) {", source)
        self.assertIn('"read", "([BII)I"', posix)
        self.assertIn("int read(byte[] buffer, int length, int waitMs) {", source)
        for name, value in (("WAITING", -2), ("NO_ANSWER", -1)):
            self.assertRegex(posix, rf"#define NK_ANDROID_HTTPS_{name} \({value}\)")
            self.assertIn(f"static final int {name} = {value};", source)
        self.assertIn('"close", "()V"', posix)
        self.assertIn("void close() {", source)
        self.assertIn('"status", "I"', posix)
        self.assertIn("    int status = NO_ANSWER;", source)
        self.assertIn('"location", "Ljava/lang/String;"', posix)
        self.assertIn("    String location;", source)
        self.assertIn('"contentType", "Ljava/lang/String;"', posix)
        self.assertIn("    String contentType;", source)
        self.assertIn('"contentLength", "J"', posix)
        self.assertIn("    long contentLength = -1;", source)
        builder = (ROOT / "src" / "player" / "package_builder.c").read_text(encoding="utf-8")
        android = builder[builder.index("#elif defined(__ANDROID__)"):]
        android = android[:android.index("#else")]
        self.assertIn("static const PackageHttpOpen k_native_open = android_open;", android)
        self.assertIn("return http_open_hops(android_get_once,", android)
        # The news and cheat database ask through the request form: GET only, no body.
        self.assertIn("static const PackageNativeRequest k_native_request = android_request;", android)
        self.assertIn('strcmp(method, "GET") != 0 || body || body_size != 0u', android)

    def test_the_installer_checks_the_signer_and_leaves_the_choice_to_the_player(self) -> None:
        """AppUpdate (#5102 part 5) refuses an APK not signed like this app before it opens a
        session, asks for install permission instead of assuming it, and always lets Android's own
        prompt ask the player."""
        source = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/AppUpdate.java").read_text(
            encoding="utf-8")
        install = source[source.index("static int install("):source.index("private static Intent confirmation(")]
        self.assertLess(install.index("sameApp(packages, self, path)"), install.index("stageAndInstall(launcher"))
        self.assertLess(install.index("canRequestPackageInstalls()"), install.index("stageAndInstall(launcher"))
        self.assertIn("STATUS_PENDING_USER_ACTION", source)
        self.assertIn("setRequireUserAction(PackageInstaller.SessionParams.USER_ACTION_REQUIRED)", source)
        self.assertNotIn("INSTALL_PACKAGES\"", source)
        posix = (ROOT / "src" / "core" / "nk_platform_posix.c").read_text(encoding="utf-8")
        self.assertIn('FindClass(env, "io/github/jstar269/nakagawa/AppUpdate")', posix)
        self.assertIn('"install", "(Ljava/lang/String;Ljava/lang/String;)I"', posix)
        self.assertIn("static int install(String path, String expectedSha256) {", source)



# Minimal platform doubles for the production AppUpdate worker. The installer owns the staging
# stream and sends its scripted callbacks through the PendingIntent supplied at commit.
_APP_UPDATE_STUBS = {
    "android/app/PendingIntent": """
        import android.content.*;
        public class PendingIntent {
            public static final int FLAG_UPDATE_CURRENT = 1, FLAG_MUTABLE = 2, FLAG_CANCEL_CURRENT = 4;
            private final IntentSender sender;
            private PendingIntent(Context c, Intent i) { sender = new IntentSender(c, i); }
            public static PendingIntent getBroadcast(Context c, int id, Intent i, int flags) {
                return new PendingIntent(c, i);
            }
            public IntentSender getIntentSender() { return sender; }
            public void cancel() {}
        }""",
    "android/content/Context": """
        public class Context {
            public static final int RECEIVER_NOT_EXPORTED = 4;
            private BroadcastReceiver receiver;
            public void registerReceiver(BroadcastReceiver r, IntentFilter f) { receiver = r; }
            public void registerReceiver(BroadcastReceiver r, IntentFilter f, int flags) { receiver = r; }
            public void unregisterReceiver(BroadcastReceiver r) {}
            public static int refusedPages, openedPages;
            /** Set: the first page is refused only once this is let go. */
            public static java.util.concurrent.CountDownLatch slowPage;
            public static String connection = "free";
            public <T> T getSystemService(Class<T> type) {
                return connection.equals("none") ? null : type.cast(new android.net.ConnectivityManager());
            }
            public void startActivity(Intent i) {
                try { if (slowPage != null) slowPage.await(); } catch (InterruptedException e) { throw new AssertionError(e); }
                if (refusedPages > 0) { refusedPages--; throw new ActivityNotFoundException(); }
                openedPages++;
            }
            public void deliver(Intent i) {
                try {
                    BroadcastReceiver r = i.component == null ? receiver :
                        (BroadcastReceiver) i.component.getConstructor().newInstance();
                    r.onReceive(this, i);
                } catch (ReflectiveOperationException e) { throw new AssertionError(e); }
            }
        }""",
    "android/content/BroadcastReceiver": """
        public abstract class BroadcastReceiver {
            public abstract void onReceive(Context c, Intent i);
        }""",
    "android/content/IntentFilter": "public class IntentFilter { public IntentFilter(String s) {} }",
    "android/content/ActivityNotFoundException":
        "public class ActivityNotFoundException extends RuntimeException {}",
    "android/content/Intent": """
        import android.net.Uri;
        import java.util.HashMap;
        public class Intent {
            public static final String EXTRA_INTENT = "intent";
            public static final int FLAG_ACTIVITY_NEW_TASK = 1;
            private String action;
            Class<?> component;
            private final HashMap<String, Object> extras = new HashMap<>();
            public Intent(String action) { this.action = action; }
            public Intent(String action, Uri uri) { this(action); }
            public Intent(Context c, Class<?> component) { this.component = component; }
            public Intent setAction(String action) { this.action = action; return this; }
            public String getAction() { return action; }
            public Intent setPackage(String p) { return this; }
            public Intent addFlags(int flags) { return this; }
            public Intent putExtra(String key, int v) { extras.put(key, v); return this; }
            public void putParcelable(String key, Object v) { extras.put(key, v); }
            public int getIntExtra(String key, int fallback) {
                return extras.containsKey(key) ? (int) extras.get(key) : fallback;
            }
            public String getStringExtra(String key) { return (String) extras.get(key); }
            public <T> T getParcelableExtra(String key, Class<T> type) { return type.cast(extras.get(key)); }
            @SuppressWarnings("unchecked")
            public <T> T getParcelableExtra(String key) { return (T) extras.get(key); }
        }""",
    "android/content/IntentSender": """
        public class IntentSender {
            public final Context context;
            public final Intent target;
            public IntentSender(Context c, Intent i) { context = c; target = i; }
            public boolean isExplicit() { return target.component != null; }
        }""",
    "android/net/ConnectivityManager": """
        import android.content.Context;
        public class ConnectivityManager {
            public boolean isActiveNetworkMetered() {
                if (Context.connection.equals("refused")) throw new SecurityException();
                return Context.connection.equals("metered");
            }
        }""",
    "android/net/Uri": "public class Uri { public static Uri parse(String s) { return new Uri(); } }",
    "android/os/Build": """
        public class Build {
            public static class VERSION { public static int SDK_INT; }
            public static class VERSION_CODES { public static final int S = 31, TIRAMISU = 33; }
        }""",
    "android/provider/Settings": """
        public class Settings {
            public static final String ACTION_MANAGE_UNKNOWN_APP_SOURCES = "unknown_sources";
        }""",
    "android/util/Log": """
        public class Log {
            public static void i(String tag, String text) { io.github.jstar269.nakagawa.LauncherActivity.logged(); }
            public static void e(String tag, String text, Throwable error) {}
        }""",
    "android/content/pm/Signature": """
        public class Signature {
            private final String cert;
            public Signature(String cert) { this.cert = cert; }
            @Override public boolean equals(Object o) {
                return o instanceof Signature && ((Signature) o).cert.equals(cert);
            }
            @Override public int hashCode() { return cert.hashCode(); }
        }""",
    "android/content/pm/PackageInfo": """
        public class PackageInfo {
            public String packageName = "nakagawa";
            public SigningInfo signingInfo = new SigningInfo("release");
            public static class SigningInfo {
                private final Signature[] signers;
                public SigningInfo(String... certs) {
                    signers = java.util.Arrays.stream(certs).map(Signature::new).toArray(Signature[]::new);
                }
                public Signature[] getApkContentsSigners() { return signers; }
            }
        }""",
    "android/content/pm/PackageManager": """
        public class PackageManager {
            public static final int GET_SIGNING_CERTIFICATES = 1;
            public static class NameNotFoundException extends Exception {}
            /** What the downloaded file is: this app's own release, or the difference under test. */
            public static String file = "";
            public PackageInfo getPackageArchiveInfo(String path, int flags) {
                PackageInfo info = new PackageInfo();
                if (file.equals("unreadable")) return null;
                if (file.equals("other-app")) info.packageName = "other";
                if (file.equals("other-key")) info.signingInfo = new PackageInfo.SigningInfo("debug");
                if (file.equals("extra-key")) info.signingInfo = new PackageInfo.SigningInfo("release", "debug");
                if (file.equals("unsigned")) info.signingInfo = new PackageInfo.SigningInfo();
                if (file.equals("no-signing-info")) info.signingInfo = null;
                return info;
            }
            public PackageInfo getPackageInfo(String name, int flags) throws NameNotFoundException {
                return new PackageInfo();
            }
            public static boolean allowInstalls = true;
            public boolean canRequestPackageInstalls() { return allowInstalls; }
            public PackageInstaller getPackageInstaller() { return new PackageInstaller(); }
        }""",
    "android/content/pm/PackageInstaller": """
        import android.content.*;
        import java.io.*;
        public class PackageInstaller {
            public static final String EXTRA_STATUS = "status", EXTRA_STATUS_MESSAGE = "message",
                EXTRA_SESSION_ID = "session";
            public static final int STATUS_PENDING_USER_ACTION = -1, STATUS_SUCCESS = 0,
                STATUS_FAILURE = 1, STATUS_FAILURE_BLOCKED = 2, STATUS_FAILURE_ABORTED = 3;
            /** The one answer Android gives after its prompt, or MIN_VALUE for the usual one. */
            public static int answer = Integer.MIN_VALUE;
            public static boolean asks;
            public static boolean stale, silent, explicit, abandoned;
            public static int commits;
            public int createSession(SessionParams params) throws IOException { return 21; }
            public Session openSession(int id) throws IOException { return new Session(); }
            public void abandonSession(int id) { abandoned = true; }
            public static class SessionParams {
                public static final int MODE_FULL_INSTALL = 1, USER_ACTION_REQUIRED = 1;
                public SessionParams(int mode) {}
                public void setAppPackageName(String name) {}
                public void setRequireUserAction(int action) {}
            }
            public static class Session implements AutoCloseable {
                public OutputStream openWrite(String name, long offset, long size) throws IOException {
                    return new ByteArrayOutputStream();
                }
                public void fsync(OutputStream out) throws IOException {}
                public void commit(IntentSender sender) {
                    commits++;
                    explicit = sender.isExplicit();
                    if (silent) return;   // Android never answers
                    if (asks) {
                        sender.target.putParcelable(Intent.EXTRA_INTENT, new Intent("confirm"));
                        deliver(sender, 21, STATUS_PENDING_USER_ACTION);
                    }
                    if (answer != Integer.MIN_VALUE) { deliver(sender, 21, answer); return; }
                    if (stale) deliver(sender, 20, STATUS_SUCCESS);
                    deliver(sender, 21, stale ? STATUS_FAILURE_ABORTED : STATUS_SUCCESS);
                }
                private void deliver(IntentSender sender, int id, int status) {
                    sender.context.deliver(sender.target.putExtra(EXTRA_SESSION_ID, id)
                        .putExtra(EXTRA_STATUS, status));
                }
                public void close() {}
            }
        }""",
    "io/github/jstar269/nakagawa/LauncherActivity": """
        import android.content.*;
        import android.content.pm.PackageManager;
        public class LauncherActivity extends Context {
            private static final LauncherActivity window = new LauncherActivity();
            public static LauncherActivity current() { return connection.equals("closed") ? null : window; }
            public boolean isFinishing() { return ui.equals("finishing"); }
            public PackageManager getPackageManager() { return new PackageManager(); }
            public String getPackageName() { return "nakagawa"; }
            /** The UI thread takes what it is given at once, later ("busy": the probe runs it then;
                "ends": Install's log line runs it, right after the wait), after the window closed, or
                with a first page that Android refuses only after Install's wait ("slow"). */
            public static String ui = "";
            public static Runnable waiting;
            public static void logged() {
                if (!ui.equals("ends") || waiting == null) return;
                Runnable r = waiting;
                waiting = null;
                r.run();
            }
            public void runOnUiThread(Runnable r) {
                if (ui.equals("busy") || ui.equals("ends")) { waiting = r; return; }
                if (ui.equals("closed")) connection = "closed";
                if (!ui.equals("slow")) { r.run(); return; }
                new Thread(r).start();
                new Thread(() -> {
                    try { Thread.sleep(600); } catch (InterruptedException e) { throw new AssertionError(e); }
                    slowPage.countDown();
                }).start();
            }
        }""",
    "io/github/jstar269/nakagawa/NakagawaHost": """
        class NakagawaHost { static final String TAG = "Nakagawa"; }""",
    "io/github/jstar269/nakagawa/AppUpdateProbe": """
        import android.content.Context;
        import android.content.pm.PackageInstaller;
        import android.content.pm.PackageManager;
        import android.os.Build;
        import java.lang.reflect.Method;
        public class AppUpdateProbe {
            public static void main(String[] args) throws Exception {
                Build.VERSION.SDK_INT = Integer.parseInt(args[0]);
                String mode = args[3];
                if (mode.startsWith("connection=")) {
                    Context.connection = mode.substring("connection=".length());
                    System.out.println("may_charge=" + AppUpdate.connectionMayCharge());
                    return;
                }
                PackageInstaller.stale = mode.equals("stale");
                PackageInstaller.silent = mode.equals("silent");
                PackageManager.allowInstalls = !mode.startsWith("permission");
                if (mode.startsWith("file-")) PackageManager.file = mode.substring(5);
                if (mode.startsWith("answer-")) {
                    PackageInstaller.asks = true;
                    PackageInstaller.answer = Integer.parseInt(mode.substring(7));
                }
                Context.refusedPages = mode.equals("permission-one-page") || mode.equals("permission-slow") ? 1
                    : mode.equals("permission-no-page") ? 2 : 0;
                AppUpdate.answerTimeoutMillis = 200;
                AppUpdate.pageTimeoutMillis = 200;
                if (mode.startsWith("permission-")) LauncherActivity.ui = mode.substring("permission-".length());
                if (LauncherActivity.ui.equals("slow")) Context.slowPage = new java.util.concurrent.CountDownLatch(1);
                Method install = AppUpdate.class.getDeclaredMethods()[0];
                for (Method method : AppUpdate.class.getDeclaredMethods()) {
                    if (method.getName().equals("install")) install = method;
                }
                Object result = install.getParameterCount() == 1 ? install.invoke(null, args[1])
                    : install.invoke(null, args[1], args[2]);
                if (LauncherActivity.waiting != null) LauncherActivity.waiting.run();
                String line = String.format("result=%d commits=%d explicit=%s abandoned=%s", result,
                    PackageInstaller.commits, PackageInstaller.explicit, PackageInstaller.abandoned);
                if (mode.startsWith("permission") || mode.startsWith("answer-")) line += " pages=" + Context.openedPages;
                if (mode.equals("silent")) {
                    // A second Install in the same process starts a new attempt.
                    PackageInstaller.silent = false;
                    PackageInstaller.abandoned = false;
                    line += " then=" + install.invoke(null, args[1], args[2]);
                }
                System.out.println(line);
            }
        }""",
}


class AndroidAppUpdateTests(unittest.TestCase):
    """Run the real installer worker with scripted bytes and platform callbacks on a host JVM."""

    work: Path
    java: list[str]

    @classmethod
    def setUpClass(cls) -> None:
        javac = shutil.which("javac") or shutil.which(
            "javac", path=str(Path(os.environ.get("JAVA_HOME", "")) / "bin"))
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent))
        scratch = tempfile.TemporaryDirectory(prefix="nk-app-update-")
        cls.addClassCleanup(scratch.cleanup)
        cls.work = Path(scratch.name)
        classes = cls.work / "classes"
        sources = [ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/AppUpdate.java"]
        for name, body in _APP_UPDATE_STUBS.items():
            path = cls.work / (name + ".java")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(f"package {name.rsplit('/', 1)[0].replace('/', '.')};\n{body}",
                            encoding="utf-8")
            sources.append(path)
        compiled = subprocess.run([javac, "-d", str(classes), "-encoding", "UTF-8", *map(str, sources)],
                                  capture_output=True, text=True, timeout=90)
        if compiled.returncode:
            raise AssertionError(compiled.stderr)
        cls.java = [cast_str(java), "-cp", str(classes), "io.github.jstar269.nakagawa.AppUpdateProbe"]

    def _install(self, sdk: int, request: str, replace: bool = False) -> str:
        apk = self.work / "update.apk"
        apk.write_bytes(b"authenticated APK" * 8192)
        digest = hashlib.sha256(apk.read_bytes()).hexdigest()
        if replace:
            apk.write_bytes(b"substituted APK!!" * 8192)
        if request == "missing":
            apk.unlink()
        return subprocess.run([*self.java, str(sdk), str(apk), digest, request],
                              check=True, capture_output=True, text=True, timeout=15).stdout.strip()

    def test_status_is_private_and_belongs_to_the_active_session(self) -> None:
        for sdk in (29, 32, 33, 36):
            with self.subTest(sdk=sdk):
                self.assertEqual(self._install(sdk, "stale"),
                                 "result=3 commits=1 explicit=true abandoned=false")
        manifest = ET.parse(ANDROID / "app/src/main/AndroidManifest.xml")
        receivers = manifest.findall("./application/receiver")
        fields = "{http://schemas.android.com/apk/res/android}"
        private_receiver = [r for r in receivers if r.get(fields + "name") == ".AppUpdate$StatusReceiver"]
        self.assertEqual(len(private_receiver), 1)
        self.assertEqual(private_receiver[0].get(fields + "exported"), "false")
        self.assertIsNone(private_receiver[0].find("intent-filter"))

    def test_download_asks_unless_android_says_the_connection_is_free(self) -> None:
        """#5103: only Android's own "not metered" skips the question before an update download. A
        metered connection asks, and so does one Android can't tell about: no launcher window, no
        connectivity service, or a refused call."""
        for connection, asks in (("free", "false"), ("metered", "true"), ("none", "true"),
                                 ("refused", "true"), ("closed", "true")):
            with self.subTest(connection=connection):
                self.assertEqual(self._install(29, f"connection={connection}"), f"may_charge={asks}")

    def test_no_answer_from_android_ends_the_attempt(self) -> None:
        """#5381 review: Android may never answer (the player leaves its prompt without choosing).
        Install gives up, abandons the session so a late confirmation installs nothing, and a
        second Install in the same process starts afresh."""
        self.assertEqual(self._install(29, "silent"),
                         "result=4 commits=1 explicit=true abandoned=true then=0")

    def test_a_missing_permission_page_does_not_stop_the_app(self) -> None:
        """#5381 review: Android does not promise the "Install unknown apps" page exists. The
        app's own page is asked for first, then the list of all apps; with neither, Install
        reports a refusal instead of stopping the app."""
        self.assertEqual(self._install(29, "permission"),
                         "result=1 commits=0 explicit=false abandoned=false pages=1")
        self.assertEqual(self._install(29, "permission-one-page"),
                         "result=1 commits=0 explicit=false abandoned=false pages=1")
        self.assertEqual(self._install(29, "permission-no-page"),
                         "result=4 commits=0 explicit=false abandoned=false pages=0")

    def test_a_permission_page_never_opens_late(self) -> None:
        """Install gave up on a UI thread that was too busy to open the page: none opens after that,
        not even at the moment the wait ends. The player is doing something else by then. Nor does
        one open for a launcher window that has closed or is closing."""
        for ui in ("busy", "ends", "closed", "finishing"):
            with self.subTest(ui=ui):
                self.assertEqual(self._install(29, f"permission-{ui}"),
                                 "result=4 commits=0 explicit=false abandoned=false pages=0")

    def test_install_waits_for_a_permission_page_that_is_opening(self) -> None:
        """Android took longer than the wait to refuse the first page. The second one opens, and
        Install says so, instead of a refusal with a page on the screen."""
        self.assertEqual(self._install(29, "permission-slow"),
                         "result=1 commits=0 explicit=false abandoned=false pages=1")

    def test_a_file_that_is_not_this_app_never_reaches_android(self) -> None:
        """Another app, another certificate, one more signer, or no signature to compare: Install
        says the file is not this app, and opens no session for it."""
        for other in ("other-app", "other-key", "extra-key", "unsigned", "no-signing-info", "unreadable"):
            with self.subTest(file=other):
                self.assertEqual(self._install(30, f"file-{other}"),
                                 "result=2 commits=0 explicit=false abandoned=false")

    def test_android_asks_and_its_answer_is_the_result(self) -> None:
        """Android's prompt opens once, and only its success is an install: declined (3) keeps the
        download for another try, and any other answer is a refusal."""
        for status, result, abandoned in ((0, 0, "false"), (3, 3, "false"), (1, 4, "true"), (2, 4, "true")):
            for sdk in (30, 36):
                with self.subTest(status=status, sdk=sdk):
                    self.assertEqual(self._install(sdk, f"answer-{status}"),
                                     f"result={result} commits=1 explicit=true abandoned={abandoned} pages=1")

    def test_changed_download_is_abandoned_before_commit(self) -> None:
        apk = self.work / "update.apk"
        self.assertEqual(self._install(29, "normal", replace=True),
                         "result=6 commits=0 explicit=false abandoned=true")
        self.assertFalse(apk.exists())
        self.assertEqual(self._install(29, "file-unreadable", replace=True),
                         "result=6 commits=0 explicit=false abandoned=false")
        self.assertFalse(apk.exists())
        for request, result in (("answer-3", 3), ("permission", 1)):
            self.assertIn(f"result={result} ", self._install(29, request))
            self.assertEqual(apk.read_bytes(), b"authenticated APK" * 8192)
        self.assertIn("result=0 commits=1", self._install(29, "normal"))

    def test_missing_download_starts_no_session(self) -> None:
        self.assertEqual(self._install(29, "missing"),
                         "result=7 commits=0 explicit=false abandoned=false")


class AndroidTitleLibraryTests(unittest.TestCase):
    """TitleActivity loads a library the APK ships, or one built in the app's files folder, and
    nothing else (TitleLibrary.java, #360). The rule is plain Java, run here with the host JDK."""

    work: Path
    java: list[str]
    lib: Path
    files: Path
    outside: Path
    links: bool

    @classmethod
    def setUpClass(cls) -> None:
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            raise unittest.SkipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        scratch = tempfile.TemporaryDirectory(prefix="nk-title-library-")
        cls.addClassCleanup(scratch.cleanup)
        cls.work = Path(scratch.name).resolve()
        package = cls.work / "src" / "io" / "github" / "jstar269" / "nakagawa"
        package.mkdir(parents=True)
        (package / "TitleLibraryProbe.java").write_text(_TITLE_LIBRARY_PROBE, encoding="utf-8")
        source = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa"
        activity = (source / "TitleActivity.java").read_text(encoding="utf-8")
        fields = activity[activity.index("    private FileObserver"):activity.index("    private String mLibraryName")]
        methods = activity[activity.index("    private void watchStartup"):
                           activity.index("    protected void onDestroy")]
        (package / "TitleActivity.java").write_text(
            _STARTUP_ACTIVITY.replace("// ACTIVITY", fields + methods[:methods.rindex("@Override")]
                                      + _java_method(activity, "    protected void main()")),
            encoding="utf-8")
        classes = cls.work / "classes"
        subprocess.run([javac, "-d", str(classes), "-encoding", "UTF-8",
                        str(source / "TitleLibrary.java"),
                        str(package / "TitleLibraryProbe.java"), str(package / "TitleActivity.java")],
                       check=True, capture_output=True, text=True, timeout=300)
        cls.java = [cast_str(java), "-cp", str(classes), "io.github.jstar269.nakagawa.TitleLibraryProbe"]
        # The app's two folders, as Android lays them out, and a folder outside both.
        cls.lib = cls.work / "app" / "lib" / "arm64"
        cls.files = cls.work / "data" / "files"
        cls.outside = cls.work / "outside"
        for folder in (cls.lib / "sub", cls.files / "Nakagawa" / "packages" / "ULUS00000", cls.outside,
                       cls.files / "demos" / "packages" / "TEST00007"):
            folder.mkdir(parents=True)
        for path in (cls.lib / "libnk_title_demo.so", cls.lib / "sub" / "libnested.so",
                     cls.files / "Nakagawa" / "packages" / "ULUS00000" / "libULUS00000.so",
                     cls.files / "demos" / "packages" / "TEST00007" / "libshowcase-scene.so",
                     cls.files / "notes.txt", cls.outside / "libother.so"):
            path.write_bytes(b"\x7fELF")
        (cls.files / "dir.so").mkdir()
        cls.links = True
        try:
            (cls.files / "escape.so").symlink_to(cls.outside / "libother.so")
            (cls.files / "inside.so").symlink_to(
                cls.files / "Nakagawa" / "packages" / "ULUS00000" / "libULUS00000.so")
        except OSError:
            cls.links = False   # Windows without the symbolic-link privilege

    def _resolve(self, *libraries: str) -> list[str]:
        out = subprocess.run([*self.java, self.lib.as_posix(), self.files.as_posix(), *libraries],
                             check=True, capture_output=True, text=True, timeout=120).stdout
        return out.splitlines()

    def _abs(self, path: Path) -> str:
        # Java's canonical form: on Windows the drive path with backslashes, else the POSIX path.
        # Built here, not taken from str(): an MSYS2 Python on Windows prints paths with "/".
        resolved = str(path.resolve())
        return resolved.replace("/", "\\") if os.name == "nt" else resolved

    def test_a_library_the_apk_ships_loads_by_name_or_path(self) -> None:
        bundled = f"{self._abs(self.lib / 'libnk_title_demo.so')}|nk_title_demo"
        self.assertEqual(self._resolve("nk_title_demo", "libnk_title_demo.so",
                                       (self.lib / "libnk_title_demo.so").as_posix()),
                         [bundled, bundled, bundled])

    def test_a_library_that_cannot_be_looked_at_says_why(self) -> None:
        """#4872: the exception behind a refusal reaches the caller, which logs it.
        Failing before: resolve dropped it, and the log had only that the library was refused."""
        missing = self.files / "Nakagawa" / "packages" / "gone" / "libgone.so"
        run = subprocess.run([*self.java, self.lib.as_posix(), self.files.as_posix(), missing.as_posix(),
                              "nk_title_demo"], check=True, capture_output=True, text=True, timeout=120)
        self.assertEqual(run.stdout.splitlines()[0], "REFUSED")
        failures = [line for line in run.stderr.splitlines() if line.startswith("FAILURE ")]
        self.assertEqual(len(failures), 1, run.stderr)
        self.assertRegex(failures[0], r"^FAILURE \w+Exception .*libgone\.so")

    def test_a_built_title_loads_by_its_path_in_the_files_folder(self) -> None:
        built = self.files / "Nakagawa" / "packages" / "ULUS00000" / "libULUS00000.so"
        self.assertEqual(self._resolve(built.as_posix()), [f"{self._abs(built)}|"])
        if self.links:
            self.assertEqual(self._resolve((self.files / "inside.so").as_posix()), [f"{self._abs(built)}|"])

    def test_android_ace_uses_the_same_library_and_launch_rules(self) -> None:
        for version in ("timing", "wide", "timing+wide"):
            folder = self.files / "Nakagawa" / "packages" / f"ULUS00000-enhanced-{version}"
            folder.mkdir()
            library = folder / "libULUS00000.so"
            library.write_bytes(b"\x7fELF")
            self.assertEqual(self._resolve(library.as_posix()), [f"{self._abs(library)}|"])
        self.assertEqual(self._probe("--variable", self.files.as_posix(), "SR_ACE=v1;tier=ace",
                                     "SR_EXPERIMENTAL_60HZ=1", "NK_ANDROID_ENHANCEMENTS=/other"),
                         ["OK", "OK", "REFUSED"])

    def test_a_bundled_demo_loads_by_the_path_the_launcher_validated(self) -> None:
        """An nk.demos package is unpacked to <files>/demos/packages/<disc>/ and Play names its
        library by that absolute path (the validated package's executable), as for a package
        the player built (#360)."""
        demo = self.files / "demos" / "packages" / "TEST00007" / "libshowcase-scene.so"
        self.assertEqual(self._resolve(demo.as_posix()), [f"{self._abs(demo)}|"])

    def test_containment_compares_real_paths(self) -> None:
        """A Windows JVM's getCanonicalFile() does not follow symbolic links, so the link cases
        above passed only where links resolve that way (#5306). Path.toRealPath() follows them
        on every JVM, Android's included, so the host run checks what Android does."""
        source = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/TitleLibrary.java").read_text(
            encoding="utf-8")
        self.assertNotIn("getCanonicalFile", source)
        self.assertIn(".toRealPath()", source)

    def test_every_other_name_is_refused(self) -> None:
        refused = [
            (self.outside / "libother.so").as_posix(),               # outside both folders
            (self.files / ".." / ".." / "outside" / "libother.so").as_posix(),   # a .. escape
            (self.lib / "sub" / "libnested.so").as_posix(),          # not directly in the lib folder
            "sub/libnested.so", "Nakagawa/packages/ULUS00000/libULUS00000.so",   # relative paths
            (self.files / "notes.txt").as_posix(),                   # not a library
            (self.files / "dir.so").as_posix(),                      # a folder
            (self.files / "missing.so").as_posix(), "nk_title_missing", "lib.so", "",
        ]
        if self.links:
            refused.append((self.files / "escape.so").as_posix())    # a link that resolves out
        self.assertEqual(self._resolve(*refused), ["REFUSED"] * len(refused))

    def _probe(self, *args: str) -> list[str]:
        out = subprocess.run([*self.java, *args], check=True, capture_output=True, text=True,
                             timeout=120).stdout
        return out.splitlines()

    def test_startup_stop_returns_to_the_launcher_only_before_a_frame(self) -> None:
        boundary = ("BOOT_EVENT phase=stop reason=semantic-boundary "
                    "boundary=unsupported-interpreter-form issue=308\n")
        self.assertEqual(self._probe("--startup", "SEMANTIC_BOUNDARY: PGD_SETUP_UNAVAILABLE: error returned\n"),
                         ["WAIT"])
        frame = "BOOT_EVENT phase=first_frame source=gpu presented=1\n"
        self.assertEqual(self._probe("--startup", "BOOT_EVENT phase=window_ready\n",
                                     boundary[:-1], "\n"), ["WAIT", "WAIT", "STOP"])
        self.assertEqual(self._probe("--startup", frame, boundary), ["FRAME", "FRAME"])
        self.assertEqual(self._probe("--startup", "other " + boundary,
                                     "SEMANTIC_BOUNDARY: bad/path: ignored\n",
                                     "BOOT_EVENT phase=stop reason=semantic-boundary "
                                     "boundary=unsupported-interpreter-form issue=308\n"),
                         ["WAIT", "WAIT", "STOP"])

    def test_a_title_is_never_covered_by_the_launcher_at_startup(self) -> None:
        """A stop ends the game's process, which brings the launcher back by itself, so onCreate
        leaves the watcher off; the tests around this one keep its own rules."""
        source = (ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/TitleActivity.java").read_text(
            encoding="utf-8")
        code = re.sub(r"/\*.*?\*/|//[^\n]*", "", source, flags=re.S)
        self.assertEqual(re.findall(r"[^\n]*\bwatchStartup\(", code), ["    private void watchStartup("])

    def test_startup_stop_handoff_rechecks_recovery(self) -> None:
        for sequence, requests in (("live", "1"), ("focus", "0"), ("queued", "0")):
            with self.subTest(sequence=sequence):
                run = subprocess.run([*self.java[:-1], "io.github.jstar269.nakagawa.TitleActivity",
                                      str(self.work), sequence], check=True, capture_output=True,
                                     text=True, timeout=120)
                self.assertEqual(run.stdout.strip(), requests)

    def test_startup_stop_rejects_malformed_issue(self) -> None:
        stop = "BOOT_EVENT phase=stop reason=semantic-boundary boundary=unsupported-interpreter-form"
        for suffix in (" garbage issue=308", " issue=+308", " issue=0308", " issue=308 extra"):
            with self.subTest(suffix=suffix):
                self.assertEqual(self._probe("--startup", stop + suffix + "\n"), ["WAIT"])

    def test_startup_stop_diagnostic_is_not_a_frame(self) -> None:
        self.assertEqual(self._probe(
            "--startup",
            "BOOT_EVENT phase=stop reason=semantic-boundary boundary=unsupported-interpreter-form\n",
            "BOOT_EVENT phase=first_frame source=gpu presented=1 extra\n",
            "BOOT_EVENT phase=first_frame source=cpu nonzero_pixels=0 total_pixels=12 t_ns=1\r\n"),
            ["STOP", "STOP", "FRAME"])

    def test_only_the_launchers_status_files_are_accepted(self) -> None:
        """A debug build lets adb start TitleActivity, so its env extra need not come from the
        launcher: the exit and pid files it names are written by renaming over them, and only
        the launcher's title-launch-<pid>-<serial>.<exit|pid> names directly in the app's cache
        folder are taken (#5129)."""
        cache = self.files / "Nakagawa" / "cache"
        cache.mkdir(parents=True, exist_ok=True)
        c = cache.as_posix()
        self.assertEqual(self._probe("--launch-file", "exit", c, f"{c}/title-launch-4242-1.exit",
                                     f"{c}/../cache/title-launch-4242-2.exit"), ["OK", "OK"])
        self.assertEqual(self._probe("--launch-file", "pid", c, f"{c}/title-launch-4242-17.pid"), ["OK"])
        elsewhere = self.files / "Nakagawa"
        refused = [
            (self.files / "Nakagawa" / "settings.json").as_posix(),
            f"{c}/title-launch-4242-1.pid",          # the other status file
            f"{c}/title-launch-4242-1.exit.tmp",
            f"{c}/title-launch-x-1.exit",
            f"{c}/title-launch-1-1.exit/../settings.json",
            f"{elsewhere.as_posix()}/title-launch-4242-1.exit",   # the launcher's name, another folder
            f"{self.outside.as_posix()}/title-launch-4242-1.exit",
            f"{c}/sub/title-launch-4242-1.exit",
            "title-launch-4242-1.exit",                # relative
            "",
        ]
        if self.links:
            link = self.files / "cache-link"
            if not link.exists():
                link.symlink_to(self.outside)
            refused.append(f"{link.as_posix()}/title-launch-4242-1.exit")   # a folder that resolves out
        self.assertEqual(self._probe("--launch-file", "exit", c, *refused), ["REFUSED"] * len(refused))

    def test_only_the_launchers_boot_event_file_is_accepted(self) -> None:
        """The log extra and SR_BOOT_EVENT_FILE are appended to by the title (NK_ANDROID_LOG_FILE in
        nk_platform_host_startup): only player-boot-<pid>-<sequence>.events directly in the app's
        cache folder is taken, the rule watchStartup already applied (#5129)."""
        cache = self.files / "Nakagawa" / "cache"
        cache.mkdir(parents=True, exist_ok=True)
        c = cache.as_posix()
        self.assertEqual(self._probe("--boot-events", c, f"{c}/player-boot-311-4.events"), ["OK"])
        refused = [f"{c}/player-boot-311-4.events.tmp", f"{c}/player-boot-x-4.events",
                   f"{c}/run.log", f"{self.files.as_posix()}/player-boot-311-4.events",
                   f"{self.outside.as_posix()}/player-boot-311-4.events", "player-boot-311-4.events", ""]
        self.assertEqual(self._probe("--boot-events", c, *refused), ["REFUSED"] * len(refused))

    def test_only_the_launchers_variables_are_taken(self) -> None:
        """Every variable the launcher sends is taken; the app's own folders, the library
        loader's variables, the title's log and any other name are not, nor a path in a numeric
        counter a device test may set from adb (#5129)."""
        cache = self.files / "Nakagawa" / "cache"
        cache.mkdir(parents=True, exist_ok=True)
        c = cache.as_posix()
        names = self._probe("--launch-variables")
        taken = [f"{name}=value" for name in names if name != "SR_BOOT_EVENT_FILE"]
        taken += [f"SR_BOOT_EVENT_FILE={c}/player-boot-1-1.events", "SR_GPU_GE=", "SR_GESTAT=1",
                  "SR_EXIT_AT_VBLANK=600", "SR_PERF=1",
                  f"NK_ANDROID_EXIT_FILE={c}/title-launch-1-1.exit",
                  f"NK_ANDROID_PID_FILE={c}/title-launch-1-1.pid"]
        self.assertEqual(self._probe("--variable", c, *taken), ["OK"] * len(taken))
        refused = [
            f"NK_ANDROID_DATA_DIR={self.outside.as_posix()}", f"NK_ANDROID_APP_DIR={c}",
            f"NK_ANDROID_NATIVE_LIB_DIR={c}", f"NK_ANDROID_LOG_FILE={c}/player-boot-1-1.events",
            f"NK_ANDROID_PACKAGE_INBOX={c}", "HOME=home",
            "TMPDIR=tmp", "SR_NOT_SENT=1", "sr_gpu_ge=1",
            f"SR_BOOT_EVENT_FILE={self.outside.as_posix()}/player-boot-1-1.events",
            f"NK_ANDROID_EXIT_FILE={self.outside.as_posix()}/title-launch-1-1.exit",
            f"NK_ANDROID_PID_FILE={c}/title-launch-1-1.exit",
            f"SR_GESTAT={c}/x", "SR_PERF=", "SR_EXIT_AT_VBLANK=-1", "SR_GESTAT=1234567890",
        ]
        self.assertEqual(self._probe("--variable", c, *refused), ["REFUSED"] * len(refused))

    def test_the_variable_list_is_the_launchers(self) -> None:
        """TitleLibrary's list is every name the launch code puts in a title's environment, and
        nothing more, so a variable the launcher adds reaches the title and one it drops is no
        longer taken. The names that record a session (#4969) and Learn from play's list (#4008) are
        the exception: the launcher offers both on a PC only, and SR_RECORD and SR_MISS_SEEDS name a
        file the runtime writes over, so they are refused."""
        launch = (ROOT / "src" / "core" / "nk_launch.c").read_text(encoding="utf-8")
        sent = set(re.findall(r'"([A-Z][A-Z0-9_]*)=', launch))
        self.assertIn("SR_MEMSTICK", sent)   # the pattern still reads the launch code
        recording = {"SR_RECORD", "SR_RECORD_PLAYED", "SR_DETERMINISTIC_CLOCK",
                     "SR_REPLAY_CHECKPOINT_EVERY", "SR_MISS_SEEDS"}
        self.assertLessEqual(recording, sent)
        self.assertEqual(set(self._probe("--launch-variables")), sent - recording)
        refused = [f"{name}=1" for name in sorted(recording)]
        self.assertEqual(self._probe("--variable", (self.files / "Nakagawa" / "cache").as_posix(), *refused),
                         ["REFUSED"] * len(refused))

    def _image(self) -> Path:
        """A bundled title's image where nk.titles puts it, titles/<id>/<id>_image.bin in the
        app's files folder (docs/ANDROID_DEVELOPMENT.md, "Run in the emulator")."""
        image = self.files / "titles" / "showcase-scene-v1" / "showcase-scene-v1_image.bin"
        image.parent.mkdir(parents=True, exist_ok=True)
        image.write_bytes(b"\0" * 16)
        return image

    def test_only_the_launchers_argument_lists_are_taken(self) -> None:
        """Every argument list the launcher builds for a title is taken (launch_start_child in
        src/core/nk_launch.c, less the program path, as SDL supplies argv[0]): the image in the
        app's files folder, the base as 0x%x and the entry as 0x%08x, both trace slots none, then
        --gui or --sched; with no image, nothing or --gui alone (#5129)."""
        image = self._image().as_posix()
        package = self.files / "Nakagawa" / "packages" / "ULUS00000" / "ULUS00000_image.bin"
        package.write_bytes(b"\0" * 16)
        taken = [f"--image,{image},0x8804000,0x088040ec,none,none,--gui",
                 f"--image,{package.as_posix()},0x8804000,0x08804000,none,none,--sched",
                 "--gui", ""]
        # The adb route docs/ANDROID_DEVELOPMENT.md documents still starts the title.
        docs = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        documented = re.findall(r'--esa args "([^"]+)"', docs)
        self.assertTrue(documented, "the documentation shows the debug am start command")
        taken += [value.replace("<app files>", self.files.as_posix()) for value in documented]
        self.assertEqual(self._probe("--arguments", self.files.as_posix(), *taken), ["OK"] * len(taken))

    def test_a_trace_slot_that_names_a_file_is_refused(self) -> None:
        """The runtime reads the first trace slot and opens the second for writing, which empties
        the file it names (sr_trace_open in src/rt/recomp.c), such as the player's settings. The
        launcher sends none for both, so any other value refuses the launch (#5129)."""
        head = f"--image,{self._image().as_posix()},0x8804000,0x088040ec"
        settings = (self.files / "Nakagawa" / "settings.json").as_posix()
        refused = [f"{head},none,{settings},--gui", f"{head},{settings},none,--gui",
                   f"{head},none,trace.txt,--sched", f"{head},none,,--gui", f"{head},None,none,--gui"]
        self.assertEqual(self._probe("--arguments", self.files.as_posix(), *refused),
                         ["REFUSED"] * len(refused))

    def test_an_argument_list_the_launcher_never_builds_is_refused(self) -> None:
        """A count, flag, address or image the launcher never sends is refused: the driver's ELF
        form, whose last slot is the trace it writes; a missing or extra flag or option; an image
        outside the app's files folder, missing, or a folder (#5129)."""
        image = self._image().as_posix()
        outside = self.outside / "image.bin"
        outside.write_bytes(b"\0" * 16)
        f = self.files.as_posix()
        tail = "0x8804000,0x088040ec,none,none,--gui"
        refused = [
            f"{f}/Nakagawa/packages/ULUS00000/libULUS00000.so,none,none",      # the driver's ELF form
            f"--image,{image},0x8804000,0x088040ec,none,none",                 # no --gui or --sched
            f"--image,{image},0x8804000,0x088040ec,none,none,--sched,--gui",   # one too many
            f"--image,{image},{tail},--expect-u32=0x08800000:0x1",
            f"--image,{image},0x8804000,0x088040ec,none,none,--headless",
            "--sched", "--gui,--gui", "--image", "none",
            f"--image,{outside.as_posix()},{tail}",                            # outside the files folder
            f"--image,{f}/../../outside/image.bin,{tail}",                     # a .. escape
            f"--image,titles/showcase-scene-v1/showcase-scene-v1_image.bin,{tail}",   # relative
            f"--image,{f}/titles/missing_image.bin,{tail}",
            f"--image,{f}/titles,{tail}",                                      # a folder
            f"--image,{image},zzzz,0x088040ec,none,none,--gui",
            f"--image,{image},0x8804000,0x1088040ec,none,none,--gui",          # nine digits
        ]
        if self.links:
            link = self.files / "escape_image.bin"
            if not os.path.lexists(link):
                link.symlink_to(outside)
            refused.append(f"--image,{link.as_posix()},{tail}")              # a link that resolves out
        self.assertEqual(self._probe("--arguments", f, *refused), ["REFUSED"] * len(refused))

    def test_startup_failure_keeps_the_reason_with_the_status(self) -> None:
        for reason in ("LIBRARY", "ENTRY", "PROCESS", "STOPPED", "STICK"):
            path = self.work / f"startup-{reason}.exit"
            self.assertEqual(self._probe("--write-status", str(path), "127", reason), ["RECORDED"])
            self.assertEqual(path.read_bytes(), f"127 {reason}\n".encode("ascii"))

    def test_a_broken_package_library_is_a_load_failure(self) -> None:
        library = self.files / "demos/packages/TEST00007/libshowcase-scene.so"
        run = subprocess.run([*self.java[:-1], "io.github.jstar269.nakagawa.TitleActivity",
                              str(library), "load"], check=True, capture_output=True, text=True, timeout=60)
        self.assertEqual(run.stdout.strip(), "127 LIBRARY")
        self.assertIn("TITLE_LIBRARY_LOAD_FAILED", run.stderr)

    def test_a_status_is_recorded_only_when_written_in_full(self) -> None:
        """As nk_android_title.c's write_number_file: the temporary file is renamed over the
        status file only after the whole number is written, so a failed write publishes
        nothing the launcher could read as a status. A file an earlier write left at the
        temporary name is replaced. No symbolic link is needed, so a host without them still
        checks writeStatus."""
        folder = self.work / "status"
        folder.mkdir(exist_ok=True)
        good = folder / "title-launch-1-1.exit"
        self.assertEqual(self._probe("--write-status", str(good), "126"), ["RECORDED"])
        self.assertEqual(good.read_text(encoding="ascii"), "126\n")
        self.assertFalse((folder / "title-launch-1-1.exit.tmp").exists())
        left = folder / "title-launch-1-4.exit"
        (folder / "title-launch-1-4.exit.tmp").write_text("99999", encoding="ascii")
        self.assertEqual(self._probe("--write-status", str(left), "7"), ["RECORDED"])
        self.assertEqual(left.read_text(encoding="ascii"), "7\n")
        bad = folder / "title-launch-1-2.exit"
        (folder / "title-launch-1-2.exit.tmp").mkdir()   # the temporary file cannot be written
        why, result = self._probe("--write-status", str(bad), "126")
        # Windows refuses to open a folder; POSIX says that the name is taken.
        self.assertIn(why, ("FileAlreadyExistsException", "AccessDeniedException"))
        self.assertEqual(result, "FAILED")
        self.assertFalse(os.path.lexists(bad), "a failed write must not be renamed into place")

    @unittest.skipUnless(sys.platform.startswith("linux"), "Linux record locks")
    def test_the_title_lock_survives_the_shim_replacing_the_pid(self) -> None:
        """#6317: the Java lock survives another atomic pid write and ends with the process."""
        import fcntl
        pid = self.work / "held.pid"
        with subprocess.Popen([*self.java, "--record-start", str(pid), "4242", "hold"],
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as title:
            assert title.stdout and title.stdin
            self.assertEqual(title.stdout.readline(), b"START\n")
            with pid.with_suffix(".lock").open("r+b") as lock:
                with self.assertRaises(BlockingIOError):
                    fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                title.stdin.close()
                self.assertEqual(title.wait(timeout=60), 0)
                fcntl.lockf(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_a_title_stopped_before_its_process_existed_does_not_start(self) -> None:
        """#5952: the launcher leaves a ".stop" file beside the pid file when it stops a title
        whose process Android has not started yet. That title records its pid, finds the file
        and ends before it loads any game code; one that cannot record its pid does too."""
        folder = self.work / "start"
        folder.mkdir(exist_ok=True)
        pid_file, stop_file = folder / "title-launch-1-1.pid", folder / "title-launch-1-1.stop"
        self.assertEqual(self._probe("--record-start", str(pid_file), "4242"), ["START"])
        self.assertEqual(pid_file.read_text(encoding="ascii"), "4242\n")
        # The stopped title is another launch, whose pid file does not exist yet.
        pid_file.unlink()
        stop_file.write_bytes(b"")
        self.assertEqual(self._probe("--record-start", str(pid_file), "4243"), ["STOPPED"])
        self.assertEqual(list(folder.iterdir()), [], "both files are gone")
        (folder / "title-launch-1-2.pid.tmp").mkdir()   # the pid cannot be written
        refused = subprocess.run([*self.java, "--record-start", str(folder / "title-launch-1-2.pid"), "4244"],
                                 check=True, capture_output=True, text=True, timeout=120)
        self.assertEqual(refused.stdout.splitlines(), ["PROCESS"])
        self.assertIn("FAILURE ", refused.stderr, "the reason reaches the log")
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        check = re.search(r"if \(pidFile != null\) \{\s+TitleLibrary.StartFailure reason = "
                          r"TitleLibrary\.recordStart\(pidFile, Process\.myPid\(\),\s+e -> Log\.e\([^\n]*, e\)\);"
                          r"\s+if \(reason != null\) \{[^}]*endProcess\(EXIT_NOT_STARTED, reason\);"
                          r"\s+return;", source)
        self.assertIsNotNone(check)
        assert check is not None
        self.assertLess(source.index("NakagawaHost.setenv(name, value);"), check.start())
        self.assertLess(check.end(), source.index("TitleLibrary.resolve("))
        self.assertLess(check.end(), source.index("super.onCreate(savedInstanceState);"))

    def test_a_status_is_never_written_through_a_link(self) -> None:
        """A link left at the temporary name is replaced, not written through: the file it
        points to keeps its bytes, and the status file gets the number (#5129)."""
        if not self.links:
            self.skipTest("NOT_RUN: symbolic links are not available")
        folder = self.work / "status-link"
        folder.mkdir(exist_ok=True)
        victim = self.outside / "victim.txt"
        victim.write_text("keep\n", encoding="ascii")
        status = folder / "title-launch-1-3.exit"
        (folder / "title-launch-1-3.exit.tmp").symlink_to(victim)
        self.assertEqual(self._probe("--write-status", str(status), "7"), ["RECORDED"])
        self.assertEqual(victim.read_text(encoding="ascii"), "keep\n")
        self.assertFalse(status.is_symlink())
        self.assertEqual(status.read_text(encoding="ascii"), "7\n")

    def test_title_activity_loads_only_what_title_library_allows(self) -> None:
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        self.assertIn("TitleLibrary.resolve(\n                    library, "
                      "getApplicationInfo().nativeLibraryDir, getFilesDir().getPath(),\n"
                      "                    e -> Log.e(NakagawaHost.TAG, ", source)
        self.assertRegex(source, r"if \(choice == null\) \{[^}]*endProcess\(EXIT_REFUSED, null\);")
        self.assertIn("static final int EXIT_REFUSED = 126;", source)
        self.assertIn("Process.killProcess(Process.myPid());", source)
        # The env is applied before the library is chosen, so a refusal can record its status.
        self.assertLess(source.index("NakagawaHost.setenv(name, value);"),
                        source.index("TitleLibrary.resolve("))

    def test_title_activity_takes_only_the_launchers_arguments(self) -> None:
        """args reach the runtime (getArguments) only when TitleLibrary.launchArguments takes
        them; any other list ends the launch as a refused library does, with status 126 in the
        exit file the env loop took first, before SDL starts (#5129)."""
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        checked = "if (!TitleLibrary.launchArguments(mArgs, getFilesDir().getPath())) {"
        self.assertIn(checked, source)
        check = source.index(checked)
        started = source.index("super.onCreate(savedInstanceState);")
        self.assertLess(check, started)
        self.assertRegex(source[check:started], r"^if \(!TitleLibrary\.launchArguments\(mArgs, getFilesDir\(\)"
                                                r"\.getPath\(\)\)\) \{[^}]*endProcess\(EXIT_REFUSED, null\);[^\n]*\n"
                                                r"\s+return;")
        self.assertLess(source.index("if (args != null) mArgs = args;"), check)
        self.assertEqual(source.count("mArgs ="), 2)   # the field's empty list, then the extra
        self.assertLess(source.index("NakagawaHost.setenv(name, value);"), check)
        self.assertRegex(source, r"protected String\[\] getArguments\(\) \{\s+return mArgs;\s+\}")

    def test_title_activity_takes_only_the_launchers_variables(self) -> None:
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        check = source.index("if (!TitleLibrary.launchVariable(name, value, cache)) {")
        self.assertLess(check, source.index("NakagawaHost.setenv(name, value);"))
        self.assertIn("continue;", source[check:source.index("NakagawaHost.setenv(name, value);")])
        self.assertEqual(source.count("NakagawaHost.setenv("), 2)   # the env loop and the checked log
        logged = source.index('NakagawaHost.setenv("NK_ANDROID_LOG_FILE", log);')
        self.assertLess(source.index("TitleLibrary.bootEventsFile(log, cache) == null"), logged)
        self.assertIn('String cache = new File(NakagawaHost.dataDir(this), "cache").getPath();', source)
        # An entry without a name is skipped with its index in the log, and nothing of its text (#5130).
        self.assertRegex(source, r'if \(eq <= 0\) \{\s+Log\.e\(NakagawaHost\.TAG, "TITLE_ACTIVITY skipped env '
                                 r'entry " \+ i\s+\+ ": no name before \'=\'"\);\s+continue;')
        # The exit status is written only through TitleLibrary.writeStatus.
        self.assertIn("TitleLibrary.writeStatus(mExitFile, status,", source)
        self.assertNotIn("renameTo(", source)

    def test_a_start_that_ends_early_is_not_started_again(self) -> None:
        """#5484: Android starts an activity on screen again when its process ends, so a refused or
        failed start came back about six times a second over the launcher. Ending the process
        records the status, finishes the activity and only then kills the process, and no other
        code in the title's activity kills it."""
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
                  / "TitleActivity.java").read_text(encoding="utf-8")
        body = _java_method(source, "    private void endProcess(int status, TitleLibrary.StartFailure reason)")
        steps = [body.index(step) for step in ("TitleLibrary.writeStatus(mExitFile, status,", "\n        finish();",
                                               "Process.killProcess(Process.myPid());", "System.exit(status);")]
        self.assertEqual(steps, sorted(steps))
        for call in ("Process.killProcess(", "System.exit("):
            self.assertEqual(source.count(call), 1, f"{call} is called outside endProcess")

    def test_a_title_that_never_starts_records_a_status(self) -> None:
        """nk_android_title_main ends the process itself, so SDL's main returning, or SDL failing
        to load a library, means the runtime never ran: the launcher gets status 127 instead of
        waiting forever for a pid or exit file."""
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        self.assertIn("static final int EXIT_NOT_STARTED = 127;", source)
        main = re.search(r"protected void main\(\) \{(.*?)\n    \}", source, re.S)
        self.assertIsNotNone(main)
        assert main is not None
        self.assertLess(main.group(1).index("super.main();"),
                        main.group(1).index("endProcess(EXIT_NOT_STARTED, reason);"))
        created = source[source.index("super.onCreate(savedInstanceState);"):]
        self.assertRegex(created, r"^super\.onCreate\(savedInstanceState\);\s+if \(mBrokenLibraries\) \{"
                                  r"[^}]*endProcess\(EXIT_NOT_STARTED, TitleLibrary\.StartFailure\.LIBRARY\);")
        shim = (ANDROID / "app" / "src" / "main" / "cpp" / "nk_android_title.c").read_text(encoding="utf-8")
        self.assertIn("    __wrap_exit(main(argc, argv));\n}", shim)

    def test_the_launcher_takes_the_system_back_itself(self) -> None:
        """Untrapped, SDL let the system end the launcher on every Back, whatever page was
        open, after sending SDLK_AC_BACK too (SDLActivity.onBackPressed): the player traps it
        before SDL starts and goes back one view, as Esc does (#3215)."""
        player = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        opened = player[player.index("static int player_open_window(PlayerRun *run) {"):]
        self.assertLess(opened.index('SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");'),
                        opened.index("SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)"))
        back = player[player.index("static const SDL_Event *player_back_as_escape("):]
        self.assertIn("event->key.key == SDLK_AC_BACK", back[:back.index("\n}\n")])

    def test_a_failed_bundled_file_unpack_is_shown(self) -> None:
        """A failed copy of the bundled files is shown by the launcher, and does not also hide
        the toolchain unpack (its flag is set before the copy)."""
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        self.assertLess(host.index("sBundlesToolchain = bundlesToolchain;"),
                        host.index('copyAssetTree(context.getAssets(), "app/" + child'))
        failed = host[host.index('Log.e(TAG, "BUNDLED_FILES_UNPACK_FAILED dir="'):]
        self.assertLess(failed.index("sBundledFilesError = "), failed.index("return;"))
        launcher = (java / "LauncherActivity.java").read_text(encoding="utf-8")
        created = launcher[launcher.index("    protected void onCreate("):]
        created = created[:created.index("\n    }\n")]
        self.assertIn("NakagawaHost.bundledFilesError()", created)
        self.assertIn("showBundledFilesFailure(", created)
        strings = (ANDROID / "app" / "src" / "main" / "res" / "values" / "strings.xml").read_text(encoding="utf-8")
        self.assertRegex(strings, r'<string name="bundled_files_failed">[^<]*%1\$s')


class AndroidBundledDemoTests(unittest.TestCase):
    """The showcase demos reach the Android launcher's library by the desktop route (#360):
    nk.demos bundles a whole `showcase.py build --target android` demos folder as demos/, the
    first start unpacks it into the files folder, which is SDL_GetBasePath() there, and the
    launcher's own showcase discovery validates each package exactly as on the desktop. nk.titles
    keeps the debug route, named by the catalogue's title id. Gradle is not run here (hosted CI
    builds the launcher-only APK); these pin what the build files and the documented commands
    say to one another."""

    gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
    cmake = (ANDROID / "app" / "CMakeLists.txt").read_text(encoding="utf-8")
    docs = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")

    def test_the_reviewer_exports_an_importable_showcase_disc(self) -> None:
        # player_game_takes_android_package excludes the bundled showcase IDs.
        from nk_core.synthetic_disc_ids import SYNTHETIC_TEST_DISC_IDS

        guide = self.docs.partition("## Try the free showcase demo")[2].partition("\n## ")[0]
        match = re.search(r"build-package (TEST\d{5}) --target android --android-apk", guide)
        self.assertIsNotNone(match)
        assert match is not None
        disc = match.group(1)
        self.assertIn(disc, SYNTHETIC_TEST_DISC_IDS)
        self.assertNotIn(disc, self._demo_discs().values())
        self.assertIn(f'"{disc}.iso", "{disc}"', guide)
        self.assertIn(f"{disc}.nkandroid", guide)

    def test_native_build_maps_host_paths_before_creating_targets(self) -> None:
        """ELF stripping leaves source locations in diagnostic strings."""
        before_dependencies = self.cmake.split('add_subdirectory("${NK_SDL3_DIR}"', 1)[0]
        for root in ("NK_REPO_ROOT", "NK_ANDROID_DEPS_DIR", "CMAKE_CURRENT_BINARY_DIR", "CMAKE_ANDROID_NDK"):
            with self.subTest(root=root):
                self.assertIn(f"-ffile-prefix-map=${{{root}}}=", before_dependencies)
        title_setup = self.cmake.split('foreach(pair IN LISTS NK_ANDROID_TITLES)', 1)[1]
        before_runtime = title_setup.split("nk_add_title_runtime(", 1)[0]
        self.assertIn("-ffile-prefix-map=${package_dir}=", before_runtime)

    def _demo_discs(self) -> dict[str, str]:
        """Each showcase demo's catalogue id and its disc id, from showcase.py's DEMOS."""
        sys.path.insert(0, str(ROOT / "tests" / "fixtures" / "showcase"))
        try:
            import showcase  # noqa: PLC0415
        finally:
            sys.path.remove(str(ROOT / "tests" / "fixtures" / "showcase"))
        return {str(demo["id"]): str(demo["disc_id"]) for demo in showcase.DEMOS}

    def test_nk_titles_is_named_by_the_id_the_package_records(self) -> None:
        """F1: a showcase package records the catalogue id (showcase-scene-v1) while its files
        carry the game's name (showcase-scene_image.bin, showcase-scene_recomp.c). nk.titles
        takes the recorded id, finds the image beside the recorded executable, and names the
        library and the staged files by the id, so the documented commands work as written."""
        parse = self.gradle[self.gradle.index("val titles: List<BundledTitle>"):]
        parse = parse[:parse.index("\n    }\n")]
        self.assertIn("require(recorded == id)", parse)
        self.assertIn('val image = File(dir, "${stem}_image.bin")', parse)
        self.assertNotIn("${id}_image.bin", parse)
        self.assertIn('rename { "${title.id}_image.bin" }', self.gradle)
        self.assertIn('"nk_title_${it.id}"', self.gradle)
        self.assertIn('"${it.id}=${it.codeName}=${it.dir.invariantSeparatorsPath}"', self.gradle)
        self.assertIn('nk_add_title_runtime(${target} "${package_dir}" "${code_name}")', self.cmake)
        self.assertIn('set(target "nk_title_${title_id}")', self.cmake)

        demos = self._demo_discs()
        titles = re.findall(r'-Pnk\.titles=([^"\s]+)', self.docs)
        self.assertTrue(titles, "the documentation shows the nk.titles command")
        for value in titles:
            for entry in value.split(";"):
                title_id, package = entry.split("=", 1)
                self.assertIn(title_id, demos, entry)
                self.assertTrue(package.endswith(f"packages/{demos[title_id]}"), entry)
        # \x5c is the shell's line-continuation backslash (spelled so it is not read as a UNC path).
        starts = re.findall(
            r"--es library nk_title_(\S+) \x5c\n\s+--esa args \"--image,<app files>/titles/"
            r"([^/]+)/([^,]+)_image\.bin", self.docs)
        self.assertTrue(starts, "the documentation shows the debug am start command")
        for library, title, image_title in starts:
            self.assertEqual((library, title, image_title), (library, library, library))
            self.assertIn(library, demos)

    def test_the_native_build_gets_one_list_entry_per_bundled_title(self) -> None:
        """#3843 item 1: NK_ANDROID_TITLES is the nk.titles list as a CMake list, one
        <title-id>=<code-name>=<package-dir> entry per title and empty without nk.titles. The
        entries are joined at the top level of the script, where the receiver can only be the
        titles list, not inside the cmake { } block, whose receiver is CmakeFlags."""
        joined = re.search(r'^val nativeTitleEntries: String = titles\.joinToString\(";"\) \{\n'
                           r'\s+"([^"\n]+)"\n\}$', self.gradle, re.MULTILINE)
        self.assertIsNotNone(joined, "build.gradle.kts joins the nk.titles entries at the top level")
        assert joined is not None
        entry = joined.group(1)
        self.assertEqual(entry, "${it.id}=${it.codeName}=${it.dir.invariantSeparatorsPath}")
        dsl = self.gradle[self.gradle.index("        externalNativeBuild {\n            cmake {"):]
        dsl = dsl[:dsl.index("targets += nativeTargets")]
        self.assertIn('"-DNK_ANDROID_TITLES=$nativeTitleEntries",', dsl)
        self.assertNotIn("joinToString", dsl, "the cmake { } block passes the joined value, not a call")
        # The entry a title gives is the one the CMake loop takes apart.
        pattern = re.search(r'if\(NOT pair MATCHES "([^"]+)"\)', self.cmake)
        self.assertIsNotNone(pattern)
        assert pattern is not None
        sample = (entry.replace("${it.id}", "showcase-scene-v1").replace("${it.codeName}", "showcase-scene")
                  .replace("${it.dir.invariantSeparatorsPath}", "C:/demos/packages/NPUG-00000"))
        parts = re.fullmatch(pattern.group(1), sample)
        self.assertIsNotNone(parts, sample)
        assert parts is not None
        self.assertEqual(parts.groups(), ("showcase-scene-v1", "showcase-scene", "C:/demos/packages/NPUG-00000"))
        self.assertIn("foreach(pair IN LISTS NK_ANDROID_TITLES)", self.cmake)

    def test_nk_demos_bundles_the_listed_files_in_the_desktop_layout(self) -> None:
        self.assertIn('findProperty("nk.demos")', self.gradle)
        parse = self.gradle[self.gradle.index("val demoPackages: List<DemoPackage> ="):]
        parse = parse[:parse.index("\nval nativeTargets")]
        # One package per ABI, and these are arm64 builds.
        self.assertIn('require(abis == listOf("arm64-v8a"))', parse)
        # A desktop package, or a library for another ABI, is refused by name before any task.
        self.assertIn('executable.startsWith("lib") && executable.endsWith(".so")', parse)
        self.assertIn("elfMachine(File(dir, executable)) == 183", parse)
        self.assertIn('File(root, "images/${dir.name}.iso").isFile', parse)
        self.assertIn("DemoPackage(dir, completionArtifacts(property, dir))", parse)
        # Exactly what each completion manifest lists, plus the manifest, the disc image and the
        # notices, in the desktop layout; never the whole folder (a stray file would ship).
        listed = self.gradle[self.gradle.index("fun completionArtifacts("):]
        listed = listed[:listed.index("\n}\n")]
        self.assertIn('require(File(dir, path).isFile)', listed)
        self.assertIn('path.split(\'/\').none { it == "." || it == ".." }', listed)
        stage = self.gradle[self.gradle.index('val stageBundledAssets = tasks.register<Sync>'):]
        stage = stage[:stage.index("\n}\n")]
        self.assertIn('include(demo.listed + "completion-manifest.json")', stage)
        self.assertIn('into("app/demos/packages/${demo.dir.name}")', stage)
        self.assertIn('"images/${demo.dir.name}.iso")) { into("app/demos/images") }', stage)
        self.assertNotIn("from(root) {", stage)

    def test_every_file_a_package_lists_reaches_the_apk(self) -> None:
        """aapt leaves out names starting with "." or folders starting with "_" by default; a
        demo package lists .game-inputs and other dot files, so the pattern keeps them."""
        match = re.search(r'ignoreAssetsPattern = "([^"]*)"', self.gradle)
        self.assertIsNotNone(match, "build.gradle.kts sets the asset pattern")
        assert match is not None
        rules = match.group(1).split(":")
        self.assertNotIn(".*", rules)
        self.assertNotIn("<dir>_*", rules)
        self.assertTrue(all(rule.startswith("!") for rule in rules), rules)

    def test_the_unpacked_demos_are_where_the_launcher_looks(self) -> None:
        java = ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
        host = (java / "NakagawaHost.java").read_text(encoding="utf-8")
        # assets/app/<child> goes to <files>/<child>, which is the working directory and so
        # SDL_GetBasePath() ("./") for the player.
        self.assertIn('copyAssetTree(context.getAssets(), "app/" + child, new File(app, child));', host)
        main = (ROOT / "src" / "player" / "main.c").read_text(encoding="utf-8")
        self.assertIn("player_app_discover_showcase(&run->app, executable_directory);", main)
        state = (ROOT / "src" / "player" / "player_state.c").read_text(encoding="utf-8")
        self.assertIn('"%sdemos", executable_directory);', state)


def cast_str(value: str | None) -> str:
    assert value is not None
    return value


#: A stand-in for git, for AndroidPinnedDependencyTests: it logs each command line to
#: NK_TEST_GIT_LOG, keeps HEAD in .git/HEAD, and fails `submodule update` while
#: NK_TEST_SUBMODULE_FAIL is set, as a network drop would.
_FAKE_GIT = r"""
import os
import sys

args = sys.argv[1:]
with open(os.environ["NK_TEST_GIT_LOG"], "a", encoding="utf-8") as log:
    log.write(" ".join(args) + "\n")
while args[:1] == ["-c"]:
    args = args[2:]
if args[:1] == ["--version"]:
    print("git version 2.45.0")
    sys.exit(0)
folder = "."
if args[:1] == ["-C"]:
    folder, args = args[1], args[2:]
command = args[0]
if command == "init":
    os.makedirs(os.path.join(args[-1], ".git"), exist_ok=True)
elif command == "fetch":
    with open(os.path.join(folder, ".git", "FETCH_HEAD"), "w", encoding="utf-8") as out:
        out.write(args[-1])
elif command == "checkout":
    with open(os.path.join(folder, ".git", "FETCH_HEAD"), encoding="utf-8") as src:
        commit = src.read()
    with open(os.path.join(folder, ".git", "HEAD"), "w", encoding="utf-8") as out:
        out.write(commit)
elif command == "submodule":
    if os.environ.get("NK_TEST_SUBMODULE_FAIL"):
        sys.exit(1)
    # Each <path>=<commit> the superproject records, checked out as its own .git/HEAD.
    for entry in filter(None, os.environ.get("NK_TEST_SUBMODULE_HEADS", "").split(";")):
        path, commit = entry.split("=")
        os.makedirs(os.path.join(folder, path, ".git"), exist_ok=True)
        with open(os.path.join(folder, path, ".git", "HEAD"), "w", encoding="utf-8") as out:
            out.write(commit)
elif command == "rev-parse":
    try:
        with open(os.path.join(folder, ".git", "HEAD"), encoding="utf-8") as src:
            print(src.read())
    except OSError:
        sys.exit(128)
"""


def _cmake_function(text: str, name: str) -> str:
    """The text of `function(<name> ...)` through its `endfunction()` in CMakeLists.txt."""
    match = re.search(r"^function\(" + re.escape(name) + r" .*?^endfunction\(\)$", text, re.S | re.M)
    if match is None:
        raise AssertionError(f"CMakeLists.txt has no function({name} ...)")
    return match.group(0)


class AndroidTitleOptimizationTests(unittest.TestCase):
    """nk_package_optimization and nk_title_unit_fallbacks (CMakeLists.txt, #3968), run by CMake in
    script mode from their own text: the bundled title takes the package build's levels from
    tools/nk_core/package_cache.py and each unit's lower level from <title-id>_recomp_opt.mk."""

    def setUp(self) -> None:
        self.cmake = shutil.which("cmake")
        if not self.cmake:
            self.skipTest("CMake is required")
        scratch = tempfile.TemporaryDirectory(prefix="nk-android-opt-")
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name)
        text = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        self.functions = "\n".join(_cmake_function(text, name) for name in
                                   ("nk_package_optimization", "nk_title_unit_fallbacks"))
        self.package = self.work / "package"
        self.package.mkdir()
        self.sources = [self.package / name for name in ("demo_recomp.c", "demo_recomp_0.c",
                                                         "demo_recomp_1.c", "nk_lib_ab12.c")]
        for source in self.sources:
            source.write_text("/* generated */\n", encoding="utf-8")

    def _run(self, root: Path) -> subprocess.CompletedProcess[str]:
        script = self.work / "probe.cmake"
        # The project's own policy version, as the functions run under it in CMakeLists.txt.
        minimum = re.search(r"^cmake_minimum_required\(VERSION [0-9.]+\)$",
                            (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"), re.M)
        if minimum is None:
            raise AssertionError("CMakeLists.txt has no cmake_minimum_required(VERSION ...)")
        script.write_text(minimum.group(0) + "\n" + self.functions + "\n" + "\n".join((
            'nk_package_optimization("${ROOT}" runtime recomp)',
            'message(STATUS "LEVELS ${runtime} ${recomp}")',
            'nk_title_unit_fallbacks("${PACKAGE}" demo pairs ${SOURCES})',
            'message(STATUS "PAIRS ${pairs}")')) + "\n", encoding="utf-8")
        sources = ";".join(source.as_posix() for source in self.sources)
        return subprocess.run([cast_str(self.cmake), f"-DROOT={root.as_posix()}",
                               f"-DPACKAGE={self.package.as_posix()}", f"-DSOURCES={sources}",
                               "-P", str(script)],
                              capture_output=True, text=True, timeout=120, check=False)

    def _opt_mk(self, *rows: str) -> None:
        (self.package / "demo_recomp_opt.mk").write_text(
            "# Generated by tools/codegen.py. Do not edit by hand.\n" + "".join(f"{row}\n" for row in rows),
            encoding="ascii")

    @staticmethod
    def _error(ran: subprocess.CompletedProcess[str]) -> str:
        """CMake's message text with its line wrapping undone."""
        return " ".join(ran.stderr.split())

    @staticmethod
    def _line(output: str, tag: str) -> str:
        return next((line.split(tag, 1)[1].strip() for line in output.splitlines() if tag in line), "")

    def test_the_levels_are_the_package_builds(self) -> None:
        sys.path.insert(0, str(ROOT / "tools"))
        try:
            from nk_core import package_cache  # noqa: PLC0415
        finally:
            sys.path.remove(str(ROOT / "tools"))
        self._opt_mk()
        ran = self._run(ROOT)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(self._line(ran.stdout, "LEVELS"),
                         f"{package_cache.PACKAGE_RUNTIME_OPT} {package_cache.PACKAGE_RECOMP_OPT}")
        self.assertEqual(self._line(ran.stdout, "PAIRS"), "")

    def test_the_levels_follow_package_cache(self) -> None:
        # Read, not copied: another value in package_cache.py is the value CMake uses.
        root = self.work / "root"
        (root / "tools" / "nk_core").mkdir(parents=True)
        (root / "tools" / "nk_core" / "package_cache.py").write_text(
            'PACKAGE_RUNTIME_OPT = "-O3"\nPACKAGE_RECOMP_OPT = "-O2"\n', encoding="utf-8")
        self._opt_mk()
        ran = self._run(root)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        self.assertEqual(self._line(ran.stdout, "LEVELS"), "-O3 -O2")
        (root / "tools" / "nk_core" / "package_cache.py").write_text(
            'PACKAGE_RUNTIME_OPT = "-O3"\nPACKAGE_RECOMP_OPT = os.environ["X"]\n', encoding="utf-8")
        ran = self._run(root)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("cannot read 'PACKAGE_RECOMP_OPT = os.environ", self._error(ran))

    def test_a_unit_codegen_gave_a_lower_level_keeps_it(self) -> None:
        self._opt_mk("# unit demo_recomp_1 body f_08804000 bytes 4000001",
                     "RECOMP_UNIT_OPT_demo_recomp_1 := -O0",
                     "# unit nk_lib_ab12 body f_08900000 bytes 4100000",
                     "RECOMP_UNIT_OPT_nk_lib_ab12 := -O0")
        ran = self._run(ROOT)
        self.assertEqual(ran.returncode, 0, ran.stderr)
        package = self.package.as_posix()
        self.assertEqual(self._line(ran.stdout, "PAIRS"),
                         f"{package}/demo_recomp_1.c=-O0;{package}/nk_lib_ab12.c=-O0")

    def test_a_package_without_its_unit_levels_stops_the_configure(self) -> None:
        ran = self._run(ROOT)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("has no demo_recomp_opt.mk", self._error(ran))

    def test_a_row_naming_no_generated_source_stops_the_configure(self) -> None:
        self._opt_mk("RECOMP_UNIT_OPT_demo_recomp_7 := -O0")
        ran = self._run(ROOT)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("names demo_recomp_7, which is not a generated source", self._error(ran))
        self._opt_mk("RECOMP_UNIT_OPT_demo_recomp_1 = -O0")
        ran = self._run(ROOT)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("cannot read 'RECOMP_UNIT_OPT_demo_recomp_1 = -O0'", self._error(ran))


class AndroidPinnedDependencyTests(unittest.TestCase):
    """android/app/deps.cmake reuses a pinned checkout only when its fetch completed: one left
    at the pinned commit by a failed or killed submodule fetch is fetched again."""

    def setUp(self) -> None:
        self.cmake = shutil.which("cmake")
        if not self.cmake:
            self.skipTest("CMake is required")
        scratch = tempfile.TemporaryDirectory(prefix="nk-android-deps-")
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name)
        script = self.work / "fake_git.py"
        script.write_text(_FAKE_GIT, encoding="utf-8")
        if os.name == "nt":
            self.git = self.work / "git.cmd"
            self.git.write_text(f'@"{sys.executable}" "{script}" %*\r\n', encoding="utf-8")
        else:
            self.git = self.work / "git"
            self.git.write_text(f'#!/bin/sh\nexec "{sys.executable}" "{script}" "$@"\n', encoding="utf-8")
            self.git.chmod(0o755)
        self.log = self.work / "git.log"
        self.deps = self.work / "deps"

    def _pins(self) -> tuple[str, str, dict[str, str]]:
        deps = (ANDROID / "app" / "deps.cmake").read_text(encoding="utf-8")
        sdl = re.search(r"set\(NK_SDL3_COMMIT ([0-9a-f]{40})\)", deps)
        ttf = re.search(r"set\(NK_SDL3_TTF_COMMIT ([0-9a-f]{40})\)", deps)
        assert sdl is not None and ttf is not None
        submodules = dict(re.findall(r'"(external/[a-z]+)=([0-9a-f]{40})"', deps))
        self.assertEqual(sorted(submodules), ["external/freetype", "external/harfbuzz", "external/plutosvg",
                                              "external/plutovg"])
        return sdl.group(1), ttf.group(1), submodules

    def _run(self, *, fetch: bool | None = None, submodules_fail: bool = False,
             submodule_heads: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
        self.log.write_text("", encoding="utf-8")
        env = dict(os.environ, NK_TEST_GIT_LOG=str(self.log))
        env.pop("NK_TEST_SUBMODULE_FAIL", None)
        if submodules_fail:
            env["NK_TEST_SUBMODULE_FAIL"] = "1"
        heads = self._pins()[2] if submodule_heads is None else submodule_heads
        env["NK_TEST_SUBMODULE_HEADS"] = ";".join(f"{path}={commit}" for path, commit in heads.items())
        command = [cast_str(self.cmake), f"-DNK_ANDROID_DEPS_DIR={self.deps.as_posix()}",
                   f"-DGIT_EXECUTABLE={self.git.as_posix()}"]
        if fetch is not None:
            command.append(f"-DNK_ANDROID_DEPS_FETCH={'ON' if fetch else 'OFF'}")
        return subprocess.run(command + ["-P", str(ANDROID / "app" / "deps.cmake")],
                              env=env, capture_output=True, text=True, timeout=300, check=False)

    def _git_commands(self) -> list[str]:
        """Each git command the run gave, without its -c options and its -C folder."""
        commands = []
        for line in self.log.read_text(encoding="utf-8").splitlines():
            words = line.split()
            while words[:1] in (["-c"], ["-C"]):
                words = words[2:]
            commands.append(words[0] if words else "")
        return commands

    def _configure(self, *, submodules_fail: bool) -> tuple[int, list[str]]:
        ran = self._run(submodules_fail=submodules_fail)
        fetches = [line for line in self.log.read_text(encoding="utf-8").splitlines() if " fetch " in line]
        return ran.returncode, fetches

    @staticmethod
    def _checkout(folder: Path, commit: str) -> None:
        """A checkout as the fake git reads one: <folder>/.git/HEAD, and a source file beside it."""
        (folder / ".git").mkdir(parents=True, exist_ok=True)
        (folder / ".git" / "HEAD").write_text(commit, encoding="utf-8")
        (folder / "CMakeLists.txt").write_text("# declared source\n", encoding="utf-8")

    def _declare(self) -> None:
        sdl, ttf, submodules = self._pins()
        self._checkout(self.deps / "SDL", sdl)
        self._checkout(self.deps / "SDL_ttf", ttf)
        for path, commit in submodules.items():
            self._checkout(self.deps / "SDL_ttf" / path, commit)

    def _tree(self) -> dict[str, str]:
        return {path.relative_to(self.deps).as_posix(): path.read_text(encoding="utf-8")
                for path in sorted(self.deps.rglob("*")) if path.is_file()}

    def test_declared_sources_are_used_offline_and_left_as_they_are(self) -> None:
        """nk.depsFetch=false (#4005): a builder's own checkouts at the pins, with no stamp of a
        fetch beside them, are used as they are: git only reads (rev-parse), and nothing in the
        folder is written, not even the fetch's lock or stamp."""
        self._declare()
        before = self._tree()
        ran = self._run(fetch=False)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        commands = self._git_commands()
        self.assertTrue(commands)
        self.assertEqual(set(commands) - {"--version"}, {"rev-parse"}, commands)
        self.assertEqual(self._tree(), before)
        self.assertEqual(sorted(p.name for p in self.deps.iterdir()), ["SDL", "SDL_ttf"])

    def test_a_declared_source_off_its_pin_stops_the_build_and_is_kept(self) -> None:
        """Each problem is named, nothing is fetched, and the builder's folders keep every file
        (a folder put aside is moved out of the dependency folder, never deleted)."""
        sdl, _, submodules = self._pins()
        other = "0" * 40
        aside = self.work / "aside"
        aside.mkdir()

        def missing_sdl(deps: Path) -> None:
            (deps / "SDL").rename(aside / f"{deps.name}-SDL")

        def sdl_not_a_checkout(deps: Path) -> None:
            (deps / "SDL" / ".git").rename(aside / f"{deps.name}-SDL.git")

        def sdl_elsewhere(deps: Path) -> None:
            (deps / "SDL" / ".git" / "HEAD").write_text(other, encoding="utf-8")

        def submodule_not_checked_out(deps: Path) -> None:
            (deps / "SDL_ttf" / "external" / "harfbuzz" / ".git").rename(aside / f"{deps.name}-harfbuzz.git")

        def submodule_elsewhere(deps: Path) -> None:
            (deps / "SDL_ttf" / "external" / "plutovg" / ".git" / "HEAD").write_text(other, encoding="utf-8")

        cases = [
            (missing_sdl, "/SDL is not a Git checkout"),
            (sdl_not_a_checkout, "/SDL is not a Git checkout"),
            (sdl_elsewhere, f"/SDL is at {other}, not the pinned {sdl}"),
            (submodule_not_checked_out, "/SDL_ttf/external/harfbuzz is not checked out"),
            (submodule_elsewhere, f"/SDL_ttf/external/plutovg is at {other}, not the pinned "
                                  f"{submodules['external/plutovg']}"),
        ]
        for number, (spoil, expected) in enumerate(cases):
            with self.subTest(expected=expected):
                self.deps = self.work / f"deps-{number}"
                self._declare()
                spoil(self.deps)
                before = self._tree()
                ran = self._run(fetch=False)
                message = " ".join((ran.stdout + ran.stderr).split())
                self.assertNotEqual(ran.returncode, 0)
                self.assertIn(expected, message)
                self.assertIn("NK_ANDROID_DEPS_FETCH is OFF", message)
                self.assertEqual(set(self._git_commands()) - {"--version", "rev-parse"}, set())
                self.assertEqual(self._tree(), before)

    def test_a_fetch_checks_the_submodules_sdl_ttf_records_against_the_pins(self) -> None:
        """A fetched SDL_ttf whose submodules are not at the commits deps.cmake lists (the list
        drifted from the pinned SDL_ttf) stops before the stamp, so it is never reused."""
        submodules = dict(self._pins()[2])
        submodules["external/harfbuzz"] = "1" * 40
        ran = self._run(fetch=True, submodule_heads=submodules)
        self.assertNotEqual(ran.returncode, 0)
        self.assertIn("external/harfbuzz is at " + "1" * 40, " ".join((ran.stdout + ran.stderr).split()))
        self.assertTrue((self.deps / "SDL.ok").is_file())
        self.assertFalse((self.deps / "SDL_ttf.ok").exists())
        ran = self._run()
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertTrue((self.deps / "SDL_ttf.ok").is_file())

    def test_gradle_passes_the_fetch_choice_to_both_cmake_runs(self) -> None:
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn('val depsFetchFlag: String = "-DNK_ANDROID_DEPS_FETCH=${if (depsFetch) "ON" else "OFF"}"', gradle)
        self.assertIn('commandLine("cmake", "-DNK_ANDROID_DEPS_DIR=$depsDir", depsFetchFlag, "-P"', gradle)
        self.assertRegex(gradle, r'"-DNK_ANDROID_DEPS_DIR=\$depsDir",\n\s*depsFetchFlag,')
        choice = re.search(r'(?s)val depsFetch: Boolean = when \(val value = \(findProperty\("nk\.depsFetch"\) '
                           r'as String\?\) \?: "true"\) \{(.*?)\n\}', gradle)
        self.assertIsNotNone(choice)
        assert choice is not None
        self.assertEqual(re.findall(r'"(\w+)" -> (\w+)', choice.group(1)), [("true", "true"), ("false", "false")])
        self.assertIn("else -> throw IllegalArgumentException(", choice.group(1))

    def test_the_guide_lists_each_pinned_revision_and_its_licence(self) -> None:
        sdl, ttf, submodules = self._pins()
        guide = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        section = guide.split("### Dependency sources", 1)
        self.assertEqual(len(section), 2, "docs/ANDROID_DEVELOPMENT.md has no Dependency sources section")
        text = section[1].split("\n### ", 1)[0]
        for commit in (sdl, ttf, *submodules.values()):
            self.assertIn(f"`{commit}`", text)
        for path in submodules:
            self.assertIn(f"`SDL_ttf/{path}`", text)
        for licence in ("zlib", "FreeType License", "MIT"):
            self.assertIn(licence, text)
        self.assertIn("-Pnk.depsFetch=false", text)

    def test_a_checkout_left_by_a_failed_submodule_fetch_is_fetched_again(self) -> None:
        status, _ = self._configure(submodules_fail=True)
        self.assertNotEqual(status, 0, "a failed submodule fetch must stop the configure")
        status, fetches = self._configure(submodules_fail=False)
        self.assertEqual(status, 0)
        # SDL completed on the first run and is reused; SDL_ttf stopped after its checkout.
        self.assertEqual(len(fetches), 1, fetches)
        self.assertIn("SDL_ttf", fetches[0])
        status, fetches = self._configure(submodules_fail=False)
        self.assertEqual((status, fetches), (0, []), "a completed checkout is reused with no fetch")


# The launcher's side of a title's process, on Linux: what the functions cut from
# nk_platform_posix.c call. Another app's process (EPERM) and a name that cannot be read are staged
# by the third argument, for the process in title.pid.
_TITLE_PROCESS_HARNESS = r"""
#include "nk_platform.h"
#include "nk_types.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define ANDROID_LOG_ERROR 6
#define __android_log_print(priority, tag, ...) ((void)(priority), (void)(tag), printf(__VA_ARGS__), puts(""))

static const char *s_dir, *s_staged = "";

static bool android_tool_child(const NkProcessHandle *process) { return process && process->tool_child; }
static bool posix_child_priority(const NkProcessHandle *p, NkProcessPriority *out) { (void)p; (void)out; abort(); }
static bool posix_child_is_running(NkProcessHandle *p) { (void)p; abort(); }
static int posix_child_wait(NkProcessHandle *p, int timeout_ms) { (void)p; (void)timeout_ms; abort(); }
static void posix_child_terminate(NkProcessHandle *p) { (void)p; abort(); }

static bool android_launch_file(unsigned serial, const char *suffix, char *out, size_t out_size) {
    (void)serial;
    int written = snprintf(out, out_size, "%s/title.%s", s_dir, suffix);
    return written > 0 && (size_t)written < out_size;
}

static int staged_kill(pid_t pid, int sig) {
    if (strcmp(s_staged, "foreign") == 0) { errno = EPERM; return -1; }
    return kill(pid, sig);
}

static FILE *staged_fopen(const char *path, const char *mode) {
    if (strcmp(s_staged, "hidden") == 0 && strncmp(path, "/proc/", 6) == 0 &&
        strncmp(path, "/proc/self/", 11) != 0) { errno = ENOENT; return NULL; }
    if (strcmp(s_staged, "late-exit") == 0 && strstr(path, "title.exit") && access(path, F_OK) != 0) {
        FILE *out = fopen(path, "w");
        if (!out || fputs("0\n", out) < 0 || fclose(out) != 0) abort();
        errno = ENOENT;
        return NULL;
    }
    if (strcmp(s_staged, "unreadable") == 0 && strncmp(path, "/proc/", 6) == 0 &&
        strncmp(path, "/proc/self/", 11) != 0) { errno = EACCES; return NULL; }
    return fopen(path, mode);
}
#define kill staged_kill
#define fopen staged_fopen

"""
#: For the test of the shared stick's lock: JNI as far as the start needs it, and
#: LauncherActivity.startTitle, which keeps the launch number it was given.
_TITLE_STICK_JNI = r"""
#include <sys/wait.h>
typedef unsigned char jboolean;
#include <pthread.h>
#include <stdint.h>
#include <sys/file.h>
#include <sys/stat.h>
#define JNIEXPORT
#define JNICALL
#define JNI_OK 0
#define JNI_EDETACHED (-2)
#define JNI_VERSION_1_6 0x00010006
typedef int32_t jint;
typedef void *jclass;
typedef const struct Env { int unused; } *JNIEnv;
typedef const struct Vm *JavaVM;
struct Vm { jint (*GetEnv)(JavaVM *, void **, jint); jint (*AttachCurrentThread)(JavaVM *, JNIEnv **, void *);
            jint (*DetachCurrentThread)(JavaVM *); };
static JNIEnv s_env;
static jint on_this_thread(JavaVM *vm, void **env, jint version) { (void)vm; (void)version; *env = &s_env; return JNI_OK; }
static jint attach(JavaVM *vm, JNIEnv **env, void *args) { (void)vm; (void)env; (void)args; abort(); }
static jint detach(JavaVM *vm) { (void)vm; abort(); }
static const struct Vm s_vm = { on_this_thread, attach, detach };
static JavaVM s_machine = &s_vm, *s_android_vm = &s_machine;
static int s_method, *s_android_start_title = &s_method;
static unsigned s_android_launch_serial, s_launch;
static bool s_java_refuses;
static bool android_start_title(JNIEnv *env, const char *library, const char *const *argv, const char *const *envp,
                                const char *cwd, const char *log, const char *pid_env, const char *exit_env,
                                unsigned launch) {
    (void)env; (void)library; (void)argv; (void)envp; (void)cwd; (void)log; (void)pid_env; (void)exit_env;
    s_launch = launch;
    return !s_java_refuses;
}
"""
_TITLE_STICK_MAIN = r"""
static char s_lock[NK_MAX_PATH];
static const char *stick(void) {
    NkFileLockFailure failure;
    if (nk_platform_file_lock_probe_existing(s_lock, &failure)) return "free";
    return failure == NK_FILE_LOCK_HELD ? "held" : "unreadable";
}
/* What the Binder thread does for a title: 1 when it got the descriptor, kept in *fd. */
static int ask(unsigned launch, int *fd) {
    *fd = Java_io_github_jstar269_nakagawa_LauncherActivity_takeStickLock(NULL, NULL, (jint)launch);
    return *fd >= 0;
}
static bool start(NkFileLock *lock, NkProcessHandle *title) {
    if (!nk_platform_file_lock_acquire(lock, s_lock, 0u)) { puts("the stick was not free"); exit(1); }
    const bool started = nk_platform_spawn_locked_process("/lib.so", NULL, NULL, NULL, NULL, lock, title);
    printf(" started=%d", started);
    return started;
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    /* BuildService must leave the child's exit status for the player (#6317). */
    pid_t child = fork();
    if (child < 0) return 3;
    if (!child) _exit(27);
    siginfo_t info = {0};
    int status;
    if (waitid(P_PID, child, &info, WEXITED | WNOWAIT) || kill(child, 0) ||
        !Java_io_github_jstar269_nakagawa_LauncherActivity_childExitedWithoutReaping(NULL, NULL, child) ||
        waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 27 ||
        Java_io_github_jstar269_nakagawa_LauncherActivity_childExitedWithoutReaping(NULL, NULL, child)) return 4;
    s_dir = argv[1];
    (void)snprintf(s_lock, sizeof(s_lock), "%s/stick.lock", s_dir);
    NkFileLock lock;
    NkProcessHandle title;
    int fd, other;
    printf("taken:");
    (void)start(&lock, &title);
    printf(" another launch=%d", ask(s_launch + 1u, &other));
    printf(" title=%d", ask(s_launch, &fd));
    printf(" again=%d", ask(s_launch, &other));
    nk_platform_file_lock_drop(&lock);   /* the launcher's process ends */
    printf(" launcher ended: %s", stick());
    (void)close(fd);
    printf(" title ended: %s\n", stick());

    char record[NK_MAX_PATH];
    const char *const cases[] = { "stopped before it started", "ended without it", "refused by Java" };
    for (int i = 0; i < 3; ++i) {
        printf("%s:", cases[i]);
        s_java_refuses = i == 2;
        (void)start(&lock, &title);
        if (i == 0) nk_platform_terminate_process(&title);
        FILE *f = i == 1 && android_launch_file(s_launch, "exit", record, sizeof(record)) ? fopen(record, "w") : NULL;
        if (f) { fputs("127\n", f); (void)fclose(f); }
        if (nk_platform_is_process_running(&title)) printf(" still running");
        nk_platform_file_lock_drop(&lock);
        printf(" launcher let go: %s", stick());
        printf(" late title=%d\n", ask(s_launch, &other));
        if (f) (void)remove(record);
    }
    s_java_refuses = false;
    s_launch = 99u;
    printf("no shared stick: started=%d",
           nk_platform_spawn_process_at_priority("/lib.so", NULL, NULL, NULL, NULL,
                                                 NK_PROCESS_PRIORITY_NORMAL, &title));
    printf(" launch=%u\n", s_launch);
    return 0;
}
"""
_TITLE_PROCESS_MAIN = r"""
int main(int argc, char **argv) {
    if (argc == 3 && strcmp(argv[1], "sleep") == 0) {
        if (*argv[2] && lockf(open(argv[2], O_WRONLY), F_TLOCK, 0) != 0) return 2;
        puts("ready");
        fflush(stdout);
        for (;;) pause();
    }
    if (argc != 4) return 2;
    s_dir = argv[2];
    s_staged = argv[3];
    NkProcessHandle title = {0};
    title.native_handle = (void *)1;
    title.is_active = true;
    if (strcmp(argv[1], "stop") == 0) nk_platform_terminate_process(&title);
    bool running = nk_platform_is_process_running(&title);
    printf("running=%d exit=%d%s%s\n", running, title.cached_exit_code,
           title.android_start_failure[0] ? " " : "", title.android_start_failure);
    return 0;
}
"""


#: A stub runtime for the title shim (nk_android_title.c), built on Linux by
#: test_the_title_shim_ends_the_process_as_exit_would. The shim's main() is renamed to
#: nk_shim_runtime_main; each mode registers handlers and ends the process one way.
_TITLE_SHIM_HARNESS = r"""
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int nk_android_title_main(int argc, char **argv);
int __real_atexit(void (*handler)(void));

static void say(const char *text) {
    int fd = open(getenv("NK_TEST_TRACE"), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return;
    if (write(fd, text, strlen(text)) < 0) {}
    close(fd);
}

/* SDL's JNI environment and the platform's import, as on Android: the import applies the
   NAME=VALUE lines of NK_TEST_IMPORTED_ENV, standing in for NakagawaHost.nativeEnvironment
   (variables Java set that this library's C library does not see), when given SDL's env. */
static int s_fake_jni_env;
void *SDL_GetAndroidJNIEnv(void) { return &s_fake_jni_env; }
bool nk_platform_android_import_environment(void *jni_env) {
    const char *list = getenv("NK_TEST_IMPORTED_ENV");
    if (!list) return true;
    if (jni_env != &s_fake_jni_env) { say("import(wrong-env) "); return false; }
    if (getenv("NK_TEST_IMPORT_FAILS")) { say("import(failed) "); return false; }
    char copy[4096];
    strncpy(copy, list, sizeof(copy) - 1);
    copy[sizeof(copy) - 1] = '\0';
    for (char *line = strtok(copy, "\n"); line; line = strtok(NULL, "\n")) {
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        setenv(line, eq + 1, 1);
    }
    say("import ");
    return true;
}

/* The platform's bundled-files folder and folder probe, as on Android (nk_platform_posix.c):
   NK_ANDROID_APP_DIR, the folder the APK's "app" tree is unpacked to. */
bool nk_platform_get_bundled_files_dir(char *out_path, size_t max_len) {
    const char *app_dir = getenv("NK_ANDROID_APP_DIR");
    if (!out_path || max_len == 0) return false;
    out_path[0] = '\0';
    if (!app_dir || !app_dir[0]) return false;
    int written = snprintf(out_path, max_len, "%s", app_dir);
    return written > 0 && (size_t)written < max_len;
}
bool nk_platform_dir_exists(const char *path) {
    struct stat st;
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static const char *s_startup_app_dir;
bool nk_platform_host_startup(const char *log_tag) {
    (void)log_tag;
    s_startup_app_dir = getenv("NK_ANDROID_APP_DIR");
    return true;
}
void nk_platform_host_shutdown(void) {
    say(access(getenv("NK_ANDROID_EXIT_FILE"), F_OK) == 0 ? "shutdown(exit-file) " : "shutdown(no-exit-file) ");
}

/* The coroutine primitive (src/rt/sr_coro.c), as on Android: "[" and "]" mark a call moved to
   the thread stack; a call made from inside one is already there and runs in place. */
static int s_on_thread_stack;
void sr_coro_call_on_thread_stack(void (*fn)(void *arg), void *arg) {
    if (s_on_thread_stack) { fn(arg); return; }
    s_on_thread_stack = 1;
    say("[");
    fn(arg);
    say("] ");
    s_on_thread_stack = 0;
}

static void handler_a(void) { say("a "); }
static void handler_b(void) { say("b "); }
static void handler_foreign(void) { say("foreign "); }   /* registered with the C library itself */
static void handler_nested(void) { say("nested "); exit(5); }
static atomic_int s_racer_started;
static void *racer(void *arg) {
    (void)arg;
    say("racer ");
    atomic_store(&s_racer_started, 1);
    exit(9);   /* must wait for the exit the main thread owns */
    return NULL;
}
static void handler_slow(void) {
    say("slow ");
    pthread_t thread;
    if (pthread_create(&thread, NULL, racer, NULL) == 0) {
        while (!atomic_load(&s_racer_started)) sched_yield();
        usleep(200000);   /* time for the racer to reach the exit lock */
    }
    say("slow-done ");
}

int nk_shim_runtime_main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "";
    if (strcmp(mode, "order") == 0) { atexit(handler_a); atexit(handler_b); return 3; }
    if (strcmp(mode, "nested") == 0) { atexit(handler_a); atexit(handler_nested); atexit(handler_b); exit(1); }
    if (strcmp(mode, "_exit") == 0) { atexit(handler_a); _exit(4); }
    if (strcmp(mode, "race") == 0) { atexit(handler_a); atexit(handler_slow); exit(2); }
    if (strcmp(mode, "foreign") == 0) { __real_atexit(handler_foreign); atexit(handler_a); exit(6); }
    if (strcmp(mode, "gpu-ge") == 0) {
        const char *ge = getenv("SR_GPU_GE");
        say("ge=");
        say(ge ? ge : "(unset)");
        say(" ");
        return 8;
    }
    if (strcmp(mode, "reduce-motion") == 0) {
        const char *motion = getenv("SR_REDUCE_MOTION");
        say("motion=");
        say(motion ? motion : "(unset)");
        say(" ");
        return 12;
    }
    if (strcmp(mode, "font-dir") == 0) {
        const char *font = getenv("SR_FONTDIR");
        say("fontdir=");
        say(font ? font : "(unset)");
        say(" ");
        return 10;
    }
    if (strcmp(mode, "perf") == 0) {
        const char *perf = getenv("SR_PERF");
        say("perf=");
        say(perf ? perf : "(unset)");
        say(" ");
        return 11;
    }
    if (strcmp(mode, "import") == 0) {
        say(s_startup_app_dir ? "startup-app=" : "startup-app=(unset)");
        if (s_startup_app_dir) say(s_startup_app_dir);
        say(" ");
        return 7;
    }
    return 99;
}

int main(int argc, char **argv) { return nk_android_title_main(argc, argv); }
"""


# The Android backend's process calls and nk_launch.c's session calls, taken from their files, with
# a forked stand-in for the title's process. argv: the cache folder, then when that process comes
# up, in milliseconds from the stop ("never": it does not; "blocked": after 1300 ms, and the
# ".stop" file cannot be made; "race": just before the ".stop" file is made, so it finds none;
# "restarted": 300 ms before the stop, and once the session is closed a second one starts with the
# same files, as Android starts a killed activity again; "recorded": 300 ms before the stop, and
# it records an exit status and stays). It follows TitleLibrary.recordStart: its pid first, then the look.
_TITLE_STOP_HARNESS = r"""
#define _GNU_SOURCE
#include "nk_launch.h"
#include "nk_platform.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ANDROID_LOG_ERROR 6
#define __android_log_print(priority, tag, ...) ((void)(priority), (void)(tag), fprintf(stderr, __VA_ARGS__))

static const char *s_cache;
bool nk_platform_get_path(NkPathType kind, char *out, size_t size) {
    return kind == NK_PATH_CACHE && snprintf(out, size, "%s", s_cache) < (int)size;
}
static bool android_tool_child(const NkProcessHandle *process) { return process->tool_child; }
static bool posix_child_is_running(NkProcessHandle *process) { (void)process; abort(); }
static int posix_child_wait(NkProcessHandle *process, int ms) { (void)process; (void)ms; abort(); }
static void posix_child_terminate(NkProcessHandle *process) { (void)process; abort(); }
static void posix_child_close(NkProcessHandle *process) { (void)process; abort(); }
static bool posix_child_priority(const NkProcessHandle *process, NkProcessPriority *out) {
    (void)process; (void)out; abort();
}
static void launch_stick_give_back(NkLaunchSession *session) { (void)session; }
/* Learn from play (#4008) is on a PC only. */
static bool launch_publish_run(const char *part) { (void)part; abort(); }
static void android_stick_withdraw(unsigned launch) { (void)launch; }
static void pause_ms(long ms) {
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) != 0 && errno == EINTR) {}
}
/* "race": the ".stop" file is made only once the title has recorded its pid and looked. */
static pid_t s_racer = -1;
static int stop_file_open(const char *path, int flags, mode_t mode) {
    if (s_racer > 0) {
        (void)kill(s_racer, SIGUSR1);
        pause_ms(400);
        s_racer = -1;
    }
    return open(path, flags, mode);
}
#define open stop_file_open
// BACKEND
// LAUNCH
#undef open

static void title(long ms, char mode, bool races) {
    const bool ignores_stop = mode == '1', records_end = mode == '2';
    char pid_file[NK_MAX_PATH], temp[NK_MAX_PATH + 8], stop[NK_MAX_PATH];
    pause_ms(ms);
    sigset_t go;
    int got = 0;
    sigemptyset(&go);
    sigaddset(&go, SIGUSR1);
    alarm(30);   /* a failed test does not leave it behind */
    if (races && sigwait(&go, &got) != 0) _exit(2);
    snprintf(pid_file, sizeof(pid_file), "%s/title-launch-%d-1.pid", s_cache, (int)getppid());
    snprintf(stop, sizeof(stop), "%s/title-launch-%d-1.stop", s_cache, (int)getppid());
    snprintf(temp, sizeof(temp), "%s/title-launch-%d-1.lock", s_cache, (int)getppid());
    if (lockf(open(temp, O_CREAT | O_WRONLY, 0600), F_TLOCK, 0) != 0) _exit(2);
    snprintf(temp, sizeof(temp), "%s.tmp", pid_file);
    FILE *f = fopen(temp, "w");
    if (!f) _exit(2);
    fprintf(f, "%d\n", (int)getpid());
    fclose(f);
    if (rename(temp, pid_file) != 0) _exit(2);
    if (!ignores_stop && access(stop, F_OK) == 0) _exit(0);
    if (records_end) {
        char exit_file[NK_MAX_PATH];
        snprintf(exit_file, sizeof(exit_file), "%s/title-launch-%d-1.exit", s_cache, (int)getppid());
        snprintf(temp, sizeof(temp), "%s.tmp", exit_file);
        f = fopen(temp, "w");
        if (!f) _exit(2);
        fprintf(f, "0\n");
        fclose(f);
        if (rename(temp, exit_file) != 0) _exit(2);
    }
    for (;;) pause();   /* it plays */
}

/* The stand-in title runs under the name Android gives it. */
static pid_t start_title(const char *self, long delay, char mode, bool races) {
    pid_t child = fork();
    if (child != 0) return child;
    char name[NK_MAX_PATH], ms[32], mode_text[2] = { mode, '\0' };
    snprintf(name, sizeof(name), "%s:title", self);
    snprintf(ms, sizeof(ms), "%ld", delay > 0 ? delay : 0);
    execl("/proc/self/exe", name, s_cache, "title", ms, mode_text, races ? "1" : "0", (char *)NULL);
    _exit(2);
}

int main(int argc, char **argv) {
    if (argc == 6 && strcmp(argv[2], "title") == 0) {
        s_cache = argv[1];
        title(atol(argv[3]), argv[4][0], argv[5][0] == '1');
    }
    if (argc != 3) return 2;
    s_cache = argv[1];
    signal(SIGCHLD, SIG_IGN);   /* not this process's to reap, as on Android */
    const bool blocked = strcmp(argv[2], "blocked") == 0;
    const bool restarted = strcmp(argv[2], "restarted") == 0;
    const bool recorded = strcmp(argv[2], "recorded") == 0;
    const long delay = blocked ? 1300 : restarted || recorded ? -300 : atol(argv[2]);
    char stop[NK_MAX_PATH];
    if (blocked && (!android_launch_file(1u, "stop", stop, sizeof(stop)) || mkdir(stop, 0700) != 0)) return 2;
    const bool races = strcmp(argv[2], "race") == 0;
    sigset_t go;
    sigemptyset(&go);
    sigaddset(&go, SIGUSR1);
    sigprocmask(SIG_BLOCK, &go, NULL);
    pid_t child = -1;
    if (strcmp(argv[2], "never") != 0) {
        child = start_title(argv[0], delay, blocked ? '1' : recorded ? '2' : '0', races);
        if (child < 0) return 2;
    }
    if (races) s_racer = child;
    if (delay < 0) pause_ms(-delay);
    static NkLaunchSession session;
    session.is_running = true;
    session.process.native_handle = (void *)(uintptr_t)1u;
    session.process.is_active = true;
    nk_launch_stop(&session);
    /* The player's monitor: it only looks, and closes the session once the title is gone. */
    for (int i = 0; i < 100 && session.is_running; ++i) {
        (void)nk_launch_is_running(&session);
        pause_ms(10);
    }
    const bool running = session.is_running;
    if (!running) nk_launch_stop(&session);
    if (restarted) {
        /* The killed title must be gone before Android would start its activity again. */
        for (int i = 0; i < 300 && kill(child, 0) == 0; ++i) pause_ms(10);
        if (kill(child, 0) == 0) return 3;
        child = start_title(argv[0], 0, '0', false);
        if (child < 0) return 2;
        pause_ms(300);   /* time to record its pid and look */
    }
    /* Past the latest start: a title that came after the session's end must be gone too. */
    for (long waited = 0; child > 0 && kill(child, 0) == 0 && waited < delay + 2000; waited += 10) pause_ms(10);
    const bool alive = child > 0 && kill(child, 0) == 0;
    if (alive) (void)kill(child, SIGKILL);
    printf("running=%d title=%s\n", running, alive ? "alive" : "gone");
    return 0;
}
"""


# #3444 stage 1: what a title library built by `showcase.py build --target android` must be.
# The libraries it may need are the ones the Makefile links (-lSDL3 -lvulkan -lm -llog
# -landroid) and the two the NDK Clang adds itself.
ANDROID_TITLE_NEEDED = frozenset({"libSDL3.so", "libvulkan.so", "libm.so", "liblog.so", "libandroid.so",
                                  "libc.so", "libdl.so"})
ANDROID_TITLE_ENTRY = "nk_android_title_main"
# What a title library may export (#3968): the entry TitleActivity calls, and the JNI entry
# points nk_platform_posix.c declares JNIEXPORT. Everything else is compiled hidden and the link
# takes -Bsymbolic, so no call or global read of the library's own goes through the PLT or GOT.
ANDROID_TITLE_EXPORTS = frozenset({ANDROID_TITLE_ENTRY, "JNI_OnLoad"})
ANDROID_TITLE_EXPORT_PREFIXES = ("Java_",)
# The weak undefined symbols a title library may leave unresolved at its minSdk, the rule the
# maintainer accepted on #3444: only memfd_create. It is a probe
# that only tests its own address: compiler-rt's AArch64 FMV resolver
# (cpu_model/aarch64/fmv/android.inc) declares memfd_create weak and reads a null address as
# "API below 30". Any other weak symbol the API 29 stubs do not provide would be a null call.
ANDROID_TITLE_WEAK_UNRESOLVED_ALLOWED = frozenset({"memfd_create"})
# Set by the hosted android_build job after it builds the showcase packages: there a missing
# build or library folder fails instead of reporting NOT_RUN.
ANDROID_SHOWCASE_REQUIRED = "NK_ANDROID_SHOWCASE_REQUIRED"
# The `showcase.py build --target android` demos folder, the folder holding the libSDL3.so the
# packages linked against (the Makefile's ANDROID_SDL3_LIBDIR), and the NDK's stub libraries for
# the API level the packages target (<sysroot>/usr/lib/aarch64-linux-android/<api>).
ANDROID_SHOWCASE_DEMO_ROOT = "NK_ANDROID_SHOWCASE_DEMO_ROOT"
ANDROID_SDL3_LIBDIR = "ANDROID_SDL3_LIBDIR"
ANDROID_NDK_STUB_DIR = "NK_ANDROID_NDK_STUB_DIR"

_EM_AARCH64 = 183
_ET_DYN = 3
_SHT_DYNSYM, _SHT_DYNAMIC, _SHT_RELA = 11, 6, 4
_R_AARCH64_JUMP_SLOT = 1026
_PT_LOAD, _PT_DYNAMIC = 1, 2
_DT_NEEDED = 1
_STB_GLOBAL, _STB_WEAK, _STB_GNU_UNIQUE = 1, 2, 10
_STV_HIDDEN, _STV_INTERNAL = 2, 1


class ElfDynamicInfo:
    """The dynamic linking facts of one little-endian ELF64 shared object: its sections, and the
    program headers the loader maps it by."""

    def __init__(self, path: Path) -> None:
        data = path.read_bytes()
        if len(data) < 64 or data[:4] != b"\x7fELF":
            raise ValueError(f"{path.name}: not an ELF file")
        if data[4] != 2 or data[5] != 1:
            raise ValueError(f"{path.name}: not a little-endian ELF64 object")
        self.elf_type, self.machine = struct.unpack_from("<HH", data, 16)
        phoff, shoff = struct.unpack_from("<QQ", data, 0x20)
        phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
        segments = [struct.unpack_from("<IIQ", data, phoff + index * phentsize) for index in range(phnum)]
        self.load_segments = sum(1 for kind, _flags, _offset in segments if kind == _PT_LOAD)
        self.dynamic_segments = [offset for kind, _flags, offset in segments if kind == _PT_DYNAMIC]
        shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, shoff + index * shentsize) for index in range(shnum)]

        def string(table: int, offset: int) -> str:
            start = sections[table][4] + offset
            return data[start:data.index(b"\0", start)].decode("utf-8", errors="replace")

        self.needed: list[str] = []
        self.exports: set[str] = set()
        self.undefined_strong: set[str] = set()
        self.undefined_weak: set[str] = set()
        # Defined symbols a dynamic relocation names: the loader may bind each to another
        # library's definition, so the code reaches it through a PLT or GOT entry.
        self.self_bound: set[str] = set()
        self.dynamic_sections = [s[4] for s in sections if s[1] == _SHT_DYNAMIC]
        dynsym = [s for s in sections if s[1] == _SHT_DYNSYM]
        if len(dynsym) != 1:
            raise ValueError(f"{path.name}: expected one .dynsym section, found {len(dynsym)}")
        dynsym_index = next(index for index, s in enumerate(sections) if s[1] == _SHT_DYNSYM)
        defined_by_index: dict[int, str] = {}
        for kind, offset, size, link, entsize in ((s[1], s[4], s[5], s[6], s[9]) for s in sections):
            if kind == _SHT_DYNAMIC:
                for position in range(offset, offset + size, entsize or 16):
                    tag, value = struct.unpack_from("<qQ", data, position)
                    if tag == 0:
                        break
                    if tag == _DT_NEEDED:
                        self.needed.append(string(link, value))
            elif kind == _SHT_DYNSYM:
                for position in range(offset + (entsize or 24), offset + size, entsize or 24):
                    name_offset, info, other, shndx = struct.unpack_from("<IBBH", data, position)
                    binding, name = info >> 4, string(link, name_offset)
                    if binding not in (_STB_GLOBAL, _STB_WEAK, _STB_GNU_UNIQUE) or not name:
                        continue
                    if shndx != 0:
                        defined_by_index[(position - offset) // (entsize or 24)] = name
                    if shndx == 0:
                        (self.undefined_weak if binding == _STB_WEAK else self.undefined_strong).add(name)
                    elif other & 3 not in (_STV_HIDDEN, _STV_INTERNAL):
                        self.exports.add(name)
        for kind, offset, size, link, entsize in ((s[1], s[4], s[5], s[6], s[9]) for s in sections):
            if kind == _SHT_RELA and link == dynsym_index:
                for position in range(offset, offset + size, entsize or 24):
                    _offset, info, _addend = struct.unpack_from("<QQq", data, position)
                    if (info >> 32) in defined_by_index:
                        self.self_bound.add(defined_by_index[info >> 32])


def android_title_library_problems(library: Path, sdl3_dir: Path, stub_dir: Path) -> list[str]:
    """What keeps `library` from loading as an arm64 title library on a device, one line each.

    It must be an AArch64 shared object with a loadable segment and one PT_DYNAMIC segment at
    its .dynamic section, export nk_android_title_main, need only the
    libraries in ANDROID_TITLE_NEEDED, and find each strong undefined dynamic symbol in a
    library it needs: libSDL3.so from `sdl3_dir`, every other one from the NDK stubs in
    `stub_dir`. Only a weak undefined symbol in ANDROID_TITLE_WEAK_UNRESOLVED_ALLOWED may stay
    unresolved: the loader binds it to zero instead of refusing the library, and the NDK's own
    runtime (libclang_rt.builtins) tests memfd_create's address that way, which API 29's libc
    does not have. Any other would be a call through null on an API 29 device.
    """
    try:
        info = ElfDynamicInfo(library)
    except ValueError as exc:
        return [str(exc)]
    problems = []
    if info.machine != _EM_AARCH64 or info.elf_type != _ET_DYN:
        problems.append(f"{library.name}: ELF machine {info.machine}, type {info.elf_type}; "
                        f"an arm64 title library is machine {_EM_AARCH64}, type {_ET_DYN}")
    if not info.load_segments:
        problems.append(f"{library.name}: has no PT_LOAD segment, so the loader maps nothing")
    if len(info.dynamic_segments) != 1 or info.dynamic_segments != info.dynamic_sections:
        problems.append(f"{library.name}: needs one PT_DYNAMIC segment at its .dynamic section "
                        f"(segments at {info.dynamic_segments}, sections at {info.dynamic_sections})")
    if ANDROID_TITLE_ENTRY not in info.exports:
        problems.append(f"{library.name}: does not export {ANDROID_TITLE_ENTRY}")
    extra_exports = sorted(name for name in info.exports - ANDROID_TITLE_EXPORTS
                           if not name.startswith(ANDROID_TITLE_EXPORT_PREFIXES))
    if extra_exports:
        shown = ", ".join(extra_exports[:10]) + (f" and {len(extra_exports) - 10} more"
                                                 if len(extra_exports) > 10 else "")
        problems.append(f"{library.name}: exports {shown}; only {sorted(ANDROID_TITLE_EXPORTS)} and "
                        f"{'/'.join(ANDROID_TITLE_EXPORT_PREFIXES)}* are visible (-fvisibility=hidden)")
    if info.self_bound:
        bound = sorted(info.self_bound)
        shown = ", ".join(bound[:10]) + (f" and {len(bound) - 10} more" if len(bound) > 10 else "")
        problems.append(f"{library.name}: reaches its own {shown} through a dynamic relocation "
                        "(PLT or GOT); link with -Wl,-Bsymbolic")
    extra = sorted(set(info.needed) - ANDROID_TITLE_NEEDED)
    if extra:
        problems.append(f"{library.name}: needs {', '.join(extra)}, outside {sorted(ANDROID_TITLE_NEEDED)}")
    provided: set[str] = set()
    for name in sorted(set(info.needed) & ANDROID_TITLE_NEEDED):
        provider = (sdl3_dir if name == "libSDL3.so" else stub_dir) / name
        try:
            provided |= ElfDynamicInfo(provider).exports
        except (OSError, ValueError) as exc:
            problems.append(f"{library.name}: cannot read {name} at {provider}: {exc}")
    missing = sorted(info.undefined_strong - provided)
    if missing and not any("cannot read" in problem for problem in problems):
        shown = ", ".join(missing[:20]) + (f" and {len(missing) - 20} more" if len(missing) > 20 else "")
        problems.append(f"{library.name}: no library it needs provides {shown}")
    weak_null = sorted(info.undefined_weak - provided - ANDROID_TITLE_WEAK_UNRESOLVED_ALLOWED)
    if weak_null and not any("cannot read" in problem for problem in problems):
        problems.append(f"{library.name}: weak {', '.join(weak_null)} would bind to null at API 29; "
                        f"only {sorted(ANDROID_TITLE_WEAK_UNRESOLVED_ALLOWED)} may stay unresolved")
    return problems


def android_package_manifest_problems(package_dir: Path) -> list[str]:
    """What the package's completion manifest fails to record about its library and its image.

    The library is the executable package.json names; the image is `<library stem>_image.bin`
    (title_codegen_plan.py, nk_title_manifest.c). Each must be listed with its file's SHA-256.
    """
    try:
        package = json.loads((package_dir / "package.json").read_text(encoding="utf-8"))
        completion = json.loads((package_dir / "completion-manifest.json").read_text(encoding="utf-8"))
        library = str(package["executable"]["path"])
        listed = {str(item["path"]): str(item["sha256"]) for item in completion["artifacts"]}
    except (OSError, ValueError, KeyError, TypeError) as exc:
        return [f"{package_dir.name}: unreadable package metadata: {exc}"]
    problems = []
    for name in (library, f"{Path(library).stem}_image.bin"):
        path = package_dir / name
        if name not in listed:
            problems.append(f"{package_dir.name}: completion-manifest.json does not list {name}")
        elif not path.is_file():
            problems.append(f"{package_dir.name}: {name} is listed but missing")
        elif hashlib.sha256(path.read_bytes()).hexdigest() != listed[name]:
            problems.append(f"{package_dir.name}: {name} does not match its listed SHA-256")
    return problems


def _synthetic_elf(path: Path, *, machine: int = _EM_AARCH64, elf_type: int = _ET_DYN,
                   needed: tuple[str, ...] = (), exports: tuple[str, ...] = (),
                   undefined: tuple[str, ...] = (), weak_undefined: tuple[str, ...] = (),
                   load_segment: bool = True, dynamic_segments: int = 1,
                   dynamic_segment_at_strtab: bool = False, self_bound: tuple[str, ...] = ()) -> Path:
    """An ELF64 shared object with the given dynamic records, for the checker's cases: one PT_LOAD
    over the whole file and one PT_DYNAMIC at .dynamic, unless a case leaves out the PT_LOAD, gives
    another number of PT_DYNAMIC segments, or points the PT_DYNAMIC at .dynstr instead. Each name
    in `self_bound` is one of `exports` that a JUMP_SLOT relocation in .rela.plt names."""
    strtab = bytearray(b"\0")

    def intern(text: str) -> int:
        strtab.extend(text.encode() + b"\0")
        return len(strtab) - len(text) - 1

    symbols = bytearray(24)
    order: list[str] = []
    for names, binding, shndx in ((exports, _STB_GLOBAL, 1), (undefined, _STB_GLOBAL, 0),
                                  (weak_undefined, _STB_WEAK, 0)):
        for name in names:
            symbols += struct.pack("<IBBHQQ", intern(name), (binding << 4) | 2, 0, shndx, 0, 0)
            order.append(name)
    relocations = b"".join(struct.pack("<QQq", 0, ((order.index(name) + 1) << 32) | _R_AARCH64_JUMP_SLOT, 0)
                           for name in self_bound)
    dynamic = b"".join(struct.pack("<qQ", _DT_NEEDED, intern(name)) for name in needed) + bytes(16)
    phnum = int(load_segment) + dynamic_segments
    strtab_off = 64 + 56 * phnum
    dynsym_off = strtab_off + len(strtab)
    dynamic_off = dynsym_off + len(symbols)
    rela_off = dynamic_off + len(dynamic)
    shoff = rela_off + len(relocations)
    shnum = 5 if relocations else 4
    header = bytearray(64)
    header[:8] = b"\x7fELF\x02\x01\x01\x00"
    struct.pack_into("<HHIQQQIHHHHHH", header, 16, elf_type, machine, 1, 0, 64 if phnum else 0, shoff, 0, 64,
                     56, phnum, 64, shnum, 0)
    file_size = shoff + shnum * 64
    program = b""
    if load_segment:
        program += struct.pack("<IIQQQQQQ", _PT_LOAD, 4, 0, 0, 0, file_size, file_size, 0x1000)
    segment_off = strtab_off if dynamic_segment_at_strtab else dynamic_off
    for _ in range(dynamic_segments):
        program += struct.pack("<IIQQQQQQ", _PT_DYNAMIC, 6, segment_off, segment_off, segment_off,
                               len(dynamic), len(dynamic), 8)
    sections = bytes(64)
    sections += struct.pack("<IIQQQQIIQQ", 0, 3, 0, 0, strtab_off, len(strtab), 0, 0, 1, 0)
    sections += struct.pack("<IIQQQQIIQQ", 0, _SHT_DYNSYM, 0, 0, dynsym_off, len(symbols), 1, 1, 8, 24)
    sections += struct.pack("<IIQQQQIIQQ", 0, _SHT_DYNAMIC, 0, 0, dynamic_off, len(dynamic), 1, 0, 8, 16)
    if relocations:
        sections += struct.pack("<IIQQQQIIQQ", 0, _SHT_RELA, 0, 0, rela_off, len(relocations), 2, 0, 8, 24)
    path.write_bytes(bytes(header) + program + bytes(strtab) + bytes(symbols) + dynamic + relocations
                     + sections)
    return path


class AndroidTitleLibraryCheckTests(unittest.TestCase):
    """The checks android_build applies to each showcase library, on synthetic ELF objects: each
    case the check must refuse is refused, and what it must accept is accepted."""

    def setUp(self) -> None:
        scratch = tempfile.TemporaryDirectory(prefix="nk-android-elf-")
        self.addCleanup(scratch.cleanup)
        self.work = Path(scratch.name)
        self.sdl3 = self.work / "sdl3"
        self.stubs = self.work / "stubs"
        self.sdl3.mkdir()
        self.stubs.mkdir()
        _synthetic_elf(self.sdl3 / "libSDL3.so", exports=("SDL_Init",))
        _synthetic_elf(self.stubs / "libc.so", exports=("malloc", "free"))
        _synthetic_elf(self.stubs / "libm.so", exports=("sinf",))

    def _problems(self, **records: object) -> list[str]:
        fields = {"needed": ("libSDL3.so", "libc.so", "libm.so"), "exports": (ANDROID_TITLE_ENTRY,),
                  "undefined": ("SDL_Init", "malloc", "sinf")}
        fields.update(records)  # type: ignore[arg-type]
        library = _synthetic_elf(self.work / "libgame.so", **fields)  # type: ignore[arg-type]
        return android_title_library_problems(library, self.sdl3, self.stubs)

    def test_a_library_that_loads_is_accepted(self) -> None:
        self.assertEqual(self._problems(), [])

    def test_another_machine_or_a_program_is_refused(self) -> None:
        self.assertIn("ELF machine 62", self._problems(machine=62)[0])  # x86_64
        self.assertIn("type 2", self._problems(elf_type=2)[0])  # ET_EXEC

    def test_a_library_the_loader_cannot_map_is_refused(self) -> None:
        # Section headers alone are no evidence of loadability: the loader reads the program
        # headers, so a library needs a PT_LOAD and its PT_DYNAMIC.
        self.assertEqual(self._problems(load_segment=False),
                         ["libgame.so: has no PT_LOAD segment, so the loader maps nothing"])
        problems = self._problems(dynamic_segments=0)
        self.assertEqual(len(problems), 1)
        self.assertIn("needs one PT_DYNAMIC segment at its .dynamic section", problems[0])

    def test_a_second_pt_dynamic_segment_is_refused(self) -> None:
        problems = self._problems(dynamic_segments=2)
        self.assertEqual(len(problems), 1)
        self.assertIn("needs one PT_DYNAMIC segment at its .dynamic section", problems[0])

    def test_a_pt_dynamic_segment_away_from_the_dynamic_section_is_refused(self) -> None:
        # The loader reads the dynamic records where PT_DYNAMIC points, not where .dynamic is.
        problems = self._problems(dynamic_segment_at_strtab=True)
        self.assertEqual(len(problems), 1)
        self.assertIn("needs one PT_DYNAMIC segment at its .dynamic section", problems[0])

    def test_a_library_without_the_title_entry_is_refused(self) -> None:
        self.assertEqual(self._problems(exports=("JNI_OnLoad",)),
                         [f"libgame.so: does not export {ANDROID_TITLE_ENTRY}"])

    def test_only_the_launchers_entry_points_may_be_exported(self) -> None:
        # #3968: the JNI entry points stay visible; a runtime or generated symbol is hidden.
        self.assertEqual(self._problems(exports=(ANDROID_TITLE_ENTRY, "JNI_OnLoad",
                                                 "Java_io_github_jstar269_nakagawa_X_y")), [])
        problems = self._problems(exports=(ANDROID_TITLE_ENTRY, "main", "f_08804000", "g_mem"))
        self.assertEqual(len(problems), 1)
        self.assertIn("libgame.so: exports f_08804000, g_mem, main; only", problems[0])

    def test_a_library_that_binds_its_own_symbol_dynamically_is_refused(self) -> None:
        # Without -Bsymbolic a default-visibility definition is preemptible: its callers in the
        # library go through a PLT slot (a JUMP_SLOT relocation naming the defined symbol).
        problems = self._problems(self_bound=(ANDROID_TITLE_ENTRY,))
        self.assertEqual(problems, [f"libgame.so: reaches its own {ANDROID_TITLE_ENTRY} through a "
                                    "dynamic relocation (PLT or GOT); link with -Wl,-Bsymbolic"])

    def test_a_library_outside_the_set_is_refused(self) -> None:
        problems = self._problems(needed=("libSDL3.so", "libc.so", "libm.so", "libc++_shared.so"))
        self.assertEqual(len(problems), 1)
        self.assertIn("needs libc++_shared.so", problems[0])

    def test_a_symbol_no_needed_library_provides_is_refused(self) -> None:
        # memfd_create is in API 30's libc and not in API 29's: a strong reference fails to load.
        problems = self._problems(undefined=("SDL_Init", "malloc", "memfd_create"))
        self.assertEqual(problems, ["libgame.so: no library it needs provides memfd_create"])
        # A symbol is provided only by a library the title needs, not by any stub in the folder.
        problems = self._problems(needed=("libSDL3.so", "libc.so"))
        self.assertEqual(problems, ["libgame.so: no library it needs provides sinf"])

    def test_the_builtins_weak_memfd_create_may_stay_unresolved(self) -> None:
        # The maintainer's rule (#3444): the one weak undefined symbol the NDK's
        # libclang_rt.builtins leaves, memfd_create, may stay unresolved at API 29.
        self.assertEqual(self._problems(weak_undefined=("memfd_create",)), [])

    def test_any_other_unresolved_weak_symbol_is_refused(self) -> None:
        # A weak reference the loader leaves null is safe only where the code tests the address;
        # a project-owned weak declaration that is called would crash on an API 29 device.
        self.assertEqual(self._problems(weak_undefined=("memfd_create", "pthread_getname_np_x")),
                         ["libgame.so: weak pthread_getname_np_x would bind to null at API 29; "
                          "only ['memfd_create'] may stay unresolved"])

    def test_an_unreadable_provider_is_named(self) -> None:
        (self.stubs / "libm.so").unlink()
        problems = self._problems()
        self.assertEqual(len(problems), 1)
        self.assertIn("cannot read libm.so", problems[0])

    def test_the_manifest_must_list_the_library_and_its_image(self) -> None:
        package = self.work / "TEST00099"
        package.mkdir()
        (package / "libgame.so").write_bytes(b"library")
        (package / "libgame_image.bin").write_bytes(b"image")
        (package / "package.json").write_text(json.dumps({"executable": {"path": "libgame.so"}}),
                                              encoding="utf-8")

        def write_manifest(*names: str, digest: str | None = None) -> list[str]:
            artifacts = [{"path": name, "sha256": digest or hashlib.sha256((package / name).read_bytes()).hexdigest()}
                         for name in names]
            (package / "completion-manifest.json").write_text(json.dumps({"artifacts": artifacts}),
                                                              encoding="utf-8")
            return android_package_manifest_problems(package)

        self.assertEqual(write_manifest("libgame.so", "libgame_image.bin"), [])
        self.assertEqual(write_manifest("libgame.so"),
                         ["TEST00099: completion-manifest.json does not list libgame_image.bin"])
        self.assertEqual(write_manifest("libgame_image.bin"),
                         ["TEST00099: completion-manifest.json does not list libgame.so"])
        self.assertIn("does not match its listed SHA-256",
                      write_manifest("libgame.so", "libgame_image.bin", digest="0" * 64)[0])


class AndroidShowcaseBuildTests(unittest.TestCase):
    """#3444 stage 1: the showcase packages `showcase.py build --target android` built with the NDK
    Clang, checked as a device would load them. Hosted android_build builds them and sets the
    variables below; locally, build them as docs/ANDROID_DEVELOPMENT.md says and set the same."""

    demo_root: Path
    sdl3_dir: Path
    stub_dir: Path

    @classmethod
    def setUpClass(cls) -> None:
        values = {name: os.environ.get(name, "") for name in
                  (ANDROID_SHOWCASE_DEMO_ROOT, ANDROID_SDL3_LIBDIR, ANDROID_NDK_STUB_DIR)}
        missing = [f"{name} is not set" if not value else f"{name} ({value}) is not a folder"
                   for name, value in values.items() if not value or not Path(value).is_dir()]
        if missing:
            reason = "NOT_RUN: no Android showcase build to check: " + "; ".join(missing)
            if os.environ.get(ANDROID_SHOWCASE_REQUIRED) == "1":
                raise AssertionError(f"{ANDROID_SHOWCASE_REQUIRED}=1: {reason}")
            raise unittest.SkipTest(reason)
        cls.demo_root = Path(values[ANDROID_SHOWCASE_DEMO_ROOT])
        cls.sdl3_dir = Path(values[ANDROID_SDL3_LIBDIR])
        cls.stub_dir = Path(values[ANDROID_NDK_STUB_DIR])

    def _packages(self) -> list[Path]:
        sys.path.insert(0, str(ROOT / "tests" / "fixtures" / "showcase"))
        try:
            import showcase  # noqa: PLC0415
        finally:
            sys.path.remove(str(ROOT / "tests" / "fixtures" / "showcase"))
        packages = [self.demo_root / "packages" / str(demo["disc_id"]) for demo in showcase.DEMOS]
        for package in packages:
            self.assertTrue((package / "package.json").is_file(), f"{package} holds no package")
        return packages

    def test_each_library_loads_as_an_arm64_title(self) -> None:
        for package in self._packages():
            library = package / json.loads((package / "package.json").read_text(encoding="utf-8"))["executable"]["path"]
            with self.subTest(package=package.name):
                self.assertRegex(library.name, r"^lib[^/]+\.so$")
                self.assertEqual(android_title_library_problems(library, self.sdl3_dir, self.stub_dir), [])

    def test_each_manifest_lists_the_library_and_its_image(self) -> None:
        for package in self._packages():
            with self.subTest(package=package.name):
                self.assertEqual(android_package_manifest_problems(package), [])


# Devices with 16 KB memory pages map a library's LOAD segments only at multiples of 16 KB, so a
# library linked for 4 KB pages may fail to load there, which can keep the app from starting.
# Android's 16 KB compatibility mode lets some such apps run, so the failure is not certain; the
# check still holds every library to 16 KB (#4544).
ANDROID_PAGE_ALIGN = 0x4000
ANDROID_APK_LIBRARY_PREFIX = "lib/arm64-v8a/"
# The APK whose arm64 libraries and zip layout AndroidApkPageAlignmentTests check (the release APK,
# android/app/build/outputs/apk/release/app-release-unsigned.apk), and a staged arm64 jniLibs
# folder AndroidJniLibsPageAlignmentTests checks (the toolchain's <nk.toolchain>/jniLibs/arm64-v8a).
# Without ..._REQUIRED=1 a missing input or tool is a NOT_RUN skip; with it, a failure.
ANDROID_ALIGNMENT_APK = "NK_ANDROID_APK"
ANDROID_ALIGNMENT_JNILIBS = "NK_ANDROID_JNILIBS"
ANDROID_ALIGNMENT_REQUIRED = "NK_ANDROID_ALIGNMENT_REQUIRED"
_PT_PHDR_SIZE = 56
# The extra-field ID zipalign pads a local header with, used by _stored_library_apk.
_ZIP_ALIGNMENT_EXTRA = 0xD935


def _alignment_not_run(case: unittest.TestCase, reason: str) -> NoReturn:
    """Report a 16 KB alignment check that cannot run: a skip that says NOT_RUN and why, or with
    NK_ANDROID_ALIGNMENT_REQUIRED=1 a failure, so a required check never passes by checking nothing."""
    if os.environ.get(ANDROID_ALIGNMENT_REQUIRED) == "1":
        case.fail(f"{ANDROID_ALIGNMENT_REQUIRED}=1: {reason}")
    case.skipTest(f"NOT_RUN: {reason}")


def _elf_head(handle: IO[bytes]) -> bytes:
    """The ELF header and program headers of the file open in `handle`, read from its start, so a
    100 MB toolchain library is not read whole. A file that is not ELF64 yields its first 64 bytes."""
    head = handle.read(64)
    if len(head) < 64 or head[:4] != b"\x7fELF" or head[4] != 2:
        return head
    phoff = struct.unpack_from("<Q", head, 0x20)[0]
    phentsize, phnum = struct.unpack_from("<HH", head, 0x36)
    end = phoff + phentsize * phnum
    return head + handle.read(end - 64) if 64 < end <= 1 << 20 else head


def android_page_alignment_problems(name: str, head: bytes) -> list[str]:
    """What can keep one arm64 library from loading on a device with 16 KB pages, one line each.

    `head` holds the file from its start through its program headers (_elf_head). It must be a
    little-endian ELF64 AArch64 object with a LOAD segment, and each LOAD segment's alignment (the
    Align column of `llvm-readelf -lW`) must be a multiple of ANDROID_PAGE_ALIGN.
    """
    return _android_page_alignment(name, head)[0]


def _android_page_alignment(name: str, head: bytes) -> tuple[list[str], int]:
    """android_page_alignment_problems, and how many LOAD segments it checked."""
    if len(head) < 64 or head[:4] != b"\x7fELF":
        return [f"{name}: not an ELF file"], 0
    if head[4] != 2 or head[5] != 1:
        return [f"{name}: not a little-endian ELF64 object"], 0
    machine = struct.unpack_from("<H", head, 18)[0]
    if machine != _EM_AARCH64:
        return [f"{name}: ELF machine {machine}, not AArch64 ({_EM_AARCH64})"], 0
    phoff = struct.unpack_from("<Q", head, 0x20)[0]
    phentsize, phnum = struct.unpack_from("<HH", head, 0x36)
    if phnum and (phentsize < _PT_PHDR_SIZE or phoff + phentsize * phnum > len(head)):
        return [f"{name}: its {phnum} program headers at {phoff:#x} are not readable"], 0
    problems = []
    loads = 0
    for index in range(phnum):
        kind, _flags, offset, _vaddr, _paddr, _filesz, _memsz, align = struct.unpack_from(
            "<IIQQQQQQ", head, phoff + index * phentsize)
        if kind != _PT_LOAD:
            continue
        loads += 1
        if align < ANDROID_PAGE_ALIGN or align % ANDROID_PAGE_ALIGN:
            problems.append(f"{name}: LOAD segment at offset {offset:#x} is aligned to {align:#x}, not a "
                            f"multiple of {ANDROID_PAGE_ALIGN:#x}, so a device with 16 KB pages may not load "
                            "it (link with -Wl,-z,max-page-size=16384)")
    if not loads:
        problems.append(f"{name}: has no LOAD segment")
    return problems, loads


def android_apk_alignment_problems(apk: Path) -> list[str]:
    """android_page_alignment_problems for every lib/arm64-v8a/*.so the APK holds; an APK that
    holds none is refused, so a wrong file or ABI never passes by checking nothing."""
    return android_apk_alignment_report(apk)[0]


def android_apk_alignment_report(apk: Path) -> tuple[list[str], int, int]:
    """android_apk_alignment_problems, the number of libraries it read and of LOAD segments it checked."""
    problems: list[str] = []
    segments = 0
    with zipfile.ZipFile(apk) as archive:
        members = [info for info in archive.infolist()
                   if info.filename.startswith(ANDROID_APK_LIBRARY_PREFIX) and info.filename.endswith(".so")]
        for info in members:
            with archive.open(info) as handle:
                found, loads = _android_page_alignment(info.filename, _elf_head(handle))
            problems += found
            segments += loads
    if not members:
        problems.append(f"{apk.name}: holds no {ANDROID_APK_LIBRARY_PREFIX}*.so")
    return problems, len(members), segments


def android_jnilibs_alignment_problems(folder: Path) -> list[str]:
    """android_page_alignment_problems for every *.so in a staged arm64 jniLibs folder; an empty
    folder is refused."""
    return android_jnilibs_alignment_report(folder)[0]


def android_jnilibs_alignment_report(folder: Path) -> tuple[list[str], int, int]:
    """android_jnilibs_alignment_problems, the number of libraries it read and of LOAD segments it
    checked."""
    libraries = sorted(folder.glob("*.so"))
    problems: list[str] = []
    segments = 0
    for library in libraries:
        with library.open("rb") as handle:
            found, loads = _android_page_alignment(library.name, _elf_head(handle))
        problems += found
        segments += loads
    if not libraries:
        problems.append(f"{folder}: holds no *.so")
    return problems, len(libraries), segments


def android_zipalign_command(apk: Path) -> list[str] | None:
    """`zipalign -c -P 16 -v 4 <apk>` from the build-tools the app builds with (buildToolsVersion
    in android/app/build.gradle.kts) under ANDROID_HOME or ANDROID_SDK_ROOT, else from PATH.
    -P 16 checks that each uncompressed .so starts on a 16 KB boundary, so the APK guards a later
    switch from useLegacyPackaging (compressed libraries) to libraries mapped from the APK."""
    gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
    version = re.search(r'buildToolsVersion = "([^"]+)"', gradle)
    tool = None
    for sdk in filter(None, (os.environ.get("ANDROID_HOME"), os.environ.get("ANDROID_SDK_ROOT"))):
        for name in ("zipalign", "zipalign.exe"):
            candidate = Path(sdk) / "build-tools" / (version.group(1) if version else "") / name
            if version and candidate.is_file():
                tool = str(candidate)
                break
        if tool:
            break
    tool = tool or shutil.which("zipalign")
    return [tool, "-c", "-P", "16", "-v", "4", str(apk)] if tool else None


def _elf_with_loads(*aligns: int, machine: int = _EM_AARCH64) -> bytes:
    """An ELF64 header and one LOAD program header per alignment in `aligns`."""
    header = bytearray(_elf_header(machine))
    struct.pack_into("<Q", header, 0x20, 64)
    struct.pack_into("<HH", header, 0x36, _PT_PHDR_SIZE, len(aligns))
    program = b"".join(struct.pack("<IIQQQQQQ", _PT_LOAD, 5, index * 0x10000, index * 0x10000,
                                   index * 0x10000, 0x100, 0x100, align)
                       for index, align in enumerate(aligns))
    return bytes(header) + program


def _android_llvm_tool(name: str) -> str | None:
    """An LLVM tool from NK_ANDROID_LLVM_BIN, the NDK the app builds with (ndkVersion) under
    ANDROID_HOME or ANDROID_SDK_ROOT, else PATH."""
    folders = [os.environ.get("NK_ANDROID_LLVM_BIN", "")]
    gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
    ndk = re.search(r'ndkVersion = "([^"]+)"', gradle)
    for sdk in filter(None, (os.environ.get("ANDROID_HOME"), os.environ.get("ANDROID_SDK_ROOT"))):
        prebuilt = Path(sdk) / "ndk" / (ndk.group(1) if ndk else "") / "toolchains" / "llvm" / "prebuilt"
        folders += [str(host / "bin") for host in sorted(prebuilt.glob("*"))] if ndk else []
    for folder in filter(None, folders):
        for candidate in (name, name + ".exe"):
            if (Path(folder) / candidate).is_file():
                return str(Path(folder) / candidate)
    return shutil.which(name)


class AndroidPageAlignmentCheckTests(unittest.TestCase):
    """The 16 KB page check AndroidApkPageAlignmentTests and AndroidJniLibsPageAlignmentTests apply,
    on synthetic and linked libraries: each case it must refuse is refused, what it must accept is
    accepted, and a missing input or tool is NOT_RUN, or a failure when required (#4544)."""

    def test_load_segments_aligned_to_16_kb_or_more_pass(self) -> None:
        self.assertEqual(android_page_alignment_problems("libok.so", _elf_with_loads(0x4000, 0x4000)), [])
        self.assertEqual(android_page_alignment_problems("libok.so", _elf_with_loads(0x10000)), [])

    def test_a_load_segment_aligned_below_16_kb_is_refused_by_name(self) -> None:
        problems = android_page_alignment_problems("libfour.so", _elf_with_loads(0x4000, 0x1000))
        self.assertEqual(len(problems), 1)
        self.assertIn("libfour.so: LOAD segment at offset 0x10000 is aligned to 0x1000", problems[0])
        self.assertEqual(len(android_page_alignment_problems("libx.so", _elf_with_loads(0x2000, 0x1000))), 2)

    def test_an_alignment_that_is_not_a_multiple_of_16_kb_is_refused(self) -> None:
        self.assertEqual(len(android_page_alignment_problems("libodd.so", _elf_with_loads(0x6000))), 1)

    def test_other_program_headers_are_not_load_segments(self) -> None:
        head = bytearray(_elf_with_loads(0x4000, 0x1000))
        struct.pack_into("<I", head, 64 + _PT_PHDR_SIZE, _PT_DYNAMIC)
        self.assertEqual(android_page_alignment_problems("libdyn.so", bytes(head)), [])

    def test_what_is_not_an_arm64_library_is_refused(self) -> None:
        self.assertEqual(android_page_alignment_problems("libx.so", b"not an elf"), ["libx.so: not an ELF file"])
        self.assertIn("not a little-endian ELF64", android_page_alignment_problems(
            "libx.so", _elf_header(_EM_AARCH64, elf_class=1))[0])
        self.assertIn("not AArch64", android_page_alignment_problems(
            "libx.so", _elf_with_loads(0x4000, machine=62))[0])
        self.assertEqual(android_page_alignment_problems("libx.so", _elf_with_loads()),
                         ["libx.so: has no LOAD segment"])
        self.assertIn("not readable", android_page_alignment_problems(
            "libx.so", _elf_with_loads(0x4000)[:100])[0])

    def test_the_apk_check_reads_every_arm64_library_and_only_those(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            apk = _fake_apk(Path(scratch) / "app.apk", {
                "lib/arm64-v8a/libmain.so": _elf_with_loads(0x4000),
                "lib/arm64-v8a/libnk_clang.so": _elf_with_loads(0x1000),
                "lib/x86_64/libmain.so": b"another ABI",
                "assets/toolchain/sysroot.tar": b"not a library"})
            problems = android_apk_alignment_problems(apk)
            self.assertEqual(len(problems), 1)
            self.assertTrue(problems[0].startswith("lib/arm64-v8a/libnk_clang.so: LOAD segment"), problems)
            empty = _fake_apk(Path(scratch) / "empty.apk", {"lib/x86_64/libmain.so": _elf_with_loads(0x4000)})
            self.assertEqual(android_apk_alignment_problems(empty),
                             ["empty.apk: holds no lib/arm64-v8a/*.so"])

    def test_the_jnilibs_check_reads_every_library_in_the_folder(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            folder = Path(scratch)
            self.assertEqual(android_jnilibs_alignment_problems(folder), [f"{folder}: holds no *.so"])
            (folder / "libnk_lld.so").write_bytes(_elf_with_loads(0x4000) + bytes(0x200))
            self.assertEqual(android_jnilibs_alignment_problems(folder), [])
            (folder / "libpython3.15.so").write_bytes(_elf_with_loads(0x1000))
            problems = android_jnilibs_alignment_problems(folder)
            self.assertEqual(len(problems), 1)
            self.assertTrue(problems[0].startswith("libpython3.15.so: LOAD segment"), problems)

    def test_a_library_linked_for_4_kb_pages_is_refused_and_one_for_16_kb_passes(self) -> None:
        """Real lld links: the check agrees with the Align column of `llvm-readelf -lW`. clang links
        with the ld.lld found beside it (--ld-path), so a partial LLVM without lld is NOT_RUN by name."""
        tools = {name: _android_llvm_tool(name) for name in ("clang", "ld.lld", "llvm-readelf")}
        missing = [name for name, path in tools.items() if path is None]
        if missing:
            _alignment_not_run(self, f"no {' or '.join(missing)} (set NK_ANDROID_LLVM_BIN or ANDROID_HOME)")
        clang, lld, readelf = (str(tools[name]) for name in ("clang", "ld.lld", "llvm-readelf"))
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            root = Path(scratch)
            (root / "x.c").write_text("int nk_align_probe(int v) { return v + 1; }\n", encoding="ascii")
            for page, refused in ((4096, True), (16384, False)):
                library = root / f"libpage{page}.so"
                link = subprocess.run(
                    [clang, "--target=aarch64-linux-android29", "-shared", "-nostdlib", "-fuse-ld=lld",
                     f"--ld-path={lld}", f"-Wl,-z,max-page-size={page}", "-o", str(library),
                     str(root / "x.c")],
                    capture_output=True, text=True, check=False, timeout=120)
                if link.returncode != 0 and "unable to find" in link.stderr + link.stdout:
                    _alignment_not_run(self, "this clang cannot link for Android: " + link.stderr.strip()[:200])
                self.assertEqual(link.returncode, 0, link.stderr)
                listing = subprocess.run([readelf, "-lW", str(library)], capture_output=True, text=True,
                                         check=True, timeout=120).stdout
                aligns = [int(line.split()[-1], 16) for line in listing.splitlines()
                          if line.split()[:1] == ["LOAD"]]
                with self.subTest(page=page):
                    self.assertTrue(aligns)
                    self.assertEqual(all(align < ANDROID_PAGE_ALIGN for align in aligns), refused, listing)
                    with library.open("rb") as handle:
                        problems = android_page_alignment_problems(library.name, _elf_head(handle))
                    self.assertEqual(len(problems), len(aligns) if refused else 0, problems)

    def test_zipalign_holds_a_stored_library_to_a_16_kb_boundary(self) -> None:
        """The zip half of the check, at the threshold: a stored .so that starts on a 4 KB or 8 KB
        boundary passes the 4 KB rule (`-P 4`) but is refused by `zipalign -c -P 16`, and one on a
        16 KB boundary passes. The manifest is compressed, so only the library's offset decides."""
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            command = android_zipalign_command(Path(scratch) / "probe.apk")
            if command is None:
                _alignment_not_run(self, "no zipalign (set ANDROID_HOME to an SDK with the build-tools)")
            for offset, accepted in ((4096, False), (8192, False), (16384, True)):
                apk = _stored_library_apk(Path(scratch) / f"at{offset}.apk", offset)
                with self.subTest(offset=offset):
                    four_kb = subprocess.run([command[0], "-c", "-P", "4", "-v", "4", str(apk)],
                                             capture_output=True, text=True, timeout=120)
                    self.assertEqual(four_kb.returncode, 0, four_kb.stdout + four_kb.stderr)
                    result = subprocess.run(android_zipalign_command(apk) or [], capture_output=True,
                                            text=True, timeout=120)
                    self.assertEqual(result.returncode == 0, accepted, result.stdout + result.stderr)
                    verdict = "(OK)" if accepted else f"(BAD - {offset})"
                    self.assertIn(f"{offset} lib/arm64-v8a/libmain.so {verdict}", result.stdout)

    def test_a_missing_linker_is_not_run_by_name_and_fails_when_required(self) -> None:
        """A partial LLVM (clang and llvm-readelf, no ld.lld) does not fail the ordinary suite: the
        link test is a NOT_RUN skip naming ld.lld, and a failure under NK_ANDROID_ALIGNMENT_REQUIRED=1."""
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            partial, empty = Path(scratch) / "llvm", Path(scratch) / "empty"
            partial.mkdir()
            empty.mkdir()
            for name in ("clang.exe", "llvm-readelf.exe"):
                (partial / name).write_bytes(b"")
            case = (AndroidPageAlignmentCheckTests,
                    "test_a_library_linked_for_4_kb_pages_is_refused_and_one_for_16_kb_passes")
            env = {"NK_ANDROID_LLVM_BIN": str(partial), "PATH": str(empty), "ANDROID_HOME": "",
                   "ANDROID_SDK_ROOT": "", ANDROID_ALIGNMENT_REQUIRED: ""}
            result, _ = _run_alignment_case(*case, env)
            self.assertEqual((result.failures, result.errors), ([], []))
            self.assertEqual(len(result.skipped), 1)
            self.assertRegex(result.skipped[0][1], r"^NOT_RUN: no ld\.lld ")
            result, _ = _run_alignment_case(*case, {**env, ANDROID_ALIGNMENT_REQUIRED: "1"})
            self.assertEqual(len(result.failures), 1, result.errors)
            self.assertIn(f"{ANDROID_ALIGNMENT_REQUIRED}=1: no ld.lld", result.failures[0][1])

    def test_the_apk_check_names_what_it_checked_and_never_passes_on_nothing_when_required(self) -> None:
        apk_tests = [(AndroidApkPageAlignmentTests, name) for name in (
            "test_every_arm64_library_in_the_apk_is_aligned_for_16_kb_pages",
            "test_the_apk_passes_zipalign_with_16_kb_pages")]
        with tempfile.TemporaryDirectory(prefix="nk-android-align-") as scratch:
            apk = _fake_apk(Path(scratch) / "app.apk", {
                "lib/arm64-v8a/libmain.so": _elf_with_loads(0x4000),
                "lib/arm64-v8a/libSDL3.so": _elf_with_loads(0x4000, 0x10000)})
            result, output = _run_alignment_case(*apk_tests[0], {ANDROID_ALIGNMENT_APK: str(apk)})
            self.assertTrue(result.wasSuccessful() and not result.skipped, result.failures)
            self.assertIn(f"{ANDROID_ALIGNMENT_APK}: checked 3 LOAD segments in 2 arm64 libraries of {apk}",
                          output)
            nothing = _fake_apk(Path(scratch) / "nothing.apk", {"lib/x86_64/libmain.so": _elf_with_loads(0x4000)})
            result, output = _run_alignment_case(*apk_tests[0], {ANDROID_ALIGNMENT_APK: str(nothing)})
            self.assertEqual(len(result.failures), 1)
            self.assertIn("checked 0 LOAD segments in 0 arm64 libraries", output)
            missing = str(Path(scratch) / "missing-release.apk")
            for required, outcome in (("", "skipped"), ("1", "failures")):
                for case in apk_tests:
                    with self.subTest(required=required, test=case[1]):
                        result, _ = _run_alignment_case(*case, {ANDROID_ALIGNMENT_APK: missing,
                                                                ANDROID_ALIGNMENT_REQUIRED: required})
                        self.assertEqual(len(getattr(result, outcome)), 1)
                        self.assertIn(f"{ANDROID_ALIGNMENT_APK} names no file ({missing})",
                                      getattr(result, outcome)[0][1])
            empty = Path(scratch) / "empty"
            empty.mkdir()
            result, _ = _run_alignment_case(*apk_tests[1], {
                ANDROID_ALIGNMENT_APK: str(apk), "PATH": str(empty), "ANDROID_HOME": "", "ANDROID_SDK_ROOT": "",
                ANDROID_ALIGNMENT_REQUIRED: "1"})
            self.assertEqual(len(result.failures), 1, result.errors)
            self.assertIn(f"{ANDROID_ALIGNMENT_REQUIRED}=1: no zipalign", result.failures[0][1])

    def test_release_check_rejects_the_picker_fixture(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            for name, data in (("classes2.dex", b"PickerTest"), ("classes.dex", b"ExportProvider"),
                               ("AndroidManifest.xml", "nakagawa.test.exports".encode("utf-16le")),
                               ("lib/arm64-v8a/libmain.so", b"ANDROID_FOCUS"), ("assets/game.nkandroid", b"export")):
                with self.subTest(name):
                    apk = _fake_apk(Path(tmp) / "app.apk", {name: data})
                    result, _ = _run_alignment_case(AndroidApkPageAlignmentTests,
                                                    "test_no_picker_fixture_in_the_apk",
                                                    {ANDROID_ALIGNMENT_APK: str(apk)})
                    self.assertEqual(len(result.failures), 1)

    def test_the_release_guide_requires_the_apk_check(self) -> None:
        """The guide's release command runs the APK class in required mode, so a missing APK or tool,
        or an APK with no arm64 library, fails it instead of passing with skips."""
        guide = (ROOT / "docs" / "ANDROID_DEVELOPMENT.md").read_text(encoding="utf-8")
        command = re.search(r"```bash\n(NK_ANDROID_APK=[^`]*?AndroidApkPageAlignmentTests)\n```", guide)
        self.assertIsNotNone(command, "no release alignment command in docs/ANDROID_DEVELOPMENT.md")
        self.assertIn(f"{ANDROID_ALIGNMENT_REQUIRED}=1", command.group(1) if command else "")


def _stored_library_apk(path: Path, offset: int) -> Path:
    """An APK holding a stored lib/arm64-v8a/libmain.so whose data starts at byte `offset`, padded by
    a zipalign extra field in its local header, then a compressed manifest. The offset is read back
    from the written local header, so the fixture is what its name says."""
    name = "lib/arm64-v8a/libmain.so"
    info = zipfile.ZipInfo(name)
    info.compress_type = zipfile.ZIP_STORED
    pad = offset - 30 - len(name)
    info.extra = struct.pack("<HHH", _ZIP_ALIGNMENT_EXTRA, pad - 4, 4) + bytes(pad - 6)
    with zipfile.ZipFile(path, "w") as archive:
        archive.writestr(info, _elf_with_loads(0x4000))
        archive.writestr("AndroidManifest.xml", b"x" * 1000, compress_type=zipfile.ZIP_DEFLATED)
    with zipfile.ZipFile(path) as archive:
        header = archive.getinfo(name).header_offset
    name_size, extra_size = struct.unpack_from("<HH", path.read_bytes(), header + 26)
    if header + 30 + name_size + extra_size != offset:
        raise AssertionError(f"{path.name}: library data at {header + 30 + name_size + extra_size}, not {offset}")
    return path


def _run_alignment_case(case_class: type[unittest.TestCase], name: str,
                        env: Mapping[str, str]) -> tuple[unittest.TestResult, str]:
    """Run one 16 KB alignment test under `env` (an empty value unsets the variable) and return its
    result and what it wrote to stderr."""
    result = unittest.TestResult()
    output = io.StringIO()
    with mock.patch.dict(os.environ, {}), contextlib.redirect_stderr(output):
        for variable, value in env.items():
            if value:
                os.environ[variable] = value
            else:
                os.environ.pop(variable, None)
        case_class(name).run(result)
    return result, output.getvalue()


def _alignment_input(case: unittest.TestCase, variable: str, want_dir: bool) -> Path:
    """The APK or folder `variable` names; NOT_RUN (a failure when required) when it names none."""
    value = os.environ.get(variable, "")
    path = Path(value)
    if value and (path.is_dir() if want_dir else path.is_file()):
        return path
    _alignment_not_run(case, f"{variable} names no {'folder' if want_dir else 'file'}"
                       + (f" ({value})" if value else ""))


def _check_alignment_report(case: unittest.TestCase, variable: str, where: Path,
                            report: tuple[list[str], int, int]) -> None:
    """Say how many libraries and LOAD segments were checked, then require no problem."""
    problems, libraries, segments = report
    print(f"{variable}: checked {segments} LOAD segments in {libraries} arm64 libraries of {where}",
          file=sys.stderr)
    case.assertEqual(problems, [])


class AndroidApkPageAlignmentTests(unittest.TestCase):
    """Every arm64 library a built APK ships is aligned for 16 KB pages, and the APK passes
    `zipalign -c -P 16 -v 4` (#4544). Run this where the release or nightly APK is built (docs/ANDROID_DEVELOPMENT.md, "The release APK"). Without NK_ANDROID_APK
    or zipalign it reports NOT_RUN as a skip, and NK_ANDROID_ALIGNMENT_REQUIRED=1 makes each a
    failure. An APK that is supplied but holds no arm64 library fails either way."""

    def test_every_arm64_library_in_the_apk_is_aligned_for_16_kb_pages(self) -> None:
        apk = _alignment_input(self, ANDROID_ALIGNMENT_APK, False)
        _check_alignment_report(self, ANDROID_ALIGNMENT_APK, apk, android_apk_alignment_report(apk))

    def test_no_picker_fixture_in_the_apk(self) -> None:
        apk = _alignment_input(self, ANDROID_ALIGNMENT_APK, False)
        with zipfile.ZipFile(apk) as archive:
            for entry in archive.infolist():
                name = entry.filename
                self.assertFalse(name.endswith(".nkandroid"), name)
                if name == "AndroidManifest.xml" or name.endswith(".dex"):
                    data = archive.read(entry)
                    for marker in ("PickerTest", "ExportProvider", ".test.exports"):
                        for encoding in ("ascii", "utf-16le"):
                            self.assertFalse(marker.encode(encoding) in data, f"{marker} in {name}")
                if name.endswith("/libmain.so"):
                    self.assertFalse(b"ANDROID_FOCUS" in archive.read(entry), name)

    def test_the_apk_passes_zipalign_with_16_kb_pages(self) -> None:
        apk = _alignment_input(self, ANDROID_ALIGNMENT_APK, False)
        command = android_zipalign_command(apk)
        if command is None:
            _alignment_not_run(self, "no zipalign (set ANDROID_HOME to an SDK with the build-tools)")
        result = subprocess.run(command, capture_output=True, text=True, timeout=600)
        print(f"zipalign {' '.join(command[1:-1])} {apk.name}: "
              + (result.stdout.strip().splitlines() or ["no output"])[-1], file=sys.stderr)
        self.assertEqual(result.returncode, 0, (result.stdout + result.stderr)[-4000:])


class AndroidJniLibsPageAlignmentTests(unittest.TestCase):
    """Every library of a staged arm64 jniLibs folder (NK_ANDROID_JNILIBS, such as the toolchain's
    under nk.toolchain) is aligned for 16 KB pages, checked before a build (#4544); NOT_RUN as for
    the APK."""

    def test_every_staged_jnilibs_library_is_aligned_for_16_kb_pages(self) -> None:
        folder = _alignment_input(self, ANDROID_ALIGNMENT_JNILIBS, True)
        _check_alignment_report(self, ANDROID_ALIGNMENT_JNILIBS, folder, android_jnilibs_alignment_report(folder))


class AndroidDeviceFacingResourceTests(unittest.TestCase):
    """What a device reads from the app besides its code (#4017): the launcher icon, the
    backup and transfer rules, Game Mode, the Vulkan requirement, and the store texts."""

    NS = "{http://schemas.android.com/apk/res/android}"
    RES = ANDROID / "app" / "src" / "main" / "res"
    STORE = ROOT / "fastlane" / "metadata" / "android" / "en-US"

    def _manifest(self) -> Any:
        import xml.etree.ElementTree as ET
        return ET.parse(ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").getroot()

    def _resource(self, reference: str | None, folder: str) -> Any:
        """The root element of the XML resource a manifest reference such as @xml/name names."""
        import xml.etree.ElementTree as ET
        self.assertIsNotNone(reference, f"the manifest names no {folder} resource")
        assert reference is not None
        match = re.fullmatch(r"@([a-z]+)/([a-z0-9_]+)", reference)
        self.assertIsNotNone(match, reference)
        assert match is not None
        self.assertEqual(match.group(1), folder.split("-")[0], reference)
        path = self.RES / folder / f"{match.group(2)}.xml"
        self.assertTrue(path.is_file(), f"{reference} names no file at {path}")
        return ET.parse(path).getroot()

    def test_the_launcher_icon_is_the_project_mark_on_every_mask(self) -> None:
        application = self._manifest().find("application")
        icon = self._resource(application.get(f"{self.NS}icon"), "mipmap-anydpi")
        self.assertEqual(icon.tag, "adaptive-icon")
        layers = {child.tag: child for child in icon}
        self.assertEqual(set(layers), {"background", "foreground", "monochrome"})
        # The monochrome layer is what Android 13's themed icons draw: the same mark.
        self.assertEqual(layers["monochrome"].get(f"{self.NS}drawable"),
                         layers["foreground"].get(f"{self.NS}drawable"))
        foreground = self._resource(layers["foreground"].get(f"{self.NS}drawable"), "drawable")
        self.assertEqual(foreground.tag, "vector")
        self.assertEqual((foreground.get(f"{self.NS}viewportWidth"),
                          foreground.get(f"{self.NS}viewportHeight")), ("108", "108"))
        paths = foreground.findall("path")
        self.assertTrue(paths)
        # Every point of the mark inside the 66 dp safe zone in the middle of the 108 dp layer,
        # the part every launcher mask keeps.
        for path in paths:
            numbers = [float(n) for n in re.findall(r"-?\d+(?:\.\d+)?", path.get(f"{self.NS}pathData"))]
            self.assertTrue(numbers)
            for value in numbers:
                self.assertGreaterEqual(value, 21.0)
                self.assertLessEqual(value, 87.0)

    def test_backup_and_device_transfer_copy_none_of_the_users_data(self) -> None:
        application = self._manifest().find("application")
        self.assertEqual(application.get(f"{self.NS}allowBackup"), "false")
        rules = self._resource(application.get(f"{self.NS}dataExtractionRules"), "xml")
        self.assertEqual(rules.tag, "data-extraction-rules")
        # Android 12+ distinguishes the storage domains in each transfer section.
        domains = (
            "root", "file", "database", "sharedpref", "external",
            "device_root", "device_file", "device_database", "device_sharedpref",
        )
        for section in ("cloud-backup", "device-transfer"):
            sections = rules.findall(section)
            self.assertEqual(len(sections), 1, section)
            entries = [(rule.tag, rule.get("domain"), rule.get("path")) for rule in sections[0]]
            self.assertCountEqual(entries, [("exclude", domain, ".") for domain in domains], section)
        # The store text promises exactly this.
        self.assertIn("The app never uploads your games, packages or saves. Android's own backup and device "
                      "transfer leave them out too", (self.STORE / "full_description.txt").read_text(encoding="utf-8"))

    def test_game_mode_allows_no_system_intervention(self) -> None:
        application = self._manifest().find("application")
        config = [meta for meta in application.findall("meta-data")
                  if meta.get(f"{self.NS}name") == "android.game_mode_config"]
        self.assertEqual(len(config), 1)
        game_mode = self._resource(config[0].get(f"{self.NS}resource"), "xml")
        self.assertEqual(game_mode.tag, "game-mode-config")
        self.assertEqual({key.removeprefix(self.NS): value for key, value in game_mode.attrib.items()},
                         {"supportsBatteryGameMode": "false", "supportsPerformanceGameMode": "false",
                          "allowGameDownscaling": "false", "allowGameFpsOverride": "false"})

    def test_games_need_vulkan_1_1_and_the_manifest_says_so(self) -> None:
        # What the game presenter asks for: a Vulkan 1.1 instance and SPIR-V 1.3 shaders, and
        # outside Windows gui_init has no other presenter to fall back to.
        sdl3vk = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn("ai.apiVersion = VK_API_VERSION_1_1;", sdl3vk)
        shader_embed = (ROOT / "tools" / "shader_embed.py").read_text(encoding="utf-8")
        self.assertIn('TARGET_ENV = "vulkan1.1"', shader_embed)
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        self.assertIn("no Win32/GDI presenter exists on", gui)
        features = {feature.get(f"{self.NS}name"): feature
                    for feature in self._manifest().findall("uses-feature")}
        vulkan = features["android.hardware.vulkan.version"]
        # VkPhysicalDeviceProperties::apiVersion's encoding: major << 22 | minor << 12 | patch.
        self.assertEqual(int(vulkan.get(f"{self.NS}version"), 16), (1 << 22) | (1 << 12))
        self.assertEqual(vulkan.get(f"{self.NS}required"), "true")
        self.assertNotIn("android.hardware.vulkan.level", features)
        self.assertIn("Vulkan 1.1", (self.STORE / "full_description.txt").read_text(encoding="utf-8"))

    def test_the_store_texts_fit_the_store_and_name_no_trademark(self) -> None:
        limits = {"title.txt": 50, "short_description.txt": 80, "full_description.txt": 4000}
        for name, limit in limits.items():
            with self.subTest(name=name):
                text = (self.STORE / name).read_text(encoding="utf-8")
                self.assertTrue(text.strip())
                self.assertLessEqual(len(text.strip()), limit)
        self.assertEqual((self.STORE / "title.txt").read_text(encoding="utf-8").strip(), "Nakagawa Recomp")
        changelogs = sorted((self.STORE / "changelogs").iterdir())
        self.assertTrue(changelogs)
        for changelog in changelogs:
            with self.subTest(changelog=changelog.name):
                self.assertRegex(changelog.name, r"^[1-9][0-9]*\.txt$")
                self.assertLessEqual(len(changelog.read_text(encoding="utf-8").strip()), 500)
        for text_file in [*(self.STORE / name for name in limits), *changelogs]:
            with self.subTest(text=text_file.name):
                self.assertNotRegex(text_file.read_text(encoding="utf-8").lower(), r"sony|playstation")

    def test_the_store_texts_claim_no_more_privacy_than_the_manifest_gives(self) -> None:
        """#5514: the texts said "no permissions" and "no network access" after the app had both. While the
        manifest declares a permission no text denies it, and with INTERNET the description and the first
        release's changelog say what uses it. The app carries the public PSP game key tables, so no text says
        it has no keys."""
        manifest = (ANDROID / "app/src/main/AndroidManifest.xml").read_text(encoding="utf-8")
        declared = set(re.findall(r'<uses-permission[^>]*android:name="android\.permission\.(\w+)"', manifest))
        self.assertIn("INTERNET", declared)
        self.assertTrue((ROOT / "src/core/nk_psp_builtin_keys.c").is_file())
        denial = re.compile(r"\bno (?:network|internet|permissions?|keys?)\b"
                            r"|\bwithout (?:any )?(?:network|internet|permissions?)\b"
                            r"|\b(?:doesn't|does not|never) (?:use|need|ask for)s? (?:the |any )?"
                            r"(?:network|internet|permissions?)\b"
                            r"|\bneeds? no (?:network|internet|permissions?)\b"
                            r"|\b(?:is|fully|completely|always) offline\b(?! by default)", re.IGNORECASE)
        for false in ("asks for no permissions", "has no network access", "needs no internet access",
                      "doesn't use the network", "The app is offline", "works fully offline",
                      "no firmware and no keys"):
            self.assertIsNotNone(denial.search(false), false)
        for true in ("asks for no location permission", "Offline by default", "is offline by default",
                     "uses the network only for Online play"):
            self.assertIsNone(denial.search(true), true)
        texts = [self.STORE / "short_description.txt", self.STORE / "full_description.txt",
                 *sorted((self.STORE / "changelogs").iterdir())]
        for path in texts:
            with self.subTest(text=path.name):
                text = path.read_text(encoding="utf-8")
                self.assertIsNone(denial.search(text))
                if path.name in ("full_description.txt", "100999.txt"):
                    self.assertRegex(text, r"Online play and Local play\b.*\boff until you turn them on")
                if path.name == "100999.txt":
                    self.assertIn("Offline by default", text)
                if path.name == "full_description.txt":
                    self.assertIn("Update checks, news and cover art also use the network. Each is off until you turn "
                                  "it on. The app downloads an update or the cheat database only when you ask.", text)

    def test_the_store_images_have_the_stores_sizes(self) -> None:
        for name, size in {"icon.png": (512, 512), "featureGraphic.png": (1024, 500)}.items():
            with self.subTest(name=name):
                data = (self.STORE / "images" / name).read_bytes()
                self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
                self.assertEqual(data[12:16], b"IHDR")
                self.assertEqual(struct.unpack(">II", data[16:24]), size)


# The single exported file (#4212): the PC writer's format, pinned by the same golden bytes as the
# C reader's test (tests/native/test_player_state.c).
GOLDEN_DISC_ID = "ULUS10390"
GOLDEN_COMPLETION = b'{"status":"complete"}\n'
GOLDEN_IDENTITY = b'{"disc":{"id":"ULUS10390"}}\n'
GOLDEN_HEX = (
    "4e4b414e44504b000100000002000000554c5553313033393000000000000000"
    "b9000000000000003b0100000000000096c420e29f551a06e2828ae644eb73c4"
    "3c51b306c946bac2dd97f1d5338849342b007061636b616765732f554c555331"
    "303339302f636f6d706c6574696f6e2d6d616e69666573742e6a736f6e160000"
    "0000000000d12df96e8d922d035ca400abb39171428d8596f829f9bad5d707ef"
    "1c145e372c3a007469746c652d696e7075742d6964656e7469746965732f554c"
    "555331303339302f7469746c652d696e7075742d6964656e746974792e6a736f"
    "6e1c00000000000000585d199da380bf812ed6fb89330f962c218cc98d971451"
    "a935ccd0ad925314307b22737461747573223a22636f6d706c657465227d0a7b"
    "2264697363223a7b226964223a22554c55533130333930227d7d0a"
)


def _independent_read_bundle(raw: bytes) -> tuple[str, dict[str, bytes]]:
    """Small independent v1 reader used only by tests to verify the writer's output."""
    if len(raw) < 80:
        raise ValueError("short header")
    magic = raw[0:8]
    if magic != b"NKANDPK\x00":
        raise ValueError(f"bad magic: {magic!r}")
    version, entry_count = struct.unpack_from("<II", raw, 8)
    if version != 1:
        raise ValueError(f"bad version: {version}")
    if not (1 <= entry_count <= 16384):
        raise ValueError(f"bad entry_count: {entry_count}")
    disc_raw = raw[16:32]
    if disc_raw[9:] != b"\x00" * 7:
        raise ValueError("non-zero disc padding")
    disc_id = disc_raw[:9].decode("ascii")
    table_bytes, total_bytes = struct.unpack_from("<QQ", raw, 32)
    table_sha = raw[48:80]
    if total_bytes != len(raw):
        raise ValueError(f"total_bytes {total_bytes} != file size {len(raw)}")
    if 80 + table_bytes > len(raw):
        raise ValueError("table out of bounds")
    table = raw[80:80 + table_bytes]
    if hashlib.sha256(table).digest() != table_sha:
        raise ValueError("table sha256 mismatch")

    pos = 0
    records: list[tuple[str, int, bytes]] = []
    prev_name: bytes | None = None
    for _ in range(entry_count):
        if pos + 2 > len(table):
            raise ValueError("truncated table record")
        (name_len,) = struct.unpack_from("<H", table, pos)
        pos += 2
        if not (1 <= name_len <= 200) or pos + name_len + 40 > len(table):
            raise ValueError("invalid table record length")
        name_bytes = table[pos:pos + name_len]
        pos += name_len
        if prev_name is not None and not (prev_name < name_bytes):
            raise ValueError("entry names not strictly ascending")
        prev_name = name_bytes
        (size,) = struct.unpack_from("<Q", table, pos)
        pos += 8
        digest = table[pos:pos + 32]
        pos += 32
        records.append((name_bytes.decode("ascii"), size, digest))
    if pos != len(table):
        raise ValueError("trailing table bytes")

    data_pos = 80 + table_bytes
    files: dict[str, bytes] = {}
    for name, size, digest in records:
        if data_pos + size > len(raw):
            raise ValueError("truncated data")
        chunk = raw[data_pos:data_pos + size]
        data_pos += size
        if hashlib.sha256(chunk).digest() != digest:
            raise ValueError(f"digest mismatch for {name}")
        files[name] = chunk
    if data_pos != len(raw):
        raise ValueError("trailing data bytes")
    return disc_id, files


def _write_tree(export_root: Path, disc_id: str, files: dict[str, bytes]) -> None:
    for rel, content in files.items():
        path = export_root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)




class AndroidBundleWriterTests(unittest.TestCase):
    def setUp(self) -> None:
        import nk_cli  # noqa: PLC0415

        self.nk_cli = nk_cli
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self) -> None:
        self._tmp.cleanup()

    def test_golden_two_file_bundle(self) -> None:
        export_root = self.root / "golden"
        _write_tree(export_root, GOLDEN_DISC_ID, {
            f"packages/{GOLDEN_DISC_ID}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{GOLDEN_DISC_ID}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        out = self.nk_cli.write_android_file(export_root, GOLDEN_DISC_ID)
        self.assertEqual(out, export_root / f"{GOLDEN_DISC_ID}.nkandroid")
        raw = out.read_bytes()
        self.assertEqual(raw.hex(), GOLDEN_HEX)
        disc, files = _independent_read_bundle(raw)
        self.assertEqual(disc, GOLDEN_DISC_ID)
        self.assertEqual(files, {
            f"packages/{GOLDEN_DISC_ID}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{GOLDEN_DISC_ID}/title-input-identity.json": GOLDEN_IDENTITY,
        })

    def test_each_version_travels_alone_and_leaves_the_standard_file_unchanged(self) -> None:
        disc = GOLDEN_DISC_ID
        stock = self.nk_cli.android_export_root(self.root, disc)
        for suffix in ("", "-enhanced-timing", "-enhanced-wide", "-enhanced-timing+wide"):
            root = self.nk_cli.android_export_root(self.root, disc + suffix)
            entries = {
                f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
                f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
            }
            if suffix:
                entries[f"packages/{disc}/libgame.so"] = suffix.encode("ascii")
            _write_tree(root, disc, entries)
            self.nk_cli._announce_android_export(root / "packages" / disc, mock.Mock(is_json_stdout=True))
            archive = root / f"{disc}{suffix}.nkandroid"
            self.assertEqual(_independent_read_bundle(archive.read_bytes()), (disc, entries))
            self.assertEqual((stock / f"{disc}.nkandroid").read_bytes().hex(), GOLDEN_HEX)
        self.assertEqual(len(self.nk_cli._android_package_folders(self.root, disc)), 4)

    def test_round_trip_multiple_files_including_empty_and_subdir(self) -> None:
        disc = "UCUS98744"
        export_root = self.root / "rt"
        expected = {
            f"packages/{disc}/completion-manifest.json": b'{"status":"complete"}\n',
            f"packages/{disc}/package.json": b'{"schema_version":3}\n',
            f"packages/{disc}/libgame_v1+2=3.so": b"\x7fELF" + bytes(range(64)),
            f"packages/{disc}/modules/empty.prx": b"",
            f"packages/{disc}/modules/sub/guest-mod_1.prx": b"PRXDATA" * 123,
            f"title-input-identities/{disc}/title-input-identity.json": b'{"disc":{"id":"UCUS98744"}}\n',
        }
        _write_tree(export_root, disc, expected)
        out = self.nk_cli.write_android_file(export_root, disc.lower())
        self.assertEqual(out, export_root / f"{disc}.nkandroid")
        parsed_disc, files = _independent_read_bundle(out.read_bytes())
        self.assertEqual(parsed_disc, disc)
        self.assertEqual(files, expected)

    def test_deterministic_ignoring_mtimes(self) -> None:
        disc = GOLDEN_DISC_ID
        tree_a = self.root / "det_a"
        tree_b = self.root / "det_b"
        content = {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"packages/{disc}/data.bin": b"0123456789abcdef" * 10,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        }
        _write_tree(tree_a, disc, content)
        _write_tree(tree_b, disc, content)
        os.utime(tree_a / f"packages/{disc}/data.bin", (1_600_000_000, 1_600_000_000))
        os.utime(tree_b / f"packages/{disc}/data.bin", (1_700_000_000, 1_700_000_000))
        bytes_a = self.nk_cli.write_android_file(tree_a, disc).read_bytes()
        bytes_b = self.nk_cli.write_android_file(tree_b, disc).read_bytes()
        self.assertEqual(bytes_a, bytes_b)

    def test_refuses_symlink(self) -> None:
        disc = GOLDEN_DISC_ID
        export_root = self.root / "sym"
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        target = self.root / "outside.bin"
        target.write_bytes(b"secret")
        link = export_root / f"packages/{disc}/linked.bin"
        try:
            os.symlink(target, link)
        except (OSError, NotImplementedError) as exc:
            self.skipTest(f"host cannot create symlinks: {exc}")
        with self.assertRaises(ValueError):
            self.nk_cli.write_android_file(export_root, disc)
        self.assertFalse((export_root / f"{disc}.nkandroid").exists())

    def test_refuses_a_windows_junction(self) -> None:
        # os.walk lists a junction as a folder and never enters it, so its files were left out of
        # the exported file without a word (#5085). The tag is played here, as only Windows has it.
        disc = GOLDEN_DISC_ID
        export_root = self.root / "junction"
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        junction = export_root / f"packages/{disc}/modules"
        junction.mkdir()
        lstat = Path.lstat

        def inspect(path: Path) -> os.stat_result | types.SimpleNamespace:
            if path == junction:
                return types.SimpleNamespace(st_mode=stat.S_IFDIR, st_reparse_tag=0xA0000003)
            return lstat(path)

        with mock.patch.object(Path, "lstat", inspect), \
                self.assertRaisesRegex(ValueError, "modules is a link"):
            self.nk_cli.write_android_file(export_root, disc)
        self.assertFalse((export_root / f"{disc}.nkandroid").exists())

    def test_refuses_bad_names_and_dotdot(self) -> None:
        disc = GOLDEN_DISC_ID
        bad_rel_paths = [
            ".hidden.json",
            "bad name.bin",
            "a" * 65 + ".bin",
            "a/b/c/d/e/f/g/h/i.bin",  # 9 components
        ]
        for idx, rel in enumerate(bad_rel_paths):
            with self.subTest(rel=rel):
                export_root = self.root / f"bad_{idx}"
                _write_tree(export_root, disc, {
                    f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
                    f"packages/{disc}/{rel}": b"x",
                    f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
                })
                with self.assertRaises(ValueError):
                    self.nk_cli.write_android_file(export_root, disc)
                self.assertFalse((export_root / f"{disc}.nkandroid").exists())
        # Direct check of the shared name validator for traversal and invalid roots.
        for bad_name in (
            f"packages/{disc}/../other.bin",
            f"packages/{disc}/sub/../x.bin",
            f"/packages/{disc}/completion-manifest.json",
            f"packages\\{disc}\\completion-manifest.json",
            f"other/{disc}/completion-manifest.json",
            "packages/ULUS00001/completion-manifest.json",
        ):
            with self.subTest(bad_name=bad_name):
                self.assertFalse(self.nk_cli._is_valid_android_file_entry_name(bad_name, disc))

    def test_name_length_borders(self) -> None:
        # The app's reader has the same borders: test_android_exported_file_name_lengths in
        # tests/native/test_player_state.c.
        root = f"packages/{GOLDEN_DISC_ID}/"
        whole = root + "a" * 64 + "/" + "b" * 64 + "/"
        for name, allowed in (
            (root + "modules/" + "a" * 64, True),
            (root + "modules/" + "a" * 65, False),
            (root + "modules/" + "a" * 128, False),
            (root + "modules/" + "a" * 129, False),
            (whole.ljust(200, "c"), True),
            (whole.ljust(201, "c"), False),
        ):
            with self.subTest(length=len(name), last=len(name.rsplit("/", 1)[1])):
                self.assertEqual(
                    self.nk_cli._is_valid_android_file_entry_name(name, GOLDEN_DISC_ID), allowed)

    def test_all_long_module_names_are_logged_before_the_build(self) -> None:
        """#5581: a title manifest allows a 128-character module name and the exported file 64. An
        Android build names such a module before it compiles; a PC build has no such file."""
        import title_manifest  # noqa: PLC0415

        fits, long_name, longest = "a" * 60 + ".prx", "b" * 61 + ".prx", "c" * 124 + ".prx"
        for name in (fits, long_name, longest):
            self.assertIsNotNone(title_manifest.FILENAME_RE.fullmatch(name))
        modules = self.root / "modules"
        modules.mkdir()
        for name in (longest, fits, long_name):
            (modules / name).write_bytes(b"x")
        disc = GOLDEN_DISC_ID
        export = self.nk_cli.android_export_root(self.root, disc) / "packages" / disc
        for target_dir, module_dir, json_stdout, named in (
            (export, modules, False, [long_name, longest]),
            (export, modules, True, [long_name, longest]),
            (export, None, False, []),
            (self.root / "packages" / disc, modules, False, []),
        ):
            with self.subTest(target=target_dir, modules=module_dir, json=json_stdout):
                entry_root = self.root / "entry"
                reporter = mock.Mock(is_json_stdout=json_stdout, log_file=None)
                st = self.nk_cli._PackageBuild(
                    args=types.SimpleNamespace(target="android" if target_dir == export else "host"),
                    stage_observer=None, reporter=reporter, entry={},
                    entry_root=entry_root, entry_package=entry_root / "package",
                    user_root=self.root, target_dir=target_dir, module_dir=module_dir)
                stdout = io.StringIO()
                with mock.patch("sys.stdout", stdout), \
                     mock.patch.object(self.nk_cli, "_package_cache_check", return_value=0) as cache:
                    if named:
                        with self.assertRaises(self.nk_cli.PackageBuildError):
                            self.nk_cli._run_package_build_stages(st)
                        cache.assert_not_called()
                    else:
                        self.assertEqual(self.nk_cli._run_package_build_stages(st), 0)
                        cache.assert_called_once_with(st)
                expected = [
                    f"ANDROID_MODULE_NAME_TOO_LONG: the module name {name} has {len(name)} characters. "
                    "The exported file allows 64." for name in named]
                logged = [call.args[0] for call in reporter.log.call_args_list
                          if call.args[0].startswith("ANDROID_")]
                self.assertEqual(logged, expected)
                printed = [line for line in stdout.getvalue().splitlines()
                           if line.startswith("ANDROID_")]
                self.assertEqual(printed, [] if json_stdout else expected)

    def test_a_long_module_name_is_named_before_the_build(self) -> None:
        """#5581: an Android export must fit even when the package is already cached."""
        import title_manifest  # noqa: PLC0415

        for target, length in (("android", 65), ("android", 128), ("android", 64),
                               ("android", 0), ("host", 128)):
            with self.subTest(target=target, length=length):
                modules = self.root / f"{target}-{length}"
                name = "a" * (length - 4) + ".prx"
                if length:
                    self.assertIsNotNone(title_manifest.FILENAME_RE.fullmatch(name))
                    modules.mkdir()
                    (modules / name).write_bytes(b"x")
                st = self.nk_cli._PackageBuild(
                    args=mock.Mock(target=target), stage_observer=None, reporter=mock.Mock(),
                    entry={}, module_dir=modules if length else None)
                with mock.patch.object(self.nk_cli, "_package_cache_check", return_value=0) as cache:
                    if target == "android" and length > 64:
                        with self.assertRaises(self.nk_cli.PackageBuildError) as caught:
                            self.nk_cli._run_package_build_stages(st)
                        self.assertIn("ANDROID_MODULE_NAME_TOO_LONG", str(caught.exception))
                        self.assertIn(name, str(caught.exception))
                        self.assertIn("64", str(caught.exception))
                        cache.assert_not_called()
                    else:
                        self.assertEqual(self.nk_cli._run_package_build_stages(st), 0)
                        cache.assert_called_once_with(st)

    def test_refuses_missing_required_entries(self) -> None:
        disc = GOLDEN_DISC_ID
        only_pkg = self.root / "no_id"
        _write_tree(only_pkg, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
        })
        with self.assertRaises(ValueError):
            self.nk_cli.write_android_file(only_pkg, disc)

        only_id = self.root / "no_manifest"
        _write_tree(only_id, disc, {
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        with self.assertRaises(ValueError):
            self.nk_cli.write_android_file(only_id, disc)

    def test_announce_writes_file_and_falls_back_on_refusal(self) -> None:
        disc = GOLDEN_DISC_ID
        export_root = self.root / "exports" / "android" / disc
        target_dir = export_root / "packages" / disc
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        reporter = mock.Mock(is_json_stdout=False)
        stdout = io.StringIO()
        with mock.patch("sys.stdout", stdout):
            self.nk_cli._announce_android_export(target_dir, reporter)
        self.assertTrue((export_root / f"{disc}.nkandroid").is_file())
        logged = [call.args[0] for call in reporter.log.call_args_list]
        self.assertTrue(any(f"{disc}.nkandroid" in line for line in logged))
        self.assertIn(f"{disc}.nkandroid", stdout.getvalue())

        # Refusal logs ANDROID_FILE_SKIPPED to console and log, and still finishes the folder announcement.
        bad_root = self.root / "bad_user" / "exports" / "android" / disc
        bad_target = bad_root / "packages" / disc
        bad_target.mkdir(parents=True)
        reporter2 = mock.Mock(is_json_stdout=False)
        stdout2 = io.StringIO()
        with mock.patch("sys.stdout", stdout2):
            self.nk_cli._announce_android_export(bad_target, reporter2)
        logged2 = [call.args[0] for call in reporter2.log.call_args_list]
        self.assertTrue(any(line.startswith("ANDROID_FILE_SKIPPED: ") for line in logged2))
        self.assertIn("ANDROID_FILE_SKIPPED: ", stdout2.getvalue())
        self.assertTrue(logged2[-1].startswith("ANDROID_EXPORT: "))

    def test_a_refused_rewrite_removes_the_older_file(self) -> None:
        disc = GOLDEN_DISC_ID
        export_root = self.root / "exports" / "android" / disc
        target_dir = export_root / "packages" / disc
        _write_tree(export_root, disc, {
            f"packages/{disc}/completion-manifest.json": GOLDEN_COMPLETION,
            f"title-input-identities/{disc}/title-input-identity.json": GOLDEN_IDENTITY,
        })
        reporter = mock.Mock(is_json_stdout=False)
        with mock.patch("sys.stdout", io.StringIO()):
            self.nk_cli._announce_android_export(target_dir, reporter)
        written = export_root / f"{disc}.nkandroid"
        self.assertTrue(written.is_file())
        # The next build puts a file in the package that the format refuses.
        (target_dir / "bad name.bin").write_bytes(b"x")
        with mock.patch("sys.stdout", io.StringIO()):
            self.nk_cli._announce_android_export(target_dir, reporter)
        self.assertFalse(written.exists())
        logged = [call.args[0] for call in reporter.log.call_args_list]
        self.assertTrue(any(line.startswith("ANDROID_FILE_SKIPPED: ") for line in logged))



# #5103: the permissions a build on the device and Local play need, each beside the code that
# uses it (AndroidPermissionTests). The online-play test above holds the rest of the manifest.
_PERMISSIONS_5103 = frozenset({
    "android.permission.FOREGROUND_SERVICE",
    "android.permission.FOREGROUND_SERVICE_DATA_SYNC",
    "android.permission.WAKE_LOCK",
    "android.permission.POST_NOTIFICATIONS",
    "android.permission.ACCESS_LOCAL_NETWORK",
    "android.permission.ACCESS_NETWORK_STATE",
})

_PERMISSION_PROBE = """
public final class PermissionProbe {
    static final String NOTIFICATIONS = "android.permission.POST_NOTIFICATIONS";
    static final String LOCAL_NETWORK = "android.permission.ACCESS_LOCAL_NETWORK";
// METHODS
    static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        check(processEnded(null), "no stat line is an exited process");
        check(processEnded(""), "an empty stat line is an exited process");
        check(processEnded("garbage"), "a stat line with no command name is an exited process");
        check(processEnded("4242 (libnk_python.so)"), "a stat line cut after the name");
        check(!processEnded("4242 (libnk_make.so) S 4100 4242 0 0 -1"), "a sleeping build runs");
        check(!processEnded("4242 (libnk_clang.so) R 4100"), "a running build runs");
        check(!processEnded("4242 (odd) Z name) D 4100"), "the state follows the last parenthesis");
        check(processEnded("4242 (libnk_python.so) Z 4100 4242"), "a zombie has exited");
        check(processEnded("4242 (a (b) c) X 4100"), "a dead process has exited");
        check(shownPercent(-7) == -1 && shownPercent(-1) == -1, "no count yet shows no percent");
        check(shownPercent(0) == 0 && shownPercent(42) == 42, "a percent shows as it is");
        check(shownPercent(150) == 100, "a percent never passes 100");
        check(shouldAsk(false, false), "a permission never asked for is asked for");
        check(!shouldAsk(true, false), "after a second refusal Android shows no prompt: no sentence");
        check(shouldAsk(true, true), "Android says a reason would help: asked again");
        check(showsSentence(false, false, false, false), "a first ask shows the sentence");
        check(!showsSentence(false, false, true, false), "no second sentence while one is on screen");
        check(!showsSentence(false, true, false, true), "Not now holds even when a reason would help");
        check(!showsSentence(true, false, false, false), "the old rule still applies");
        check(!answered(false, false, true, true), "an interrupted request is no answer");
        check(!answered(true, false, false, false), "a question closed without a choice is no answer");
        check(answered(true, false, false, true), "the first no turns the rationale on");
        check(answered(true, false, true, false), "the second no turns it off again");
        check(answered(true, true, false, false), "a yes is an answer");
        // One build moving from 0 to 100 percent, ending, then a second build: two starts.
        boolean[] states = { true, true, true, true, false, false, true, true };
        boolean was = false;
        int starts = 0;
        for (boolean running : states) {
            if (buildStarts(was, running)) starts++;
            was = running;
        }
        check(starts == 2, "each build asks at its start only, not on its percent steps");
        check(firstAskedOn(NOTIFICATIONS) == 33, "notifications are asked for from Android 13");
        check(firstAskedOn(LOCAL_NETWORK) == 37, "the home network is asked for from Android 17");
        System.out.println("PERMISSION_PROBE_OK");
    }
}
"""

# LauncherActivity's own ask and onRequestPermissionsResult, with stand-ins for the Android classes
# they call. The stand-in Android keeps a permission's state as developer.android.com describes it:
# a closed question changes nothing, and it asks no more after the second no.
_PERMISSION_ASK_PROBE = """
import java.util.*;

public class PermissionAskProbe extends Base {
    static final String NOTIFICATIONS = "android.permission.POST_NOTIFICATIONS";
    static final String LOCAL_NETWORK = "android.permission.ACCESS_LOCAL_NETWORK";
    static final int ASK_NOTIFICATIONS = 0x5103;
    static final int ASK_LOCAL_NETWORK = 0x5104;
    static final String ASKED = "permissions-asked";
    static PermissionAskProbe sCurrent;
    void finishSplash() {}
// FIELDS
// METHODS
    static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    /** A new installation, with the app just started. */
    static PermissionAskProbe installed() {
        SharedPreferences.kept.clear();
        noes = 0;
        blocked = false;
        granted = false;
        return started();
    }

    static PermissionAskProbe started() {
        sNotNow.clear();
        return sCurrent = new PermissionAskProbe();
    }

    /** A feature needs the permission: whether the sentence shows. */
    boolean needs() {
        AlertDialog.shown = null;
        ask(LOCAL_NETWORK);
        return AlertDialog.shown != null;
    }

    /** The same, then Continue, and what the person does with Android's question. */
    boolean needs(String person) {
        if (!needs()) return false;
        AlertDialog.shown.press(true);
        check(requests == 1, "Continue asks Android once");
        check(!needs(), "no second sentence while Android's question is open");
        requests = 0;
        String[] names = { LOCAL_NETWORK };
        if (person.equals("interrupted")) {
            onRequestPermissionsResult(ASK_LOCAL_NETWORK, new String[0], new int[0]);
            return true;
        }
        if (!blocked && person.equals("no")) noes++;
        if (!blocked && person.equals("yes")) granted = true;
        onRequestPermissionsResult(ASK_LOCAL_NETWORK, names, new int[] { granted ? 0 : -1 });
        return true;
    }

    public static void main(String[] args) {
        PermissionAskProbe app = installed();
        check(app.needs("closed"), "the first need asks");
        check(app.needs("closed"), "a closed question comes back the next time");
        check(app.needs("interrupted"), "and again");
        check(app.needs("no"), "an interrupted one comes back too");
        check(app.needs("closed"), "after one no Android still gives a reason to ask");
        check(app.needs("no"), "and still after that question was closed");
        check(!app.needs(), "two noes: the app asks no more");
        check(!started().needs(), "nor after a restart");

        app = installed();
        blocked = true;
        for (int i = 0; i < 3; i++) {
            check(app.needs("no"), "a blocked permission: one sentence for each need");
            check(AlertDialog.shown == null, "and none by itself after the result");
        }
        check(app.needs(), "the sentence shows");
        AlertDialog.shown.press(false);
        check(!app.needs(), "Not now holds");
        check(started().needs(), "until the app starts again");

        app = installed();
        check(app.needs("yes"), "asked");
        check(!app.needs(), "allowed: nothing to ask");
        System.out.println("PERMISSION_ASK_PROBE_OK");
    }
}

class Base {
    static final int MODE_PRIVATE = 0;
    static int noes, requests;
    static boolean blocked, granted;
    boolean isFinishing() { return false; }
    boolean isDestroyed() { return false; }
    int checkSelfPermission(String permission) { return granted ? 0 : -1; }
    boolean shouldShowRequestPermissionRationale(String permission) { return !granted && noes == 1; }
    void requestPermissions(String[] permissions, int code) { requests++; }
    SharedPreferences getSharedPreferences(String name, int mode) { return new SharedPreferences(); }
    public void onRequestPermissionsResult(int code, String[] permissions, int[] results) {}
}

class SharedPreferences {
    static final Map<String, Boolean> kept = new HashMap<>();
    boolean getBoolean(String key, boolean other) { return kept.getOrDefault(key, other); }
    SharedPreferences edit() { return this; }
    SharedPreferences putBoolean(String key, boolean value) { kept.put(key, value); return this; }
    void apply() {}
}

class AlertDialog {
    interface Click { void onClick(AlertDialog dialog, int which); }
    interface Gone { void on(AlertDialog dialog); }
    static AlertDialog shown;
    Click yes, no;
    Gone gone;

    void press(boolean positive) {
        shown = null;
        (positive ? yes : no).onClick(this, 0);
        gone.on(this);
    }

    static class Builder {
        final AlertDialog made = new AlertDialog();
        Builder(Object context) {}
        Builder setMessage(int text) { return this; }
        Builder setPositiveButton(int text, Click click) { made.yes = click; return this; }
        Builder setNegativeButton(int text, Click click) { made.no = click; return this; }
        Builder setOnCancelListener(Gone cancelled) { return this; }
        Builder setOnDismissListener(Gone gone) { made.gone = gone; return this; }
        void show() { shown = made; }
    }
}

class Build { static class VERSION { static final int SDK_INT = 37; } }
class PackageManager { static final int PERMISSION_GRANTED = 0; }
class NakagawaHost { static final String TAG = ""; }
class Log { static void i(String tag, String text) {} }
class R {
    static class string {
        static final int ask_notifications = 0, ask_local_network = 1, ask_continue = 2, ask_not_now = 3;
    }
}
"""


def _java_method(source: str, signature: str) -> str:
    """The method whose declaration starts with `signature`, through its closing brace at the
    same four-space indent."""
    start = source.index(signature)
    start = source.rindex("\n", 0, start) + 1
    end = source.index("\n    }\n", start) + len("\n    }\n")
    return source[start:end]


# android.content.pm.ActivityInfo's values, and the table for NakagawaHost.handheldLandscape (#5470).
_HANDHELD_LANDSCAPE_PROBE = """
    static final class ActivityInfo {
        static final int SCREEN_ORIENTATION_UNSPECIFIED = -1;
        static final int SCREEN_ORIENTATION_LANDSCAPE = 0;
        static final int SCREEN_ORIENTATION_SENSOR_LANDSCAPE = 6;
        static final int SCREEN_ORIENTATION_REVERSE_LANDSCAPE = 8;
        static final int SCREEN_ORIENTATION_USER_LANDSCAPE = 11;
    }

    /** The device the stand-ins below describe. */
    static boolean sTelephony;
    static int sWidthDp;
    static int[] sHomes = {};

    static final class Resources {
        static Resources getSystem() { return new Resources(); }
        Configuration getConfiguration() { return new Configuration(); }
    }
    static final class Configuration {
        static final int UI_MODE_TYPE_TELEVISION = 4;
        int smallestScreenWidthDp = sWidthDp;
    }
    static final class Log { static void i(String tag, String text) { } }
    static final String TAG = "";
    static final class Intent {
        static final String ACTION_MAIN = "main", CATEGORY_HOME = "home";
        Intent(String action) { if (!action.equals(ACTION_MAIN)) throw new AssertionError(action); }
        Intent addCategory(String category) {
            if (!category.equals(CATEGORY_HOME)) throw new AssertionError(category);
            return this;
        }
    }
    static final class ResolveInfo { int priority; HomeInfo activityInfo = new HomeInfo(); }
    static final class HomeInfo { int screenOrientation; }
    static final class PackageManager {
        static final String FEATURE_TELEPHONY = "telephony";
        static final int MATCH_SYSTEM_ONLY = 1;
        boolean hasSystemFeature(String name) {
            if (!name.equals(FEATURE_TELEPHONY)) throw new AssertionError(name);
            return sTelephony;
        }
        java.util.List<ResolveInfo> queryIntentActivities(Intent intent, int flags) {
            java.util.List<ResolveInfo> found = new java.util.ArrayList<>();
            for (int home : sHomes) {
                ResolveInfo info = new ResolveInfo();
                info.activityInfo.screenOrientation = home;
                found.add(info);
            }
            // Android's stand-in while it starts, upright, and an upright home the user installed.
            ResolveInfo starting = new ResolveInfo();
            starting.priority = -1000;
            starting.activityInfo.screenOrientation = 1;
            found.add(starting);
            if (flags != MATCH_SYSTEM_ONLY) {
                ResolveInfo installed = new ResolveInfo();
                installed.activityInfo.screenOrientation = 1;
                found.add(installed);
            }
            return found;
        }
    }
    // Android InputDevice and Handle controller actions. AOSP EventHub uses device.internal
    // or, by default, marks USB and Bluetooth pads external even at startup.
    static final class KeyEvent {
        static final int KEYCODE_BUTTON_A = 96, KEYCODE_BUTTON_B = 97, KEYCODE_BUTTON_X = 99,
                KEYCODE_BUTTON_Y = 100;
    }
    static final class InputDevice {
        static final int SOURCE_GAMEPAD = 0x401, SOURCE_JOYSTICK = 0x1000010, SOURCE_DPAD = 0x201;
        static InputDevice[] devices;
        final int sources, key;
        final boolean external, virtual;
        InputDevice(int sources, int key, boolean external, boolean virtual) {
            this.sources = sources;
            this.key = key;
            this.external = external;
            this.virtual = virtual;
        }
        static void setPad(boolean pad, boolean stick) {
            int sources = (pad ? SOURCE_GAMEPAD : 0) | (stick ? SOURCE_JOYSTICK : 0);
            devices = new InputDevice[] {null, new InputDevice(sources, KeyEvent.KEYCODE_BUTTON_A, false, false)};
        }
        static int[] getDeviceIds() { return java.util.stream.IntStream.range(0, devices.length).toArray(); }
        static InputDevice getDevice(int id) { return devices[id]; }
        boolean supportsSource(int source) { return (sources & source) == source; }
        boolean isExternal() { return external; }
        boolean isVirtual() { return virtual; }
        boolean[] hasKeys(int... keys) {
            boolean[] found = new boolean[keys.length];
            for (int i = 0; i < keys.length; ++i) found[i] = keys[i] == key;
            return found;
        }
    }
    static class Context {
        PackageManager getPackageManager() { return new PackageManager(); }
    }
    static final class Activity extends Context {
        final java.util.List<Integer> asked = new java.util.ArrayList<>();
        void setRequestedOrientation(int orientation) { asked.add(orientation); }
    }

    /**
     * What an activity asks for on a device: held in `want`, or, for -1, false and no request at
     * all, so it goes on to ask for what it always did.
     */
    static void ask(String device, int want, boolean pad, boolean stick, boolean telephony, int widthDp,
                    int... homes) {
        InputDevice.setPad(pad, stick);
        sTelephony = telephony;
        sWidthDp = widthDp;
        sHomes = homes;
        sHandheldLandscape = null;   // a new process
        Activity activity = new Activity();
        boolean held = holdHandheldLandscape(activity);
        java.util.List<Integer> asked = want == -1 ? java.util.List.of() : java.util.List.of(want);
        if (held != (want != -1) || !activity.asked.equals(asked)) {
            throw new AssertionError(device + ": held " + held + ", asked for " + activity.asked);
        }
        // A pad connected or removed later never changes the answer.
        InputDevice.setPad(!pad, !stick);
        if (holdHandheldLandscape(new Activity()) != held) throw new AssertionError(device + ": a later pad");
    }

    static void check(String device, int want, boolean gamepad, boolean telephony, int... homes) {
        int got = handheldLandscape(homes, gamepad, telephony, 468);
        if (got != want) throw new AssertionError(device + ": " + got + ", want " + want);
    }

    static void form(String want, int mode, boolean leanback, InputDevice... devices) {
        InputDevice.devices = devices;
        String got = deviceForm(mode, leanback, false, true);
        if (!want.equals(got)) throw new AssertionError("got " + got + ", want " + want);
    }

    public static void main(String[] args) {
        int pad = InputDevice.SOURCE_GAMEPAD, stick = InputDevice.SOURCE_JOYSTICK, dpad = InputDevice.SOURCE_DPAD;
        int a = KeyEvent.KEYCODE_BUTTON_A;
        InputDevice builtIn = new InputDevice(pad | stick, a, false, false);
        InputDevice attached = new InputDevice(pad | stick, a, true, false);
        form("touch", 1, false);
        form("touch", 1, false, attached);
        form("touch", 1, false, new InputDevice(pad | dpad, a, true, false));
        form("touch", 1, false, new InputDevice(pad | stick, a, false, true));
        form("touch", 1, false, new InputDevice(pad | dpad, 0, false, false));
        form("touch", 1, false, new InputDevice(pad, a, false, false), new InputDevice(stick, a, false, false));
        form("touch", 1, false, new InputDevice(dpad, a, false, false));
        // #6208: TV mode and a TV home each win, even with touch and no controller.
        form("tv", 4, false);
        form("tv", 1, true);
        if (!deviceForm(4, false, false, false).equals("tv")) throw new AssertionError("TV without touch");
        if (!deviceForm(1, true, false, false).equals("tv")) throw new AssertionError("TV home without touch");
        form("tv", 4, false, builtIn);
        form("tv", 1, true, builtIn);
        form("handheld", 1, false, null, attached, builtIn);
        if (!deviceForm(1, false, false, false).equals("touch")) throw new AssertionError("no touch screen");
        // A Retroid Pocket Duo's own pad reads as external: the landscape it is held in tells.
        InputDevice.devices = new InputDevice[] {attached};
        if (!deviceForm(1, false, true, true).equals("handheld")) throw new AssertionError("held one way up");
        if (!deviceForm(4, false, true, true).equals("tv")) throw new AssertionError("a TV with a landscape home");
        form("handheld", 1, false, new InputDevice(pad | dpad, KeyEvent.KEYCODE_BUTTON_Y, false, false));

        final int turns = -1, landscape = 0, portrait = 1, nosensor = 5, sensorLandscape = 6,
                reverse = 8, fullUser = 13, userLandscape = 11;
        // Measured on a Retroid Pocket Duo: its home screen, and the maker's second one.
        check("Retroid Pocket Duo", landscape, true, false, landscape, userLandscape);
        check("the same, listed the other way round", landscape, true, false, userLandscape, landscape);
        check("a handheld mounted the other way", reverse, true, false, reverse);
        check("a phone", turns, false, true, turns);
        check("a phone in a clip-on controller", turns, true, true, turns);
        check("a phone with an upright home and a controller", turns, true, true, portrait);
        check("a phone with a landscape home and a controller", turns, true, true, landscape);
        check("a tablet", turns, false, false, turns);
        check("a tablet with a keyboard", turns, false, false, fullUser);
        check("a tablet with a controller", turns, true, false, turns);
        check("a tablet whose home ignores the sensor", turns, true, false, nosensor);
        check("a foldable, open", turns, false, true, turns);
        check("a foldable, closed, in a controller", turns, true, true, turns, portrait);
        check("a landscape screen with no buttons", turns, false, false, landscape);
        check("one home that turns", turns, true, false, landscape, turns);
        check("homes that only follow the sensor", turns, true, false, sensorLandscape, userLandscape);
        check("homes fixed to opposite landscapes", turns, true, false, landscape, reverse);
        check("no home found", turns, true, false);
        // The same, from what Android says about the device to what the activity asks for.
        ask("Retroid Pocket Duo", landscape, true, true, false, 468, landscape, userLandscape);
        ask("a handheld just under a large screen", landscape, true, true, false, 599, landscape);
        ask("a tablet with a landscape home and a controller", turns, true, true, false, 600, landscape);
        ask("a phone", turns, false, false, true, 411, turns);
        ask("a phone in a clip-on controller", turns, true, true, true, 411, turns);
        ask("a phone with a landscape home and a controller", turns, true, true, true, 411, landscape);
        ask("a tablet", turns, false, false, false, 800, turns);
        ask("a foldable, open", turns, false, false, true, 673, turns);
        ask("a landscape screen with no buttons", turns, false, false, false, 468, landscape);
        ask("a landscape screen with a remote's buttons", turns, true, false, false, 468, landscape);
        ask("a landscape screen with a stick alone", turns, false, true, false, 468, landscape);
    }
}
"""


class AndroidHandheldLandscapeTests(unittest.TestCase):
    """#5470: a handheld whose own home screen is fixed to one landscape keeps the player and its
    games that way up; every other device keeps turning as it did."""

    JAVA = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa"

    def test_launcher_starts_like_home_then_releases_phones(self) -> None:
        manifest = ET.parse(ANDROID / "app/src/main/AndroidManifest.xml")
        launcher = next(a for a in manifest.iter("activity") if a.get(ANDROID_NS + "name") == ".LauncherActivity")
        self.assertEqual(launcher.get(ANDROID_NS + "screenOrientation"), "behind")
        java = (self.JAVA / "LauncherActivity.java").read_text()
        create = _java_method(java, "    protected void onCreate(Bundle savedInstanceState)")
        self.assertIn("if (!NakagawaHost.holdHandheldLandscape(this))", create)
        self.assertLess(create.index("SCREEN_ORIENTATION_UNSPECIFIED"), create.index("super.onCreate("))

    def test_which_devices_are_held_one_way_up(self) -> None:
        """The decision, and what is read from Android for it and asked of it, compiled and run
        with the host JDK against stand-ins for the few Android classes it uses."""
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            self.skipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        assert java
        host = (self.JAVA / "NakagawaHost.java").read_text(encoding="utf-8")
        probe = ("import java.util.ArrayList;\nimport java.util.List;\nclass HandheldProbe {\n"
                 "    private static final int LARGE_SCREEN_DP = 600;\n"
                 "    private static Integer sHandheldLandscape;\n"
                 + "".join(_java_method(host, name) for name in (
                     "    static int handheldLandscape(", "    static synchronized int deviceLandscape(",
                     "    static String deviceForm(",
                     "    static boolean holdHandheldLandscape(",
                     "    private static int[] systemHomes(", "    private static boolean hasGamepad()"))
                 + _HANDHELD_LANDSCAPE_PROBE)
        self.assertIn("    private static final int LARGE_SCREEN_DP = 600;", host)
        with tempfile.TemporaryDirectory(prefix="handheld-") as directory:
            source = Path(directory) / "HandheldProbe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
            subprocess.run([java, "-cp", directory, "HandheldProbe"], check=True, timeout=60)

    def test_both_activities_ask_before_sdl_and_in_place_of_sdl(self) -> None:
        for name in ("LauncherActivity.java", "TitleActivity.java"):
            java = (self.JAVA / name).read_text(encoding="utf-8")
            create = _java_method(java, "    protected void onCreate(Bundle savedInstanceState)")
            self.assertLess(create.index("NakagawaHost.holdHandheldLandscape(this)"),
                            create.index("super.onCreate(savedInstanceState);"), name)
            request = _java_method(java, "    public void setOrientationBis(")
            self.assertLess(request.index("NakagawaHost.holdHandheldLandscape(this)"),
                            request.index("super.setOrientationBis("), name)
        # Any other device: SDL's own request, unchanged.
        launcher = (self.JAVA / "LauncherActivity.java").read_text(encoding="utf-8")
        self.assertIn("if (!NakagawaHost.holdHandheldLandscape(this)) "
                      "super.setOrientationBis(w, h, resizable, hint);", launcher)

    def test_a_game_starts_in_the_direction_its_device_is_held_in(self) -> None:
        """#6103: Android turns the screen to the manifest entry's orientation before the game's
        process exists, so a handheld needs an entry that names its one landscape: with the
        sensor's, the picture could start upside down. The launcher picks the entry, compiled and
        run with the host JDK, and the manifest says the matching orientation for each."""
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            self.skipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        assert java
        title = (self.JAVA / "TitleActivity.java").read_text(encoding="utf-8")
        probe = ("class ActivityInfo { static final int SCREEN_ORIENTATION_LANDSCAPE = 0,"
                 " SCREEN_ORIENTATION_REVERSE_LANDSCAPE = 8; }\nclass TitleActivity {\n"
                 + _java_method(title, "    public static final class Landscape extends TitleActivity ")
                 + _java_method(title, "    public static final class ReverseLandscape extends TitleActivity ")
                 + _java_method(title, "    static Class<? extends TitleActivity> entry(")
                 + "    public static void main(String[] args) {\n        for (String value : args) {\n"
                 "            System.out.println(entry(Integer.parseInt(value)).getName());\n        }\n    }\n}\n")
        with tempfile.TemporaryDirectory(prefix="title-entry-") as directory:
            source = Path(directory) / "TitleActivity.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
            entries = subprocess.run([java, "-cp", directory, "TitleActivity", "0", "8", "-1"], check=True,
                                     capture_output=True, text=True, timeout=60).stdout.split()
        manifest = ET.parse(ANDROID / "app/src/main/AndroidManifest.xml").getroot()
        declared = {str(activity.get(ANDROID_NS + "name")): dict(activity.attrib)
                    for activity in manifest.iter("activity")}
        self.assertEqual([declared["." + name][ANDROID_NS + "screenOrientation"] for name in entries],
                         ["landscape", "reverseLandscape", "fullUser"])
        for name in entries:
            self.assertEqual(declared["." + name].get(ANDROID_NS + "theme"), "@style/TitleStart")
        styles = ET.parse(ANDROID / "app/src/main/res/values/styles.xml")
        theme = next(s for s in styles.iter("style") if s.get("name") == "TitleStart")
        self.assertEqual(theme.get("parent"), "@android:style/Theme.DeviceDefault.NoActionBar")
        items = {item.get("name"): item.text for item in theme}
        self.assertEqual(items["android:windowBackground"], "@android:color/black")
        self.assertEqual(items["android:windowSplashScreenBackground"], "@android:color/black")
        self.assertEqual(items["android:windowFullscreen"], "true")
        # Otherwise each entry is the same activity: its process, one instance, private, and the
        # changes it handles without a restart.
        differs = (ANDROID_NS + "name", ANDROID_NS + "screenOrientation")
        same = [{key: value for key, value in declared["." + name].items() if key not in differs}
                for name in entries]
        self.assertEqual(same[0], same[2])
        self.assertEqual(same[1], same[2])
        launcher = (self.JAVA / "LauncherActivity.java").read_text(encoding="utf-8")
        start = _java_method(launcher, "    public static boolean startTitle(")
        self.assertIn("TitleActivity.entry(NakagawaHost.deviceLandscape(launcher))", start)

    def test_the_decision_is_made_once_from_the_systems_home_screens(self) -> None:
        host = (self.JAVA / "NakagawaHost.java").read_text(encoding="utf-8")
        hold = _java_method(host, "    static synchronized int deviceLandscape(")
        self.assertEqual(host.count("sHandheldLandscape = "), 1)
        self.assertLess(hold.index("if (sHandheldLandscape == null) {"), hold.index("sHandheldLandscape = "))
        homes = _java_method(host, "    private static int[] systemHomes(")
        # Never a home screen the user installed, nor the stand-in shown while Android starts.
        self.assertIn("PackageManager.MATCH_SYSTEM_ONLY", homes)
        self.assertIn("if (found.priority >= 0)", homes)
        # Android 11 and later hide other apps from one that does not say what it looks for.
        manifest = ET.parse(ANDROID / "app/src/main/AndroidManifest.xml").getroot()
        intents = manifest.findall("queries/intent")
        self.assertEqual([[child.get(ANDROID_NS + "name") for child in intent] for intent in intents],
                         [["android.intent.action.MAIN", "android.intent.category.HOME"]])
        self.assertEqual(len(list(manifest.iter("queries"))), 1)


class AndroidPermissionTests(unittest.TestCase):
    """#5103: what a build on the device and Local play ask Android for. Each permission is
    declared beside the code that uses it, asked for only at the moment its feature needs it,
    with one sentence why, and the feature still works when it is refused. No all-files access,
    no location, nothing for Wi-Fi scans. Gradle and a device cannot run here: the manifest and
    the Java are read, and the Java's own decisions run with the host JDK."""

    JAVA = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa"
    MAIN = ANDROID / "app/src/main/AndroidManifest.xml"

    def _manifest(self) -> ET.Element:
        return ET.parse(self.MAIN).getroot()

    def _java(self, name: str) -> str:
        return (self.JAVA / name).read_text(encoding="utf-8")

    def test_each_permission_is_declared_once_and_nothing_broader(self) -> None:
        root = self._manifest()
        names = [node.get(ANDROID_NS + "name") for node in root
                 if node.tag.startswith("uses-permission")]
        self.assertEqual(len(names), len(set(names)), "a permission is declared twice")
        self.assertTrue(_PERMISSIONS_5103 <= set(names), sorted(_PERMISSIONS_5103 - set(names)))
        for node in root:
            if node.tag.startswith("uses-permission") and node.get(ANDROID_NS + "name") in _PERMISSIONS_5103:
                self.assertEqual(node.tag, "uses-permission")
                self.assertEqual(set(node.attrib), {ANDROID_NS + "name"}, "no version cap or flag")
        refused = {
            # All-files and old storage access: the file picker needs none.
            "android.permission.MANAGE_EXTERNAL_STORAGE", "android.permission.READ_EXTERNAL_STORAGE",
            "android.permission.WRITE_EXTERNAL_STORAGE", "android.permission.READ_MEDIA_IMAGES",
            # Location, and the Wi-Fi permission that stands in for it: Local play opens sockets
            # by address and uses no Wi-Fi API, scan or multicast.
            "android.permission.ACCESS_FINE_LOCATION", "android.permission.ACCESS_COARSE_LOCATION",
            "android.permission.ACCESS_BACKGROUND_LOCATION", "android.permission.NEARBY_WIFI_DEVICES",
            "android.permission.ACCESS_WIFI_STATE", "android.permission.CHANGE_WIFI_MULTICAST_STATE",
            # A foreground service type with no use here.
            "android.permission.FOREGROUND_SERVICE_SPECIAL_USE",
            "android.permission.FOREGROUND_SERVICE_MEDIA_PROCESSING",
        }
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            text = manifest.read_text(encoding="utf-8")
            for name in refused:
                self.assertNotIn(name, text, manifest)
            self.assertNotIn("requestLegacyExternalStorage", text, manifest)

    def test_the_build_service_is_a_data_sync_service_in_the_main_process(self) -> None:
        app = self._manifest().find("application")
        assert app is not None
        services = [node for node in app if node.tag == "service"]
        self.assertEqual(len(services), 1)
        service = services[0]
        self.assertEqual(service.get(ANDROID_NS + "name"), ".BuildService")
        self.assertEqual(service.get(ANDROID_NS + "exported"), "false")
        # Android 14 requires a type, with its permission; "local file processing" is dataSync.
        self.assertEqual(service.get(ANDROID_NS + "foregroundServiceType"), "dataSync")
        # The build is a child of the launcher's process, which the service must keep alive.
        self.assertIsNone(service.get(ANDROID_NS + "process"))
        java = self._java("BuildService.java")
        self.assertIn("public final class BuildService extends Service", java)
        self.assertIn("startForeground(ONGOING, ongoing(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)", java)
        self.assertIn("PowerManager.PARTIAL_WAKE_LOCK", java)
        # The wake lock ends with the service, and never outlasts the type's 6 hours.
        self.assertIn("mWakeLock.acquire(WAKE_LOCK_MS)", java)
        self.assertIn("if (mWakeLock != null && mWakeLock.isHeld()) mWakeLock.release();",
                      _java_method(java, "    public void onDestroy()"))
        # Android 15's dataSync limit: the service stops at once when told.
        self.assertIn("end(false);", _java_method(java, "    public void onTimeout(int startId"))
        self.assertIn("stopSelf();", _java_method(java, "    private void end(boolean exited)"))

    def test_a_hidden_build_keeps_its_wake_lock(self) -> None:
        """#6317: proc_pid_permission can hide stat while the build still runs."""
        service = self._java("BuildService.java")
        self._run_probe("WatchProbe", """
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.*;
public class WatchProbe {
    static int mProcess = Integer.MAX_VALUE, WATCH_MS, mWatch;
    static WatchProbe mHandler = new WatchProbe();
    static boolean ended, watching;
    static class LauncherActivity {
        static boolean zombie;
        static boolean childExitedWithoutReaping(int pid) {
            if (pid != mProcess) throw new AssertionError(pid);
            return zombie;
        }
    }
    void end(boolean exited) { ended = exited; }
    void postDelayed(int watch, int delay) { watching = true; }
    static class OsConstants { static int ESRCH = 3; }
    static class ErrnoException extends Exception { int errno = Os.error; }
    static class Os {
        static int error;
        static void kill(int pid, int sig) throws ErrnoException {
            if (pid != mProcess || sig != 0) throw new AssertionError();
            if (error != 0) throw new ErrnoException();
        }
    }
    public static void main(String[] args) {
        for (int error : new int[]{0, 1, OsConstants.ESRCH}) {
            ended = watching = false;
            Os.error = error;
            mHandler.watch();
            if (ended == watching || ended != (error == OsConstants.ESRCH)) throw new AssertionError(error);
        }
        ended = watching = false;
        Os.error = 0;
        LauncherActivity.zombie = true;
        mHandler.watch();
        if (!ended || watching) throw new AssertionError("unreaped child");
        System.out.println("WATCH_OK");
    }
""" + _java_method(service, "    private void watch()")
            + _java_method(service, "    static boolean processEnded(String stat)") + "}", "WATCH_OK")

    def test_each_permission_is_asked_for_only_where_its_feature_starts(self) -> None:
        launcher = self._java("LauncherActivity.java")
        # One place asks Android, after the sentence's Continue.
        self.assertEqual(launcher.count("requestPermissions("), 1)
        ask = _java_method(launcher, "    private void ask(String permission)")
        self.assertIn("requestPermissions(", ask)
        self.assertIn(".setPositiveButton(R.string.ask_continue", ask)
        self.assertLess(ask.index(".setMessage("), ask.index("requestPermissions("))
        # Notifications when a build starts; the home network when Local play, or Online play
        # with a server there, is turned on.
        self.assertEqual(launcher.count("ask(NOTIFICATIONS)"), 1)
        build_state = _java_method(launcher, "    private void buildState(")
        self.assertIn("if (starts && !setup) askBuildNotifications();", build_state)
        self.assertIn("if (mBuildRunning && sCurrent == this) ask(NOTIFICATIONS);",
                      _java_method(launcher, "    private void askBuildNotifications("))
        setup = _java_method(launcher, "    private boolean setupNotifications(")
        self.assertIn("if (allowed(NOTIFICATIONS)) return false;", setup)
        self.assertIn("if (show) runOnUiThread(this::askBuildNotifications);", setup)
        self.assertLess(build_state.index("buildStarts(mBuildRunning, running)"),
                        build_state.index("mBuildRunning = running;"))
        # One sentence at a time, and Not now (or closing it) holds until the app restarts.
        ask_method = _java_method(launcher, "    private void ask(String permission)")
        self.assertRegex(ask_method, r"mShowing\.contains\(permission\) \|\| mAsking\.containsKey\(permission\),"
                                     r"\s+sNotNow\.contains\(permission\)")
        self.assertLess(ask_method.index("mShowing.add(permission);"), ask_method.index(".show();"))
        self.assertEqual(launcher.count("ask(LOCAL_NETWORK)"), 1)
        self.assertIn("ask(LOCAL_NETWORK)", _java_method(launcher, "    private void askLocalNetwork()"))
        for start in ("    protected void onCreate(", "    protected void main()"):
            self.assertNotIn("ask(", _java_method(launcher, start))
        for other in ("NakagawaHost.java", "TitleActivity.java", "TitleLibrary.java",
                      "ToolchainArchive.java", "BuildService.java"):
            self.assertNotIn("requestPermissions(", self._java(other), other)
        # Only TURN ON and the discovery buttons ask for the network. The
        # build's state goes to the host from the frame loop only when it changed.
        state = (ROOT / "src/player/player_state.c").read_text(encoding="utf-8")
        self.assertEqual(state.count("app->local_network_ask = true;"), 3)
        for turn_on, asks in (
                ("void player_app_discovery_request(PlayerApp *app) {", "    app->local_network_ask = true;"),
                ("bool player_app_local_play_turn_on(PlayerApp *app) {", "    app->local_network_ask = true;"),
                # Online play asks only for a server on the home network.
                ("bool player_app_online_play_turn_on(PlayerApp *app) {",
                 "    if (player_app_uses_local_network(&app->settings)) app->local_network_ask = true;")):
            self.assertIn(asks, state.split(turn_on, 1)[1].split("\n}\n", 1)[0].splitlines())
        main = (ROOT / "src/player/main.c").read_text(encoding="utf-8")
        self.assertEqual(main.count("player_host_ask_local_network();"), 1)
        tick = main.split("static void player_local_network_tick(PlayerRun *run) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("if (player_app_take_local_network_ask(app)) {\n        player_host_ask_local_network();", tick)
        self.assertIn("if (nk_offline() || !player_app_uses_local_network(&app->settings)) {", tick)
        self.assertEqual(main.count("player_host_build_state("), 1)
        build = main.split("static void player_build_host_tick(PlayerRun *run) {", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("if (!package_builder_host_state_changed(&run->build_host_state, &now)) return;", build)
        self.assertNotIn("wizard.updates", build)
        self.assertIn("app->wizard.step == WIZARD_STEP_PLAY", build)
        self.assertIn("player_host_setup_notifications(true)", build)

    def test_a_refusal_leaves_each_feature_working(self) -> None:
        launcher = self._java("LauncherActivity.java")
        build = _java_method(launcher, "    private void buildState(")
        # The service starts whatever the notification answer: the ask does not gate it.
        self.assertIn("BuildService.update(getApplicationContext(), running, name, percent, process);", build)
        self.assertNotRegex(build, r"if \([^)]*allowed\(")
        # Not now does nothing; a refusal is only logged.
        ask = _java_method(launcher, "    private void ask(String permission)")
        self.assertIn(".setNegativeButton(R.string.ask_not_now, (dialog, which) -> sNotNow.add(permission))",
                      ask)
        self.assertIn(".setOnCancelListener(dialog -> sNotNow.add(permission))", ask)
        self.assertIn(".setOnDismissListener(dialog -> mShowing.remove(permission))", ask)
        answered = _java_method(launcher, "    public void onRequestPermissionsResult(")
        self.assertIn("return;", answered)
        self.assertIn("super.onRequestPermissionsResult(requestCode, permissions, grantResults);", answered)
        # Allowed below the version that asks, and otherwise as Android says.
        allowed = _java_method(launcher, "    boolean allowed(String permission)")
        self.assertIn("Build.VERSION.SDK_INT < firstAskedOn(permission)", allowed)
        self.assertIn("checkSelfPermission(permission) == PackageManager.PERMISSION_GRANTED", allowed)
        service = self._java("BuildService.java")
        # A refused start (background start, or Android 15's used-up time) leaves the build alone.
        update = _java_method(service, "    static void update(")
        self.assertIn("catch (IllegalStateException refused)", update)
        start = _java_method(service, "    public int onStartCommand(")
        self.assertIn("catch (RuntimeException refused)", start)
        # Local play stays on when the network is refused; its row says what is missing.
        ui = (ROOT / "src/player/ui/player_ui_nk.c").read_text(encoding="utf-8")
        fill = ui.split("static void player_ui_local_play_fill(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("player_app_local_play_blocked_text(app)", fill)
        text = (ROOT / "src/ui/nk_ui_text.h").read_text(encoding="utf-8")
        self.assertIn("NK_UI_EN_SETTINGS_LOCAL_PLAY_NETWORK_REFUSED", text)
        # So does Online play with a server on the home network, on its row and its page.
        settings = ui.split("static PlayerUiAction player_ui_render_settings(", 1)[1].split("\n}\n", 1)[0]
        self.assertIn("model.online_play_blocked = player_app_online_play_blocked_text(app);", settings)
        self.assertRegex(settings, r"if \(model\.online_play_blocked != NULL\) \{\s+snprintf\("
                                   r"player->settings_online_play_status,\s+sizeof\(player->"
                                   r"settings_online_play_status\), \"%s\", model\.online_play_blocked\);")
        self.assertIn("NK_UI_EN_SETTINGS_ONLINE_PLAY_NETWORK_REFUSED", text)
        # A game that hosts a room doesn't invite the others while they can't reach it.
        hosting = ui.split("NK_UI_STR(TITLE_LOCAL_PLAY_HOSTING_FORMAT), shown);", 1)[1]
        refused = hosting.split("model.local_play_line =", 1)[0]
        self.assertIn("if (player_app_local_play_blocked_text(app) != NULL) {", refused)
        self.assertRegex(refused, r"\"%s\", player_app_local_play_blocked_text\(app\)\);\s+"
                                  r"model\.local_play_line_blocked = true;")

    def test_the_native_and_java_names_agree(self) -> None:
        host = (ROOT / "src/player/player_host.c").read_text(encoding="utf-8")
        launcher = self._java("LauncherActivity.java")
        for name, signature, declaration in (
                ("buildState", "(Z[BIIZ)V",
                 "private void buildState(boolean running, byte[] title, int percent, int process, boolean setup)"),
                ("setupNotifications", "(Z)Z", "private boolean setupNotifications(boolean show)"),
                ("askLocalNetwork", "()V", "private void askLocalNetwork()"),
                ("localNetworkAllowed", "()Z", "private boolean localNetworkAllowed()")):
            self.assertIn(f'"{name}", "{signature}"', host)
            self.assertIn(declaration, launcher)

    def test_every_string_the_java_names_exists(self) -> None:
        strings = ET.parse(ANDROID / "app/src/main/res/values/strings.xml").getroot()
        defined = {node.get("name") for node in strings.iter("string")}
        for name in ("BuildService.java", "LauncherActivity.java"):
            for used in re.findall(r"R\.string\.([a-z_]+)", self._java(name)):
                self.assertIn(used, defined, f"{name} names R.string.{used}")
        for node in strings.iter("string"):
            if (node.get("name") or "").startswith(("build_", "ask_")):
                self.assertNotIn("phone", (node.text or "").lower(), node.get("name"))

    def _run_probe(self, name: str, text: str, passed: str) -> None:
        """Compiles and runs `text`, a public class `name`, with the host JDK."""
        home = os.environ.get("JAVA_HOME", "")
        javac = shutil.which("javac") or (shutil.which("javac", path=str(Path(home) / "bin")) if home else None)
        if not javac:
            self.skipTest("a JDK (javac) is required")
        java = shutil.which("java", path=str(Path(javac).parent)) or shutil.which("java")
        assert java
        with tempfile.TemporaryDirectory(prefix="nk-permission-") as directory:
            source = Path(directory) / f"{name}.java"
            source.write_text(text, encoding="utf-8")
            built = subprocess.run([javac, "-encoding", "UTF-8", str(source)],
                                   capture_output=True, text=True, timeout=120)
            self.assertEqual(built.returncode, 0, built.stderr)
            result = subprocess.run([java, "-cp", directory, name],
                                    capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(passed, result.stdout)

    def test_start_cover(self) -> None:
        """#6185: the Android exit callback may arrive on either side of the first frame."""
        launcher = self._java("LauncherActivity.java")
        manifest = (ANDROID / "app/src/main/AndroidManifest.xml").read_text()
        self.assertRegex(manifest, r'<activity\s+android:name="\.LauncherActivity"[^>]*android:theme="@style/LauncherStart"')
        self.assertIn("getSplashScreen().setOnExitAnimationListener", launcher)
        self.assertIn("Build.VERSION.SDK_INT >= 31", launcher)
        self.assertIn("mBrokenLibraries || unpackFailure != null || install != null", launcher)
        for signature in ("private void ask(String permission)", "protected void messageboxCreateAndShow(",
                          "private void firstPicture()", "protected void onDestroy()"):
            self.assertIn("finishSplash()", _java_method(launcher, signature))
        main = (ROOT / "src/player/main.c").read_text()
        self.assertIn('player_ui_nk_presented_count(next_ui) == 1', main)
        for stage in ("nativeMainStarted", "windowCreated", "firstPicture", "libraryLoaded"):
            self.assertIn(f'player_host_startup("{stage}")', main)
            self.assertIn(f"void {stage}()", launcher)
        cover = _java_method(launcher, "private static final class StartCover")
        log = _java_method(launcher, "private void logStart()")
        self._run_probe("StartProbe", "public class StartProbe {\n" + cover + log + """
    static class Process { static long getStartElapsedRealtime() { return 100; } }
    static class NakagawaHost { static String TAG = "test"; }
    static class Log { static void i(String tag, String msg) { output += msg; } }
    static String output = "";
    long mJavaReady = 110, mNativeMain = 120, mWindow = 150, mPicture = 160, mLibrary;
    static int removed;
    public static void main(String[] args) {
        StartProbe probe = new StartProbe();
        probe.logStart();
        if (!output.isEmpty()) throw new AssertionError();
        probe.mLibrary = 180;
        probe.logStart();
        if (!output.equals("ANDROID_START_MS process=0 java_ready=10 native_main=20 window=50"
                + " first_picture=60 library_loaded=80")) throw new AssertionError(output);
        for (boolean late : new boolean[]{false, true}) {
            removed = 0;
            StartCover cover = new StartCover();
            if (late) cover.finish();
            cover.hold(() -> removed++);
            if (removed != (late ? 1 : 0)) throw new AssertionError();
            cover.finish();
            cover.finish();
            if (removed != 1) throw new AssertionError();
        }
        System.out.println("OK");
    }
}
""", "OK")

    def test_a_question_closed_without_an_answer_comes_back(self) -> None:
        """#5903: the launcher's own ask and onRequestPermissionsResult, run against stand-ins for
        Android. Failing before: Continue counted as the answer, so a question closed with Back
        never came back."""
        launcher = self._java("LauncherActivity.java")
        fields = "".join(
            line + "\n" for line in launcher.splitlines()
            if re.match(r"    private (static )?final (Set|Map)<.*> (sNotNow|mShowing|mAsking) =", line))
        methods = "".join(_java_method(launcher, signature) for signature in (
            "    static int firstAskedOn(String permission)",
            "    static boolean shouldAsk(boolean askedBefore, boolean rationale)",
            "    static boolean showsSentence(boolean askedBefore",
            "    static boolean answered(boolean delivered",
            "    boolean allowed(String permission)",
            "    private void ask(String permission)",
            "    public void onRequestPermissionsResult(",
        ))
        self._run_probe("PermissionAskProbe",
                        _PERMISSION_ASK_PROBE.replace("// FIELDS", fields).replace("// METHODS", methods),
                        "PERMISSION_ASK_PROBE_OK")

    def test_the_java_decisions(self) -> None:
        """BuildService's reading of /proc/<id>/stat and its percent, and when the launcher asks:
        the methods themselves, compiled and run with the host JDK."""
        service = self._java("BuildService.java")
        launcher = self._java("LauncherActivity.java")
        methods = "".join((
            _java_method(service, "    static boolean processEnded(String stat)"),
            _java_method(service, "    static int shownPercent(int percent)"),
            _java_method(launcher, "    static int firstAskedOn(String permission)"),
            _java_method(launcher, "    static boolean shouldAsk(boolean askedBefore, boolean rationale)"),
            _java_method(launcher, "    static boolean showsSentence(boolean askedBefore"),
            _java_method(launcher, "    static boolean answered(boolean delivered"),
            _java_method(launcher, "    static boolean buildStarts(boolean wasRunning, boolean running)"),
        ))
        self._run_probe("PermissionProbe", _PERMISSION_PROBE.replace("// METHODS", methods),
                        "PERMISSION_PROBE_OK")


if __name__ == "__main__":
    unittest.main()
