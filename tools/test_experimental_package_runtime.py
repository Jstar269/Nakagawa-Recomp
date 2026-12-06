"""Check the generic Experimental package declaration reader.

The reader is shared runtime code: it must accept only a declaration for the
exact image, and it must expose symbolic names and values without carrying a
title's addresses in C.
"""

from __future__ import annotations

import json
import hashlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent


class ExperimentalPackageRuntimeTests(unittest.TestCase):
    def test_symbolic_declaration_is_read_and_nonmatching_image_is_refused(self) -> None:
        temp = Path(tempfile.mkdtemp(prefix="nk-experimental-runtime-"))
        try:
            harness = temp / "harness.c"
            package = temp / "package.json"
            exe = temp / "harness.exe"
            image = bytes(64)
            document = {
                "schema_version": 1,
                "id": "test.package",
                "display_name": "Test package",
                "version": "0.1.0",
                "category": "guest_memory_code_hook",
                "target_title_id": "experimental-test00000",
                "capabilities": ["native_aiming"],
                "status": "experimental",
                "experimental_reason": "Synthetic test.",
                "executable_sha256": hashlib.sha256(image).hexdigest(),
                "guest_addresses": [
                    {"address": "0x08801000", "width": 4, "access": "read",
                     "purpose": "Read the synthetic camera"},
                ],
                "frame_input_writes": [
                    {"address": "0x08801004", "width": 4, "access": "write",
                     "purpose": "Write the synthetic camera"},
                ],
                "guest_symbols": {
                    "camera": "0x08801000",
                    "camera_write": "0x08801004",
                },
                "guest_fields": {
                    "camera_target": {
                        "base": "camera",
                        "offset": 8,
                        "width": 4,
                        "access": "write",
                        "purpose": "Write the synthetic camera target",
                        "indirect": False,
                    }
                },
                "guest_values": {"active": 1234},
            }
            package.write_text(json.dumps(document), encoding="utf-8")
            harness.write_text(
                """
#include "experimental_package.h"
#include "recomp.h"
#include "vfpu_tables.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    (void)argc;
    uint8_t image[64] = {0};
    NkExperimentalPackage package;
    assert(nk_experimental_package_load(argv[1], 0, image, sizeof image, &package));
    uint32_t value = 0;
    assert(nk_experimental_package_symbol(&package, "camera", &value));
    assert(value == 0x08801000u);
    assert(nk_experimental_package_value(&package, "active", &value));
    assert(value == 1234u);
    assert(nk_experimental_package_access_ok(&package, 0x08801004u, 4u, true));
    assert(!nk_experimental_package_access_ok(&package, 0x08802000u, 4u, true));
    uint32_t width = 0;
    assert(nk_experimental_package_field(&package, "camera_target", 0x08801000u,
                                          &value, &width, true));
    assert(value == 0x08801008u && width == 4u);
    assert(nk_experimental_package_field_access_ok(&package, "camera_target",
                                                   0x08801000u, 4u, true));
    assert(!nk_experimental_package_field_access_ok(&package, "missing_field",
                                                    0x08801000u, 4u, true));
    assert(!nk_experimental_package_field_access_ok(&package, "camera_target",
                                                    0x08801000u, 2u, true));
    {
        NkExperimentalPackage unloaded;
        memset(&unloaded, 0, sizeof unloaded);
        assert(!nk_experimental_package_access_ok(&unloaded, 0x08801004u, 4u, true));
        assert(!nk_experimental_package_field(&unloaded, "camera_target", 0x08801000u,
                                              &value, &width, true));
    }
    image[0] = 1;
    assert(!nk_experimental_package_load(argv[1], 0, image, sizeof image, &package));
    puts("PASS: Experimental package declaration and exact-image check");
    return 0;
}
""",
                encoding="utf-8",
            )
            compiler = shutil.which("gcc")
            self.assertIsNotNone(compiler)
            built = subprocess.run(
                [
                    str(compiler), "-std=gnu11", "-O2", "-Wall", "-Wextra",
                    "-Werror=implicit-function-declaration", "-Werror=incompatible-pointer-types",
                    "-Isrc/rt", "-Isrc/core",
                    "-o", str(exe), str(harness),
                    str(ROOT / "src/rt/experimental_package.c"),
                    str(ROOT / "src/core/nk_json.c"),
                    str(ROOT / "src/core/nk_shared_helpers.c"),
                    str(ROOT / "src/rt/vfpu_tables.c"),
                    "-lm",
                ],
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(built.returncode, 0, built.stderr)
            ran = subprocess.run([str(exe), str(package)], cwd=ROOT,
                                 capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr)
            self.assertIn("PASS", ran.stdout)
        finally:
            shutil.rmtree(temp, ignore_errors=True)


if __name__ == "__main__":
    unittest.main()
