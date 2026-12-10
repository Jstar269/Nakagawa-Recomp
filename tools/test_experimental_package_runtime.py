# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check the generic Experimental package reader and its guest access (src/rt/experimental_package.c).

The reader is shared runtime code: it must load only the declaration the build was made with,
for the exact executable codegen translated and only for an Ace launch; it must reach guest
memory only through the accesses the declaration lists; and with every switch off, or outside
an Ace launch, a host_value site must give the game its own value. The harness drives the
production functions with a synthetic guest memory, so no title and no runtime are needed.
"""

from __future__ import annotations

import copy
import hashlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import enhancement_package  # noqa: E402

GCC = shutil.which("gcc") or shutil.which("cc")
EXECUTABLE_SHA256 = hashlib.sha256(b"synthetic executable").hexdigest()


def _declaration() -> dict[str, Any]:
    return {
        "schema_version": 1,
        "id": "test.package",
        "display_name": "Test package",
        "version": "0.1.0",
        "category": "guest_memory_code_hook",
        "target_title_id": "experimental-test00000",
        "capabilities": ["native_aiming", "menu_shortcuts", "projection_fov", "host_value"],
        "hooks": [{"symbol": "synthetic_camera", "type": "notify"}],
        "status": "experimental",
        "experimental_reason": "Synthetic test.",
        "executable_sha256": EXECUTABLE_SHA256,
        "guest_addresses": [
            {"address": "0x08801000", "width": 4, "access": "read", "purpose": "Read the camera pointer"},
            {"address": "0x08801004", "width": 2, "access": "read", "purpose": "Read the gameplay state"},
            {"address": "0x08801008", "width": 4, "access": "read", "purpose": "Read the camera mode"},
            {"address": "0x0880100c", "width": 4, "access": "read", "purpose": "Read the zoom"},
        ],
        "frame_input_writes": [
            {"address": "0x08801010", "width": 4, "access": "write", "purpose": "Write a declared word"},
        ],
        "guest_symbols": {
            "camera_pointer": "0x08801000",
            "gameplay_state": "0x08801004",
            "camera_state": "0x08801008",
            "zoom": "0x0880100c",
            "declared_word": "0x08801010",
        },
        "guest_fields": {
            "camera_pointer_value": {"base": "camera_pointer", "offset": 0, "width": 4, "access": "read",
                                     "purpose": "Read the camera pointer", "indirect": False},
            "gameplay_state_value": {"base": "gameplay_state", "offset": 0, "width": 2, "access": "read",
                                     "purpose": "Read the gameplay state", "indirect": False},
            "camera_state_value": {"base": "camera_state", "offset": 0, "width": 4, "access": "read",
                                   "purpose": "Read the camera mode", "indirect": False},
            "zoom_value": {"base": "zoom", "offset": 0, "width": 4, "access": "read",
                           "purpose": "Read the zoom", "indirect": False},
            "declared_word_write": {"base": "declared_word", "offset": 0, "width": 4, "access": "write",
                                    "purpose": "Write the declared word", "indirect": False},
            "camera_marker": {"base": "camera_pointer", "offset": 16, "width": 4, "access": "read",
                              "purpose": "Check the camera", "indirect": True},
            "camera_tag": {"base": "camera_pointer", "offset": 20, "width": 4, "access": "read",
                           "purpose": "Check the camera type", "indirect": True},
            "camera_yaw": {"base": "camera_pointer", "offset": 24, "width": 4, "access": "read",
                           "purpose": "Read the yaw", "indirect": True},
            "camera_yaw_write": {"base": "camera_pointer", "offset": 24, "width": 4, "access": "write",
                                 "purpose": "Set the yaw", "indirect": True},
            "camera_pitch": {"base": "camera_pointer", "offset": 28, "width": 4, "access": "read",
                             "purpose": "Read the pitch", "indirect": True},
            "camera_pitch_write": {"base": "camera_pointer", "offset": 28, "width": 4, "access": "write",
                                   "purpose": "Set the pitch", "indirect": True},
        },
        "guest_values": {
            "camera_marker_value": 4294967295,
            "camera_mode_excluded": 16,
            "camera_tag_value": 1234,
            "gameplay_active": 7,
            "gameplay_menu": 8,
            "menu_back_key": 113,
            "menu_confirm_key": 101,
        },
    }


HARNESS = r"""
#include "experimental_package.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

