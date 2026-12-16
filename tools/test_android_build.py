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
- the app asks for no permission at all (the product is offline, AGENTS.md section 5);
- the names the native and Java halves use to find each other agree;
- machine-local Android state stays out of the repository.

`AndroidShowcaseBuildTests` checks real libraries instead: the showcase packages that hosted
android_build compiles for aarch64-linux-android with the NDK Clang (#3444), or a local build
named by its environment variables.
"""

from __future__ import annotations

from collections.abc import Mapping
import contextlib
import copy
import errno
import functools
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import subprocess
import tempfile
import types
from typing import Any
import unittest
from unittest import mock
import sys
import warnings
import xml.etree.ElementTree as ET
import zipfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_test_runner as runner  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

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
        self.assertEqual(self._options("gen"), ["${recomp_opt}", "${recomp_flags}", "${elf_visibility}"])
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
                         COLUMN_SIZE = 3, COLUMN_FLAGS = 4, FLAG_PARTIAL = 8192;
        static final String MIME_TYPE_DIR = "folder";
    }

    static final class Cursor {
        int flags;
        long size;
        int getColumnIndexOrThrow(int index) { return index; }
        int getColumnIndex(int index) { return index; }
        String getString(int index) { return new String[]{"opaque", "file.bin", "data"}[index]; }
        boolean isNull(int index) { return index == Document.COLUMN_SIZE && size == -1; }
        int getInt(int index) { assert index == Document.COLUMN_FLAGS; return flags; }
        long getLong(int index) { assert index == Document.COLUMN_SIZE; return size; }
    }

    static final class Provider implements SaveTree.Source {
        final String mode;
        final SaveTree owner;
        final java.util.concurrent.CountDownLatch reading = new java.util.concurrent.CountDownLatch(1);
        final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
        Provider(String mode, SaveTree owner) { this.mode = mode; this.owner = owner; }
        public SaveTree.Entry root() {
            return new SaveTree.Entry("opaque:root/42", mode.equals("root") ? "wrong name" : "TEST00005_SAVE",
                                      true, -1);
        }
        public void children(String id, SaveTree.Visitor visitor) throws IOException {
            if (id.equals("opaque:root/42")) {
                if (!mode.equals("missing")) visitor.visit(new SaveTree.Entry("a", "PARAM.SFO", false, 2));
                visitor.visit(new SaveTree.Entry("b", "empty.bin", false, 0));
                visitor.visit(new SaveTree.Entry("c", "nested", true, -1));
                if (mode.equals("listing")) throw new IOException("incomplete listing");
                if (mode.equals("duplicate")) visitor.visit(new SaveTree.Entry("e", "empty.bin", false, 0));
                if (mode.equals("invalid")) visitor.visit(new SaveTree.Entry("f", "../other", false, 0));
                if (mode.equals("cycle")) visitor.visit(new SaveTree.Entry(id, "again", true, -1));
            } else {
                assert id.equals("c");
                long size = mode.equals("short") || mode.equals("conflict") ? 4
                        : mode.equals("long") ? 2 : mode.equals("changed") ? 3 : -1;
                visitor.visit(new SaveTree.Entry("opaque:123/456", "file.bin", false, size));
            }
        }
        public SaveTree.OpenFile open(String id) throws IOException {
            if (id.equals("a")) return new SaveTree.OpenFile(new java.io.ByteArrayInputStream(new byte[]{1, 2}), 2);
            if (id.equals("b")) return new SaveTree.OpenFile(new java.io.ByteArrayInputStream(new byte[0]), 0);
            if (mode.equals("denied")) throw new SecurityException("unavailable");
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

    public static void main(String[] args) throws Exception {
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
        File inbox = new File(args[0], "owned");
        for (String mode : new String[]{"root", "missing", "listing", "duplicate", "invalid", "cycle",
                                       "short", "long", "denied", "close", "depth", "count", "bytes",
                                       "descriptor", "conflict", "changed", "cancel", "late", "ok"}) {
            SaveTree tree = new SaveTree(mode.equals("depth") ? 1 : 2, mode.equals("count") ? 3 : 4,
                                         mode.equals("bytes") ? 4 : mode.equals("ok") ? 5 : 6);
            assert tree.poll() == null;
            tree.prepare(new Provider(mode, tree), inbox);
            if (mode.equals("ok")) {
                File save = new File(tree.poll());
                assert save.getName().equals("TEST00005_SAVE");
                assert new File(save, "empty.bin").isFile() && new File(save, "empty.bin").length() == 0;
                assert java.util.Arrays.equals(Files.readAllBytes(new File(save, "PARAM.SFO").toPath()),
                                               new byte[]{1, 2});
                assert java.util.Arrays.equals(Files.readAllBytes(new File(save, "nested/file.bin").toPath()),
                                               new byte[]{3, 4, 5});
                assert tree.poll().equals(save.getAbsolutePath());
                File work = tree.cancel();
                assert work.equals(save.getParentFile()) && work.getParentFile().equals(inbox);
                SaveTree.remove(work);
            } else if (mode.equals("cancel") || mode.equals("late")) {
                assert tree.poll() == null : mode;
            } else {
                assert "unreadable".equals(tree.poll()) : mode;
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


class AndroidAppContractTests(unittest.TestCase):
    # SDL calls that enter Java on Android (SDL3's src/core/android/SDL_android.c): event pumping
    # polls the input and haptic devices, a gamepad's open and close reach the HIDAPI device
    # manager, the text input shows the system keyboard, and window
    # and subsystem teardown and the pointer grab call the activity. SDL_SetWindowFullscreen
    # would too, but the presenter refuses a fullscreen change on Android before SDL
    # (sdl3vk_fullscreen), and the window is made full screen by the activity.
    JAVA_REACHING_SDL_CALLS = (
        "SDL_PollEvent", "SDL_PumpEvents", "SDL_WaitEvent", "SDL_WaitEventTimeout",
        "SDL_StartTextInput", "SDL_StopTextInput", "SDL_SetWindowRelativeMouseMode",
        "SDL_DestroyWindow", "SDL_QuitSubSystem", "SDL_Quit", "SDL_Init", "SDL_InitSubSystem",
        "SDL_CreateWindow", "SDL_CreateWindowWithProperties", "SDL_RumbleGamepad",
        "SDL_OpenGamepad", "SDL_CloseGamepad",
        "SDL_SetWindowTitle", "SDL_ShowCursor", "SDL_HideCursor", "SDL_SetCursor",
        "SDL_MinimizeWindow", "SDL_ShowSimpleMessageBox", "SDL_ShowMessageBox", "SDL_OpenURL",
        "SDL_GetClipboardText", "SDL_SetClipboardText", "SDL_GetPrefPath",
        "SDL_EnableScreenSaver", "SDL_DisableScreenSaver",
    )

    def test_presenter_calls_that_reach_java_run_on_the_thread_stack(self) -> None:
        """The JVM takes a JNI call made from a guest coroutine's stack, which lies outside the
        stack it registered for the thread, for a stack overflow. SDL leaves that
        StackOverflowError pending, and the thread's next JNI call aborts the process under
        CheckJNI: a phone died at every system keyboard and save notice, and at the end of a run.
        So each such call in the presenter sits in a function that only
        sr_coro_call_on_thread_stack runs, or in sdl3vk_init's window setup, which runs before the
        scheduler starts a guest thread."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        source = re.sub(r"/\*.*?\*/", lambda m: "\n" * m.group(0).count("\n"), source, flags=re.S)
        source = re.sub(r"//[^\n]*", "", source)
        lines = source.splitlines()
        on_thread_stack = set(re.findall(r"sr_coro_call_on_thread_stack\(\s*(\w+)\s*,", source))
        before_the_guest = {"sdl3vk_init", "sdl3vk_create_window"}
        definition = re.compile(r"^[A-Za-z_][\w \*]*?\b(\w+)\([^;{}]*\)\s*\{\s*$")
        calls = re.compile(r"\b(" + "|".join(self.JAVA_REACHING_SDL_CALLS) + r")\s*\(")
        found = 0
        for number, line in enumerate(lines):
            for call in calls.findall(line):
                found += 1
                owner = next((m.group(1) for m in (definition.match(text) for text in
                              reversed(lines[:number])) if m), None)
                with self.subTest(call=call, line=number + 1, function=owner):
                    self.assertIn(owner, on_thread_stack | before_the_guest)
        self.assertGreaterEqual(found, 6)
        self.assertTrue({"poll_input_on_this_stack", "set_text_input_on_this_stack",
                         "wait_events_on_this_stack", "shutdown_on_this_stack"} <= on_thread_stack)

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

    def test_package_import_is_requested_from_the_title_card_and_checked_before_launch(self) -> None:
        java = ANDROID / "app/src/main/java/io/github/jstar269/nakagawa/LauncherActivity.java"
        self.assertIn('getExternalFilesDir("package-import")', java.read_text(encoding="utf-8"))
        ui = (ROOT / "src/player/ui/player_ui_nk.c").read_text(encoding="utf-8")
        self.assertIn("ADAPTER_TITLE_ACTION_IMPORT_AND_PLAY", ui)
        # The library opens its title card through the UI router while the player
        # state stays on the library view. Only the actual title page may probe.
        title_fill = ui.split("static PlayerUiPrimaryAction player_ui_fill_title(", 1)[1]
        android_gate = title_fill.split("bool android_import_ready =", 1)[1].split(";", 1)[0]
        self.assertIn("on_title_page &&", android_gate)
        self.assertNotIn("app->active_view", android_gate)
        self.assertIn("player_ui_fill_title(player, app, index, true,", ui)
        self.assertIn("player_ui_fill_title(player, app, (int)i, false,", ui)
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
        self.assertIn('from(File(repoRoot, "assets/fonts/ui")) { into("app/assets/fonts/ui") }', body)
        for source, name in (("SDL_ttf/LICENSE.txt", "SDL_ttf-LICENSE.txt"),
                             ("SDL_ttf/external/freetype/LICENSE.TXT", "FreeType-LICENSE.TXT"),
                             ("SDL_ttf/external/freetype/docs/FTL.TXT", "FreeType-FTL.TXT"),
                             ("SDL_ttf/external/harfbuzz/COPYING", "HarfBuzz-COPYING"),
                             ("SDL_ttf/external/plutosvg/LICENSE", "plutosvg-LICENSE"),
                             ("SDL_ttf/external/plutovg/LICENSE", "plutovg-LICENSE")):
            self.assertIn(f'from(File(depsDir, "{source}"))', body)
            self.assertIn(f'rename {{ "{name}" }}', body)
        self.assertEqual(len(re.findall(r'into\("app/assets/licenses"\)', body)), 6)
        # Every submodule deps.cmake pins is one the APK names the licence of.
        deps = (ANDROID / "app" / "deps.cmake").read_text(encoding="utf-8")
        for path in re.findall(r'"(external/[a-z]+)=[0-9a-f]{40}"', deps):
            self.assertIn(f'from(File(depsDir, "SDL_ttf/{path}/', body, path)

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

    def test_the_title_keeps_landscape_when_sdl_requests_a_rotation(self) -> None:
        """The runtime's game window is resizable, and SDL then asks the activity for a rotation
        of its own, which replaces the manifest's: with no list of orientations it asks for every
        one, so a phone turned upright rotated the title to portrait. TitleActivity names the
        orientations in that request."""
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" / "nakagawa"
                  / "TitleActivity.java").read_text(encoding="utf-8")
        override = re.search(r"@Override\s+public void setOrientationBis\(int w, int h, boolean resizable, "
                             r"String hint\)\s*\{(.*?)\n    \}", source, re.S)
        self.assertIsNotNone(override, "the title does not decide the orientations SDL may turn it to")
        assert override is not None
        self.assertEqual(re.sub(r"\s+", " ", override.group(1)).strip(),
                         "super.setOrientationBis(w, h, resizable, LANDSCAPE_ORIENTATIONS);")
        orientations = re.search(r'static final String LANDSCAPE_ORIENTATIONS = "([^"]*)";', source)
        self.assertIsNotNone(orientations)
        assert orientations is not None
        # What SDL does with that value, against what it does with none (the failure).
        self.assertEqual(self._sdl_orientation_request(orientations.group(1), True), "landscape")
        self.assertIn("LandscapeLeft", orientations.group(1))
        self.assertIn("LandscapeRight", orientations.group(1))
        self.assertEqual(self._sdl_orientation_request("", True), "full-user")

    def test_the_manifest_asks_the_title_for_sensor_landscape_and_handles_its_own_rotation(self) -> None:
        manifest = (ANDROID / "app" / "src" / "main" / "AndroidManifest.xml").read_text(encoding="utf-8")
        title = re.search(r'<activity\s+android:name="\.TitleActivity"(.*?)/>', manifest, re.S)
        self.assertIsNotNone(title)
        assert title is not None
        self.assertIn('android:screenOrientation="sensorLandscape"', title.group(1))
        # SDL, not an activity restart, sees the rotation, so the surface is the same one.
        self.assertRegex(title.group(1), r'android:configChanges="[^"]*orientation[^"]*screenSize')

    def test_the_presenter_follows_a_rotated_surface(self) -> None:
        """Rotating a title showed its picture on its side and stretched: the swapchain was made
        with the surface's own rotated transform, which the presenter never pre-rotates for, and
        was not rebuilt when SDL reported the window's new size."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        self.assertIn("sci.preTransform     = (VkSurfaceTransformFlagBitsKHR)pre_xform;", source)
        self.assertNotIn("sci.preTransform     = caps.currentTransform;", source)
        self.assertIn("sdl3vk_swap_extent((int)caps.supportedTransforms", source)
        events = re.search(r"#if defined\(__ANDROID__\)\n\s*case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:"
                           r".*?case SDL_EVENT_DISPLAY_ORIENTATION:.*?#endif", source, re.S)
        self.assertIsNotNone(events, "the presenter does not follow SDL's window size events on Android")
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

    def test_the_swapchain_line_is_not_added_to_desktop_output(self) -> None:
        """Every desktop swapchain replacement printed a new line: it is now Android's, and a
        desktop surface's only when its transform is not the identity."""
        source = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        line = re.search(r"#if defined\(__ANDROID__\)\n(?:[^\n]*\n){0,3}?\s*fprintf\(stderr, \"sdl3vk: swapchain %ux%u"
                         r".*?#else\n\s*if \(cur_xform != 1 \|\| pre_xform != cur_xform\)\n\s*fprintf\(stderr, "
                         r"\"sdl3vk: swapchain %ux%u.*?#endif", source, re.S)
        self.assertIsNotNone(line, "the swapchain line is printed on every desktop replacement")

    def test_manifest_requests_no_permissions(self) -> None:
        manifests = sorted(ANDROID.glob("app/src/*/AndroidManifest.xml"))
        # An empty glob (a moved source set) would otherwise pass without reading one manifest.
        self.assertIn(ANDROID / "app" / "src" / "main" / "AndroidManifest.xml", manifests)
        for manifest in manifests:
            text = manifest.read_text(encoding="utf-8")
            self.assertNotIn("uses-permission", text, f"{manifest} asks for a permission")

    def test_a_tv_launcher_entry_comes_with_its_banner(self) -> None:
        """#3843 item 11: Android TV's home screen shows an app by its 320x180 dp banner, and a
        Leanback launcher entry without one is an error. The entry was dropped until TV support
        (#3897) adds the banner with it."""
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            text = manifest.read_text(encoding="utf-8")
            if "android.intent.category.LEANBACK_LAUNCHER" in text:
                self.assertTrue("android:banner=" in text, f"{manifest} has a TV launcher entry without a banner")

    def test_the_activities_have_no_title_bar(self) -> None:
        """The activities show only SDL's surface: the default theme's ActionBar put a separate
        "Nakagawa" title bar, about 270 px tall on a phone, over the top of the player."""
        for manifest in sorted(ANDROID.glob("app/src/*/AndroidManifest.xml")):
            text = manifest.read_text(encoding="utf-8")
            # No activity, in any source set, brings a theme of its own back.
            self.assertNotRegex(text, r'<activity[^>]*android:theme=', f"{manifest} themes an activity")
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
        self.assertLess(broken.index("endProcess(EXIT_NOT_STARTED);\n            return;\n        }"),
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
        self.assertIn("player_host_import_content_uri(", worker)
        self.assertIn("player_font_import_documents(job->fonts, content_import_font_document,", worker)
        self.assertIn("player_host_import_content_uri(", document)
        self.assertEqual(source.count("player_host_import_content_uri("), 2)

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
        probe = "\n".join(imports) + "\nclass SaveProbe {\n" + worker + entry + pool + _SAVE_TREE_PROBE
        with tempfile.TemporaryDirectory(prefix="save-tree-") as directory:
            source = Path(directory) / "SaveProbe.java"
            source.write_text(probe, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", str(source)], check=True, timeout=90)
            subprocess.run([java, "-ea", "-cp", directory, "SaveProbe", directory],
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
        shutdown = main.split("static void content_import_shutdown(void) {", 1)[1].split("\n}", 1)[0]
        self.assertLess(shutdown.index("SDL_DetachThread(thread);"), shutdown.index("SDL_WaitThread("))
        self.assertIn("Closing without waiting for the document", shutdown)
        self.assertIn("player_queue_picked_path(&s_disc_pick, filelist[0]);", main)
        # The font picker's whole list is queued, not its first path alone (#4031).
        self.assertIn("PlayerFontPick *pick = player_font_pick_from_list(filelist);", main)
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
                                   r"String\[\] env, String cwd,\s+String logPath\)")
        # (String, String[], String[], String, String) -> boolean
        self.assertIn('"(Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Ljava/lang/String;"\n'
                      '        "Ljava/lang/String;)Z"', posix)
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
                                      "const uint32_t *upload) {"):]
        present = present[:present.index("\n}\n")]
        self.assertIn("Sdl3VkPresentPlan plan = sdl3vk_window_plan(showw, showh, dw, dh);", present)
        self.assertNotIn("sdl3vk_present_plan(", present)
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        pause = gui[gui.index("static int gui_pause_compose_base(int w, int h, SDL_PixelFormat format) {"):]
        pause = pause[:pause.index("\n}\n")]
        self.assertIn("sdl3vk_present_plan_inset(sdl3vk_present_scaling(), PSP_W, PSP_H, w, h,\n"
                      "                                                               "
                      "sdl3vk_present_inset(w, h), INT32_MAX)", pause)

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
        self.assertEqual(statements[0], "(void)nk_platform_android_import_environment(SDL_GetAndroidJNIEnv());")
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
        # The project fonts the APK unpacks to <files>/font, for a direct launch (#4012).
        self.assertEqual(statements[3], "set_project_font_default();")
        self.assertEqual(statements[4], '(void)nk_platform_host_startup("nakagawa-title");')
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

    def test_the_app_version_is_the_players(self) -> None:
        gradle = self._gradle()
        self.assertIn('val playerVersionHeader = File(repoRoot, "src/player/ui/player_ui_nk.h")', gradle)
        self.assertRegex(gradle, r"(?m)^val playerVersion: String = playerVersionFrom\(playerVersionHeader\.readText\(\), ")
        self.assertRegex(gradle, r"(?m)^\s*versionName = playerVersion$")
        self.assertRegex(gradle, r"(?m)^\s*versionCode = androidVersionCode\(playerVersion\)$")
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
        app with games, and it keeps TitleActivity's landscape on a large screen, where Android 16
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
        self.assertEqual(application.get(f"{ANDROID_NS}label"), "@string/app_name")
        self.assertEqual(application.get(f"{ANDROID_NS}description"), "@string/app_description")
        strings = self._strings()
        description = strings.get("app_description", "")
        self.assertRegex(description, r"^[^.!?]+\.$", "Use one sentence for the app description")
        for fact in ("PSP games you own", "no game data", "Experimental on Android"):
            self.assertIn(fact, description)
        for name, text in strings.items():
            self.assertNotRegex(text, r"(?i)\b(sony|playstation)\b", name)

    def test_settings_name_the_app_in_full_and_the_launcher_shortly(self) -> None:
        """Owner decision 2026-12-08: Settings > Apps and the package installer, which read the
        application's label, say "Nakagawa Recomp"; the launcher, which reads the launcher
        activity's label, keeps "Nakagawa" under the icon."""
        strings = self._strings()

        def label(element: Any) -> str:
            reference = element.get(f"{ANDROID_NS}label")
            self.assertIsNotNone(reference)
            match = re.fullmatch(r"@string/([a-z0-9_]+)", reference)
            self.assertIsNotNone(match, reference)
            assert match is not None
            return strings[match.group(1)]

        application = self._application()
        self.assertEqual(label(application), "Nakagawa Recomp")
        launchers = [activity for activity in application.findall("activity")
                     if any(category.get(f"{ANDROID_NS}name") == "android.intent.category.LAUNCHER"
                            for category in activity.iter("category"))]
        self.assertEqual(len(launchers), 1)
        self.assertEqual(label(launchers[0]), "Nakagawa")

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

    def test_no_workflow_holds_a_signing_setting(self) -> None:
        """The APK signing key is the owner's and stays off CI (#4004): no workflow names a signing
        setting, a keystore or apksigner's sign command."""
        for workflow in sorted((ROOT / ".github" / "workflows").glob("*.yml")):
            text = workflow.read_text(encoding="utf-8")
            with self.subTest(workflow=workflow.name):
                self.assertNotRegex(text, r"nk\.signing\.|NK_ANDROID_SIGNING_|(?i:keystore)|apksigner\s+sign")


# The device scratch folder, kept out of literals: the publication audit reads a literal
# temporary-folder path as a local path.
SCRATCH = runner.DEVICE_SCRATCH_ROOT
DEVICE = f"{SCRATCH}/nk-test"


class AndroidDeviceTestRunnerTests(unittest.TestCase):
    """tools/android_test_runner.py, the CTest emulator that runs the native tests on a device."""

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
        # src/rt/sr_coro.c does not build on macOS (ELF-only assembly, no _XOPEN_SOURCE for
        # Apple's ucontext), so neither coroutine target may be defined there.
        self.assertRegex(cmake, r"if\(NOT APPLE\)\n\s*add_executable\(test_sr_coro ")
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
        self.assertRegex(help_text, r"--target \{host,android\}")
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
    import nk_cli  # noqa: PLC0415

    bin_dir = root / "toolchains" / "llvm" / "prebuilt" / nk_cli._android_ndk_host_tag() / "bin"
    bin_dir.mkdir(parents=True)
    (bin_dir / f"aarch64-linux-android{nk_cli.ANDROID_TITLE_API}-clang").write_text("", encoding="ascii")
    return root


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
        self.assertIn(f"minSdk = {self.nk_cli.ANDROID_TITLE_API}", gradle)

    def test_the_player_knows_every_refusal_and_names_the_pinned_ndk(self) -> None:
        # The player's Build for Android dialog reads the code a refusal starts with: its
        # table is exactly the ANDROID_* codes nk_cli.py refuses an export with, and its NDK
        # screen names the version discovery accepts.
        cli = (ROOT / "tools" / "nk_cli.py").read_text(encoding="utf-8")
        refusals = set(re.findall(r'f?"(ANDROID_[A-Z0-9_]+): ', cli))
        refusals.discard("ANDROID_EXPORT")  # the success line, not a refusal
        refusals.discard("ANDROID_EXPORT_ENV")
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
        # The result card sends the export to the folder the app's launcher imports from.
        launcher = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                    "nakagawa" / "LauncherActivity.java").read_text(encoding="utf-8")
        self.assertIn('getExternalFilesDir("package-import")', launcher)
        gradle = (ANDROID / "app" / "build.gradle.kts").read_text(encoding="utf-8")
        self.assertIn('applicationId = "io.github.jstar269.nakagawa"', gradle)
        steps = re.search(r"#define NK_UI_EN_REMOVE_ANDROID_STEPS (.*)", text)
        assert steps is not None
        self.assertIn("Android/data/io.github.jstar269.nakagawa/files/package-import/", steps.group(1))

    def test_an_export_builds_only_the_stock_package(self) -> None:
        stock = mock.Mock(enhancement_package=None, experimental_60hz=False,
                          code_hook_package=None, ace_cull=False)
        self.nk_cli._refuse_android_export_variants(stock)
        for name, value in (("enhancement_package", Path("p.json")), ("experimental_60hz", True),
                            ("code_hook_package", Path("h.json")), ("ace_cull", True)):
            args = mock.Mock(enhancement_package=None, experimental_60hz=False,
                             code_hook_package=None, ace_cull=False)
            setattr(args, name, value)
            with self.subTest(option=name), self.assertRaises(self.nk_cli.PackageBuildError) as caught:
                self.nk_cli._refuse_android_export_variants(args)
            self.assertIn("ANDROID_EXPORT_STOCK_ONLY", str(caught.exception))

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
        export.mkdir(parents=True)
        (export / "marker").write_text("android", encoding="ascii")
        backup = self.nk_cli._swap_in_package_folder(self._staging("android-new"), export, cache)
        self.assertIsNotNone(backup)
        self.assertNotEqual(self.nk_cli._swap_backup_prefix(host),
                            self.nk_cli._swap_backup_prefix(export))
        self.assertIsNone(self.nk_cli._restore_interrupted_swap(host, cache))
        self.assertFalse(host.exists())
        # The PC's own interrupted swap is restored, and only into the PC's folder.
        host.mkdir(parents=True)
        (host / "marker").write_text("pc", encoding="ascii")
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
        self.assertEqual(written, [self.user, self.nk_cli.android_export_root(self.user, "ULUS99998")])
        self.assertIn("ANDROID_EXPORT:", reporter.log.call_args.args[0])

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
        _fake_ndk(sdk / "ndk" / self.nk_cli.ANDROID_NDK_VERSION)
        clang = self.nk_cli._resolve_android_ndk_clang(None, {"ANDROID_HOME": str(sdk)})
        self.assertEqual(clang.name, f"aarch64-linux-android{self.nk_cli.ANDROID_TITLE_API}-clang")
        self.assertTrue(clang.is_relative_to(sdk / "ndk" / self.nk_cli.ANDROID_NDK_VERSION))
        # ANDROID_NDK_HOME comes first; an explicit folder is used as it is, any version.
        other = _fake_ndk(self.root / "ndk-other")
        self.assertTrue(self.nk_cli._resolve_android_ndk_clang(
            None, {"ANDROID_HOME": str(sdk), "ANDROID_NDK_HOME": str(other)}).is_relative_to(other))
        self.assertTrue(self.nk_cli._resolve_android_ndk_clang(other, {}).is_relative_to(other))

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

    def test_the_environment_names_the_ndk_the_apk_sdl3_and_only_sdl_headers(self) -> None:
        sdk = self.root / "sdk"
        _fake_ndk(sdk / "ndk" / self.nk_cli.ANDROID_NDK_VERSION)
        include = self._host_include()
        apk = _fake_apk(self.root / "app.apk", {self.nk_cli.ANDROID_APK_SDL3_MEMBER: _arm64_library()})
        environ = {"ANDROID_HOME": str(sdk), "SDL3_DIR": str(include.parent), "PATH": ""}
        args = mock.Mock(android_ndk=None, android_apk=apk)
        overrides = self.nk_cli._android_export_environment(args, self.user, environ)
        self.assertTrue(overrides["CC"].endswith(f"aarch64-linux-android{self.nk_cli.ANDROID_TITLE_API}-clang"))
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
                mock.patch.object(self.nk_cli, "_SYSTEM_INCLUDE_DIRS", ()):
            self.nk_cli._android_export_environment(args, self.user, {"ANDROID_HOME": str(sdk), "PATH": ""})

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

    def test_the_overrides_last_only_for_the_build(self) -> None:
        name = "NK_ANDROID_EXPORT_TEST_VALUE"
        with mock.patch.dict(os.environ, {name: "before"}):
            with self.nk_cli._environment_overrides({name: "during", name + "_NEW": "x"}):
                self.assertEqual(os.environ[name], "during")
            self.assertEqual(os.environ[name], "before")
            self.assertNotIn(name + "_NEW", os.environ)

    def _command_args(self, **overrides: Any) -> mock.Mock:
        """A build-package command line, as argparse hands it to cmd_build_package."""
        args = mock.Mock(
            disc_id="ULUS99998", user_data_root=self.user, target="android",
            enhancement_package=None, experimental_60hz=False, code_hook_package=None,
            ace_cull=False, build_speed=None, progress_json=None, log_file=None,
            register_local_compatibility_record=False, android_ndk=None, android_apk=None,
            aot_stage_dir=None)
        for name, value in overrides.items():
            setattr(args, name, value)
        return args

    def test_an_export_refuses_the_variants_through_the_command(self) -> None:
        """The command itself refuses an enhanced or Ace export with ANDROID_EXPORT_STOCK_ONLY,
        and only a build for Android on another host is held to that rule."""
        import title_codegen_plan as plan  # noqa: PLC0415

        with mock.patch.object(plan.sys, "platform", "linux"):
            for name, value in (("enhancement_package", Path("package.json")),
                                ("experimental_60hz", True),
                                ("code_hook_package", Path("hook.json")),
                                ("ace_cull", True)):
                with self.subTest(option=name):
                    stderr = io.StringIO()
                    with contextlib.redirect_stderr(stderr):
                        status = self.nk_cli.cmd_build_package(self._command_args(**{name: value}))
                    self.assertNotEqual(status, 0)
                    self.assertIn("ANDROID_EXPORT_STOCK_ONLY", stderr.getvalue())
            stderr = io.StringIO()
            with contextlib.redirect_stderr(stderr):
                status = self.nk_cli.cmd_build_package(
                    self._command_args(target="host", ace_cull=True))
        # The PC's own route keeps its variants: no Android refusal or requirement reaches it.
        self.assertNotEqual(status, 0)
        self.assertNotIn("ANDROID_EXPORT_STOCK_ONLY", stderr.getvalue())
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

    def test_a_configured_toolchain_and_sdl3_are_used_as_given(self) -> None:
        """The developer route: CC, ANDROID_SDL3_INCLUDE and ANDROID_SDL3_LIBDIR set in the
        environment are used, and nothing is copied over them."""
        headers = self.root / "android-headers"
        (headers / "SDL3").mkdir(parents=True)
        (headers / "SDL3" / "SDL_version.h").write_text("#define SDL_MAJOR_VERSION 3\n",
                                                         encoding="ascii")
        libdir = self.root / "apk-libs"
        libdir.mkdir()
        (libdir / "libSDL3.so").write_bytes(b"\x7fELF synthetic")
        environ = {"CC": str(self.root / "aarch64-linux-android29-clang"),
                   "ANDROID_SDL3_INCLUDE": str(headers),
                   "ANDROID_SDL3_LIBDIR": str(libdir)}
        with mock.patch.object(self.nk_cli.package_cache, "compiler_target",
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


class AndroidExportArchiveTests(unittest.TestCase):
    """#4212 slice 1: the PC Android export also writes one archive beside its two folders."""

    DISC = "ULUS99998"
    # Synthetic local-path pieces, joined at run time so that this source file itself holds
    # none of the local-path shapes the publication audit (tools/publish_audit.py) refuses.
    HOME = "/" + "home"
    USERS = "Us" + "ers"
    TMP = "/" + "tmp"

    def setUp(self) -> None:
        import nk_cli  # noqa: PLC0415

        self.nk_cli = nk_cli
        temporary = tempfile.TemporaryDirectory(prefix="nk-android-archive-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.export = self.root / "exports" / "android" / self.DISC

    def _folder_files(self, export: Path) -> dict[str, bytes]:
        archive_name = f"{self.DISC}.nkandroid"
        return {
            path.relative_to(export).as_posix(): path.read_bytes()
            for path in sorted(export.rglob("*"))
            if path.is_file() and path.name != archive_name
        }

    def _invented_tree(self, export: Path | None = None, *,
                       mtime: int | None = None) -> dict[str, bytes]:
        export = export or self.export
        package = export / "packages" / self.DISC
        (package / "modules").mkdir(parents=True)
        (package / "package.json").write_bytes(b'{"schema_version": 3}\n')
        (package / "modules" / "game.prx").write_bytes(b"invented module\x00\x01")
        identity = export / "title-input-identities" / self.DISC
        identity.mkdir(parents=True)
        (identity / "title-input-identity.json").write_bytes(self._identity_record())
        self._complete_package(package)
        if mtime is not None:
            for path in export.rglob("*"):
                if path.is_file():
                    os.utime(path, (mtime, mtime))
        return self._folder_files(export)

    def _valid_identity(self) -> dict[str, Any]:
        return self.nk_cli.package_cache.build_title_input_identity(
            manifest={"id": "synthetic", "schema_version": 1},
            executable_name="EBOOT.BIN",
            executable_sha256="a" * 64,
            modules=[],
            disc_id=self.DISC,
            region="NA",
        )

    def _identity_record(self, identity: Mapping[str, Any] | None = None) -> bytes:
        """The identity record exactly as the build writes it."""
        package_cache = self.nk_cli.package_cache
        normalized = package_cache.validate_title_input_identity(
            dict(identity or self._valid_identity()))
        return package_cache.canonical_json(normalized).encode("utf-8")

    def _archive_key(self, identity: Mapping[str, Any] | None = None) -> dict[str, Any]:
        """A real cache key for the invented package, bound to its title identity."""
        return self.nk_cli.package_cache.build_cache_key(
            input_hashes={"manifest": {"sha256": "1" * 64}, "executable": {"sha256": "a" * 64},
                          "modules": [], "psp_header": None},
            title_input_identity=identity or self._valid_identity(),
            codegen_options={"profile": "none"},
            analyzer_sha256="3" * 64, codegen_sha256="4" * 64, compiler="clang:test",
            target="aarch64-linux-android", runtime_source_digest="5" * 64,
        )

    def _complete_package(self, package: Path) -> Path:
        """Write the package's completion manifest with the build's own writer."""
        return self.nk_cli.package_cache.write_completion_manifest(
            package, self._archive_key(), title_input_identity=self._valid_identity())

    def _write_raw_archive(self, entries: tuple[Any, ...]) -> Path:
        path = self.root / "raw.nkandroid"
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")
            with zipfile.ZipFile(path, "w") as archive:
                for entry in entries:
                    if isinstance(entry, zipfile.ZipInfo):
                        archive.writestr(entry, b"entry bytes")
                    else:
                        name, data = entry
                        info = zipfile.ZipInfo(name, date_time=(1980, 1, 1, 0, 0, 0))
                        info.compress_type = zipfile.ZIP_STORED
                        info.create_system = 0
                        info.external_attr = 0x20
                        archive.writestr(info, data)
        return path

    def _base_entries(self) -> list[tuple[str, bytes]]:
        return [
            (f"packages/{self.DISC}/package.json", b"{}"),
            (f"title-input-identities/{self.DISC}/title-input-identity.json", b"{}"),
        ]

    def _assert_refused(self, entries: tuple[Any, ...], expected: str,
                        **kwargs: int) -> None:
        path = self._write_raw_archive(entries)
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.read_android_export_archive(path, self.DISC, **kwargs)
        self.assertIn(expected, str(caught.exception))

    def test_round_trip_gives_back_the_same_files_and_bytes(self) -> None:
        expected = self._invented_tree()
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertEqual(archive_path, self.export / f"{self.DISC}.nkandroid")
        self.assertTrue(archive_path.is_file())
        files = self.nk_cli.read_android_export_archive(archive_path, self.DISC)
        self.assertEqual(files, expected)
        for name, data in expected.items():
            self.assertEqual(files[name], data)

    def test_two_exports_of_the_same_build_are_byte_identical(self) -> None:
        first_export = self.root / "first" / "exports" / "android" / self.DISC
        second_export = self.root / "second" / "exports" / "android" / self.DISC
        expected = self._invented_tree(first_export, mtime=1_000_000_000)
        self._invented_tree(second_export, mtime=1_700_000_000)
        first = self.nk_cli.write_android_export_archive(first_export, self.DISC)
        second = self.nk_cli.write_android_export_archive(second_export, self.DISC)
        data = first.read_bytes()
        self.assertEqual(data, second.read_bytes())
        self.assertNotIn(str(self.root).encode("utf-8"), data)
        with zipfile.ZipFile(first) as archive:
            infos = archive.infolist()
        self.assertEqual([info.filename for info in infos], sorted(expected))
        for info in infos:
            self.assertEqual(info.date_time, (1980, 1, 1, 0, 0, 0))
            self.assertEqual(info.compress_type, zipfile.ZIP_STORED)
            self.assertEqual(info.create_system, 0)

    def test_rejects_an_entry_outside_the_two_folders(self) -> None:
        entries = tuple(self._base_entries() + [("other/file.txt", b"x")])
        self._assert_refused(entries, "outside the two expected folders")

    def test_rejects_an_absolute_entry_path(self) -> None:
        for name in (f"/packages/{self.DISC}/abs.txt",
                     f"C:/packages/{self.DISC}/abs.txt"):
            with self.subTest(name=name):
                entries = tuple(self._base_entries() + [(name, b"x")])
                self._assert_refused(entries, "absolute path")

    def test_rejects_a_parent_traversal_entry(self) -> None:
        entries = tuple(self._base_entries() + [
            (f"packages/{self.DISC}/../evil.txt", b"x")])
        self._assert_refused(entries, "leaves the export folder")

    def test_rejects_a_link_entry(self) -> None:
        link = zipfile.ZipInfo(f"packages/{self.DISC}/link",
                               date_time=(1980, 1, 1, 0, 0, 0))
        link.create_system = 3
        link.external_attr = (stat.S_IFLNK | 0o777) << 16
        self._assert_refused(tuple(self._base_entries()) + (link,),
                             "is a link, not a regular file")

    def test_rejects_other_non_regular_entries(self) -> None:
        folder = zipfile.ZipInfo(f"packages/{self.DISC}/folder/",
                                 date_time=(1980, 1, 1, 0, 0, 0))
        folder.create_system = 3
        folder.external_attr = (stat.S_IFDIR | 0o755) << 16
        self._assert_refused(tuple(self._base_entries()) + (folder,),
                             "is a folder, not a regular file")
        fifo = zipfile.ZipInfo(f"packages/{self.DISC}/fifo",
                               date_time=(1980, 1, 1, 0, 0, 0))
        fifo.create_system = 3
        fifo.external_attr = (stat.S_IFIFO | 0o600) << 16
        self._assert_refused(tuple(self._base_entries()) + (fifo,),
                             "is not a regular file")

    def test_rejects_a_duplicate_entry_name(self) -> None:
        entries = self._base_entries()
        entries.append((f"packages/{self.DISC}/package.json", b"again"))
        self._assert_refused(tuple(entries), "appears more than once")

    def test_rejects_a_name_differing_only_by_case(self) -> None:
        entries = self._base_entries()
        entries.append((f"packages/{self.DISC}/PACKAGE.JSON", b"again"))
        self._assert_refused(tuple(entries), "differs only by letter case")

    def test_rejects_an_entry_over_the_size_bound(self) -> None:
        entries = self._base_entries()
        entries.append((f"packages/{self.DISC}/big.bin", b"x" * 16))
        self._assert_refused(tuple(entries), "larger than the 8 bytes limit",
                             max_entry_bytes=8, max_total_bytes=1024)

    def test_rejects_a_total_over_the_size_bound(self) -> None:
        entries = self._base_entries()
        entries.append((f"packages/{self.DISC}/more.bin", b"12345"))
        self._assert_refused(tuple(entries), "total limit",
                             max_entry_bytes=8, max_total_bytes=6)

    def test_rejects_a_truncated_archive(self) -> None:
        self._invented_tree()
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        raw = archive_path.read_bytes()
        archive_path.write_bytes(raw[: len(raw) // 2])
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.read_android_export_archive(archive_path, self.DISC)
        self.assertIn("incomplete or damaged", str(caught.exception))

    def test_a_failure_midway_leaves_no_new_archive_and_keeps_the_earlier_one(self) -> None:
        self._invented_tree()
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        original_writestr = zipfile.ZipFile.writestr

        def fail_second(zip_file: zipfile.ZipFile, info: Any, data: bytes) -> Any:
            fail_second.calls += 1  # type: ignore[attr-defined]
            if fail_second.calls == 2:  # type: ignore[attr-defined]
                raise OSError("simulated disk full midway")
            return original_writestr(zip_file, info, data)

        fail_second.calls = 0  # type: ignore[attr-defined]
        with mock.patch.object(zipfile.ZipFile, "writestr", fail_second):
            with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("simulated disk full midway", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        prefix = f".{self.DISC}.nkandroid."
        self.assertEqual(
            [path.name for path in self.export.iterdir() if path.name.startswith(prefix)], [])
        fresh = self.root / "fresh" / "exports" / "android" / self.DISC
        self._invented_tree(fresh)
        fail_second.calls = 0  # type: ignore[attr-defined]
        with mock.patch.object(zipfile.ZipFile, "writestr", fail_second):
            with self.assertRaises(self.nk_cli.AndroidArchiveError):
                self.nk_cli.write_android_export_archive(fresh, self.DISC)
        self.assertEqual(sorted(path.name for path in fresh.iterdir()),
                         ["packages", "title-input-identities"])

    def test_two_folder_output_is_unchanged_with_and_without_the_option(self) -> None:
        identity = self._valid_identity()
        plain_user = self.root / "plain-user"
        archive_user = self.root / "archive-user"
        plain_export = self.nk_cli.android_export_root(plain_user, self.DISC)
        archive_export = self.nk_cli.android_export_root(archive_user, self.DISC)
        self._invented_tree(plain_export)
        self._invented_tree(archive_export)
        for user_root, export_root, write_archive in (
            (plain_user, plain_export, False),
            (archive_user, archive_export, True),
        ):
            reporter = mock.Mock(is_json_stdout=True)
            self.nk_cli._record_title_input_identity(
                user_root, identity, export_root / "packages" / self.DISC, reporter,
                write_archive=write_archive)
            message = reporter.log.call_args.args[0]
            self.assertIn("ANDROID_EXPORT:", message)
            archive_name = f"{self.DISC}.nkandroid"
            if write_archive:
                self.assertIn(archive_name, message)
                self.assertIn("holds the same two folders in one file", message)
                self.assertIn("still there", message)
                self.assertIn("cannot open this file yet.", message)
            else:
                self.assertNotIn(archive_name, message)
        self.assertEqual(self._folder_files(plain_export), self._folder_files(archive_export))
        self.assertFalse((plain_export / f"{self.DISC}.nkandroid").exists())
        archive_path = archive_export / f"{self.DISC}.nkandroid"
        self.assertTrue(archive_path.is_file())
        files = self.nk_cli.read_android_export_archive(archive_path, self.DISC)
        self.assertEqual(files, self._folder_files(archive_export))
        self.assertIn(f"packages/{self.DISC}/package.json", files)
        self.assertIn(f"title-input-identities/{self.DISC}/title-input-identity.json", files)

    def _check_cache_reuse(self, user_root: Path, *, android_archive: bool,
                           fail_archive: bool = False,
                           reporter: mock.Mock | None = None) -> tuple[int, mock.Mock, Path]:
        disc = self.DISC
        export = self.nk_cli.android_export_root(user_root, disc)
        target = export / "packages" / disc
        target.mkdir(parents=True)
        (target / "package.json").write_bytes(b'{"schema_version": 3}\n')
        self._complete_package(target)
        cache_dir = user_root / "cache" / "packages" / disc
        identity = self._valid_identity()
        key = self._archive_key()
        args = types.SimpleNamespace(
            target="android", android_archive=android_archive,
            enhancement_package=None, experimental_60hz=False,
            code_hook_package=None, ace_cull=False, instruction_trace=False,
        )
        reporter = reporter or mock.Mock(is_json_stdout=True)
        state = types.SimpleNamespace(
            actual_hash="a" * 64, args=args, cache_dir=cache_dir, cached_header=None,
            disc_id=disc, entry={"title_id": "synthetic"}, manifest={},
            manifest_cache_path=self.root / "manifest.json", module_dir=None,
            reporter=reporter, stage_observer=None, title_input_identity=identity,
            user_root=user_root,
        )
        patches = [
            mock.patch.object(self.nk_cli, "_android_export_build", return_value=True),
            mock.patch.object(self.nk_cli, "_select_enhancement_package",
                              return_value=(None, user_root / "packages" / disc)),
            mock.patch.object(self.nk_cli, "_select_code_hook_package", return_value=None),
            mock.patch.object(self.nk_cli, "_stack_code_hook_package",
                              return_value=(None, None, user_root / "packages" / disc)),
            mock.patch.object(self.nk_cli, "_current_package_cache_key", return_value=key),
            mock.patch.object(self.nk_cli.package_cache, "package_cache_key",
                              return_value={"previous": "key"}),
            mock.patch.object(self.nk_cli.package_cache, "compare_cache_keys",
                              return_value=mock.Mock(action="reuse", reasons=[])),
            mock.patch.object(self.nk_cli.package_cache, "validate_package_cache",
                              return_value=(True, "ok")),
            mock.patch.object(self.nk_cli.package_cache, "package_manifest_schema_version",
                              return_value=3),
            mock.patch.object(self.nk_cli, "_prune_package_cache"),
        ]
        if fail_archive:
            patches.append(mock.patch.object(
                self.nk_cli, "write_android_export_archive",
                side_effect=self.nk_cli.AndroidArchiveError("simulated archive failure")))
        with contextlib.ExitStack() as stack:
            for patch in patches:
                stack.enter_context(patch)
            status = self.nk_cli._package_cache_check(state)
        return status, reporter, export

    def test_cache_reuse_writes_archive_only_with_the_flag(self) -> None:
        for flag, expected in ((False, False), (True, True)):
            with self.subTest(android_archive=flag):
                status, reporter, export = self._check_cache_reuse(
                    self.root / f"reuse-{flag}", android_archive=flag)
                self.assertEqual(status, 0)
                archive = export / f"{self.DISC}.nkandroid"
                self.assertEqual(archive.is_file(), expected)
                if expected:
                    files = self.nk_cli.read_android_export_archive(archive, self.DISC)
                    self.assertIn(f"packages/{self.DISC}/package.json", files)
                    self.assertIn(
                        f"title-input-identities/{self.DISC}/title-input-identity.json", files)
                    self.assertTrue(any(archive.name in call.args[0]
                                        for call in reporter.log.call_args_list))

    def test_a_failed_archive_stops_cache_reuse_before_any_pass_report(self) -> None:
        reporter = mock.Mock(is_json_stdout=True)
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self._check_cache_reuse(self.root / "reuse-fail", android_archive=True,
                                    fail_archive=True, reporter=reporter)
        self.assertIn("simulated archive failure", str(caught.exception))
        self.assertEqual(reporter.report.call_args_list, [])
        reporter.log.assert_not_called()

    def _promote_export(self, user_root: Path, *,
                        android_archive: bool) -> tuple[int, mock.Mock, Path]:
        disc = self.DISC
        export = self.nk_cli.android_export_root(user_root, disc)
        target = export / "packages" / disc
        # As in every real build, the build folder is in the data folder (the cache entry's).
        build_dir = user_root / f"build-{user_root.name}"
        build_dir.mkdir(parents=True)
        (build_dir / "package.json").write_text('{"schema_version": 3}\n', encoding="utf-8")
        args = types.SimpleNamespace(
            target="android", android_archive=android_archive,
            enhancement_package=None, experimental_60hz=False,
            code_hook_package=None, ace_cull=False, instruction_trace=False,
            aot_stage_result={},
        )
        reporter = mock.Mock(is_json_stdout=True)
        state = types.SimpleNamespace(
            args=args, build_dir=build_dir, cache_dir=user_root / "cache" / "packages" / disc,
            cache_key=self._archive_key(),
            disc_id=disc, entry_root=None, native_only=False, package_started=0.0,
            reporter=reporter, stage_observer=None, target_dir=target,
            title_input_identity=self._valid_identity(), user_root=user_root,
            reuse_cache_stage=False, cache_stage_planner_accepted=False,
        )

        def fake_copy(_build: Path, staging: Path, _dest: Path, _needed: int) -> None:
            # Like the real copy, the staged package carries its completion manifest: the
            # archive is bound to the manifest the staging validation accepts (#4212).
            staging.mkdir(parents=True, exist_ok=True)
            (staging / "package.json").write_bytes(b'{"schema_version": 3}\n')
            self._complete_package(staging)

        def fake_swap(_staging: Path, destination: Path, _cache: Path) -> None:
            destination.mkdir(parents=True, exist_ok=True)
            (destination / "package.json").write_bytes(b'{"schema_version": 3}\n')
            self._complete_package(destination)

        with mock.patch.object(self.nk_cli, "_copy_package_tree_with_space_diagnostics",
                               side_effect=fake_copy), \
                mock.patch.object(self.nk_cli.package_cache, "validate_package_cache",
                                  return_value=(True, "ok")), \
                mock.patch.object(self.nk_cli, "_swap_in_package_folder",
                                  side_effect=fake_swap), \
                mock.patch.object(self.nk_cli, "_prune_package_cache"):
            status = self.nk_cli._package_promote(state)
        return status, reporter, export

    def test_promotion_writes_archive_only_with_the_flag(self) -> None:
        for flag, expected in ((False, False), (True, True)):
            with self.subTest(android_archive=flag):
                status, reporter, export = self._promote_export(
                    self.root / f"promote-{flag}", android_archive=flag)
                self.assertEqual(status, 0)
                archive = export / f"{self.DISC}.nkandroid"
                self.assertEqual(archive.is_file(), expected)
                if expected:
                    files = self.nk_cli.read_android_export_archive(archive, self.DISC)
                    self.assertEqual(files[f"packages/{self.DISC}/package.json"],
                                     b'{"schema_version": 3}\n')
                    self.assertIn(
                        f"title-input-identities/{self.DISC}/title-input-identity.json", files)
                    self.assertTrue(any(archive.name in call.args[0]
                                        for call in reporter.log.call_args_list))

    def _archive_inventory(self, package: Path) -> bytes:
        return self._complete_package(package).read_bytes()

    def _reuse_package(self, user_root: Path, reporter: mock.Mock) -> int:
        disc = self.DISC
        target = self.nk_cli.android_export_root(user_root, disc) / "packages" / disc
        args = types.SimpleNamespace(
            target="android", android_archive=True, enhancement_package=None,
            experimental_60hz=False, code_hook_package=None, ace_cull=False,
            instruction_trace=False,
        )
        key = self._archive_key()
        state = types.SimpleNamespace(
            actual_hash="a" * 64, args=args, cache_dir=user_root / "cache" / "packages" / disc,
            cached_header=None, disc_id=disc, entry={"title_id": "synthetic"}, manifest={},
            manifest_cache_path=self.root / "manifest.json", module_dir=None,
            reporter=reporter, stage_observer=None, title_input_identity=self._valid_identity(),
            user_root=user_root,
        )
        with mock.patch.object(self.nk_cli, "_android_export_build", return_value=True), \
                mock.patch.object(self.nk_cli, "_select_enhancement_package",
                                  return_value=(None, user_root / "packages" / disc)), \
                mock.patch.object(self.nk_cli, "_select_code_hook_package", return_value=None), \
                mock.patch.object(self.nk_cli, "_stack_code_hook_package",
                                  return_value=(None, None, user_root / "packages" / disc)), \
                mock.patch.object(self.nk_cli, "_current_package_cache_key", return_value=key), \
                mock.patch.object(self.nk_cli.package_cache, "package_cache_key",
                                  return_value={"previous": "key"}), \
                mock.patch.object(self.nk_cli.package_cache, "compare_cache_keys",
                                  return_value=mock.Mock(action="reuse", reasons=[])), \
                mock.patch.object(self.nk_cli.package_cache, "validate_package_cache",
                                  return_value=(True, "ok")), \
                mock.patch.object(self.nk_cli.package_cache, "package_manifest_schema_version",
                                  return_value=3), \
                mock.patch.object(self.nk_cli, "_prune_package_cache"):
            status = self.nk_cli._package_cache_check(state)
        assert target.is_dir()
        return status

    def test_an_unreadable_package_folder_stops_cache_reuse_and_keeps_the_old_archive(
        self,
    ) -> None:
        user_root = self.root / "scan-failure"
        export = self.nk_cli.android_export_root(user_root, self.DISC)
        package = export / "packages" / self.DISC
        (package / "assets").mkdir(parents=True)
        (package / "package.json").write_bytes(b'{"schema_version": 3}\n')
        (package / "assets" / "nested.bin").write_bytes(b"nested payload")
        self._archive_inventory(package)
        identity = export / "title-input-identities" / self.DISC
        identity.mkdir(parents=True)
        (identity / "title-input-identity.json").write_bytes(self._identity_record())
        self.nk_cli.write_android_export_archive(export, self.DISC)
        archive_path = self.nk_cli.android_export_archive_path(export, self.DISC)
        earlier = archive_path.read_bytes()
        reporter = mock.Mock(is_json_stdout=True)
        real_scandir = os.scandir

        def fail_assets(path: Any):
            if Path(path) == package / "assets":
                raise PermissionError("simulated scan I/O failure")
            return real_scandir(path)

        with mock.patch.object(os, "scandir", side_effect=fail_assets):
            with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                self._reuse_package(user_root, reporter)
        self.assertIn("cannot be read", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertEqual(reporter.report.call_args_list, [])
        reporter.log.assert_not_called()
        self.assertEqual(list(export.glob("*.tmp")), [])

    def test_an_unreadable_extra_package_folder_propagates_the_traversal_error(
        self,
    ) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        (package / "extra").mkdir()
        (package / "extra" / "hidden.bin").write_bytes(b"hidden")
        self._archive_inventory(package)
        self.nk_cli.write_android_export_archive(self.export, self.DISC)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        real_scandir = os.scandir

        def fail_extra(path: Any):
            if Path(path) == package / "extra":
                raise PermissionError("simulated scan I/O failure")
            return real_scandir(path)

        with mock.patch.object(os, "scandir", side_effect=fail_extra):
            with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("cannot be read", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)

    def test_archive_refuses_a_package_that_differs_from_the_manifest_inventory(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        (package / "assets").mkdir()
        (package / "assets" / "nested.bin").write_bytes(b"nested payload")
        self._archive_inventory(package)
        self.nk_cli.write_android_export_archive(self.export, self.DISC)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        (package / "assets" / "nested.bin").unlink()
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("inventory", str(caught.exception))
        self.assertIn("missing", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertEqual(list(self.export.glob("*.tmp")), [])

    @unittest.skipUnless(os.name == "nt", "Windows directory junctions are Windows-only")
    def test_a_real_windows_junction_is_refused_before_archiving(self) -> None:
        import _winapi  # noqa: PLC0415

        self._invented_tree()
        package = self.export / "packages" / self.DISC
        identity = self.export / "title-input-identities" / self.DISC
        self.nk_cli.write_android_export_archive(self.export, self.DISC)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        outside = self.root / "outside-junction"
        outside.mkdir()
        (outside / "marker.txt").write_bytes(b"synthetic outside marker")
        junction = identity / "junction"
        _winapi.CreateJunction(str(outside), str(junction))
        self.addCleanup(lambda: junction.rmdir() if junction.is_junction() else None)
        reporter = mock.Mock(is_json_stdout=True)
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli._record_title_input_identity(
                self.root, self._valid_identity(), package, reporter, write_archive=True)
        self.assertIn("junction", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertEqual(reporter.log.call_args_list, [])
        self.assertEqual(list(self.export.glob("*.tmp")), [])

    def test_the_identity_folder_archives_only_the_expected_identity_record(self) -> None:
        expected = self._invented_tree()
        identity = self.export / "title-input-identities" / self.DISC
        (identity / "notes.txt").write_bytes(b"not part of the identity record")
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        files = self.nk_cli.read_android_export_archive(archive_path, self.DISC)
        self.assertEqual(set(files), set(expected))
        self.assertNotIn(f"title-input-identities/{self.DISC}/notes.txt", files)

    def test_a_file_changed_during_writing_is_refused_before_publication(self) -> None:
        # The per-entry limit is the largest file of the export (its completion manifest), so
        # package.json grown one byte past it is refused for growth, not for its first size.
        limit = max(len(data) for data in self._invented_tree().values())
        package_json = self.export / "packages" / self.DISC / "package.json"
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        original = package_json.read_bytes()
        original_writestr = zipfile.ZipFile.writestr
        written_sizes: list[int] = []

        def shrink_later(zip_file: zipfile.ZipFile, info: Any, data: bytes) -> Any:
            written_sizes.append(len(data))
            if info.filename.endswith("game.prx"):
                package_json.write_bytes(b"")
            return original_writestr(zip_file, info, data)

        with mock.patch.object(zipfile.ZipFile, "writestr", shrink_later):
            with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("changed", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertTrue(all(size <= limit for size in written_sizes))
        package_json.write_bytes(original)
        written_sizes.clear()

        def grow_later(zip_file: zipfile.ZipFile, info: Any, data: bytes) -> Any:
            written_sizes.append(len(data))
            if info.filename.endswith("game.prx"):
                package_json.write_bytes(b"G" * (limit + 1))
            return original_writestr(zip_file, info, data)

        with mock.patch.object(zipfile.ZipFile, "writestr", grow_later):
            with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                self.nk_cli.write_android_export_archive(
                    self.export, self.DISC, max_entry_bytes=limit)
        self.assertIn("changed", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertTrue(all(size <= limit for size in written_sizes))

    def test_local_paths_in_package_metadata_are_refused_before_archiving(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        package_json = package / "package.json"
        original_package_json = package_json.read_bytes()
        self.nk_cli.write_android_export_archive(self.export, self.DISC)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        cases = (
            f"-IC:/{self.USERS}/SyntheticReviewer/sdk/include",
            f"-I{self.HOME}/SyntheticReviewer/sdk/include",
            "-I\\\\server\\share\\sdk",
            f"-isystemC:\\{self.USERS}\\SyntheticReviewer\\sdk\\include",
            f"-isystem{self.HOME}/SyntheticReviewer/sdk/include",
            f"C:\\{self.USERS}\\SyntheticReviewer\\sdk\\include",
        )
        for flag in cases:
            with self.subTest(flag=flag):
                package_json.write_bytes(json.dumps({"compile_flags": flag}).encode("utf-8"))
                reporter = mock.Mock(is_json_stdout=True)
                with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                    self.nk_cli._record_title_input_identity(
                        self.root, self._valid_identity(), package, reporter,
                        write_archive=True)
                self.assertIn("local path", str(caught.exception))
                self.assertEqual(archive_path.read_bytes(), earlier)
                reporter.log.assert_not_called()
        package_json.write_bytes(original_package_json)
        for metadata_name in ("extra.json", "build-report.json"):
            with self.subTest(metadata_name=metadata_name):
                metadata = package / metadata_name
                metadata.write_text(
                    json.dumps({"path": f"C:/{self.USERS}/SyntheticReviewer/sdk/include"}),
                    encoding="utf-8")
                try:
                    with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                        self.nk_cli.write_android_export_archive(self.export, self.DISC)
                    self.assertIn("local path", str(caught.exception))
                    self.assertIn(metadata_name, str(caught.exception))
                    self.assertEqual(archive_path.read_bytes(), earlier)
                finally:
                    metadata.unlink()
        manifest = package / "completion-manifest.json"
        document = json.loads(self._archive_inventory(package).decode("utf-8"))
        document["note"] = f"C:/{self.USERS}/SyntheticReviewer/sdk/include"
        manifest.write_text(json.dumps(document), encoding="utf-8")
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("local path", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)
        self.assertEqual(list(self.export.glob("*.tmp")), [])

    def test_a_plain_export_warns_but_keeps_an_earlier_archive(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        identity = self._valid_identity()
        initial = mock.Mock(is_json_stdout=True)
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, initial, write_archive=True)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        earlier = archive_path.read_bytes()
        (package / "package.json").write_bytes(b'{"schema_version": 3, "newer": true}\n')
        reporter = mock.Mock(is_json_stdout=True)
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, reporter, write_archive=False)
        self.assertEqual(archive_path.read_bytes(), earlier)
        messages = "\n".join(call.args[0] for call in reporter.log.call_args_list)
        self.assertIn(archive_path.name, messages)
        self.assertIn("earlier export", messages)
        self.assertIn("does not match", messages)
        self.assertIn("--android-archive", messages)

    def test_a_failed_fresh_promotion_cleans_up_the_previous_package_backup(self) -> None:
        user_root = self.root / "promotion-failure"
        export = self.nk_cli.android_export_root(user_root, self.DISC)
        package = export / "packages" / self.DISC
        package.mkdir(parents=True)
        (package / "package.json").write_bytes(b'{"schema_version": 3, "old": true}\n')
        archive_path = self.nk_cli.android_export_archive_path(export, self.DISC)
        archive_path.write_bytes(b"earlier good archive")
        cache_dir = user_root / "cache" / "packages" / self.DISC
        cache_dir.mkdir(parents=True)
        # As in every real build, the build folder is in the data folder (the cache entry's).
        build_dir = user_root / "promotion-build"
        build_dir.mkdir()
        (build_dir / "package.json").write_bytes(b'{"schema_version": 3, "new": true}\n')
        reporter = mock.Mock(is_json_stdout=True)
        args = types.SimpleNamespace(
            target="android", android_archive=True, enhancement_package=None,
            experimental_60hz=False, code_hook_package=None, ace_cull=False,
            instruction_trace=False, aot_stage_result={},
        )
        state = types.SimpleNamespace(
            args=args, build_dir=build_dir, cache_dir=cache_dir,
            cache_key={"aot": {"digest": "a" * 64}, "native": {"digest": "b" * 64}},
            disc_id=self.DISC, entry_root=None, native_only=False, package_started=0.0,
            reporter=reporter, stage_observer=None, target_dir=package,
            title_input_identity=self._valid_identity(), user_root=user_root,
            reuse_cache_stage=False, cache_stage_planner_accepted=False,
        )

        def fake_copy(_build: Path, staging: Path, _dest: Path, _needed: int) -> None:
            staging.mkdir(parents=True, exist_ok=True)
            (staging / "package.json").write_bytes(b'{"schema_version": 3, "new": true}\n')
            # As every real package does, it carries its completion manifest (#4212).
            self._complete_package(staging)

        with mock.patch.object(self.nk_cli, "_copy_package_tree_with_space_diagnostics",
                               side_effect=fake_copy), \
                mock.patch.object(self.nk_cli.package_cache, "validate_package_cache",
                                  return_value=(True, "ok")), \
                mock.patch.object(self.nk_cli, "_prune_package_cache"), \
                mock.patch.object(self.nk_cli, "write_android_export_archive",
                                  side_effect=self.nk_cli.AndroidArchiveError(
                                      "simulated archive failure")):
            with self.assertRaises(self.nk_cli.AndroidArchiveError):
                self.nk_cli._package_promote(state)
        self.assertEqual(archive_path.read_bytes(), b"earlier good archive")
        self.assertEqual(list(cache_dir.glob("previous-android-*")), [])
        self.assertEqual((package / "package.json").read_bytes(),
                         b'{"schema_version": 3, "new": true}\n')
        self.assertEqual(reporter.report.call_args_list, [])

    # Round 3 (#4212): the production stages with a package the real package writers build and
    # the real validator accepts. Only the current cache key (an input of the build, not of the
    # archive) and the injected faults are controlled.
    def _real_export(self, *, android_archive: bool = True) -> types.SimpleNamespace:
        import test_package_cache  # noqa: PLC0415 - imported here so this module collects none of its tests

        fixture = test_package_cache.PackageCacheTests()
        fixture.setUp()
        self.addCleanup(fixture.tearDown)
        fixture.root = Path(fixture.temp.name).resolve()
        user_root = fixture.root
        disc = "TEST00001"
        source, key = fixture._completed_package("source")
        cache_dir = user_root / "cache" / "packages" / disc
        cache_dir.mkdir(parents=True)
        export = self.nk_cli.android_export_root(user_root, disc)
        args = types.SimpleNamespace(
            target="android", android_archive=android_archive, disc_id=disc,
            user_data_root=user_root, aot_stage_result={}, enhancement_package=None,
            experimental_60hz=False, code_hook_package=None, ace_cull=False,
            instruction_trace=False,
        )
        state = types.SimpleNamespace(
            args=args, actual_hash="2" * 64, cache_dir=cache_dir, cached_header=None,
            disc_id=disc, entry={"title_id": "synthetic-cache-test"}, manifest={},
            manifest_cache_path=user_root / "manifest.json", module_dir=None,
            stage_observer=None, title_input_identity=copy.deepcopy(fixture.identity),
            user_root=user_root, build_dir=source, cache_key=key, entry_root=None,
            native_only=False, package_started=0.0, target_dir=export / "packages" / disc,
            reuse_cache_stage=False, cache_stage_planner_accepted=False, reporter=None,
        )
        return types.SimpleNamespace(
            fixture=fixture, state=state, export=export, disc=disc, key=key,
            cache_dir=cache_dir, user_root=user_root,
            archive=self.nk_cli.android_export_archive_path(export, disc),
        )

    def _run_stage(self, real: types.SimpleNamespace,
                   stage: Any) -> tuple[int | None, BaseException | None]:
        real.state.reporter = mock.Mock(is_json_stdout=True)
        with mock.patch.object(self.nk_cli, "_current_package_cache_key",
                               return_value=real.state.cache_key):
            try:
                return stage(real.state), None
            except (ValueError, OSError, self.nk_cli.PackageBuildError) as exc:
                return None, exc

    def _assert_no_success(self, real: types.SimpleNamespace) -> None:
        reporter = real.state.reporter
        self.assertEqual([call for call in reporter.report.call_args_list
                          if "PASS" in call.args], [])
        self.assertFalse(any("PACKAGE_REUSED" in str(call.args[0])
                             for call in reporter.log.call_args_list))
        self.assertEqual(list(real.export.glob("*.tmp")), [])

    def _newer_build(self, real: types.SimpleNamespace) -> None:
        """Point the state at a valid package of the next disc revision (another identity and key)."""
        fixture = real.fixture
        fixture.identity["disc"]["disc_version"] = "1.01"
        fixture.identity["param_sfo"]["DISC_VERSION"] = "1.01"
        newer, newer_key = fixture._completed_package("newer")
        self.assertNotEqual(newer_key, real.key)
        real.state.build_dir = newer
        real.state.cache_key = newer_key
        real.state.title_input_identity = copy.deepcopy(fixture.identity)

    def _remove_link(self, link: Path) -> None:
        if os.path.lexists(link):
            if os.name == "nt":
                os.rmdir(link)  # a junction or directory symlink, never its target
            else:
                os.unlink(link)

    def _make_link(self, kind: str, link: Path, target: Path) -> None:
        if kind == "junction":
            import _winapi  # noqa: PLC0415

            _winapi.CreateJunction(str(target), str(link))
        else:
            try:
                os.symlink(target, link, target_is_directory=True)
            except OSError as exc:
                self.skipTest(f"NOT_RUN: this host cannot create a directory symlink ({exc})")

    def test_publication_is_bound_to_the_completion_manifest_and_identity(self) -> None:
        real = self._real_export()
        self.assertEqual(self._run_stage(real, self.nk_cli._package_promote), (0, None))
        earlier = real.archive.read_bytes()
        package = real.state.target_dir
        manifest = package / "completion-manifest.json"
        nested = package / "assets" / "nested.bin"
        identity = real.export / "title-input-identities" / real.disc / "title-input-identity.json"
        package_cache = self.nk_cli.package_cache
        other = copy.deepcopy(real.state.title_input_identity)
        other["disc"]["disc_version"] = "1.01"
        other["param_sfo"]["DISC_VERSION"] = "1.01"

        def incomplete() -> None:
            document = json.loads(manifest.read_text(encoding="utf-8"))
            document["status"] = "incomplete"
            manifest.write_text(package_cache.canonical_json(document), encoding="utf-8")

        tampers = {
            "manifest removed": manifest.unlink,
            "manifest marked incomplete": incomplete,
            "manifest of another build": lambda: package_cache.write_completion_manifest(
                package, real.fixture.key(compiler="gcc:other")),
            "identity record emptied": lambda: identity.write_bytes(b"{}"),
            "identity record of another revision": lambda: identity.write_bytes(
                package_cache.canonical_json(other).encode("utf-8")),
            "listed file removed": nested.unlink,
        }
        writer = self.nk_cli.write_android_export_archive
        for name, tamper in tampers.items():
            with self.subTest(tamper=name):
                saved = {path: path.read_bytes() for path in (manifest, nested, identity)}

                def tamper_then_write(*args: Any, _tamper: Any = tamper, **kwargs: Any) -> Path:
                    _tamper()  # after the real cache validation, at entry to the writer
                    return writer(*args, **kwargs)

                try:
                    with mock.patch.object(self.nk_cli, "write_android_export_archive",
                                           side_effect=tamper_then_write):
                        status, error = self._run_stage(real, self.nk_cli._package_cache_check)
                finally:
                    for path, data in saved.items():
                        path.write_bytes(data)
                self.assertIsNone(status)
                self.assertIsInstance(error, self.nk_cli.AndroidArchiveError)
                self.assertEqual(real.archive.read_bytes(), earlier)
                self._assert_no_success(real)
        # Untampered, the same reuse publishes again, byte for byte the same archive.
        self.assertEqual(self._run_stage(real, self.nk_cli._package_cache_check), (0, None))
        self.assertEqual(real.archive.read_bytes(), earlier)

    # Round 4 (#4212, R3.1): a completion manifest regenerated after the route's validation, with
    # the unchanged cache key and identity, lists a self-consistent but incomplete package. Each
    # route binds publication to the manifest its own validation accepted, so it is refused.
    def _route_ready(self, route: str) -> types.SimpleNamespace:
        real = self._real_export()
        self.assertEqual(self._run_stage(real, self.nk_cli._package_promote), (0, None))
        if route == "cache entry reuse":
            # The installed package is gone; the content-addressed entry supplies it.
            entry = self.nk_cli.package_cache.cache_entry_root(real.cache_dir, real.key) / "package"
            entry.parent.mkdir(parents=True)
            parked = real.user_root / "parked"
            real.state.target_dir.rename(parked)
            shutil.copytree(parked, entry)
        return real

    _ROUTE_STAGES = {
        "fresh promotion": "_package_promote",
        "installed package reuse": "_package_cache_check",
        "cache entry reuse": "_package_cache_check",
    }

    def test_a_same_key_replacement_manifest_never_publishes_on_any_route(self) -> None:
        package_cache = self.nk_cli.package_cache
        writer = self.nk_cli.write_android_export_archive
        for route, stage_name in self._ROUTE_STAGES.items():
            for removed in ("synthetic_image.bin", "package.json"):
                with self.subTest(route=route, removed=removed):
                    real = self._route_ready(route)
                    earlier = real.archive.read_bytes()
                    package = real.state.target_dir
                    identity = real.state.title_input_identity

                    def replace_then_write(*args: Any, _removed: str = removed,
                                           _package: Path = package,
                                           _real: Any = real, _identity: Any = identity,
                                           **kwargs: Any) -> Path:
                        # After the route's real validation, at entry to the writer.
                        (_package / _removed).unlink()
                        package_cache.write_completion_manifest(
                            _package, _real.key, title_input_identity=_identity)
                        consistent, reason, _ = package_cache.validate_completion_manifest(
                            _package, expected_key=_real.key)
                        self.assertTrue(consistent, reason)  # same key, consistent inventory
                        return writer(*args, **kwargs)

                    with mock.patch.object(self.nk_cli, "write_android_export_archive",
                                           side_effect=replace_then_write):
                        status, error = self._run_stage(
                            real, getattr(self.nk_cli, stage_name))
                    self.assertIsNone(status)
                    self.assertIsInstance(error, self.nk_cli.AndroidArchiveError)
                    self.assertIn("not the completion manifest the package was checked with",
                                  str(error))
                    self.assertEqual(real.archive.read_bytes(), earlier)
                    self._assert_no_success(real)

    def test_every_route_publishes_the_package_it_validated(self) -> None:
        # The binding refuses only a changed manifest: untouched, each route publishes again,
        # byte for byte the archive of the same package.
        for route, stage_name in self._ROUTE_STAGES.items():
            with self.subTest(route=route):
                real = self._route_ready(route)
                earlier = real.archive.read_bytes()
                real.archive.unlink()
                self.assertEqual(
                    self._run_stage(real, getattr(self.nk_cli, stage_name)), (0, None))
                self.assertEqual(real.archive.read_bytes(), earlier)

    def test_validation_accepts_only_the_completion_manifest_its_caller_read(self) -> None:
        real = self._real_export()
        package_cache = self.nk_cli.package_cache
        source = real.state.build_dir
        digest = package_cache.completion_manifest_sha256(source)
        self.assertEqual(package_cache.validate_package_cache(
            source, expected_key=real.key, expected_completion_sha256=digest), (True, ""))
        (source / "assets" / "nested.bin").write_bytes(b"changed")
        package_cache.write_completion_manifest(source, real.key)
        self.assertEqual(package_cache.validate_package_cache(source, expected_key=real.key),
                         (True, ""))
        valid, reason = package_cache.validate_package_cache(
            source, expected_key=real.key, expected_completion_sha256=digest)
        self.assertFalse(valid)
        self.assertIn("changed", reason)

    # Round 4 (#4212, R3.2): the content-addressed cache entry is trusted as the cache's own
    # folder; a link or junction there or above it never supplies the package or the archive.
    def test_a_redirected_cache_entry_never_supplies_the_package(self) -> None:
        kinds = (["junction"] if os.name == "nt" else []) + ["symlink"]
        for kind in kinds:
            for level in ("entry package folder", "entry folder"):
                with self.subTest(kind=kind, level=level):
                    real = self._real_export()
                    self.assertEqual(self._run_stage(real, self.nk_cli._package_promote),
                                     (0, None))
                    earlier = real.archive.read_bytes()
                    real.state.target_dir.rename(real.user_root / "parked")
                    entry_root = self.nk_cli.package_cache.cache_entry_root(
                        real.cache_dir, real.key)
                    elsewhere = real.user_root / "unrelated"
                    other_package = (elsewhere / "package" if level == "entry folder"
                                     else elsewhere)
                    shutil.copytree(real.user_root / "parked", other_package)
                    marker = b"outside the cache entry"
                    (other_package / "assets" / "nested.bin").write_bytes(marker)
                    self.nk_cli.package_cache.write_completion_manifest(other_package, real.key)
                    self.assertEqual(self.nk_cli.package_cache.validate_package_cache(
                        other_package, expected_key=real.key), (True, ""))
                    if level == "entry folder":
                        entry_root.parent.mkdir(parents=True)
                        link = entry_root
                    else:
                        entry_root.mkdir(parents=True)
                        link = entry_root / "package"
                    self._make_link(kind, link, elsewhere)
                    self.addCleanup(self._remove_link, link)
                    status, error = self._run_stage(real, self.nk_cli._package_cache_check)
                    self.assertIsNone(status)
                    self.assertIsInstance(error, self.nk_cli.PackageBuildError)
                    if kind == "junction":
                        self.assertIn("link or junction", str(error))
                    self.assertFalse(real.state.target_dir.exists())
                    self.assertEqual(real.archive.read_bytes(), earlier)
                    self.assertNotIn(marker, real.archive.read_bytes())
                    self._assert_no_success(real)

    @unittest.skipUnless(os.name == "nt", "NOT_RUN: a junction is a Windows reparse point")
    def test_a_junction_inside_a_copy_source_is_refused_before_anything_behind_it(self) -> None:
        import _winapi  # noqa: PLC0415

        source = self.root / "copy-source"
        (source / "assets").mkdir(parents=True)
        (source / "package.json").write_bytes(b"{}")
        outside = self.root / "outside-copy"
        outside.mkdir()
        (outside / "marker.bin").write_bytes(b"outside the copy source")
        junction = source / "linked"
        _winapi.CreateJunction(str(outside), str(junction))
        self.addCleanup(lambda: junction.rmdir() if junction.is_junction() else None)
        staging = self.root / "copy-staging"
        with self.assertRaises(self.nk_cli.PackageBuildError) as caught:
            self.nk_cli._copy_package_tree_with_space_diagnostics(source, staging, self.root, 0)
        self.assertIn("junction", str(caught.exception))
        self.assertEqual([path for path in staging.rglob("*") if path.name == "marker.bin"], [])

    @unittest.skipUnless(os.name == "nt", "NOT_RUN: a junction is a Windows reparse point")
    def test_a_pc_build_never_reuses_a_junctioned_cache_entry_either(self) -> None:
        import _winapi  # noqa: PLC0415

        real = self._real_export(android_archive=False)
        real.state.args.target = "host"
        real.state.target_dir = real.user_root / "packages" / real.disc
        self.assertEqual(self._run_stage(real, self.nk_cli._package_promote), (0, None))
        parked = real.user_root / "parked"
        real.state.target_dir.rename(parked)
        entry_root = self.nk_cli.package_cache.cache_entry_root(real.cache_dir, real.key)
        entry_root.mkdir(parents=True)
        link = entry_root / "package"
        _winapi.CreateJunction(str(parked), str(link))
        self.addCleanup(self._remove_link, link)
        status, error = self._run_stage(real, self.nk_cli._package_cache_check)
        self.assertIsNone(status)
        self.assertIsInstance(error, self.nk_cli.PackageBuildError)
        self.assertIn("link or junction", str(error))
        self.assertFalse(real.state.target_dir.exists())
        self._assert_no_success(real)

    def test_only_a_name_surrogate_reparse_point_redirects_a_build_wide_check(self) -> None:
        # Every build's copy and cache checks treat a reparse point as a redirect only when its
        # tag stands for another entry (a junction or symlink); a cloud-sync placeholder or a
        # compressed file in place is the file itself. The archive keeps the stricter test.
        reparse = self.nk_cli._ANDROID_ARCHIVE_FILE_ATTRIBUTE_REPARSE_POINT

        class Entry:
            def __init__(self, attributes: int, **tag: int) -> None:
                self.status = types.SimpleNamespace(st_file_attributes=attributes, **tag)

            def is_symlink(self) -> bool:
                return False

            def is_junction(self) -> bool:
                return False

            def stat(self, *, follow_symlinks: bool) -> Any:
                self.follow_symlinks = follow_symlinks
                return self.status

        cases = (
            (Entry(0x20), False, False),
            (Entry(reparse, st_reparse_tag=0xA0000003), True, True),  # a mount point
            (Entry(reparse, st_reparse_tag=0xA000000C), True, True),  # a symlink
            (Entry(reparse, st_reparse_tag=0x9000701A), True, False),  # a cloud placeholder
            (Entry(reparse, st_reparse_tag=0x80000017), True, False),  # compressed in place
            (Entry(reparse), True, True),  # no tag to judge by
        )
        for entry, strict, build_wide in cases:
            with self.subTest(tag=getattr(entry.status, "st_reparse_tag", None)):
                self.assertEqual(self.nk_cli._is_redirect(entry), strict)
                self.assertFalse(entry.follow_symlinks)
                self.assertEqual(
                    self.nk_cli._is_redirect(entry, any_reparse_point=False), build_wide)

    def test_a_link_at_the_export_root_or_above_stops_archiving(self) -> None:
        kinds = (["junction"] if os.name == "nt" else []) + ["symlink"]
        for kind in kinds:
            for level in ("export root", "exports folder"):
                with self.subTest(kind=kind, level=level):
                    real = self._real_export()
                    self.assertEqual(self._run_stage(real, self.nk_cli._package_promote),
                                     (0, None))
                    linked = (real.export if level == "export root"
                              else real.user_root / "exports")
                    elsewhere = real.user_root / "elsewhere"
                    shutil.copytree(linked, elsewhere)
                    inner = elsewhere if level == "export root" else (
                        elsewhere / "android" / real.disc)
                    other_package = inner / "packages" / real.disc
                    (other_package / "assets" / "nested.bin").write_bytes(b"unrelated marker")
                    self.nk_cli.package_cache.write_completion_manifest(other_package, real.key)
                    valid, reason = self.nk_cli.package_cache.validate_package_cache(
                        other_package, expected_key=real.key)
                    self.assertTrue(valid, reason)
                    other_archive = inner / real.archive.name
                    before = other_archive.read_bytes()
                    original = real.user_root / "original"
                    linked.rename(original)
                    self.addCleanup(original.rename, linked)
                    self._make_link(kind, linked, elsewhere)
                    self.addCleanup(self._remove_link, linked)
                    status, error = self._run_stage(real, self.nk_cli._package_cache_check)
                    self.assertIsNone(status)
                    self.assertIsInstance(error, self.nk_cli.AndroidArchiveError)
                    self.assertIn("link or junction", str(error))
                    self.assertEqual(other_archive.read_bytes(), before)
                    self.assertNotIn(b"unrelated marker", other_archive.read_bytes())
                    self._assert_no_success(real)

    def test_every_promotion_failure_keeps_the_previous_package_and_archive(self) -> None:
        nk_cli = self.nk_cli
        replace_package_folder = nk_cli._replace_package_folder
        real_os_replace = os.replace
        real_rmtree = shutil.rmtree

        def folder_rename_fails(failing_call: int) -> Any:
            calls = []

            def replace(source: Path, target: Path, **kwargs: Any) -> None:
                calls.append(source)
                if len(calls) == failing_call:
                    raise OSError(errno.EIO, "injected rename failure")
                replace_package_folder(source, target, **kwargs)
            return mock.patch.object(nk_cli, "_replace_package_folder", side_effect=replace)

        def archive_rename_fails(source: Any, target: Any) -> None:
            if str(target).endswith(nk_cli.ANDROID_ARCHIVE_SUFFIX):
                raise OSError(errno.EIO, "injected archive rename failure")
            real_os_replace(source, target)

        def backup_cleanup_fails(path: Any, *args: Any, **kwargs: Any) -> None:
            if Path(path).name.startswith("previous-"):
                raise OSError(errno.EIO, "injected backup cleanup failure")
            real_rmtree(path, *args, **kwargs)

        faults = {
            "rename of the old package to its backup": (folder_rename_fails(1), "old"),
            "rename of the new package into place": (folder_rename_fails(2), "old"),
            "identity record write": (mock.patch.object(
                nk_cli.package_cache, "_atomic_write",
                side_effect=OSError(errno.ENOSPC, "injected identity write failure")), "new+backup"),
            "backup cleanup": (mock.patch.object(
                nk_cli.shutil, "rmtree", side_effect=backup_cleanup_fails), "new+backup"),
            "rename of the archive's temporary file": (mock.patch.object(
                nk_cli.os, "replace", side_effect=archive_rename_fails), "new"),
        }
        for name, (fault, expected) in faults.items():
            with self.subTest(fault=name):
                real = self._real_export()
                self.assertEqual(self._run_stage(real, nk_cli._package_promote), (0, None))
                earlier = real.archive.read_bytes()
                old_key = real.key
                self._newer_build(real)
                with fault:
                    status, error = self._run_stage(real, nk_cli._package_promote)
                self.assertIsNone(status)
                self.assertIsNotNone(error)
                self.assertIn("injected", str(error))
                self.assertEqual(real.archive.read_bytes(), earlier)
                self._assert_no_success(real)
                in_place_key = real.key if expected == "old" else real.state.cache_key
                valid, reason = nk_cli.package_cache.validate_package_cache(
                    real.state.target_dir, expected_key=in_place_key)
                self.assertTrue(valid, reason)
                backups = list(real.cache_dir.glob("previous-*"))
                if expected == "new+backup":
                    self.assertEqual(len(backups), 1, backups)
                    valid, reason = nk_cli.package_cache.validate_package_cache(
                        backups[0], expected_key=old_key)
                    self.assertTrue(valid, reason)
                else:
                    self.assertEqual(backups, [])

    def test_a_failed_identity_write_keeps_the_previous_package_without_the_option(self) -> None:
        # The round 2 regression: the backup went in every build, the archive option or not.
        for route in ("plain Android export", "PC package"):
            with self.subTest(route=route):
                real = self._real_export(android_archive=False)
                if route == "PC package":
                    real.state.args.target = "host"
                    real.state.target_dir = real.user_root / "packages" / real.disc
                self.assertEqual(self._run_stage(real, self.nk_cli._package_promote), (0, None))
                old_key = real.key
                self._newer_build(real)
                with mock.patch.object(self.nk_cli.package_cache, "_atomic_write",
                                       side_effect=OSError(errno.ENOSPC, "identity disk full")):
                    status, error = self._run_stage(real, self.nk_cli._package_promote)
                self.assertIsNone(status)
                self.assertIn("identity disk full", str(error))
                backups = list(real.cache_dir.glob("previous-*"))
                self.assertEqual(len(backups), 1, backups)
                valid, reason = self.nk_cli.package_cache.validate_package_cache(
                    backups[0], expected_key=old_key)
                self.assertTrue(valid, reason)

    def test_metadata_paths_are_judged_by_their_structure(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        package_json = package / "package.json"
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        refused = (
            f"-IC:/{self.USERS}/SyntheticReviewer/sdk/include",
            f"-I{self.HOME}/SyntheticReviewer/sdk",
            f"-I{self.TMP}/SyntheticReviewer/sdk/include",
            "-I/opt/SyntheticReviewer/sdk/include",
            "-I//server/share/sdk",
            "-I\\\\server\\share\\sdk",
            "\\\\?\\C:\\sdk\\include",
            "//?/C:/sdk/include",
            "-isystem /opt/sdk/include",
            "-isystemD:\\sdk\\include",
            "--sysroot=/opt/ndk",
            "-I/opt",
            "-Wl,-rpath,/opt/sdk/lib",
            "-DSR_BUILD_DIR=C:/build",
            "-O0|/opt/sdk/include",
            "~/sdk/include",
            "-I~user/sdk",
            "~",
            "file:///C:/sdk/include",
            "(/opt/sdk/include)",
        )
        accepted = (
            f"-Iassets{self.HOME}/shaders",
            f"-DSITE=https://example.invalid{self.HOME}/help",
            "-Irelative/include",
            "-O2 -fno-math-errno -Wall -Isrc/rt -DSR_SDL3VK",
            f"https://example.invalid/?next={self.HOME}/x",
            f"assets/{self.USERS}/readme",
            "$(BUILD_DIR)/atrac3p/atrac.o",
            "sublicense, and /or sell",
            "~5 MiB",
            "disc0:/PSP_GAME/USRDIR/module.prx",
            "../shared/include",
        )
        for flag in refused:
            with self.subTest(refused=flag):
                earlier = archive_path.read_bytes()
                package_json.write_bytes(json.dumps({"compile_flags": flag}).encode("utf-8"))
                self._complete_package(package)
                with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                    self.nk_cli.write_android_export_archive(self.export, self.DISC)
                self.assertIn("local path", str(caught.exception))
                self.assertEqual(archive_path.read_bytes(), earlier)
        for flag in accepted:
            with self.subTest(accepted=flag):
                package_json.write_bytes(json.dumps({"compile_flags": flag}).encode("utf-8"))
                self._complete_package(package)
                self.nk_cli.write_android_export_archive(self.export, self.DISC)
                files = self.nk_cli.read_android_export_archive(archive_path, self.DISC)
                self.assertEqual(json.loads(files[f"packages/{self.DISC}/package.json"]),
                                 {"compile_flags": flag})
        # A repeated JSON key cannot hide a value from the check.
        package_json.write_bytes(b'{"compile_flags": "-I/opt/x/y", "compile_flags": "-O2"}')
        self._complete_package(package)
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("more than once", str(caught.exception))
        package_json.write_bytes(b'{"schema_version": 3}\n')
        # Text metadata is read in chunks; a path across a chunk boundary is still one word.
        chunk = self.nk_cli._ANDROID_ARCHIVE_READ_CHUNK
        notes = package / "notes.txt"
        for text, refusal in (
            (b"a" * (chunk - 2) + b" C:/sdk/include and more", True),
            (b"a" * (chunk - 2) + b" /opt/sdk/include", True),
            (f"see assets{self.HOME}/x, and /or https://example.invalid{self.HOME}/".encode(),
             False),
        ):
            with self.subTest(text=text[-40:]):
                earlier = archive_path.read_bytes()
                notes.write_bytes(text)
                self._complete_package(package)
                if refusal:
                    with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                        self.nk_cli.write_android_export_archive(self.export, self.DISC)
                    self.assertIn("local path", str(caught.exception))
                    self.assertEqual(archive_path.read_bytes(), earlier)
                else:
                    self.nk_cli.write_android_export_archive(self.export, self.DISC)

    def test_compiler_argument_values_are_judged_in_every_form(self) -> None:
        # Round 4 (#4212, R3.4): a value is a path argument when it is a response file (@file,
        # -Wl,@file), the next word after its option (-I /opt), an item after its option in a
        # JSON argument list, or a member of a -Wl/-Wa/-Wp pass-through list.
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        package_json = package / "package.json"
        archive_path = self.nk_cli.write_android_export_archive(self.export, self.DISC)
        refused = (
            {"compile_flags": f"@C:/{self.USERS}/SyntheticReviewer/flags.rsp"},
            {"compile_flags": f"-Wl,@{self.HOME}/SyntheticReviewer/flags.rsp"},
            {"compile_flags": f"@{self.HOME}/SyntheticReviewer/flags.rsp"},
            {"compile_flags": "@/opt"},
            {"compile_flags": f"-I /{self.USERS}"},
            {"compile_flags": "-I /opt"},
            {"compile_flags": "-O0|-I|/opt|-g"},
            {"compile_flags": "-isystem /opt"},
            {"compile_flags": "-L /opt"},
            {"compile_flags": "-o /out"},
            {"compile_flags": "-Xlinker /opt"},
            {"compile_flags": "-Wl,-rpath,/opt"},
            {"compile_flags": f"-include-pch{self.HOME}/SyntheticReviewer/inputs.pch"},
            {"compile_flags": "-include-pch /opt"},
            {"argv": ["-I", "/opt"]},
            {"argv": ["-O2", "-isystem", f"/{self.USERS}"]},
        )
        accepted = (
            {"compile_flags": "@flags.rsp"},
            {"compile_flags": "-Wl,@build/flags.rsp"},
            {"compile_flags": "-I assets"},
            {"compile_flags": f"-I assets{self.HOME}/shaders"},
            {"compile_flags": "-Wl,-rpath,$ORIGIN"},
            {"compile_flags": "-Wl,--gc-sections,-z,now"},
            {"argv": ["-I", "include", "-o", "out.o"]},
            {"argv": ["-I", 3, "/opt"]},
            {"notice": "sublicense, and /or sell"},
            {"notice": "contact: team@example.invalid"},
        )
        for document in refused:
            with self.subTest(refused=document):
                earlier = archive_path.read_bytes()
                package_json.write_bytes(json.dumps(document).encode("utf-8"))
                self._complete_package(package)
                with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                    self.nk_cli.write_android_export_archive(self.export, self.DISC)
                self.assertIn("local path", str(caught.exception))
                self.assertEqual(archive_path.read_bytes(), earlier)
        for document in accepted:
            with self.subTest(accepted=document):
                package_json.write_bytes(json.dumps(document).encode("utf-8"))
                self._complete_package(package)
                self.nk_cli.write_android_export_archive(self.export, self.DISC)
                files = self.nk_cli.read_android_export_archive(archive_path, self.DISC)
                self.assertEqual(json.loads(files[f"packages/{self.DISC}/package.json"]),
                                 document)
        package_json.write_bytes(b'{"schema_version": 3}\n')
        # In text metadata, read in chunks, the option and its value may fall in two chunks.
        chunk = self.nk_cli._ANDROID_ARCHIVE_READ_CHUNK
        notes = package / "notes.txt"
        notes.write_bytes(b"a" * (chunk - 4) + b" -I " + b"/opt\n")
        self._complete_package(package)
        earlier = archive_path.read_bytes()
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("local path", str(caught.exception))
        self.assertEqual(archive_path.read_bytes(), earlier)

    def test_an_archive_build_with_recorded_code_captures_stops_before_building(self) -> None:
        # Round 4 (#4212, R3.3): the package names each recorded capture by its path on this PC,
        # so an archive build of such a title is refused by name in the preflight.
        import test_package_cache  # noqa: PLC0415

        user_root = self.root / "capture-user"
        capture = test_package_cache._write_synthetic_capture(
            self.nk_cli.bringup_capture_dir(user_root, self.DISC), 0x08804000, (0x03E00008, 0))
        for android_archive in (False, True):
            with self.subTest(android_archive=android_archive):
                state = types.SimpleNamespace(
                    args=types.SimpleNamespace(android_archive=android_archive),
                    disc_id=self.DISC, reporter=mock.Mock(is_json_stdout=True))
                if not android_archive:
                    self.assertEqual(
                        [path.name for path in
                         self.nk_cli._package_code_captures(state, user_root)],
                        [capture.name])
                    continue
                with self.assertRaises(self.nk_cli.PackageBuildError) as caught:
                    self.nk_cli._package_code_captures(state, user_root)
                message = str(caught.exception)
                self.assertIn(self.nk_cli.ANDROID_ARCHIVE_CODE_CAPTURES, message)
                self.assertIn("1 recorded code capture", message)
                self.assertIn("without --android-archive", message)
                self.assertNotIn(str(user_root), message)
        empty = types.SimpleNamespace(
            args=types.SimpleNamespace(android_archive=True), disc_id="ULUS99997",
            reporter=mock.Mock(is_json_stdout=True))
        self.assertEqual(self.nk_cli._package_code_captures(empty, user_root), [])
        # A capture named in the build's own arguments is refused at the archive by name too.
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        (package / "package.json").write_bytes(json.dumps({"codegen_user_args": (
            f"--code-capture={self.HOME}/SyntheticReviewer/captures/{capture.name}")}).encode())
        self._complete_package(package)
        with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
            self.nk_cli.write_android_export_archive(self.export, self.DISC)
        self.assertIn("recorded code capture", str(caught.exception))
        self.assertIn("Copy the two folders", str(caught.exception))

    # Round 5 (#4212, R4.1): the extract stage resolves the disc cache folder, so a link or
    # junction at that folder or above it vanished from every later check and the build archived
    # whatever stood behind it. One rule (_archive_plain_path) now judges each path of the
    # package's way to the archive as spelled from the data folder, before validation and copy.
    _CACHE_PATH_LEVELS = ("cache root", "packages folder", "disc cache folder",
                          "entry package folder")
    _REDIRECT_MARKER = b"unrelated cache marker"

    def _link_kinds(self) -> tuple[str, ...]:
        return (("junction",) if os.name == "nt" else ()) + ("symlink",)

    def _plant_marked_entry(self, real: types.SimpleNamespace) -> Path:
        """Move the installed package aside and make the cache entry a valid package that holds
        one file more than the archived one, as the reviewer's reproduction does."""
        package_cache = self.nk_cli.package_cache
        parked = real.user_root / "parked"
        real.state.target_dir.rename(parked)
        entry = package_cache.cache_entry_root(real.cache_dir, real.key) / "package"
        shutil.copytree(parked, entry)
        (entry / "extra-marker.bin").write_bytes(self._REDIRECT_MARKER)
        package_cache.write_completion_manifest(entry, real.key)
        self.assertEqual(package_cache.validate_package_cache(entry, expected_key=real.key),
                         (True, ""))
        return entry

    def _redirect_level(self, real: types.SimpleNamespace, kind: str, level: str) -> Path:
        """Move the folder at `level` elsewhere in the data folder and link it back in place."""
        entry = self.nk_cli.package_cache.cache_entry_root(real.cache_dir, real.key) / "package"
        spelled = {
            "cache root": real.user_root / "cache",
            "packages folder": real.user_root / "cache" / "packages",
            "disc cache folder": real.cache_dir,
            "entry package folder": entry,
        }[level]
        elsewhere = real.user_root / "unrelated" / level.replace(" ", "-")
        elsewhere.parent.mkdir(exist_ok=True)
        spelled.rename(elsewhere)
        self._make_link(kind, spelled, elsewhere)
        self.addCleanup(self._remove_link, spelled)
        return spelled

    def _assert_refused_and_kept(self, real: types.SimpleNamespace, status: Any,
                                 error: BaseException | None, earlier: bytes) -> None:
        self.assertIsNone(status)
        self.assertIsInstance(error, (self.nk_cli.PackageBuildError,
                                      self.nk_cli.AndroidArchiveError))
        self.assertIn("link or junction", str(error))
        self.assertFalse(real.state.target_dir.exists())
        self.assertEqual(real.archive.read_bytes(), earlier)
        self.assertNotIn(self._REDIRECT_MARKER, real.archive.read_bytes())
        self._assert_no_success(real)
        self.assertFalse(any("content-addressed entry reused" in str(call.args[0])
                             for call in real.state.reporter.log.call_args_list))

    def test_a_redirect_anywhere_on_the_cache_path_never_supplies_the_archive(self) -> None:
        for kind in self._link_kinds():
            for level in self._CACHE_PATH_LEVELS:
                with self.subTest(kind=kind, level=level):
                    real = self._real_export()
                    self.assertEqual(self._run_stage(real, self.nk_cli._package_promote),
                                     (0, None))
                    earlier = real.archive.read_bytes()
                    self._plant_marked_entry(real)
                    self._redirect_level(real, kind, level)
                    # What the extract stage hands on: the cache folder as it resolves it.
                    real.state.cache_dir = self.nk_cli._require_child(
                        real.user_root, real.cache_dir, "Package cache")
                    status, error = self._run_stage(real, self.nk_cli._package_cache_check)
                    self._assert_refused_and_kept(real, status, error, earlier)

    def test_an_archive_build_judges_the_cache_folder_before_it_writes_there(self) -> None:
        for kind in self._link_kinds():
            for level in self._CACHE_PATH_LEVELS[:3]:
                with self.subTest(kind=kind, level=level):
                    real = self._real_export()
                    self._redirect_level(real, kind, level)
                    behind = real.cache_dir.resolve()
                    state = types.SimpleNamespace(
                        args=types.SimpleNamespace(android_archive=True, psp_header=None,
                                                   module_dir=None),
                        decrypted_eboot=None, disc_id=real.disc, entry={}, expected_hash=None,
                        iso_path=None, manifest={}, manifest_selected=None,
                        manifest_source=None, preflight=None,
                        reporter=mock.Mock(is_json_stdout=True), selected=None,
                        user_root=real.user_root, uses_decrypted_eboot=False)
                    with self.assertRaises(self.nk_cli.AndroidArchiveError) as caught:
                        self.nk_cli._package_extract(state)
                    self.assertIn("link or junction", str(caught.exception))
                    self.assertIn("the package cache", str(caught.exception))
                    self.assertEqual(sorted(path.name for path in behind.iterdir()), [])

    def test_a_redirect_swapped_in_after_the_entry_is_checked_is_refused(self) -> None:
        package_cache = self.nk_cli.package_cache
        validate = package_cache.validate_package_cache
        copy_tree = self.nk_cli._copy_package_tree_with_space_diagnostics
        for kind in self._link_kinds():
            for moment in ("after the entry's validation", "while the entry is copied"):
                with self.subTest(kind=kind, moment=moment):
                    real = self._real_export()
                    self.assertEqual(self._run_stage(real, self.nk_cli._package_promote),
                                     (0, None))
                    earlier = real.archive.read_bytes()
                    entry = self._plant_marked_entry(real)
                    swapped: list[Path] = []

                    def swap(_real: Any = real, _kind: str = kind,
                             _swapped: list[Path] = swapped) -> None:
                        if not _swapped:
                            _swapped.append(self._redirect_level(
                                _real, _kind, "disc cache folder"))

                    def validate_then_swap(package_dir: Path, *args: Any,
                                           _entry: Path = entry, **kwargs: Any) -> Any:
                        result = validate(package_dir, *args, **kwargs)
                        if Path(package_dir) == _entry:
                            swap()
                        return result

                    def copy_then_swap(*args: Any, **kwargs: Any) -> None:
                        copy_tree(*args, **kwargs)
                        swap()

                    patched = (mock.patch.object(package_cache, "validate_package_cache",
                                                 side_effect=validate_then_swap)
                               if moment.startswith("after") else
                               mock.patch.object(self.nk_cli,
                                                 "_copy_package_tree_with_space_diagnostics",
                                                 side_effect=copy_then_swap))
                    with patched:
                        status, error = self._run_stage(real, self.nk_cli._package_cache_check)
                    self.assertEqual(len(swapped), 1)
                    self._assert_refused_and_kept(real, status, error, earlier)

    def test_the_build_command_refuses_a_redirected_cache_and_local_link_paths(self) -> None:
        # The reviewer's route (#4212 round 4): the real build command, its extract, cache,
        # planner (which records LDFLAGS in package.json, build-report.json and the completion
        # manifest), promotion and archive stages; only the native compile and the APK are
        # synthetic.
        import test_player_package_route as route  # noqa: PLC0415
        import title_codegen_plan as plan  # noqa: PLC0415

        nk_cli = self.nk_cli
        package_cache = nk_cli.package_cache
        work = self.root / "cli"
        fixture = types.SimpleNamespace(root=work, fixture_dir=work / "fixture",
                                        user_root=work / "user", assertEqual=self.assertEqual)
        fixture.user_root.mkdir(parents=True)
        fixture.stage_library = lambda *a: route.TestPlayerPackageRoute.stage_library(fixture, *a)
        manifest = route.TestPlayerPackageRoute.generate_fixture(fixture)
        disc = route.DISC_ID
        game = plan._package_game_name(manifest, None)
        headers = work / "headers" / "SDL3"
        headers.mkdir(parents=True)
        (headers / "SDL_version.h").write_text("/* fixture */", encoding="ascii")
        library = _arm64_library()
        apk = _fake_apk(work / "synthetic.apk", {nk_cli.ANDROID_APK_SDL3_MEMBER: library})
        environment = {"CC": "gcc", "ANDROID_SDL3_INCLUDE": str(headers.parent),
                       "NK_BUILD_ROOT": str(work / "make"), "BUILD_ROOT": str(work / "make")}

        def compile_package(st: Any) -> int | None:
            def phase(*_args: Any, build_dir: Any, **_kwargs: Any) -> int:
                output = Path(build_dir)
                output.mkdir(parents=True, exist_ok=True)
                commands = plan.build_plan(
                    st.manifest, game_name=game, game_elf=st.elf_path, build_dir=output,
                    module_dir=st.module_dir, psp_header=st.cached_header,
                    python_command=sys.executable)["commands"]
                for name in ("prxload", "imports", "codegen"):
                    completed = subprocess.run(commands[name], cwd=ROOT, capture_output=True,
                                               text=True, check=False)
                    self.assertEqual(completed.returncode, 0,
                                     (completed.stdout + completed.stderr)[-2000:])
                (output / f"lib{game}.so").write_bytes(library)
                (output / f"{game}.map").write_text("object.o", encoding="ascii")
                (output / "h264sub_test.o").write_bytes(b"obj")
                return 0

            progress = {plan.COMPILE_PROGRESS_FILE_ENV: str(work / "compile.jsonl")}
            with mock.patch.dict(os.environ, dict(st.build_environment, **progress)), \
                    mock.patch.object(plan, "_make_build_targets", return_value=("compile",)), \
                    mock.patch.object(plan, "_run_compile_phase", side_effect=phase):
                return plan.main(st.command[2:]) or None

        export = nk_cli.android_export_root(fixture.user_root, disc)
        archive = nk_cli.android_export_archive_path(export, disc)

        def build(log_name: str) -> tuple[int, str]:
            log = work / f"{log_name}.log"
            command = ["nk_cli.py", "build-package", disc, "--user-data-root",
                       str(fixture.user_root), "--target", "android", "--android-apk", str(apk),
                       "--log-file", str(log), "--android-archive"]
            output = io.StringIO()
            with mock.patch.object(sys, "argv", command), \
                    contextlib.redirect_stdout(output), \
                    contextlib.redirect_stderr(output):
                status = nk_cli.main()
            text = output.getvalue() + (log.read_text(encoding="utf-8") if log.exists() else "")
            return status, text

        with mock.patch.dict(os.environ, environment), \
                mock.patch.object(package_cache, "compiler_target",
                                  return_value="aarch64-linux-android29"), \
                mock.patch.object(package_cache, "compiler_identity", return_value="clang:test"), \
                mock.patch.object(nk_cli, "_package_compile", side_effect=compile_package):
            os.environ.pop("LDFLAGS", None)
            status, text = build("fresh")
            self.assertEqual(status, 0, text[-3000:])
            earlier = archive.read_bytes()
            package = export / "packages" / disc
            fresh = work / "fresh-package"
            shutil.copytree(package, fresh)
            # LDFLAGS lands in all three metadata records through the planner's own cache key.
            user = "SyntheticReviewer"
            os.environ["LDFLAGS"] = f"-Wl,-R{self.HOME}/{user}/sdk"
            with self.subTest(LDFLAGS=os.environ["LDFLAGS"]):
                try:
                    status, text = build("linkflag")
                finally:
                    os.environ.pop("LDFLAGS", None)
                self.assertNotEqual(status, 0)
                self.assertIn("local path", text)
                for record in ("package.json", "build-report.json", "completion-manifest.json"):
                    self.assertIn(user.encode(), (package / record).read_bytes(), record)
                self.assertEqual(archive.read_bytes(), earlier)
                files = nk_cli.read_android_export_archive(archive, disc)
                self.assertFalse([name for name, data in files.items() if user.encode() in data])
            # The fresh build's cache entry, with one file more, behind a link at the cache
            # folder or above it: the next build would reuse it for the archive.
            key = package_cache.package_cache_key(fresh)
            cache_dir = fixture.user_root / "cache" / "packages" / disc
            entry = package_cache.cache_entry_root(cache_dir, key) / "package"
            if not entry.exists():
                shutil.copytree(fresh, entry)
            (entry / "extra-marker.bin").write_bytes(self._REDIRECT_MARKER)
            package_cache.write_completion_manifest(entry, key)
            self.assertEqual(package_cache.validate_package_cache(entry, expected_key=key),
                             (True, ""))
            installed = (package / "completion-manifest.json").read_bytes()
            for kind in self._link_kinds():
                for spelled in (fixture.user_root / "cache",
                                fixture.user_root / "cache" / "packages", cache_dir):
                    with self.subTest(kind=kind, level=spelled.name):
                        elsewhere = work / "user" / "unrelated" / spelled.name
                        elsewhere.parent.mkdir(exist_ok=True)
                        spelled.rename(elsewhere)
                        self._make_link(kind, spelled, elsewhere)
                        try:
                            status, text = build(f"redirect-{kind}-{spelled.name}")
                        finally:
                            self._remove_link(spelled)
                            elsewhere.rename(spelled)
                        self.assertNotEqual(status, 0)
                        self.assertIn("link or junction", text)
                        self.assertNotIn("entry reused", text)
                        self.assertNotIn("PACKAGE_REUSED", text)
                        self.assertEqual(archive.read_bytes(), earlier)
                        self.assertFalse((package / "extra-marker.bin").exists())
                        self.assertEqual((package / "completion-manifest.json").read_bytes(),
                                         installed)

    # Round 5 (#4212, R4.2): no option is known by name any more; an absolute path is found
    # wherever it begins in an argument. The shapes the review found, and more.
    _USER = "SyntheticReviewer"

    def _user_folder_shapes(self) -> tuple[str, ...]:
        user, home, users = self._USER, self.HOME, self.USERS
        return (
            f"-Wl,-R{home}/{user}/sdk", f"-Wl,-RC:/{users}/{user}/lib",
            f"@\\{users}\\{user}\\args.rsp", f"-I\\{users}\\{user}\\sdk",
            f"@C:/{users}/{user}/args.rsp", f"-Wl,@{home}/{user}/flags.rsp",
            f"-include-pch{home}/{user}/inputs.pch", f"-Xlinker -R{home}/{user}/lib",
            f"-Wl,-rpath={home}/{user}/lib", f"-Wl,-rpath,{home}/{user}/lib",
            f"-L {home}/{user}/lib", f"-fdebug-prefix-map={home}/{user}/src=.",
            f"-ffile-prefix-map=/{users}/{user}=.", f"PATH=/usr/bin:{home}/{user}/bin",
            f"-B{home}/{user}/bin", f"-MF{home}/{user}/x.d", f"-Wl,-Map,{home}/{user}/x.map",
            f"-Wl,--sysroot,C:\\{users}\\{user}", f"-I\\\\server\\{user}\\sdk",
            f"-I//server/{user}/sdk", f"-R~{user}/sdk", f"-I~/{user}",
            f'-DROOT=\\"{home}/{user}\\"', f"-isystemC:{users}\\{user}\\sdk",
            f"x%2F{users}%2F{user}", f"file:///C:/{users}/{user}", f"-Wl,-R,{home}/{user}",
            f"-Wl,-rpath-link={home}/{user}/lib", f"--sysroot {home}/{user}/ndk",
            f"-Wl,--dynamic-linker={home}/{user}/ld.so", f"-T{home}/{user}/link.ld",
            f"-specs={home}/{user}/nano.specs", f"-Xclang -load -Xclang {home}/{user}/x.so",
        )

    def test_no_user_folder_survives_in_any_archived_metadata_record(self) -> None:
        records = ("package.json", "build-report.json", "completion-manifest.json")
        for shape in self._user_folder_shapes():
            with self.subTest(link_flags=shape):
                real = self._real_export()
                self.assertEqual(self._run_stage(real, self.nk_cli._package_promote), (0, None))
                earlier = real.archive.read_bytes()
                fixture = real.fixture
                fixture.key = functools.partial(type(fixture).key, fixture, link_flags=shape)
                flagged, flagged_key = fixture._completed_package("flagged")
                for record in records:  # the shape reached all three records
                    self.assertIn(self._USER.encode(), (flagged / record).read_bytes(), record)
                real.state.build_dir = flagged
                real.state.cache_key = flagged_key
                status, error = self._run_stage(real, self.nk_cli._package_promote)
                self.assertIsNone(status)
                self.assertIsInstance(error, self.nk_cli.AndroidArchiveError)
                self.assertIn("local path", str(error))
                self.assertEqual(real.archive.read_bytes(), earlier)
                files = self.nk_cli.read_android_export_archive(real.archive, real.disc)
                for record in records:
                    self.assertNotIn(self._USER.encode(),
                                     files[f"packages/{real.disc}/{record}"], record)

    def test_every_generated_join_of_a_user_folder_is_refused(self) -> None:
        user, home, users = self._USER, self.HOME, self.USERS
        forms = (
            f"{home}/{user}/x", f"/{users}/{user}/x", f"/opt/{user}/x", f"C:/{users}/{user}/x",
            f"C:\\{users}\\{user}\\x", f"\\{users}\\{user}\\x", f"\\\\host\\{user}\\x",
            f"//host/{user}/x", f"~{user}/x", f"D:{user}\\x",
        )
        # Joined with no separator, an option's value starts right after its name: one letter,
        # two or three capitals, or a lowercase name (as compilers and linkers read them).
        joined = tuple(f"-{letter}" for letter in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") + (
            "-MF", "-MT", "-MQ", "-MMD", "-isystem", "-iquote", "-idirafter", "-include",
            "-include-pch", "-isysroot", "-imacros", "-iframework", "-rpath", "-resource-dir",
            "--sysroot", "-specs", "-fprofile-use", "-fdebug-prefix-map", "--include-directory")
        # With a separator, any option at all, whatever its spelling.
        separated = joined + ("-Xlinker", "-Wl", "-Map", "-Xclang", "--Output", "-zNow")
        wrappers = ("{}", "-Wl,{}", "-Xlinker {}", "-O2 {} -g")
        check_text = self.nk_cli._android_archive_pc_path_in_text
        check_json = self.nk_cli._android_archive_pc_path_in_json
        missed = []
        for form in forms:
            arguments = [option + form for option in joined]
            arguments += [option + separator + form for option in separated
                          for separator in ("=", ",", ":", " ")]
            arguments += ["@" + form, form]
            for argument in arguments:
                for wrapper in wrappers:
                    text = wrapper.format(argument)
                    if check_text(text) is None or check_json(text.split(" ")) is None \
                            or check_json({"flags": text}) is None:
                        missed.append(text)
        self.assertEqual(missed, [])
        # The controls: relative paths, web addresses, PSP paths and licence text stay accepted.
        relative = (f"assets{home}/x", f"assets/{users}/readme", "$(BUILD_DIR)/x.o",
                    "../shared/include", "include", f"https://example.invalid{home}/x",
                    "disc0:/PSP_GAME/USRDIR/x.prx")
        accepted = [option + separator + path for path in relative
                    for option in separated for separator in ("=", ",", " ")]
        # One capital joined to a relative path; a lowercase letter could be the start of a
        # lowercase option name, so -oassets/x is read as -oassets then /x (refused: fail closed).
        accepted += [f"-{letter}{path}" for path in relative[:5] for letter in "ILRBFT"]
        accepted += ["sublicense, and /or sell", "~5 MiB", "and/or", "/*", "*/",
                     "contact: team@example.invalid", "[LICENSE](../../LICENSE)",
                     "-Wl,-rpath,$ORIGIN", "-Wl,--gc-sections,-z,now", "ms0:/PSP/GAME"]
        refused = [text for text in accepted if check_text(text) is not None]
        self.assertEqual(refused, [])

    # Round 5 (#4212, R4.3): an earlier archive the comparison cannot read, whatever the reason,
    # is reported and kept; the ordinary export goes on.
    def test_an_unreadable_earlier_archive_never_stops_an_ordinary_export(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        identity = self._valid_identity()
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, mock.Mock(is_json_stdout=True), write_archive=True)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        member = f"packages/{self.DISC}/completion-manifest.json"
        stored = archive_path.read_bytes()

        def recompressed() -> bytearray:
            source = io.BytesIO(stored)
            target = io.BytesIO()
            with zipfile.ZipFile(source) as old, \
                    zipfile.ZipFile(target, "w", compression=zipfile.ZIP_DEFLATED) as new:
                for info in old.infolist():
                    new.writestr(info.filename, old.read(info), zipfile.ZIP_DEFLATED)
            return bytearray(target.getvalue())

        def headers(data: bytearray) -> tuple[int, int, int]:
            """The local header, its data start, and the central header of the member."""
            with zipfile.ZipFile(io.BytesIO(bytes(data))) as archive:
                info = archive.getinfo(member)
            local = info.header_offset
            name_length, extra_length = struct.unpack_from("<HH", data, local + 26)
            name = member.encode()
            central = data.find(b"PK\x01\x02")
            while data[central + 46:central + 46 + len(name)] != name:
                central = data.find(b"PK\x01\x02", central + 4)
            return local, local + 30 + name_length + extra_length, central

        def damaged_deflate() -> bytearray:
            data = recompressed()
            _local, start, _central = headers(data)
            data[start:start + 5] = b"\x00\x01\x00\x01\x00"  # a stored block of wrong length
            return data

        def unsupported_method() -> bytearray:
            data = recompressed()
            local, _start, central = headers(data)
            struct.pack_into("<H", data, local + 8, 99)
            struct.pack_into("<H", data, central + 10, 99)
            return data

        def encrypted() -> bytearray:
            data = recompressed()
            local, _start, central = headers(data)
            struct.pack_into("<H", data, local + 6, struct.unpack_from("<H", data, local + 6)[0] | 1)
            struct.pack_into("<H", data, central + 8,
                             struct.unpack_from("<H", data, central + 8)[0] | 1)
            return data

        # A readable recompressed archive still compares as the same export.
        archive_path.write_bytes(bytes(recompressed()))
        same = mock.Mock(is_json_stdout=True)
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, same, write_archive=False)
        self.assertIn("are the same as in the current export folders",
                      "\n".join(call.args[0] for call in same.log.call_args_list))
        for name, make in (("damaged deflate data", damaged_deflate),
                           ("unsupported compression", unsupported_method),
                           ("encrypted entry", encrypted)):
            with self.subTest(earlier=name):
                data = bytes(make())
                archive_path.write_bytes(data)
                reporter = mock.Mock(is_json_stdout=True)
                self.nk_cli._record_title_input_identity(
                    self.root, identity, package, reporter, write_archive=False)
                messages = "\n".join(call.args[0] for call in reporter.log.call_args_list)
                self.assertIn("could not be compared", messages)
                self.assertIn("may be stale", messages)
                self.assertIn("ANDROID_EXPORT:", messages)
                self.assertEqual(archive_path.read_bytes(), data)

    def test_a_plain_export_says_only_what_it_compared(self) -> None:
        self._invented_tree()
        package = self.export / "packages" / self.DISC
        identity = self._valid_identity()
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, mock.Mock(is_json_stdout=True), write_archive=True)
        archive_path = self.nk_cli.android_export_archive_path(self.export, self.DISC)
        unchanged = mock.Mock(is_json_stdout=True)
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, unchanged, write_archive=False)
        messages = "\n".join(call.args[0] for call in unchanged.log.call_args_list)
        self.assertIn(f"{archive_path.name} was not rewritten", messages)
        self.assertIn("are the same as in the current export folders", messages)
        self.assertNotIn("does not match", messages)
        self.assertNotIn("WARNING", messages)
        archive_path.write_bytes(b"not an archive")
        damaged = mock.Mock(is_json_stdout=True)
        self.nk_cli._record_title_input_identity(
            self.root, identity, package, damaged, write_archive=False)
        messages = "\n".join(call.args[0] for call in damaged.log.call_args_list)
        self.assertIn("could not be compared", messages)
        self.assertIn("may be stale", messages)
        self.assertNotIn("does not match", messages)
        self.assertEqual(archive_path.read_bytes(), b"not an archive")

    def test_the_build_package_help_lists_the_archive_option(self) -> None:
        result = subprocess.run(
            [sys.executable, str(ROOT / "tools" / "nk_cli.py"), "build-package", "--help"],
            capture_output=True, encoding="utf-8", errors="replace", check=False,
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("--android-archive", result.stdout)
        self.assertIn(".nkandroid", result.stdout)


# A local run of the whole export route: the arm64 Nakagawa APK whose libSDL3.so the package
# links, and the NDK (found as the build finds it). Without them the route reports NOT_RUN.
ANDROID_EXPORT_APK = "NK_ANDROID_EXPORT_APK"


class AndroidPackageExportRouteTests(unittest.TestCase):
    """The export route end to end (#3956): a source-owned title built for Android on this PC."""

    def test_a_pc_build_for_android_writes_the_inbox_and_keeps_the_pc_package(self) -> None:
        import nk_cli  # noqa: PLC0415

        apk = os.environ.get(ANDROID_EXPORT_APK)
        if not apk:
            self.skipTest(f"NOT_RUN: {ANDROID_EXPORT_APK} names no arm64 Nakagawa APK")
        try:
            clang = nk_cli._resolve_android_ndk_clang(None, os.environ)
        except nk_cli.PackageBuildError as exc:
            self.skipTest(f"NOT_RUN: {exc}")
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
        self.assertEqual([path.name for path in package.rglob("*.dll")], [])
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


_TITLE_LIBRARY_PROBE ="""package io.github.jstar269.nakagawa;

public final class TitleLibraryProbe {
    public static void main(String[] args) {
        if (args[0].equals("--launch-file")) {
            for (int i = 2; i < args.length; i++) {
                System.out.println(TitleLibrary.launchFile(args[i], args[1]) == null ? "REFUSED" : "OK");
            }
            return;
        }
        if (args[0].equals("--write-status")) {
            boolean recorded = TitleLibrary.writeStatus(args[1], Integer.parseInt(args[2]));
            System.out.println(recorded ? "RECORDED" : "FAILED");
            return;
        }
        for (int i = 2; i < args.length; i++) {
            TitleLibrary.Choice choice = TitleLibrary.resolve(args[i], args[0], args[1]);
            System.out.println(choice == null ? "REFUSED" : choice.path + "|" + choice.bundledName);
        }
    }
}
"""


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
        classes = cls.work / "classes"
        subprocess.run([javac, "-d", str(classes), "-encoding", "UTF-8",
                        str(ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                            "nakagawa" / "TitleLibrary.java"),
                        str(package / "TitleLibraryProbe.java")],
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

    def test_a_built_title_loads_by_its_path_in_the_files_folder(self) -> None:
        built = self.files / "Nakagawa" / "packages" / "ULUS00000" / "libULUS00000.so"
        self.assertEqual(self._resolve(built.as_posix()), [f"{self._abs(built)}|"])
        if self.links:
            self.assertEqual(self._resolve((self.files / "inside.so").as_posix()), [f"{self._abs(built)}|"])

    def test_a_bundled_demo_loads_by_the_path_the_launcher_validated(self) -> None:
        """An nk.demos package is unpacked to <files>/demos/packages/<disc>/ and Play names its
        library by that absolute path (the validated package's executable), as for a package
        the player built (#360)."""
        demo = self.files / "demos" / "packages" / "TEST00007" / "libshowcase-scene.so"
        self.assertEqual(self._resolve(demo.as_posix()), [f"{self._abs(demo)}|"])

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

    def test_only_the_launchers_status_files_are_accepted(self) -> None:
        """A debug build exports TitleActivity, so its env extra may come from any app: the exit
        and pid files it names are written by renaming over them, and only the launcher's
        title-launch-<pid>-<serial>.<exit|pid> names are taken."""
        cache = (self.files / "Nakagawa" / "cache").as_posix()
        self.assertEqual(self._probe("--launch-file", "exit", f"{cache}/title-launch-4242-1.exit"), ["OK"])
        self.assertEqual(self._probe("--launch-file", "pid", f"{cache}/title-launch-4242-17.pid"), ["OK"])
        refused = [
            (self.files / "Nakagawa" / "settings.json").as_posix(),
            f"{cache}/title-launch-4242-1.pid",          # the other status file
            f"{cache}/title-launch-4242-1.exit.tmp",
            f"{cache}/title-launch-x-1.exit",
            f"{cache}/title-launch-1-1.exit/../settings.json",
            "",
        ]
        self.assertEqual(self._probe("--launch-file", "exit", *refused), ["REFUSED"] * len(refused))

    def test_a_status_is_recorded_only_when_written_in_full(self) -> None:
        """As nk_android_title.c's write_number_file: the temporary file is renamed over the
        status file only after the whole number is written, so a failed write publishes
        nothing the launcher could read as a status."""
        folder = self.work / "status"
        folder.mkdir(exist_ok=True)
        good = folder / "title-launch-1-1.exit"
        self.assertEqual(self._probe("--write-status", str(good), "126"), ["RECORDED"])
        self.assertEqual(good.read_text(encoding="ascii"), "126\n")
        self.assertFalse((folder / "title-launch-1-1.exit.tmp").exists())
        bad = folder / "title-launch-1-2.exit"
        (folder / "title-launch-1-2.exit.tmp").mkdir()   # the temporary file cannot be written
        self.assertEqual(self._probe("--write-status", str(bad), "126"), ["FAILED"])
        self.assertFalse(os.path.lexists(bad), "a failed write must not be renamed into place")

    def test_title_activity_loads_only_what_title_library_allows(self) -> None:
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        self.assertIn("TitleLibrary.resolve(\n                    library, "
                      "getApplicationInfo().nativeLibraryDir, getFilesDir().getPath());", source)
        self.assertRegex(source, r"if \(choice == null\) \{[^}]*endProcess\(EXIT_REFUSED\);")
        self.assertIn("static final int EXIT_REFUSED = 126;", source)
        self.assertIn("Process.killProcess(Process.myPid());", source)
        # The env is applied before the library is chosen, so a refusal can record its status.
        self.assertLess(source.index("NakagawaHost.setenv(name, value);"),
                        source.index("TitleLibrary.resolve("))

    def test_title_activity_takes_only_the_launchers_status_files(self) -> None:
        source = (ANDROID / "app" / "src" / "main" / "java" / "io" / "github" / "jstar269" /
                  "nakagawa" / "TitleActivity.java").read_text(encoding="utf-8")
        check = source.index("TitleLibrary.launchFile(value, suffix) == null")
        self.assertIn('name.equals("NK_ANDROID_EXIT_FILE") ? "exit"', source)
        self.assertIn('name.equals("NK_ANDROID_PID_FILE") ? "pid"', source)
        self.assertLess(check, source.index("NakagawaHost.setenv(name, value);"))
        self.assertIn("continue;", source[check:source.index("NakagawaHost.setenv(name, value);")])
        # The exit status is written only through TitleLibrary.writeStatus.
        self.assertIn("TitleLibrary.writeStatus(mExitFile, status)", source)
        self.assertNotIn("renameTo(", source)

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
                        main.group(1).index("endProcess(EXIT_NOT_STARTED);"))
        created = source[source.index("super.onCreate(savedInstanceState);"):]
        self.assertRegex(created, r"^super\.onCreate\(savedInstanceState\);\s+if \(mBrokenLibraries\) \{"
                                  r"[^}]*endProcess\(EXIT_NOT_STARTED\);")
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
    if (strcmp(mode, "font-dir") == 0) {
        const char *font = getenv("SR_FONTDIR");
        say("fontdir=");
        say(font ? font : "(unset)");
        say(" ");
        return 10;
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
        for section in ("cloud-backup", "device-transfer"):
            element = rules.find(section)
            self.assertIsNotNone(element, section)
            assert element is not None
            self.assertEqual(element.findall("include"), [], section)
            excluded = {(rule.get("domain"), rule.get("path")) for rule in element.findall("exclude")}
            self.assertEqual(excluded, {("root", "."), ("device_root", "."), ("external", ".")}, section)
        # The store text promises exactly this.
        self.assertIn("Android's backup and device transfer copy none of your games, packages or saves",
                      (self.STORE / "full_description.txt").read_text(encoding="utf-8"))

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

    def test_the_store_images_have_the_stores_sizes(self) -> None:
        for name, size in {"icon.png": (512, 512), "featureGraphic.png": (1024, 500)}.items():
            with self.subTest(name=name):
                data = (self.STORE / "images" / name).read_bytes()
                self.assertEqual(data[:8], b"\x89PNG\r\n\x1a\n")
                self.assertEqual(data[12:16], b"IHDR")
                self.assertEqual(struct.unpack(">II", data[16:24]), size)


if __name__ == "__main__":
    unittest.main()