/* 64 KiB of synthetic guest memory at 0x08800000, and 4 KiB at the start of VRAM, which the
   host maps as guest memory but which is not user RAM; everything else is unmapped. */
#define BASE 0x08800000u
#define SIZE 0x10000u
#define VRAM 0x04000000u
static uint8_t g_ram[SIZE];
static uint8_t g_vram[0x1000];
static unsigned g_writes;

static bool in_ram(uint32_t a, uint32_t w) { return a >= BASE && a - BASE <= SIZE - w; }
static bool in_vram(uint32_t a, uint32_t w) { return a >= VRAM && a - VRAM <= sizeof g_vram - w; }
static bool mapped(uint32_t a, uint32_t w) { return in_ram(a, w) || in_vram(a, w); }
static uint8_t *host(uint32_t a, uint32_t w) {
    assert(mapped(a, w));
    return in_ram(a, w) ? &g_ram[a - BASE] : &g_vram[a - VRAM];
}
static bool readable(void *u, uint32_t a, uint32_t w) { (void)u; return mapped(a, w); }
static bool writable(void *u, uint32_t a, uint32_t w) { (void)u; return mapped(a, w); }
static uint32_t rd(void *u, uint32_t a, uint32_t w) {
    (void)u;
    uint32_t v = 0;
    memcpy(&v, host(a, w), w);
    return v;
}
static void wr(void *u, uint32_t a, uint32_t w, uint32_t v) {
    (void)u;
    memcpy(host(a, w), &v, w);
    g_writes++;
}
static void put32(uint32_t a, uint32_t v) { memcpy(&g_ram[a - BASE], &v, 4); }
static void put16(uint32_t a, uint16_t v) { memcpy(&g_ram[a - BASE], &v, 2); }
static uint32_t get32(uint32_t a) { uint32_t v; memcpy(&v, &g_ram[a - BASE], 4); return v; }
static uint32_t fbits(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static const NkExperimentalGuestIo io = { readable, writable, rd, wr, NULL };

#define CAMERA 0x08802000u

static void camera_in_play(void) {
    memset(g_ram, 0, sizeof g_ram);
    put32(0x08801000u, CAMERA);
    put16(0x08801004u, 7);
    put32(0x08801008u, 1);
    put32(0x0880100cu, fbits(1.0f));
    put32(CAMERA + 16u, 0xffffffffu);
    put32(CAMERA + 20u, 1234u);
    put32(CAMERA + 24u, fbits(0.5f));
    put32(CAMERA + 28u, fbits(0.25f));
}

static int load_case(const char *path, const char *exe, const char *decl, bool ace,
                     NkExperimentalPackage *pkg) {
    return nk_experimental_package_load(path, exe, decl, ace, pkg);
}

int main(int argc, char **argv) {
    assert(argc == 4);
    const char *good = argv[1], *exe = argv[2], *decl = argv[3];
    NkExperimentalPackage pkg;

    /* Loading: only for an Ace launch, only a build that recorded a package, only the
       declaration it was made with, only for the executable it translated. */
    assert(!load_case(good, exe, decl, false, &pkg) && !pkg.loaded);
    assert(strstr(pkg.why, "Ace") != NULL);
    assert(!load_case(good, "", "", true, &pkg) && strstr(pkg.why, "no Experimental package"));
    char other[65];
    snprintf(other, sizeof other, "%s", decl);
    other[0] = other[0] == '0' ? '1' : '0';
    assert(!load_case(good, exe, other, true, &pkg) && strstr(pkg.why, "made with"));
    snprintf(other, sizeof other, "%s", exe);
    other[0] = other[0] == '0' ? '1' : '0';
    assert(!load_case(good, other, decl, true, &pkg) && strstr(pkg.why, "another executable"));
    assert(load_case(good, exe, decl, true, &pkg) && pkg.loaded);

    /* The access list is exact: address, width and direction. Nothing else, even with
       writable indirect fields declared. */
    assert(nk_experimental_package_access_ok(&pkg, 0x08801010u, 4u, true));
    assert(nk_experimental_package_access_ok(&pkg, 0x08801000u, 4u, false));
    assert(!nk_experimental_package_access_ok(&pkg, 0x08801000u, 4u, true));
    assert(!nk_experimental_package_access_ok(&pkg, 0x08801010u, 2u, true));
    assert(!nk_experimental_package_access_ok(&pkg, 0x08802000u, 4u, true));
    assert(!nk_experimental_package_access_ok(&pkg, 0x09F00000u, 4u, true));
    assert(!nk_experimental_package_access_ok(&pkg, CAMERA + 24u, 4u, true));

    /* Direct and indirect fields. An indirect field follows the declared pointer as it is now,
       and must lie in PSP RAM and be mapped. */
    camera_in_play();
    uint32_t address = 0, value = 0;
    assert(nk_experimental_package_resolve(&pkg, "declared_word_write", 4u, true, &io, &address));
    assert(address == 0x08801010u);
    assert(!nk_experimental_package_resolve(&pkg, "declared_word_write", 4u, false, &io, &address));
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw_write", 2u, true, &io, &address));
    assert(nk_experimental_package_resolve(&pkg, "camera_yaw_write", 4u, true, &io, &address));
    assert(address == CAMERA + 24u);
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw", 4u, true, &io, &address));
    assert(!nk_experimental_package_resolve(&pkg, "missing", 4u, false, &io, &address));
    put32(0x08801000u, 0x09F00000u);          /* in RAM, not mapped here */
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw_write", 4u, true, &io, &address));
    put32(0x08801000u, 0x0BFFFFF0u);          /* past the 32 MiB a declaration may name */
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw_write", 4u, true, &io, &address));
    put32(0x08801000u, 0x00010000u);          /* below RAM */
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw", 4u, false, &io, &address));
    put32(0x08801000u, VRAM);                 /* mapped guest memory, but not user RAM */
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw", 4u, false, &io, &address));
    assert(!nk_experimental_package_resolve(&pkg, "camera_yaw_write", 4u, true, &io, &address));
    g_writes = 0;
    assert(!nk_experimental_package_mouse_look(&pkg, &io, VRAM, 1.0f, 0.0f, 100, false, false));
    assert(g_writes == 0);
    put32(0x08801000u, CAMERA + 2u);          /* misaligned object */
    assert(!nk_experimental_package_read(&pkg, "camera_yaw", 4u, &io, &value));
    put32(0x08801000u, 0u);
    assert(!nk_experimental_package_read(&pkg, "camera_yaw", 4u, &io, &value));

    /* The camera: state, mode, marker and tag all have to match. */
    camera_in_play();
    assert(nk_experimental_package_camera(&pkg, &io) == CAMERA);
    put16(0x08801004u, 8);
    assert(nk_experimental_package_camera(&pkg, &io) == CAMERA);
    put16(0x08801004u, 9);
    assert(nk_experimental_package_camera(&pkg, &io) == 0u);
    camera_in_play();
    put32(0x08801008u, 16u);
    assert(nk_experimental_package_camera(&pkg, &io) == 0u);
    camera_in_play();
    put32(CAMERA + 20u, 99u);
    assert(nk_experimental_package_camera(&pkg, &io) == 0u);

    /* Mouse look writes only the two declared camera fields. */
    camera_in_play();
    g_writes = 0;
    assert(nk_experimental_package_mouse_look(&pkg, &io, CAMERA, 10.0f, -5.0f, 100, false, false));
    assert(g_writes == 2u);
    assert(get32(CAMERA + 24u) != fbits(0.5f) && get32(CAMERA + 28u) != fbits(0.25f));
    g_writes = 0;
    assert(!nk_experimental_package_mouse_look(&pkg, &io, CAMERA + 4u, 10.0f, 0.0f, 100, false, false));
    assert(!nk_experimental_package_mouse_look(&pkg, &io, CAMERA, 0.0f, 0.0f, 100, false, false));
    assert(!nk_experimental_package_mouse_look(&pkg, &io, CAMERA, NAN, 0.0f, 100, false, false));
    assert(g_writes == 0u);

    /* host_value: outside an Ace launch, or with its switch off, the game's own value. */
    camera_in_play();
    const uint32_t spread = fbits(2.0f);
    NkExperimentalSwitches authentic = { false, true, true, 50 };
    NkExperimentalSwitches off = { true, false, false, 50 };
    NkExperimentalSwitches on = { true, true, true, 50 };
    const char *handlers[] = { "aim_lock", "shot_spread", "unknown" };
    for (size_t i = 0; i < 3; ++i) {
        assert(nk_experimental_package_host_value(&pkg, handlers[i], 0x5au, CAMERA, &authentic, &io) == 0x5au);
        assert(nk_experimental_package_host_value(&pkg, handlers[i], spread, CAMERA, &authentic, &io) == spread);
        assert(nk_experimental_package_host_value(&pkg, handlers[i], 0x5au, CAMERA, &off, &io) == 0x5au);
        assert(nk_experimental_package_host_value(&pkg, handlers[i], spread, CAMERA, &off, &io) == spread);
    }
    assert(nk_experimental_package_host_value(&pkg, "aim_lock", 0x5au, 0u, &on, &io) == 0u);
    assert(nk_experimental_package_host_value(&pkg, "shot_spread", spread, CAMERA, &on, &io) == fbits(1.0f));
    assert(nk_experimental_package_host_value(&pkg, "shot_spread", spread, CAMERA + 4u, &on, &io) == spread);
    assert(nk_experimental_package_host_value(&pkg, "unknown", 0x5au, CAMERA, &on, &io) == 0x5au);
    {
        NkExperimentalPackage unloaded;
        memset(&unloaded, 0, sizeof unloaded);
        assert(nk_experimental_package_host_value(&unloaded, "aim_lock", 0x5au, 0u, &on, &io) == 0x5au);
        assert(!nk_experimental_package_access_ok(&unloaded, 0x08801010u, 4u, true));
        assert(nk_experimental_package_camera(&unloaded, &io) == 0u);
    }

    /* Menu keys come back as key names, never as raw character codes. */
    char back[2], confirm[2];
    assert(nk_experimental_package_menu_key_names(&pkg, back, confirm));
    assert(strcmp(back, "q") == 0 && strcmp(confirm, "e") == 0);
    puts("PASS: Experimental package reader and guest access");
    return 0;
}
"""


class ExperimentalPackageRuntimeTests(unittest.TestCase):
    def setUp(self) -> None:
        if GCC is None:
            self.skipTest("TOOLCHAIN_MISSING: needs a host C compiler")
        self.temp = Path(tempfile.mkdtemp(prefix="nk-experimental-runtime-"))
        self.addCleanup(shutil.rmtree, self.temp, True)

    def _write(self, name: str, document: dict[str, Any]) -> tuple[Path, str]:
        data = enhancement_package.experimental_declaration_bytes(document)
        path = self.temp / name
        path.write_bytes(data)
        return path, hashlib.sha256(data).hexdigest()

    def _build(self, source: str, name: str) -> Path:
        harness = self.temp / f"{name}.c"
        exe = self.temp / f"{name}.exe"
        harness.write_text(source, encoding="utf-8")
        built = subprocess.run(
            [str(GCC), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror",
             "-Isrc/rt", "-Isrc/core", "-o", str(exe), str(harness),
             str(ROOT / "src/rt/experimental_package.c"), str(ROOT / "src/core/nk_json.c"),
             str(ROOT / "src/core/nk_shared_helpers.c"), str(ROOT / "src/rt/vfpu_tables.c"), "-lm"],
            cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stderr)
        return exe

    def test_the_declaration_is_validated_by_the_python_validator(self) -> None:
        self.assertEqual(enhancement_package.validate_package(_declaration()), _declaration())

    def test_the_package_build_carries_the_declaration_the_runtime_loads(self) -> None:
        """The package build writes the bytes codegen hashed into the generated startup, so the
        reader loads that file with the build's recorded digest; a build of any other package
        records nothing."""
        import title_codegen_plan

        source = self.temp / "ace.json"
        source.write_text(json.dumps(_declaration(), indent=2), encoding="utf-8")
        workspace = self.temp / "package"
        workspace.mkdir()
        package: dict[str, Any] = {"format": "nakagawa-aot-package"}
        title_codegen_plan._record_experimental_declaration(package, workspace, source)
        self.assertEqual(package["experimental_package"], "experimental-package.json")
        carried = workspace / "experimental-package.json"
        expected = enhancement_package.experimental_declaration_bytes(
            enhancement_package.load_and_validate_package(source))
        self.assertEqual(carried.read_bytes(), expected)
        exe = self._build(
            '#include "experimental_package.h"\n#include <stdio.h>\n'
            "int main(int argc, char **argv) {\n"
            "    (void)argc;\n"
            "    NkExperimentalPackage pkg;\n"
            "    bool ok = nk_experimental_package_load(argv[1], argv[2], argv[3], true, &pkg);\n"
            '    puts(ok ? "LOADED" : pkg.why);\n'
            "    return ok ? 0 : 1;\n"
            "}\n", "carried")
        ran = subprocess.run([str(exe), str(carried), EXECUTABLE_SHA256,
                              hashlib.sha256(expected).hexdigest()],
                             cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
        self.assertIn("LOADED", ran.stdout)

        released = copy.deepcopy(_declaration())
        del released["status"]
        for label, path, loaded in (("no package", None, None),
                                    ("a package without the Experimental status", source, released)):
            with self.subTest(label), mock.patch.object(
                    enhancement_package, "load_and_validate_package", return_value=loaded):
                other = self.temp / f"other-{len(label)}"
                other.mkdir()
                plain: dict[str, Any] = {"format": "nakagawa-aot-package"}
                title_codegen_plan._record_experimental_declaration(plain, other, path)
                self.assertEqual(plain, {"format": "nakagawa-aot-package"})
                self.assertEqual(list(other.iterdir()), [])

    def test_reader_and_guest_access_on_the_production_path(self) -> None:
        good, digest = self._write("good.json", _declaration())
        exe = self._build(HARNESS, "harness")
        ran = subprocess.run([str(exe), str(good), EXECUTABLE_SHA256, digest],
                             cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(ran.returncode, 0, ran.stderr + ran.stdout)
        self.assertIn("PASS", ran.stdout)

    def test_a_field_past_the_access_list_is_refused_at_load(self) -> None:
        """Both the validator and the runtime reader refuse a field the access list does not back."""
        direct = _declaration()
        direct["guest_fields"]["declared_word_write"]["offset"] = 4   # 0x08801014: never declared
        pointer = _declaration()
        pointer["guest_addresses"][0]["width"] = 2                     # the pointer is no 4-byte read
        pointer["guest_fields"]["camera_pointer_value"]["width"] = 2
        for label, document, message in (
                ("direct", direct, r"0x08801014 is not a declared write of width 4"),
                ("pointer", pointer, r"pointer camera_pointer of an indirect field is not a declared")):
            with self.subTest(label), self.assertRaisesRegex(
                    enhancement_package.EnhancementPackageError, message):
                enhancement_package.validate_package(copy.deepcopy(document))
        exe = self._build(
            '#include "experimental_package.h"\n#include <stdio.h>\n#include <string.h>\n'
            "int main(int argc, char **argv) {\n"
            "    (void)argc;\n"
            "    NkExperimentalPackage pkg;\n"
            "    if (nk_experimental_package_load(argv[1], argv[2], argv[3], true, &pkg)) return 1;\n"
            '    puts(pkg.why);\n'
            "    return 0;\n"
            "}\n", "refuse")
        for label, document, why in (
                ("direct", direct, "direct guest field"),
                ("pointer", pointer, "indirect guest field")):
            with self.subTest(label):
                path, digest = self._write(f"{label}.json", document)
                ran = subprocess.run([str(exe), str(path), EXECUTABLE_SHA256, digest],
                                     cwd=ROOT, capture_output=True, text=True)
                self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
                self.assertIn(why, ran.stdout)


if __name__ == "__main__":
    unittest.main()
