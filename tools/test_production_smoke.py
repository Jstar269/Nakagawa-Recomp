# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Regressions for the source-owned full-production smoke guest."""

from __future__ import annotations

import argparse
import contextlib
import copy
import dataclasses
from dataclasses import replace
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
from typing import Any, Iterator
import unittest
from unittest import mock
import zlib


ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
GENERATOR_PATH = ROOT / "tests" / "fixtures" / "production_smoke" / "generate.py"
DISPLAY_GENERATOR_PATH = ROOT / "tests" / "fixtures" / "display_smoke" / "generate.py"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

import analyze  # noqa: E402
import enhancement_package  # noqa: E402
import hle_manifest  # noqa: E402
import hle_sources  # noqa: E402
import imports as imports_tool  # noqa: E402
import nk_cli  # noqa: E402
import prxload  # noqa: E402
import title_codegen_plan  # noqa: E402
from test_build_truth import _class_scratch_build_root  # noqa: E402
from test_flight_diff import event as flight_event_fixture, make_bundle as flight_bundle_fixture  # noqa: E402
from test_hle_manifest import LIVE_MEMO  # noqa: E402
from test_iso_parity import (  # noqa: E402
    build_plain_mips_elf,
    build_psp_container,
    create_test_iso_with_modules,
    create_test_iso_with_executables,
)
from test_import_name_safety import build_synthetic_import_prx  # noqa: E402
from test_nk_core import launcher_c_source, launcher_english_catalog  # noqa: E402
from import_fixtures import SYSLIB_EXPORT, build_module_elf  # noqa: E402
from nk_core import package_cache  # noqa: E402
from nk_core.iso_inspect import PBP_BOUNDARY_CODES, runtime_registered_nids  # noqa: E402
from nk_core.types import TitleProfile  # noqa: E402
from makefile_text import read_makefile  # noqa: E402


# The name the Makefile gives a title executable on this host: $(GAME_NAME)$(EXE_EXT), and EXE_EXT
# is ".exe" on Windows and empty elsewhere (mk/runtime_sources.mk, #5263). Spelled out here, not
# read from the generator, so a generator that asks for the wrong name fails.
HOST_EXE = ".exe" if os.name == "nt" else ""


SPEC = importlib.util.spec_from_file_location("production_smoke_generator", GENERATOR_PATH)
if SPEC is None or SPEC.loader is None:
    raise RuntimeError(f"cannot load {GENERATOR_PATH}")
generator = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(generator)

DISPLAY_SPEC = importlib.util.spec_from_file_location(
    "display_smoke_generator", DISPLAY_GENERATOR_PATH
)
if DISPLAY_SPEC is None or DISPLAY_SPEC.loader is None:
    raise RuntimeError(f"cannot load {DISPLAY_GENERATOR_PATH}")
display_generator = importlib.util.module_from_spec(DISPLAY_SPEC)
DISPLAY_SPEC.loader.exec_module(display_generator)


EXPECTED_PRX_SHA256 = "bcbc14f27058263bdfbe086f542c22f3d6274539966b521c25c3d90679c546f6"
EXPECTED_PSP_SHA256 = "678288e4c033fb4b3ba6cd9ff0a857daa959aafcc0acfac26e2450e3cc976c5d"
GAP_EXPECTED_PRX_SHA256 = "ebc81e3a82ea47d1745e07d8ae5ffa0133bc74adbfd919db7c64eb1d7305c06f"


def build_synthetic_cfw_loader(library: bytes = b"SystemCtrlForKernel") -> bytes:
    """Build a small source-owned executable with one CFW-only import."""
    executable, _stub = build_synthetic_import_prx(library, 0)
    executable = bytearray(executable)
    struct.pack_into("<H", executable, 16, 2)  # ordinary ET_EXEC EBOOT
    struct.pack_into("<H", executable, 50, 0)  # no section-name table
    shoff = struct.unpack_from("<I", executable, 32)[0]
    shentsize, shnum = struct.unpack_from("<HH", executable, 46)
    for index in range(shnum):
        struct.pack_into("<I", executable, shoff + index * shentsize, 0)
    phoff = struct.unpack_from("<I", executable, 28)[0]
    struct.pack_into("<I", executable, phoff + 28, 1)  # valid for file offset 0x100
    module_info = 0x100 + 0x40
    module_name = b"SyntheticLoader"
    executable[module_info + 4:module_info + 4 + len(module_name)] = module_name
    struct.pack_into("<I", executable, module_info + 32, 4)
    return bytes(executable)


def build_synthetic_original_elf() -> bytes:
    """Build a linked source-owned MIPS ELF suitable for an experimental profile."""
    executable, _stub = build_synthetic_import_prx(b"sceSynthetic", 0x08804000)
    executable = bytearray(executable)
    struct.pack_into("<H", executable, 16, 2)
    struct.pack_into("<I", executable, 24, 0x08804000)
    phoff = struct.unpack_from("<I", executable, 28)[0]
    struct.pack_into("<II", executable, phoff + 8, 0x08804000, 0x08804000)
    struct.pack_into("<I", executable, phoff + 28, 0x1000)
    shoff = struct.unpack_from("<I", executable, 32)[0]
    shentsize, shnum = struct.unpack_from("<HH", executable, 46)
    for section_index in range(1, shnum - 1):
        address_offset = shoff + section_index * shentsize + 12
        section_address = struct.unpack_from("<I", executable, address_offset)[0]
        struct.pack_into("<I", executable, address_offset, 0x08804000 + section_address)
    struct.pack_into("<H", executable, 50, 0)  # no section-name table
    for section_index in range(shnum):
        struct.pack_into("<I", executable, shoff + section_index * shentsize, 0)
    module_info = 0x100 + 0x40
    module_name = b"SyntheticOriginal"
    executable[module_info + 4:module_info + 4 + len(module_name)] = module_name
    struct.pack_into("<I", executable, module_info + 32, 4)
    return bytes(executable)


def build_synthetic_iso_elf() -> bytes:
    """Build a linked ELF that the ISO preflight accepts as EBOOT.BIN."""
    executable, _stub = build_synthetic_import_prx(b"sceSynthetic", 0x08804000)
    executable = bytearray(executable)
    struct.pack_into("<H", executable, 16, 2)
    struct.pack_into("<I", executable, 24, 0x08804000)
    phoff = struct.unpack_from("<I", executable, 28)[0]
    struct.pack_into("<II", executable, phoff + 8, 0x08804000, 0x08804000)
    struct.pack_into("<I", executable, phoff + 28, 0x100)
    shoff = struct.unpack_from("<I", executable, 32)[0]
    shentsize, shnum = struct.unpack_from("<HH", executable, 46)
    for section_index in range(1, shnum - 1):
        address_offset = shoff + section_index * shentsize + 12
        section_address = struct.unpack_from("<I", executable, address_offset)[0]
        struct.pack_into("<I", executable, address_offset, 0x08804000 + section_address)
    return bytes(executable)


def build_synthetic_decrypted_prx() -> bytes:
    """Build a small source-owned ELF module for decrypted-PRX intake tests."""
    module, _stub = build_synthetic_import_prx(b"sceSynthetic", 0)
    module = bytearray(module)
    phoff = struct.unpack_from("<I", module, 28)[0]
    struct.pack_into("<I", module, phoff + 28, 0x100)
    return bytes(module)


#: The object cache the package builds of this module share (#4167), created by setUpModule
#: and removed with the module. See ``shared_object_cache``.
_SHARED_OBJECT_CACHE: list[Path] = []

#: The cache variables of the package route: where it takes and stores objects (the object
#: cache and the shared library cache) and how large those caches may grow. A caller's
#: values never reach a test here (#4167, #4190 review): setUpModule takes them out of the
#: environment for the whole module, the builds that share objects pin the module's own
#: cache, and the builds whose subject is compilation run with none. Written out, not read
#: from package_cache, so a renamed variable fails ``TestSharedObjectCache``.
CALLER_CACHE_VARIABLES = (
    "NK_OBJECT_CACHE_DIR",
    "NK_SHARED_LIBRARY_CACHE_DIR",
    "NK_OBJECT_CACHE_MAX_BYTES",
    "NK_AOT_CACHE_MAX_ENTRIES",
)


def without_caller_caches(environment: dict[str, str]) -> dict[str, str]:
    """A copy of ``environment`` with none of ``CALLER_CACHE_VARIABLES`` in it.

    Names compare without case: Windows passes a child ``nk_object_cache_dir`` as the same
    variable.
    """
    return {name: value for name, value in environment.items()
            if name.upper() not in CALLER_CACHE_VARIABLES}


def setUpModule() -> None:
    """The package plans build the live HLE manifest in title_codegen_plan, which reads
    hle_manifest.build_manifest by name at call time. LIVE_MEMO serves those builds (#4087).

    Every test runs without the caller's cache variables (#4190 review): they are taken out
    of ``os.environ`` for the whole module and restored after it, so no build, mocked or
    real, in process or in a child, sees a cache this module did not set up.
    """
    patcher = mock.patch.object(hle_manifest, "build_manifest", LIVE_MEMO.build_manifest)
    patcher.start()
    unittest.addModuleCleanup(patcher.stop)
    environment = mock.patch.dict(os.environ, without_caller_caches(dict(os.environ)), clear=True)
    environment.start()
    unittest.addModuleCleanup(environment.stop)
    cache_root = Path(tempfile.mkdtemp(prefix="nk-smoke-objects-"))
    unittest.addModuleCleanup(shutil.rmtree, cache_root, True)
    unittest.addModuleCleanup(_SHARED_OBJECT_CACHE.clear)
    _SHARED_OBJECT_CACHE[:] = [cache_root]


@contextlib.contextmanager
def shared_object_cache() -> Iterator[None]:
    """Send the package builds made inside this context through the module's object cache.

    Most package builds here exercise paths, reports and refusals, not compilation, yet
    each compiled the same runtime objects from nothing (#4167). Inside this context
    ``NK_OBJECT_CACHE_DIR`` names one cache for the whole module, so the package route's
    own object reuse (``title_codegen_plan._run_compile_phase``) takes an object compiled
    by an earlier build. The route keys each object by the compiler's identity, the exact
    compile command and the preprocessed source (``package_cache.object_cache_key``), so
    an object is reused only for the same compile; any changed input compiles afresh
    (``TestSharedObjectCache``). The cache is a new temporary folder for each run of the
    module, so nothing carries over between runs. Every other cache variable is taken out
    of the environment inside it, so no object from outside the module reaches these
    builds.

    Builds whose subject is compilation itself stay outside it and run with no cache
    (``without_caller_caches``):
    ``test_package_action_runs_production_smoke_and_emits_deterministic_contract`` builds
    cold, and ``test_compiled_stage_packages_the_bytes_regeneration_packages`` compares
    a cold compile against the cached one.
    """
    if not _SHARED_OBJECT_CACHE:
        raise AssertionError("setUpModule did not create the shared object cache")
    pinned = without_caller_caches(dict(os.environ))
    pinned[package_cache.OBJECT_CACHE_DIR_ENV] = str(_SHARED_OBJECT_CACHE[0])
    with mock.patch.dict(os.environ, pinned, clear=True):
        yield


class TestProductionSmoke(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="production_smoke_")
        self.addCleanup(self.temporary.cleanup)
        self.out_dir = Path(self.temporary.name)
        self.assertEqual(generator.generate(self.out_dir), 0)
        self.prx_path = self.out_dir / "guest.prx"
        self.psp_path = self.out_dir / "guest.psp"

    def test_generation_is_pinned_and_no_churn(self):
        prx = self.prx_path.read_bytes()
        psp = self.psp_path.read_bytes()
        manifest_path = self.out_dir / "manifest.json"
        # Keep the no-churn check independent of the filesystem's timestamp tick.
        # A redundant rewrite must move these outputs off this old timestamp.
        sentinel_mtime_ns = 946_684_800_000_000_000  # 2000-01-01 UTC
        for path in (self.prx_path, self.psp_path, manifest_path):
            os.utime(path, ns=(sentinel_mtime_ns, sentinel_mtime_ns))
        before = {
            path.name: (path.read_bytes(), path.stat().st_mtime_ns)
            for path in (self.prx_path, self.psp_path, manifest_path)
        }
        self.assertEqual(generator.sha256(prx), EXPECTED_PRX_SHA256)
        self.assertEqual(generator.sha256(psp), EXPECTED_PSP_SHA256)
        self.assertEqual(generator.generate(self.out_dir), 0)
        after = {
            path.name: (path.read_bytes(), path.stat().st_mtime_ns)
            for path in (self.prx_path, self.psp_path, manifest_path)
        }
        self.assertEqual(after, before)
        manifest = json.loads(manifest_path.read_text(encoding="ascii"))
        self.assertEqual(manifest["kind"], "source-owned-psp-production-smoke")
        self.assertEqual(manifest["mode"], "aot")
        self.assertEqual(manifest["load_segments"], 2)
        self.assertEqual(manifest["relocation_count"], 18)
        self.assertEqual(manifest["bss_size"], 0x40)

    def test_gap_fixture_is_pinned_and_keeps_guest_bytes(self):
        gap_dir = self.out_dir / "gap"
        self.assertEqual(generator.generate(gap_dir, mode="aot-gap"), 0)
        prx = (gap_dir / "guest.prx").read_bytes()
        self.assertEqual(generator.sha256(prx), GAP_EXPECTED_PRX_SHA256)
        self.assertEqual(
            generator.sha256((gap_dir / "guest.psp").read_bytes()), EXPECTED_PSP_SHA256
        )
        # The omitted region keeps its full body in the guest IMAGE bytes: an
        # AOT gap is an emission choice, never a byte removal.
        helper_off = generator.HELPER - generator.BASE
        raw_helper = generator.build_text_segment("aot-gap")[helper_off:helper_off + 0x68]
        self.assertIn(struct.pack("<I", 0x08000026), raw_helper)  # j REGION_B
        self.assertEqual(struct.unpack_from("<I", raw_helper, 0x08)[0], 0x24091234)
        self.assertEqual(struct.unpack_from("<I", raw_helper, 0x0C)[0], 0xAD090000)
        self.assertEqual(struct.unpack_from("<I", raw_helper, 0x10)[0], 0x8D020000)
        self.assertEqual(struct.unpack_from("<I", raw_helper, 0x18)[0], 0x24420001)
        manifest = json.loads((gap_dir / "manifest.json").read_text(encoding="ascii"))
        self.assertEqual(manifest["relocation_count"], 20)

    def test_real_loader_analyzer_and_import_parser_accept_fixture(self):
        loaded = prxload.Prx(self.prx_path, generator.BASE, psp_header=self.psp_path)
        load_segments = [segment for segment in loaded.segments if segment["type"] == 1]
        self.assertEqual(len(load_segments), 2)
        self.assertEqual(loaded.psp_bss_size, 0x40)
        self.assertEqual(loaded.relocate(), 18)
        self.assertEqual(len(loaded.mem), 0x10B8)
        pointer_offset = generator.RESULT_POINTER - generator.BASE
        result_offset = generator.RESULT - generator.BASE
        self.assertEqual(struct.unpack_from("<I", loaded.mem, pointer_offset)[0], generator.RESULT)
        self.assertEqual(struct.unpack_from("<I", loaded.mem, result_offset)[0], 0)
        self.assertEqual(loaded.mem[-0x40:], b"\0" * 0x40)

        elf = analyze.Elf(self.prx_path, base=generator.BASE)
        starts, ranges = analyze.analyze(elf)
        self.assertEqual(
            starts,
            {generator.ENTRY, generator.HELPER, generator.IMPORT_STUB,
             generator.STUB_SET, generator.STUB_GET},
        )
        self.assertEqual(
            ranges,
            [
                (generator.BASE, generator.BASE + generator.TEXT_SECTION_SIZE_AOT),
                (generator.IMPORT_STUB, generator.STUB_GET + 8),
            ],
        )
        self.assertEqual(
            imports_tool.parse_imports(elf),
            {generator.IMPORT_STUB: (generator.LIBRARY, generator.NID),
             generator.STUB_SET: (generator.LIBRARY, generator.NID_SET),
             generator.STUB_GET: (generator.LIBRARY, generator.NID_GET)},
        )

    def test_the_display_generator_defines_no_dataclass(self):
        # This module, test_player_package_route and picture_gate load the generator by path and do not
        # register it in sys.modules. A dataclass there ends the import before Python 3.15.
        self.assertNotIn(display_generator.__name__, sys.modules)
        self.assertNotRegex(DISPLAY_GENERATOR_PATH.read_text(encoding="utf-8"), r"(?m)^\s*@(dataclasses\.)?dataclass")

    def test_direct_damage_always_changes_bytes_and_requires_an_outcome(self):
        for seed in range(240):
            _, changed, _ = display_generator.direct_changed_segments([("TEST", bytes(4))], seed)
            self.assertNotEqual(changed, bytes(4), seed)
        check = display_generator._direct_changed_load
        with self.assertRaisesRegex(RuntimeError, "seed 17"):
            check("seed 17", mock.Mock(side_effect=subprocess.TimeoutExpired("load", 30)))
        for code, out in ((0, ""), (7, "DIRECTSTATE_LOADED frame=1"), (1, "unrelated")):
            with self.assertRaises(RuntimeError):
                check("seed", lambda code=code, out=out: (code, out))
        self.assertTrue(check("seed", lambda: (0, "DIRECTSTATE_LOADED frame=1")))
        self.assertFalse(check("seed", lambda: (1, "DIRECTSTATE_LOAD_REFUSED reason=segment-payload")))

    def test_the_shells_own_settings_do_not_reach_a_save_state_run(self):
        ask = "import os; print(*sorted(name for name in os.environ if name.startswith('SR_')))"
        with mock.patch.dict(os.environ, {"SR_STALE_DETECT": "1", "SR_NOT_KNOWN_HERE": "1"}):
            code, output = display_generator._offscreen_run([sys.executable, "-c", ask], {"SR_DISC_ID": "NKTEST"})
        self.assertEqual((code, output.split()), (0, ["SR_DISC_ID", "SR_VIDEO"]))

    def test_the_direct_state_guest_declares_the_imports_it_has(self):
        prx, psp_header, settings = display_generator.build_direct_prx()
        with tempfile.TemporaryDirectory(prefix="display-smoke-direct-fixture-") as temp_dir:
            path = Path(temp_dir) / "guest.prx"
            path.write_bytes(prx)
            found = {nid for _, nid in imports_tool.parse_imports(
                analyze.Elf(path, base=display_generator.BASE)).values()}
        # The runtime's functions, and those of the modules it loads while it runs.
        declared = display_generator.DIRECT_IMPORTS + display_generator.DIRECT_MODULE_IMPORTS
        self.assertEqual(found, {nid for _, functions in declared for _, nid in functions})
        self.assertEqual(psp_header[:4], b"~PSP")
        self.assertEqual(sorted(settings), ["frames", "mode"])

    def test_direct_state_recognises_only_the_module_staging_buffer(self):
        # #6245: GNU ld keeps these hidden globals global. lld makes them local.
        names = ("s_prx_stage_base", "s_prx_stage_len", "s_prx_stage_cap")
        for kind in ("B", "b"):
            rows = ["1000 D __data_start", "0000 a hle_kernel_module.c", "1000 8 b s_prx_stage"]
            rows.extend(f"{0x1008 + i * 4:x} 4 {kind} {name}" for i, name in enumerate(names))
            rows.extend(["1014 4 b s_prx_staging", "0000 a other.c", "1018 4 b s_prx_stage_len"])
            with self.subTest(kind=kind), mock.patch.object(display_generator.subprocess, "run") as nm:
                nm.return_value.stdout = "\n".join(rows)
                self.assertEqual(display_generator._direct_image_symbols(Path("guest")),
                                 [(20, 4, "hle_kernel_module.c:s_prx_staging"),
                                  (24, 4, "other.c:s_prx_stage_len")])

    def test_direct_state_matches_local_switches_in_their_own_file(self):
        rows = ["1000 D __data_start", "0000 a hle.c", "1000 4 d enabled.12",
                "1004 4 d hle_log_on.enabled", "1008 4 b read.counter", "0000 a other.c",
                "100c 4 d hle_log_on.enabled", "0000 a hle.c", "1010 4 d guest_counter.enabled",
                "1014 4 d hle_log_on.enabled.3"]
        with mock.patch.object(display_generator.subprocess, "run") as nm:
            nm.return_value.stdout = "\n".join(rows)
            self.assertEqual(display_generator._direct_image_symbols(Path("guest")),
                             [(8, 4, "hle.c:read.counter"), (12, 4, "other.c:hle_log_on.enabled"),
                              (16, 4, "hle.c:guest_counter.enabled")])

    def test_the_comparison_of_two_processes_reports_a_forgotten_variable(self):
        """What the direct-state gate reads the two images for, on images made here: 128 thread records of 32
        bytes whose last 8 are the host's, that number, a counter and an address."""
        symbols = [(0, 128 * 32, "sched.c:s_tcb"), (4096, 4, "sched_state_thread_host_bytes"),
                   (4104, 8, "hle.c:counter"), (4112, 8, "hle.c:pointer")]

        def image(counter=7, pointer=0x7F0000001000, thread=(1, 5, 9)):
            uid, register, host = thread
            data = bytearray(4120)
            struct.pack_into("<I4xQ8xQ", data, 32, uid, register, host)
            struct.pack_into("<I", data, 4096, 8)
            struct.pack_into("<2Q", data, 4104, counter, pointer)
            return bytes(data)

        def found(loaded, same=None, gone=()):
            same = image(pointer=0x7F0000002000) if same is None else same
            return display_generator.direct_image_differences(symbols, image(), same, loaded, lambda uid: uid in gone)

        self.assertEqual(found(image(pointer=0x7F0000003000, thread=(1, 5, 0))), [])
        self.assertEqual(found(image(counter=8, pointer=0x7F0000003000)), ["hle.c:counter+0"])
        self.assertEqual(found(image(counter=8), same=image(counter=6)), [])    # a clock
        self.assertEqual(found(image(pointer=0)), ["hle.c:pointer+0"])          # an address that is not there
        self.assertEqual(found(image(thread=(1, 6, 9))), ["sched.c:s_tcb+40"])
        self.assertEqual(found(image(thread=(1, 6, 9)), gone=(1,)), [])
        for reason, names in display_generator.DIRECT_HOST_ONLY.items():
            with self.subTest(reason=reason):
                self.assertTrue(reason and names.split())

    def test_plain_elf_without_section_names_keeps_imports_as_hle_stubs(self):
        image = bytearray(build_synthetic_original_elf())
        entry = 0x08804000
        stub = entry + 0x80
        struct.pack_into("<I", image, 0x100, 0x0C000000 | ((stub >> 2) & 0x03FFFFFF))
        struct.pack_into("<I", image, 0x104, 0)
        struct.pack_into("<2I", image, 0x108, 0x03E00008, 0)
        elf_path = self.out_dir / "plain_import.elf"
        elf_path.write_bytes(image)

        elf = analyze.Elf(elf_path)
        self.assertIsNone(elf.reloc)
        self.assertIsNone(elf.sec(".sceStub.text"))
        self.assertIsNotNone(elf.sec(".lib.stub"))
        imports = imports_tool.parse_imports(elf)
        self.assertEqual(len(imports), 1)
        stub, (_library, nid) = next(iter(imports.items()))

        output = self.out_dir / "plain_import_recomp.c"
        generated = subprocess.run(
            [sys.executable, str(TOOLS / "codegen.py"), str(elf_path), str(output)],
            cwd=ROOT, capture_output=True, text=True,
        )
        self.assertEqual(generated.returncode, 0, generated.stderr)
        code = output.read_text(encoding="ascii") + "\n".join(
            path.read_text(encoding="ascii")
            for path in sorted(self.out_dir.glob("plain_import_recomp_*.c"))
        )
        self.assertIn(f"void f_{stub:08x}(CpuState *s)", code)
        self.assertIn(f"sr_syscall(s, 0x{nid:08x}u);", code)

    def test_gap_mode_discovers_but_can_omit_the_seam_region(self):
        """Analyzer still discovers the helper; codegen omission is emission-only."""
        gap_dir = self.out_dir / "gap"
        self.assertEqual(generator.generate(gap_dir, mode="aot-gap"), 0)
        elf = analyze.Elf(gap_dir / "guest.prx", base=generator.BASE)
        starts, _ = analyze.analyze(elf)
        self.assertIn(generator.HELPER, starts)
        self.assertIn(generator.REGION_B, starts)

        plain = subprocess.run(
            [sys.executable, str(TOOLS / "codegen.py"),
             str(gap_dir / "guest.prx"), str(self.out_dir / "plain.c"),
             f"--base={generator.BASE:#010x}", "--funcs-per-chunk=1"],
            capture_output=True, text=True, cwd=ROOT,
        )
        self.assertEqual(plain.returncode, 0, plain.stderr)
        chunks = sorted((self.out_dir).glob("plain_[0-9]*.c"))
        plain_text = (self.out_dir / "plain.c").read_text(encoding="ascii") + "\n".join(
            p.read_text(encoding="ascii") for p in chunks
        )
        self.assertIn(f"f_{generator.HELPER:08x}(", plain_text)

        omitted = subprocess.run(
            [sys.executable, str(TOOLS / "codegen.py"),
             str(gap_dir / "guest.prx"), str(self.out_dir / "omitted.c"),
             f"--base={generator.BASE:#010x}", "--funcs-per-chunk=1",
             f"--omit-aot=0x{generator.HELPER:08x}"],
            capture_output=True, text=True, cwd=ROOT,
        )
        self.assertEqual(omitted.returncode, 0, omitted.stderr)
        self.assertIn(f"CODEGEN_OMIT_AOT 0x{generator.HELPER:08x}", omitted.stderr)
        chunks = sorted((self.out_dir).glob("omitted_[0-9]*.c"))
        omitted_text = (self.out_dir / "omitted.c").read_text(encoding="ascii") + "\n".join(
            p.read_text(encoding="ascii") for p in chunks
        )
        # The seam: control leaves the compiled destination set through the
        # typed production dispatcher, targeting the omitted guest address with
        # the native continuation kept separate from $ra.
        self.assertIn(
            f"if (dispatch_call_checked(s, 0x{generator.HELPER:08x}u, "
            f"0x{generator.ENTRY + 0x10:08x}u)) return;",
            omitted_text,
        )
        self.assertNotIn(f"f_{generator.HELPER:08x}(", omitted_text)
        self.assertIn(f"f_{generator.REGION_B:08x}(", omitted_text)
        self.assertIn(
            f"sr_exec_span_register(0x{generator.BASE:08x}u, "
            f"0x{generator.STUB_GET + 8:08x}u)",
            omitted_text,
        )
        self.assertEqual(omitted_text.count("sr_exec_span_register("), 1)
        self.assertNotIn(f"sr_exec_span_register(0x{generator.DATA_BASE:08x}u", omitted_text)

    def test_result_pointer_relocation_is_load_bearing(self):
        mutated = bytearray(self.prx_path.read_bytes())
        record_index = len(generator.relocation_records()) - 1
        record_offset = generator.RELOCATION_FILE_OFFSET + record_index * 8
        offset, info = struct.unpack_from("<II", mutated, record_offset)
        self.assertEqual(offset, 0x70)
        self.assertEqual(info & 0xF, generator.R_MIPS_32)
        struct.pack_into("<II", mutated, record_offset, offset, info & ~0xF)
        mutated_path = self.out_dir / "guest-no-result-relocation.prx"
        mutated_path.write_bytes(mutated)

        loaded = prxload.Prx(mutated_path, generator.BASE, psp_header=self.psp_path)
        self.assertEqual(loaded.relocate(), 18)
        pointer_offset = generator.RESULT_POINTER - generator.BASE
        self.assertEqual(struct.unpack_from("<I", loaded.mem, pointer_offset)[0],
                         generator.RESULT - generator.DATA_BASE)
        self.assertNotEqual(struct.unpack_from("<I", loaded.mem, pointer_offset)[0], generator.RESULT)

    def test_unknown_run_mode_is_refused(self):
        with self.assertRaises(RuntimeError):
            generator.run(self.out_dir, mode="does-not-exist")

    def test_gap_checker_rejects_every_look_alike(self):
        """Acceptance requires transfer, interpretation, AOT resume, and final state."""
        good = (
            f"DISPATCH 0x{generator.HELPER:08x} from 0x{generator.ENTRY:08x} "
            f"(ra=0x{generator.ENTRY + 0x10:08x})\n"
            f"GUEST_INTERP_ENTER entry=0x{generator.HELPER:08x} "
            f"caller_pc=0x{generator.ENTRY:08x} ra=0x{generator.ENTRY + 0x10:08x}\n"
            f"GUEST_INTERP_AOT_HANDOFF pc=0x{generator.REGION_B:08x} instructions=7\n"
            f"DISPATCH 0x{generator.REGION_B:08x} from 0x{generator.REGION_B:08x}\n"
            f"HLE: calling sceKernelSetCompiledSdkVersion (0x{generator.NID:08x})\n"
            f"HLE: calling sceImposeSetLanguageMode (0x{generator.NID_SET:08x})\n"
            f"sceImposeSetLanguageMode: language={generator.IMPOSE_LANG} "
            f"buttonConfirm={generator.IMPOSE_BTN}\n"
            f"HLE: calling sceImposeGetLanguageMode (0x{generator.NID_GET:08x})\n"
            f"DRIVER_EXPECT_U32 addr=0x{generator.SLOT_LANG:08x} "
            f"got=0x{generator.IMPOSE_LANG:08x} "
            f"expected=0x{generator.IMPOSE_LANG:08x} status=PASS\n"
            f"DRIVER_EXPECT_U32 addr=0x{generator.SLOT_BTN:08x} "
            f"got=0x{generator.IMPOSE_BTN:08x} "
            f"expected=0x{generator.IMPOSE_BTN:08x} status=PASS\n"
            f"DRIVER_EXPECT_U32 addr=0x{generator.RESULT:08x} "
            f"got=0x{generator.INTERP_RESULT:08x} "
            f"expected=0x{generator.INTERP_RESULT:08x} status=PASS\n"
        )
        generator.assert_gap_runtime_evidence(good, returncode=0)

        mutants = {
            "omission-removed": good.split("DISPATCH", 1)[0] + good.split("HLE:", 1)[1],
            "wrong-helper-target": good.replace(
                f"DISPATCH 0x{generator.HELPER:08x}",
                f"DISPATCH 0x{generator.REGION_B:08x}",
                1,
            ),
            "no-interpreter-transfer": good.replace("GUEST_INTERP_AOT_HANDOFF", "NO_TRANSFER"),
            "no-aot-region-b": good.replace(
                f"DISPATCH 0x{generator.REGION_B:08x} from 0x{generator.REGION_B:08x}",
                "AOT_REGION_B_SKIPPED",
            ),
            "old-fatal-miss": good + "NONPLT_MISS\n",
            "no-impose-dispatch": good.replace(
                f"HLE: calling sceImposeSetLanguageMode (0x{generator.NID_SET:08x})\n",
                "",
            ),
            "impose-setter-silent": good.replace(
                f"sceImposeSetLanguageMode: language={generator.IMPOSE_LANG} "
                f"buttonConfirm={generator.IMPOSE_BTN}\n",
                "",
            ),
            "impose-roundtrip-lost": good.replace(
                f"got=0x{generator.IMPOSE_LANG:08x} expected=0x{generator.IMPOSE_LANG:08x} status=PASS",
                f"got=0xDEADBEEF expected=0x{generator.IMPOSE_LANG:08x} status=FAIL",
            ),
            "unimplemented-nid": good + "HLE: unimplemented nid 0x24fd7bcf (sceImposeGetLanguageMode)\n",
            "delay-slot-skipped": good.replace(
                f"got=0x{generator.INTERP_RESULT:08x} expected=0x{generator.INTERP_RESULT:08x} status=PASS",
                f"got=0x{generator.INTERP_STORE:08x} expected=0x{generator.INTERP_RESULT:08x} status=FAIL",
            ),
        }
        for name, log in mutants.items():
            with self.subTest(name=name), self.assertRaises(RuntimeError):
                generator.assert_gap_runtime_evidence(log, returncode=0)
        # The old fatal miss also exited 1, but the exit check alone must not be what
        # rejects it: the NONPLT_MISS marker is refused whatever the exit status.
        with self.assertRaisesRegex(RuntimeError, "contains: NONPLT_MISS"):
            generator.assert_gap_runtime_evidence(mutants["old-fatal-miss"], returncode=1)

    def _fabricated_aot_tree(self, root: Path, relative_dir: str) -> Path:
        """Minimal build tree satisfying verify(--mode aot) with RELATIVE-spelled
        link-map entries, for the relative/absolute --build-dir contract test."""
        build_dir = root / relative_dir
        build_dir.mkdir(parents=True, exist_ok=True)
        self.addCleanup(shutil.rmtree, build_dir, ignore_errors=True)
        fixture = build_dir / "fixture"
        fixture.mkdir()
        self.assertEqual(generator.generate(fixture), 0)

        image = bytearray(0x10B8)
        struct.pack_into("<I", image, generator.RESULT_POINTER - generator.BASE, generator.RESULT)
        helper_bytes = generator.expected_helper_bytes("aot")
        image[generator.HELPER - generator.BASE:generator.HELPER - generator.BASE + len(helper_bytes)] = helper_bytes
        (build_dir / "production_smoke_image.bin").write_bytes(bytes(image))
        (build_dir / f"production_smoke{HOST_EXE}").write_bytes(b"MZ-fake")

        (build_dir / "production_smoke_recomp.c").write_text(
            f"sr_exec_span_register(0x{generator.BASE:08x}u, "
            f"0x{generator.BASE + generator.TEXT_SECTION_SIZE_AOT:08x}u);\n"
            f"sr_exec_span_register(0x{generator.IMPORT_STUB:08x}u, "
            f"0x{generator.STUB_GET + 8:08x}u);\n"
            'fprintf(stderr, "sr_register_all: registered 2 executable span(s)\\n");\n'
            'fprintf(stderr, "sr_register_all: starting 5 registrations\\n");\n'
            "sr_register_chunk_0();\nsr_register_chunk_1();\nsr_register_chunk_2();\n"
            "sr_register_chunk_3();\nsr_register_chunk_4();\n",
            encoding="ascii",
        )
        (build_dir / "production_smoke_recomp_funcs.h").write_text(
            "/* fabricated */\n", encoding="ascii"
        )
        generated = (
            f"void f_{generator.ENTRY:08x}(CpuState *s) {{}}\n"
            f"void f_{generator.HELPER:08x}(CpuState *s) {{}}\n"
            f"void f_{generator.IMPORT_STUB:08x}(CpuState *s) {{}}\n"
            f"void f_{generator.STUB_SET:08x}(CpuState *s) {{}}\n"
            f"void f_{generator.STUB_GET:08x}(CpuState *s) {{}}\n"
            f"sr_syscall(s, 0x{generator.NID:08x}u);\n"
            f"sr_syscall(s, 0x{generator.NID_SET:08x}u);\n"
            f"sr_syscall(s, 0x{generator.NID_GET:08x}u);\n"
        )
        for index in range(5):
            (build_dir / f"production_smoke_recomp_{index}.c").write_text(generated, encoding="ascii")
            (build_dir / f"production_smoke_recomp_{index}.o").write_bytes(b"\0")
        (build_dir / "production_smoke_imports.toml").write_text(
            f'{generator.LIBRARY} = ["0x{generator.NID:08x}", '
            f'"0x{generator.NID_SET:08x}", "0x{generator.NID_GET:08x}"]\n', encoding="ascii"
        )

        required = [
            "production_smoke_recomp.o",
            "production_smoke_recomp_0.o",
            "production_smoke_recomp_1.o",
            "production_smoke_recomp_2.o",
            "production_smoke_recomp_3.o",
            "production_smoke_recomp_4.o",
            "ge.o", "flight_recorder.o", "recomp.o", "guest_interp.o", "title_config.o", "vfpu_tables.o", "debug.o",
            "watchpoints_file.o", "guest_printf.o", "perf.o", "fbcap_policy.o", "fbcap.o",
            "ge_capture.o", "vfpu_interp.o", "hle.o", "sched.o", "sr_coro.o",
            "iso_public.o", "iso_dir_walk.o", "iso_mods.o", "pgd.o", "mpeg.o", "pgf_public.o",
            "gui.o", "audio_sdl3.o", "h264_mf.o", "h264_null.o", "savedata.o",
            "osk_win.o", "driver.o", "sdl3vk.o", "ge_gpu.o",
            "atrac3p_atrac3p_api.o",
            "atrac3p_libavcodec/atrac.o", "atrac3p_libavcodec/atrac3plus.o",
            "atrac3p_libavcodec/atrac3plusdec.o", "atrac3p_libavcodec/atrac3plusdsp.o",
            "atrac3p_libavcodec/bitstream.o", "atrac3p_libavcodec/fft_float.o",
            "atrac3p_libavcodec/fft_init_table.o", "atrac3p_libavcodec/mdct_float.o",
            "atrac3p_libavcodec/sinewin.o", "atrac3p_libavutil/float_dsp.o",
            "atrac3p_libavutil/intmath.o", "atrac3p_libavutil/log2_tab.o",
            "atrac3p_libavutil/mem.o", "atrac3p_libavutil/reverse.o",
            "atrac3p_bridge.o",
        ]
        # Map spelled RELATIVE to the process cwd, exactly like the production
        # link produces when BUILD_DIR is relative.
        (build_dir / "production_smoke.map").write_text(
            "\n".join(f"{relative_dir}/{name}" for name in required) + "\n",
            encoding="utf-8",
        )
        return build_dir

    def test_verify_accepts_relative_and_absolute_build_dir_spellings(self):
        with tempfile.TemporaryDirectory(prefix="nk_prod_smoke_") as tmp_dir:
            temp_root = Path(tmp_dir)
            relative_dir = "sub_build"
            build_dir = self._fabricated_aot_tree(temp_root, relative_dir)
            cwd = os.getcwd()
            try:
                os.chdir(temp_root)
                # Relative spelling.
                generator.verify(Path(relative_dir), mode="aot")
                # Semantically identical absolute spelling of the SAME directory.
                generator.verify(build_dir.resolve(), mode="aot")
            finally:
                os.chdir(cwd)

    def test_verify_accepts_lld_link_map_input_sections(self):
        with tempfile.TemporaryDirectory(prefix="nk_prod_smoke_lld_") as tmp_dir:
            temp_root = Path(tmp_dir)
            relative_dir = "sub_build"
            build_dir = self._fabricated_aot_tree(temp_root, relative_dir)
            map_path = build_dir / "production_smoke.map"
            paths = map_path.read_text(encoding="utf-8").splitlines()
            map_path.write_text(
                "Address  Size     Align Out     In      Symbol\n"
                + "\n".join(
                    f"00001000 00000020 16 {path}:(.text)" for path in paths
                )
                + "\n",
                encoding="utf-8",
            )
            cwd = os.getcwd()
            try:
                os.chdir(temp_root)
                generator.verify(Path(relative_dir), mode="aot")
            finally:
                os.chdir(cwd)

    def test_verify_lld_link_map_reports_an_omitted_object(self):
        with tempfile.TemporaryDirectory(prefix="nk_prod_smoke_lld_missing_") as tmp_dir:
            temp_root = Path(tmp_dir)
            relative_dir = "sub_build"
            build_dir = self._fabricated_aot_tree(temp_root, relative_dir)
            map_path = build_dir / "production_smoke.map"
            paths = map_path.read_text(encoding="utf-8").splitlines()
            omitted_object = paths.pop(0).rsplit("/", 1)[-1]
            retained_object = paths[0].rsplit("/", 1)[-1]
            map_path.write_text(
                "Address  Size     Align Out     In      Symbol\n"
                + "\n".join(f"00001000 00000020 16 {path}:(.text)" for path in paths)
                + "\n",
                encoding="utf-8",
            )
            cwd = os.getcwd()
            try:
                os.chdir(temp_root)
                with self.assertRaisesRegex(RuntimeError, "production link map omits") as raised:
                    generator.verify(Path(relative_dir), mode="aot")
            finally:
                os.chdir(cwd)
            self.assertIn(omitted_object, str(raised.exception))
            self.assertNotIn(retained_object, str(raised.exception))

    def test_verify_link_map_reports_every_omitted_chunk_object(self):
        # The aot build emits five chunks: a map that drops chunk 3 or 4 (the sceImpose
        # stubs) fails like one that drops chunk 0.
        for omitted in ("production_smoke_recomp_3.o", "production_smoke_recomp_4.o"):
            with self.subTest(omitted=omitted), \
                    tempfile.TemporaryDirectory(prefix="nk_prod_smoke_chunk_") as tmp_dir:
                temp_root = Path(tmp_dir)
                relative_dir = "sub_build"
                build_dir = self._fabricated_aot_tree(temp_root, relative_dir)
                map_path = build_dir / "production_smoke.map"
                paths = [path for path in map_path.read_text(encoding="utf-8").splitlines()
                         if path.rsplit("/", 1)[-1] != omitted]
                map_path.write_text("\n".join(paths) + "\n", encoding="utf-8")
                cwd = os.getcwd()
                try:
                    os.chdir(temp_root)
                    with self.assertRaisesRegex(RuntimeError, "production link map omits") as raised:
                        generator.verify(Path(relative_dir), mode="aot")
                finally:
                    os.chdir(cwd)
                self.assertIn(omitted, str(raised.exception))

    def _assert_title_link_uses_response_file(self, makefile):
        """The title link reads its objects from a response file, never the command line.

        A package build under the player's user-data folder expanded the inline
        object list past the Windows command-line limit; the command was cut
        mid-path and ld reported a missing ".../atrac3p" input. Every object the
        compile target depends on must reach the linker through the file."""
        compile_rule = makefile.split("\ncompile: shader-verify ", 1)[1].split("\n\n", 1)[0]
        prerequisites = compile_rule.split("\n", 1)[0].split("|", 1)[0].split()
        recipe = compile_rule.split("\n", 1)[1]
        link_objects = makefile.split("\nLINK_OBJECTS = ", 1)[1].split("\n", 1)[0].split()
        self.assertEqual(sorted(link_objects), sorted(prerequisites))
        self.assertIn("$(file >$(LINK_OBJECTS_RSP),$(subst \\,/,$(LINK_OBJECTS)))", recipe)
        self.assertIn("@$(LINK_OBJECTS_RSP)", recipe)
        for group in link_objects:
            self.assertNotIn(group, recipe, f"{group} is still passed on the link command line")

    def test_the_refusal_links_stay_short_below_a_long_build_folder(self):
        """Failing-before (#5963): both links spelled every runtime object on the command line, over
        20000 characters below a 60-letter folder, more than cmd.exe takes."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("TOOLCHAIN_MISSING: no make on PATH")
        for name in ("twin", "display"):
            with self.subTest(route=name), tempfile.TemporaryDirectory() as scratch:
                build_root = f"{Path(scratch).as_posix()}/{'l' * 60}"
                objects = f"{build_root}/display_smoke/{name}-refusal-title.rsp"
                printed = subprocess.run(
                    [make, "-n", "GAME_NAME=display_smoke", f"BUILD_ROOT={build_root}",
                     f"BUILD_DIR={build_root}/display_smoke", "CC=gcc", f"display-smoke-{name}-refusal-link"],
                    cwd=ROOT, capture_output=True, text=True, timeout=120)
                self.assertEqual(printed.returncode, 0, printed.stderr)
                lines = printed.stdout.replace("\\\n", " ").splitlines()
                link = [line for line in lines if f"/{name}-refusal-title.c" in line]
                self.assertEqual(len(link), 1, link)
                self.assertIn(f"@{objects}", link[0])
                self.assertLess(len(link[0]), 8191)   # the longest line cmd.exe runs
                self.assertFalse(Path(objects).exists(), "a dry run wrote the response file")

    def test_build_and_ci_route_use_the_production_targets(self):
        makefile = read_makefile(ROOT)
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        self.assertIn("production-smoke:", makefile)
        production_recipe = makefile.split("production-smoke:\n", 1)[1].split(
            "production-smoke-clean:", 1
        )[0]
        self.assertIn("$(MAKE) all", production_recipe)
        self.assertIn("GAME_PSP_HEADER=$(PRODUCTION_SMOKE_PSP)", production_recipe)
        self.assertIn("FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1", production_recipe)
        self.assertNotIn("gate_stub", production_recipe)
        self._assert_title_link_uses_response_file(makefile)
        gap_recipe =makefile.split("production-smoke-gap:\n", 1)[1].split(
            "production-smoke-gap-clean:", 1
        )[0]
        self.assertIn("--mode aot-gap", gap_recipe)
        self.assertIn("CODEGEN_USER_ARGS=$(PRODUCTION_SMOKE_GAP_CODEGEN_ARGS)", gap_recipe)
        self.assertIn("PRODUCTION_SMOKE_GAP_CODEGEN_ARGS := --omit-aot=", makefile)
        self.assertIn("mingw32-make --no-print-directory", workflow)
        smoke_step = workflow.split(
            "- name: Build and run full production pipeline smoke", 1
        )[1].split("- name:", 1)[0]
        self.assertIn("shell: msys2 {0}", smoke_step)
        self.assertIn("MSYS2_PATH_TYPE: inherit", smoke_step)
        self.assertIn("command -v pwsh", smoke_step)
        self.assertIn(
            "mingw32-make --no-print-directory CC=gcc VULKAN_SDK=/ucrt64 production-smoke",
            smoke_step,
        )
        gap_step = workflow.split(
            "- name: Build and run AOT-gap dispatch-seam smoke", 1
        )[1].split("- name:", 1)[0]
        self.assertIn("MSYS2_PATH_TYPE: inherit", gap_step)
        self.assertIn(
            "mingw32-make --no-print-directory CC=gcc VULKAN_SDK=/ucrt64 production-smoke-gap",
            gap_step,
        )


class TestExecutableName(unittest.TestCase):
    """#5263: every step names the executable the build writes on this host, so a Linux build's
    production_smoke is not reported missing as production_smoke.exe."""

    def test_verify_finds_the_executable_the_build_writes(self):
        for mode in ("aot", "aot-gap"):
            stem = "production_smoke" if mode == "aot" else "production_smoke_gap"
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                build_dir = Path(tmp)
                with contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(generator.generate(build_dir / "fixture", mode), 0)
                for name in (f"{stem}{HOST_EXE}", f"{stem}_image.bin", f"{stem}.map",
                             f"{stem}_recomp.c", f"{stem}_recomp_funcs.h", f"{stem}_imports.toml"):
                    (build_dir / name).write_bytes(b"")
                # Every file the build writes is there, so verify goes past its missing-file
                # check and stops at the first check of their contents.
                with self.assertRaisesRegex(
                    RuntimeError, r"^expected \d+ generated chunk sources and objects"
                ):
                    generator.verify(build_dir, mode)

    def test_runs_spawn_the_executable_the_build_writes(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_dir = Path(tmp)
            want = (build_dir / f"production_smoke{HOST_EXE}").resolve()
            spawned = []

            def fake_run(command, **kwargs):
                spawned.append(Path(command[0]))
                return subprocess.CompletedProcess(list(command), 1, stdout="", stderr="")

            with mock.patch.object(generator.subprocess, "run", side_effect=fake_run), \
                    contextlib.redirect_stderr(io.StringIO()):
                for step in (generator.run, generator.refuse_channel):
                    with self.assertRaises(RuntimeError):
                        step(build_dir, mode="aot")
            self.assertEqual(spawned, [want, want])


class TestStagedRunFailClosed(unittest.TestCase):
    """A broken staging path must fail closed with a named error."""

    STAGING_ERROR = "PRODUCTION_SMOKE_STAGING_FAILED"

    def _dummy_build_dir(self, root: Path) -> Path:
        build_dir = root / "build"
        build_dir.mkdir()
        (build_dir / f"production_smoke{HOST_EXE}").write_bytes(b"MZ-stub-not-executed")
        return build_dir

    def test_staging_helper_fails_closed_on_impossible_stage_dir(self):
        with tempfile.TemporaryDirectory(prefix="nk_stage_helper_") as tmp_dir:
            root = Path(tmp_dir)
            build_dir = self._dummy_build_dir(root)
            blocker = root / "not_a_directory"
            blocker.write_text("a file, not a directory", encoding="utf-8")
            with self.assertRaisesRegex(RuntimeError, self.STAGING_ERROR):
                generator.stage_executable(
                    build_dir / f"production_smoke{HOST_EXE}", blocker / "stage"
                )

    def test_run_staged_cli_fails_closed_on_impossible_stage_dir(self):
        with tempfile.TemporaryDirectory(prefix="nk_stage_cli_") as tmp_dir:
            root = Path(tmp_dir)
            build_dir = self._dummy_build_dir(root)
            blocker = root / "not_a_directory"
            blocker.write_text("a file, not a directory", encoding="utf-8")
            result = subprocess.run(
                [
                    sys.executable,
                    str(GENERATOR_PATH),
                    "run-staged",
                    "--build-dir", str(build_dir),
                    "--stage-dir", str(blocker / "stage"),
                ],
                capture_output=True,
                text=True,
            )
            self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn(self.STAGING_ERROR, result.stdout + result.stderr)

    def test_run_staged_spawns_the_staged_copy_by_absolute_path(self):
        with tempfile.TemporaryDirectory(prefix="nk_stage_spawn_") as tmp_dir:
            root = Path(tmp_dir)
            build_dir = self._dummy_build_dir(root)
            stage_dir = root / "stage"
            captured = {}

            def fake_run(command, **kwargs):
                captured["command"] = list(command)
                return subprocess.CompletedProcess(list(command), 1, stdout="", stderr="")

            with mock.patch.object(generator.subprocess, "run", side_effect=fake_run):
                with self.assertRaises(RuntimeError):
                    generator.run_staged(build_dir, mode="aot", stage_dir=stage_dir)
            staged = stage_dir / f"production_smoke{HOST_EXE}"
            self.assertTrue(staged.is_file())
            self.assertTrue(os.path.isabs(captured["command"][0]))
            self.assertEqual(Path(captured["command"][0]).resolve(), staged.resolve())
            self.assertNotEqual(
                Path(captured["command"][0]).resolve(),
                (build_dir / f"production_smoke{HOST_EXE}").resolve(),
            )


class TestProductionSmokePackage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        # Probes and the packaging route build into one scratch BUILD_ROOT for the class
        # (exported to the package planner's Make runs too), never the checkout's build/.
        cls.binary_dir = _class_scratch_build_root(cls, "production-smoke-package")

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nk-package-smoke-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.build_dir = self.root / "package"
        self.fixture_dir = self.build_dir / "fixture"
        self.assertEqual(generator.generate(self.fixture_dir), 0)
        self.manifest_path = self.root / "title.json"
        self.manifest = {
            "schema_version": 1,
            # The generated bytes remain the source-owned smoke fixture. The
            # synthetic library identity exercises the same experimental
            # profile binding used by an imported uncatalogued disc.
            "id": "experimental-ulus99998",
            "display_name": "Synthetic production smoke package",
            "kind": "retail",
            "disc": {
                "id": "ULUS99998",
                "region": "NA",
                "revision_policy": "exact-disc-id",
            },
            "game_name": "production_smoke",
            "executable": {
                "base": generator.BASE,
                "entry": generator.ENTRY,
                "bss_metadata_source": "psp-header",
                "extra_executable_spans": [],
            },
            "modules": [],
            "filesystem": {
                "data_root": "tests/fixtures/production_smoke/data",
                "memory_stick_root": "build/production_smoke/memstick",
                "device_prefixes": ["host0:", "ms0:"],
            },
            "hle_profile": "synthetic-minimal",
            "codegen_profile": "none",
            "feature_requirements": ["allegrex-core"],
            "verification_profile": "synthetic-public",
        }
        self.manifest_path.write_text(
            json.dumps(self.manifest, sort_keys=True) + "\n", encoding="utf-8"
        )

    def skip_if_toolchain_unusable(self, run):
        """The package route links SDL3; a host without the supported toolchain is a
        SKIP with the Makefile's own remedy, not a failure of the route."""
        output = (run.stdout + run.stderr)
        if run.returncode != 0 and "sdl3 dependency is missing" in output.lower():
            reason = next(line for line in output.splitlines()
                          if "sdl3 dependency is missing" in line.lower())
            self.skipTest(reason.strip())

    @staticmethod
    def echoed_objects(run: subprocess.CompletedProcess) -> list[str]:
        """The names of the objects a package build's echoed commands wrote, sorted.

        Make echoes every compile it runs: C through the compiler and the Windows icon
        through windres. The cold builds and the incremental repeat count them the same way.
        """
        output = run.stdout + run.stderr
        echoed = [path.name for path in title_codegen_plan.planned_compile_objects(output, ROOT)]
        echoed += [Path(match.group(1)).name for match in re.finditer(
            r'^\S*windres\S*\s.*?\s-o\s+"?([^"\s]+\.o)"?\s*$', output, re.MULTILINE)]
        return sorted(echoed)

    def assert_compiled_every_object(self, run: subprocess.CompletedProcess,
                                     report: dict[str, Any]) -> int:
        """The package build compiled each object it reports, itself, with no cache.

        The route prints an ``OBJECT_CACHE:`` count (and any ``SHARED_LIBRARY:`` line) only
        when it has a cache, so neither may appear. Make echoes each compile it runs (C
        through the compiler, the Windows icon through windres), so the objects those
        commands write must be exactly the build report's compiled objects: a build that
        took any object from a cache or from an earlier build in the same folder fails here
        (#4190 review). Returns the number of objects compiled.
        """
        output = run.stdout + run.stderr
        reuse = [line for line in output.splitlines()
                 if line.startswith(("OBJECT_CACHE:", "SHARED_LIBRARY:"))]
        self.assertEqual(reuse, [], "a build whose subject is compilation used a cache")
        echoed = self.echoed_objects(run)
        reported = sorted(Path(record["path"]).name
                          for record in report["artifacts"]["compiled_objects"])
        self.assertTrue(reported, "the build report lists no compiled object")
        self.assertEqual(echoed, reported, "the compiles Make ran are not the reported objects")
        return len(echoed)

    def skip_if_sdl3_toolchain_unavailable(self):
        """Prerequisite probe for in-process ``build_package`` calls.

        ``build_package`` streams make's output to the inherited console, so a
        failing build cannot be fed to ``skip_if_toolchain_unusable`` afterwards.
        Probe the Makefile's own ``sdl3-check`` gate first (it has no side
        effects): SDL3 ships with the MSYS2 UCRT64 toolchain (docs/SETUP.md),
        and the gate states the remedy. The documented missing-toolchain
        condition is a SKIP with that remedy; every other build failure stays a
        failure of the route.
        """
        make_name = "mingw32-make" if os.name == "nt" else "make"
        probe = subprocess.run(
            [make_name, "--no-print-directory", "sdl3-check",
             f"BUILD_ROOT={self.binary_dir.as_posix()}"],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.skip_if_toolchain_unusable(probe)

    def package_command(self, *, executable=None, output_dir=None):
        return [
            sys.executable,
            str(ROOT / "tools" / "title_codegen_plan.py"),
            str(self.manifest_path),
            "--package",
            "--game-elf",
            str(executable or (self.fixture_dir / "guest.prx")),
            "--psp-header",
            str(self.fixture_dir / "guest.psp"),
            "--output-dir",
            str(output_dir or self.build_dir),
            "--funcs-per-chunk",
            "1",
            "--public-safe",
        ]

    def test_translation_fallback_keeps_a_named_semantic_boundary(self):
        elf = analyze.Elf(self.fixture_dir / "guest.prx", base=generator.BASE)
        instruction_address = generator.HELPER + 4
        report_path = self.root / "synthetic-stubs.txt"
        report_path.write_text(
            f"0x{generator.HELPER:08x} opcode 0x3f at 0x{instruction_address:08x}\n",
            encoding="ascii",
        )
        regions, instructions = title_codegen_plan._read_codegen_fallbacks(
            report_path,
            [{"name": "guest.prx", "ranges": analyze.exec_ranges(elf), "elf": elf}],
        )
        self.assertEqual(regions[0]["boundary"], f"AOT function at 0x{generator.HELPER:08x}")
        self.assertEqual(regions[0]["status"], "in the works")
        self.assertIsNone(regions[0]["tracking_issue"])
        self.assertEqual(instructions[0]["address"], f"0x{instruction_address:08x}")
        self.assertTrue(instructions[0]["word"].startswith("0x"))
        self.assertEqual(instructions[0]["status"], "in the works")

    def test_make_unsafe_inputs_are_staged_not_refused(self):
        spaced = self.root / "My Games" / "disc input"
        spaced.mkdir(parents=True)
        source = spaced / "guest file.prx"
        source.write_bytes(b"synthetic bytes")
        stage = self.build_dir / "staged-inputs"
        staged = title_codegen_plan._stage_for_make(source, stage, "executable ELF")
        self.assertEqual(staged.parent, stage)
        self.assertFalse(title_codegen_plan._make_unsafe(staged.as_posix()))
        self.assertEqual(staged.read_bytes(), source.read_bytes())
        safe = self.fixture_dir / "guest.prx"
        self.assertEqual(title_codegen_plan._stage_for_make(safe, stage, "x"), safe)

    @unittest.skipUnless(sys.platform == "win32", "SKIP: Windows only")
    def test_make_gets_only_plain_names(self):
        """#5618: Make itself, the folder it runs in and every path it is given, below such a folder."""
        for folder in ("Łukasz", "Иван", "O'Brien", "R&D", "Zoë"):
            with self.subTest(folder=folder):
                # GCC would put the folder's own name in a dependency file, for Make to read.
                for command in self.assert_make_gets_only_plain_names(folder):
                    self.assertIn("DEPFLAGS=", command)
        # Make reads these names. The second gets a new workspace too, for its space.
        for folder in ("Lukas", "Jane Doe"):
            with self.subTest(folder=folder):
                for command in self.assert_make_gets_only_plain_names(folder):
                    self.assertNotIn("DEPFLAGS=", command)

    def assert_make_gets_only_plain_names(self, folder):
        import _winapi
        from nk_core import plain_names

        base = self.root / folder
        (base / "tools").mkdir(parents=True)
        for name in ("make.exe", "gcc.exe"):
            (base / "tools" / name).write_bytes(b"")
        _winapi.CreateJunction(str(title_codegen_plan.ROOT), str(base / "source"))
        names = plain_names.PlainNames()
        self.addCleanup(names.close)
        real_which, real_run, calls = shutil.which, subprocess.run, []

        def record_make(command, *args, **kwargs):
            if Path(command[0]).name == "make.exe":
                calls.append((command, str(kwargs["cwd"]), dict(kwargs["env"])))
                self.assertTrue(os.path.samefile(command[0], base / "tools" / "make.exe"))
                self.assertTrue(os.path.samefile(kwargs["cwd"], title_codegen_plan.ROOT))
                return subprocess.CompletedProcess(command, 0, stdout="")
            return real_run(command, *args, **kwargs)

        with (
            mock.patch.dict(os.environ, {"CC": "gcc"}),
            mock.patch.object(plain_names, "NAMES", names),
            mock.patch.object(title_codegen_plan, "ROOT", base / "source"),
            mock.patch.object(title_codegen_plan.shutil, "which", side_effect=lambda name, **kw: (
                str(base / "tools" / f"{name}.exe") if name in {"make", "gcc"} else real_which(name, **kw))),
            mock.patch.object(title_codegen_plan, "_version_identity", return_value=("synthetic", "synthetic")),
            mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=record_make),
            contextlib.redirect_stdout(io.StringIO()),
            self.assertRaises(title_codegen_plan.PackageRouteError) as caught,
        ):
            os.environ.pop("NK_BUILD_ROOT", None)
            title_codegen_plan.build_package(
                self.manifest, manifest_path=self.manifest_path, game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp", output_dir=base / "packages" / "pkg",
                make_command="make",
            )
        self.assertEqual(caught.exception.code, "PACKAGE_BUILD_INCOMPLETE", caught.exception)
        self.assertTrue(calls)
        for command, cwd, environment in calls:
            for text in (*command, cwd, *(environment[key] for key in ("BUILD_DIR", "GAME_ELF", "PYTHON"))):
                self.assertTrue(text.isascii(), text)
                self.assertFalse(plain_names.needs_plain_name(text.replace("DEPFLAGS=", "")), text)
        return [command for command, _cwd, _environment in calls]

    @unittest.skipUnless(sys.platform == "win32", "SKIP: Windows only")
    def test_cleanup_does_not_follow_a_link_in_place_of_the_workspace(self):
        import _winapi

        build_root, kept = self.root / "build-root", self.root / "kept"
        build_root.mkdir()
        kept.mkdir()
        (kept / "save.bin").write_bytes(b"kept")

        def swap(_path, stage, _label):
            workspace = stage.parent
            workspace.rename(self.root / "moved")
            _winapi.CreateJunction(str(kept), str(workspace))
            raise title_codegen_plan.PackageRouteError("PACKAGE_TEST", "stopped")

        with mock.patch.dict(os.environ, {"NK_BUILD_ROOT": str(build_root)}), \
                mock.patch.object(title_codegen_plan, "_stage_for_make", side_effect=swap), \
                self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=self.root / "out dir",
            )
        self.assertEqual(caught.exception.code, "PACKAGE_TEST")
        self.assertEqual((kept / "save.bin").read_bytes(), b"kept")

    def test_make_unsafe_output_directory_is_refused_with_remedy(self):
        with mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NK_BUILD_ROOT", None)
            with mock.patch("title_codegen_plan._windows_short_path", return_value=None), \
                    mock.patch("title_codegen_plan._new_work_folder", return_value=None):
                with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
                    title_codegen_plan.build_package(
                        self.manifest,
                        manifest_path=self.manifest_path,
                        game_elf=self.fixture_dir / "guest.prx",
                        psp_header=self.fixture_dir / "guest.psp",
                        output_dir=self.root / "out dir",
                    )
                self.assertEqual(caught.exception.code, "PACKAGE_UNSUPPORTED_PATH")
                self.assertIn("its path has a space", str(caught.exception))
                self.assertIn("to a folder without spaces in its path", str(caught.exception))

    def test_make_unsafe_characters_output_directory_is_refused(self):
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=self.root / "out#dir",
            )
        self.assertEqual(caught.exception.code, "PACKAGE_UNSUPPORTED_PATH")
        self.assertIn("characters the Make recipes cannot quote", str(caught.exception))

    def test_spaced_profile_keeps_short_build_root_to_make(self):
        """#2281: a package whose data folder has a space builds in the 8.3 short form
        of that folder, and every path the planner derives from it, the staged guest
        PRXs included, reaches Make in that form. On Windows Path.resolve() expands
        an 8.3 alias back to the long, spaced name; this resolve does the same on any
        host, so a check that resolves a staged path refuses a Make-safe build.
        The enhancement package is staged and the spaced enhancement data root is named
        by its short form, so both reach Make unsafe-free."""
        long_root = self.root / "Spaced Profile"
        alias_root = self.root / "short_alias_root"
        for directory in (long_root, alias_root):
            directory.mkdir()
        module_dir = long_root / "disc modules"
        module_dir.mkdir()
        (module_dir / "block.i3d.prx").write_bytes(build_synthetic_decrypted_prx())
        output_dir = long_root / "packages" / "pkg"
        manifest = json.loads(json.dumps(self.manifest))
        manifest["modules"] = [{
            "name": "block.i3d.prx",
            "role": "guest-prx",
            "required": True,
            "placement": "runtime",
            "guest_path": "disc0:/PSP_GAME/USRDIR/block.i3d.prx",
        }]
        # Every input lives under the spaced folder, as a cached disc's do, so each
        # one is staged into the build workspace.
        inputs = long_root / "disc files"
        inputs.mkdir()
        manifest_path = inputs / "title manifest.json"
        manifest_path.write_text(json.dumps(manifest, sort_keys=True) + "\n", encoding="utf-8")
        game_elf = inputs / "EBOOT.BIN"
        shutil.copyfile(self.fixture_dir / "guest.prx", game_elf)
        psp_header = inputs / "EBOOT header.psp"
        shutil.copyfile(self.fixture_dir / "guest.psp", psp_header)
        enhancement_package = inputs / "enhancement package.json"
        enhancement_package.write_text("{}", encoding="utf-8")
        # A code-hook package beside it (contract section 9.9), with its symbols sidecar.
        code_hook_package = inputs / "enhancement package.cull.json"
        code_hook_package.write_text("{}", encoding="utf-8")
        code_hook_package.with_suffix(".symbols.json").write_text("{}", encoding="utf-8")
        enhancement_data_root = long_root / "enhancement data"
        enhancement_data_root.mkdir()
        data_root_alias = alias_root / "ENHDAT~1"

        path_class = type(self.root)
        real_resolve = path_class.resolve
        real_which = shutil.which
        real_run = subprocess.run

        def short_path(path):
            # GetShortPathNameW: the alias of the spaced folder, absolute, not resolved.
            if Path(path) == enhancement_data_root:
                return data_root_alias
            relative = Path(path).relative_to(long_root)
            return alias_root.joinpath(relative)

        def expanding_resolve(path, strict=False):
            resolved = real_resolve(path, strict=strict)
            if resolved.is_relative_to(alias_root):
                return long_root.joinpath(resolved.relative_to(alias_root))
            return resolved

        make_calls = []
        hook_sidecars = []
        option_environments = []

        def record_make(command, *args, **kwargs):
            if command and command[0] == "/toolchain/make":
                make_calls.append((list(command), dict(kwargs["env"])))
                # The staged workspace is gone once build_package returns: look at Make time.
                hook = kwargs["env"].get("ENHANCEMENT_CODE_HOOK_PACKAGE")
                hook_sidecars.append(bool(hook) and Path(hook).with_suffix(".symbols.json").is_file())
                return subprocess.CompletedProcess(command, 0)
            return real_run(command, *args, **kwargs)

        def record_options(environment, staged_symbol_map=None):
            option_environments.append(dict(environment))
            return {}

        with (
            mock.patch.dict(os.environ, {}, clear=False),
            mock.patch.object(title_codegen_plan, "_windows_short_path", side_effect=short_path),
            mock.patch.object(path_class, "resolve", expanding_resolve),
            mock.patch.object(title_codegen_plan.shutil, "which", side_effect=lambda name, **kw: (
                f"/toolchain/{name}" if name in {"make", "gcc"} else real_which(name, **kw))),
            mock.patch.object(title_codegen_plan, "_version_identity",
                              return_value=("synthetic 1.0", "synthetic 1.0")),
            # The package file is staged, not parsed, by this route test.
            mock.patch("nk_core.package_cache.enhancement_package_options", side_effect=record_options),
            mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=record_make),
            contextlib.redirect_stdout(io.StringIO()),
            self.assertRaises(title_codegen_plan.PackageRouteError) as caught,
        ):
            os.environ.pop("NK_BUILD_ROOT", None)
            os.environ["CC"] = "gcc"
            title_codegen_plan.build_package(
                manifest,
                manifest_path=manifest_path,
                game_elf=game_elf,
                psp_header=psp_header,
                module_dir=module_dir,
                output_dir=output_dir,
                make_command="make",
                enhancement_package_path=enhancement_package,
                enhancement_data_root=enhancement_data_root,
                code_hook_package_path=code_hook_package,
            )
        # Make was recorded, not run, so the package is incomplete; any path refusal
        # would have stopped the route before Make with PACKAGE_UNSUPPORTED_PATH.
        self.assertEqual(caught.exception.code, "PACKAGE_BUILD_INCOMPLETE", caught.exception)
        self.assertTrue(make_calls)
        path_keys = (
            "GAME_ELF", "GAME_PSP_HEADER", "TITLE_MANIFEST", "BUILD_DIR", "LINK_MAP",
            "ENHANCEMENT_PACKAGE", "ENHANCEMENT_DATA_ROOT", "ENHANCEMENT_CODE_HOOK_PACKAGE",
        )
        for command, environment in make_calls:
            for argument in command[1:]:
                self.assertFalse(title_codegen_plan._make_unsafe(argument), argument)
            for key in path_keys:
                value = environment[key]
                self.assertFalse(title_codegen_plan._make_unsafe(value), (key, value))
                self.assertTrue(Path(value).is_relative_to(alias_root), (key, value))
            # The code-hook package is staged under a name of its own.
            self.assertNotEqual(environment["ENHANCEMENT_CODE_HOOK_PACKAGE"], environment["ENHANCEMENT_PACKAGE"])
            # The data root is read in place: its short form is passed on as written.
            self.assertEqual(environment["ENHANCEMENT_DATA_ROOT"], data_root_alias.as_posix())
            extra = environment["GAME_EXTRA_ELFS"].split(" ")
            self.assertEqual(len(extra), 1, extra)
            module_path = extra[0].rsplit("@", 1)[0]
            self.assertTrue(Path(module_path).is_relative_to(alias_root), module_path)
            self.assertEqual(Path(module_path).name, "block.i3d.prx")
            self.assertEqual(Path(module_path).parent.name, "modules")
        # Its sidecar was staged beside it, and the cache key was computed with it named.
        self.assertEqual(hook_sidecars, [True] * len(make_calls))
        self.assertTrue(option_environments)
        for environment in option_environments:
            # Every Ace declaration is snapshotted into the build's own stage, under
            # _stage_for_make's "<label>_<name>" form, so the key names that copy.
            self.assertEqual(Path(environment["ENHANCEMENT_CODE_HOOK_PACKAGE"]).name,
                             "code-hook_package_enhancement_package.cull.json", environment)

    def test_spaced_enhancement_data_root_uses_short_form_or_is_refused(self):
        """#2281: the data root is read in place and interpolated into the codegen
        recipe, so a spaced one is named by its short form, or refused by name."""
        spaced = self.root / "Spaced Data" / "title files"
        spaced.mkdir(parents=True)
        alias = self.root / "short_alias_data"
        path_class = type(self.root)
        real_resolve = path_class.resolve

        def expanding_resolve(path, strict=False):
            # Windows expands an 8.3 alias back to its long, spaced name when resolved.
            resolved = real_resolve(path, strict=strict)
            if resolved.is_relative_to(alias):
                return spaced.joinpath(resolved.relative_to(alias))
            return resolved

        with (
            mock.patch.object(title_codegen_plan, "_windows_short_path", return_value=alias),
            mock.patch.object(path_class, "resolve", expanding_resolve),
        ):
            named = title_codegen_plan._make_safe_directory(spaced, "enhancement data root")
        self.assertEqual(named, alias)
        self.assertFalse(title_codegen_plan._make_unsafe(named.as_posix()), named)
        for unavailable in (None, self.root / "Still Spaced"):
            with (
                mock.patch.object(title_codegen_plan, "_windows_short_path",
                                  return_value=unavailable),
                self.assertRaises(title_codegen_plan.PackageRouteError) as caught,
            ):
                title_codegen_plan._make_safe_directory(spaced, "enhancement data root")
            self.assertEqual(caught.exception.code, "PACKAGE_UNSUPPORTED_PATH")
            self.assertIn("enhancement data root", str(caught.exception))
        safe = self.root / "safe_data"
        safe.mkdir()
        self.assertEqual(
            title_codegen_plan._make_safe_directory(safe, "enhancement data root"),
            safe.resolve(),
        )

    def test_unsafe_path_refusal_does_not_claim_pending_work(self):
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            title_codegen_plan._require_make_safe(self.root / "has space.prx", "guest PRX x")
        self.assertEqual(caught.exception.code, "PACKAGE_UNSUPPORTED_PATH")
        self.assertNotIn("in the works", str(caught.exception))
        self.assertNotIn("#296", str(caught.exception))

    def test_package_builds_to_spaced_destination_via_nk_build_root(self):
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")
        self.skip_if_sdl3_toolchain_unavailable()
        safe_build_root = self.root / "safe_build_root"
        safe_build_root.mkdir(parents=True)
        spaced_dest = self.root / "Spaced Destination Root"
        with shared_object_cache(), mock.patch.dict(os.environ, {"NK_BUILD_ROOT": str(safe_build_root)}):
            title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=spaced_dest,
            )
        self.assertTrue((spaced_dest / "package.json").is_file())
        self.assertTrue((spaced_dest / "build-report.json").is_file())
        self.assertTrue((spaced_dest / "production_smoke.exe").is_file())
        package_text = (spaced_dest / "package.json").read_text(encoding="utf-8")
        report_text = (spaced_dest / "build-report.json").read_text(encoding="utf-8")
        self.assertNotIn(str(safe_build_root), package_text)
        self.assertNotIn(".build-", package_text)
        self.assertNotIn(str(safe_build_root), report_text)
        self.assertNotIn(".build-", report_text)
        scratch_dirs = list(safe_build_root.glob(".build-*"))
        self.assertEqual(len(scratch_dirs), 0)

    def test_a_data_folder_with_a_space_and_no_short_names_builds_twice(self):
        """#5707: the build finds a plain folder itself, leaves nothing there, and the next
        build of the same game compiles nothing."""
        make = "mingw32-make" if os.name == "nt" else "make"
        required = (make, "gcc", "pwsh") if os.name == "nt" else (make, "gcc")
        if not all(shutil.which(name) for name in required):
            self.skipTest("TOOLCHAIN_MISSING: the package route requires " + ", ".join(required))
        self.skip_if_sdl3_toolchain_unavailable()
        data_root = self.root / "Nakagawa data"
        output_dir = data_root / "cache" / "package"
        for build in range(2):
            log = io.StringIO()
            with shared_object_cache(), contextlib.redirect_stdout(log), \
                    mock.patch("title_codegen_plan._windows_short_path", return_value=None):
                os.environ.pop("NK_BUILD_ROOT", None)
                title_codegen_plan.build_package(
                    self.manifest,
                    manifest_path=self.manifest_path,
                    game_elf=self.fixture_dir / "guest.prx",
                    psp_header=self.fixture_dir / "guest.psp",
                    output_dir=output_dir,
                    data_root=data_root,
                    python_command=sys.executable if os.name != "nt" else "python",
                )
            valid, reason = package_cache.validate_package_cache(output_dir)
            self.assertTrue(valid, reason)
            for name in ("package.json", "build-report.json"):
                self.assertNotIn("nakagawa-work-", (output_dir / name).read_text(encoding="utf-8"))
            self.assertEqual(list(self.root.glob("nakagawa-work-*")), [])
            self.assertEqual(list((data_root / "cache" / "work-folders").iterdir()), [])
            if build:
                reused = re.search(r"OBJECT_CACHE: reused (\d+) of (\d+) objects", log.getvalue())
                self.assertIsNotNone(reused, log.getvalue()[-2000:])
                assert reused is not None
                self.assertEqual(reused[1], reused[2])
            shutil.rmtree(output_dir)

    def test_a_title_scale_import_list_still_gets_a_package(self):
        # #3362: Ape Escape Academy lists 139,476 per-module import rows (59 modules of
        # 2,364 NIDs), a 26 MB build report that the planner refused after the build with
        # PACKAGE_REPORT_TOO_LARGE. The report folds them to one row per distinct import.
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")
        self.skip_if_sdl3_toolchain_unavailable()
        real_make_input_images = title_codegen_plan._make_input_images
        scale_rows = [
            {
                "boundary": f"PSP import main:0x{nid:08x}",
                "module": f"{module:03d}_module.bin",
                "library": "main",
                "nid": f"0x{nid:08x}",
                "name": None,
                "classification": "missing",
                "status": "in the works",
                "tracking_issue": None,
            }
            for module in range(59)
            for nid in range(0x200000, 0x200000 + 2364)
        ]
        self.assertGreater(
            len(package_cache.canonical_json(scale_rows).encode("utf-8")), 20 * 1024 * 1024)

        def with_title_scale_imports(*args, **kwargs):
            sources, summary, imports, diagnostics = real_make_input_images(*args, **kwargs)
            return sources, summary, imports + scale_rows, diagnostics

        with shared_object_cache(), mock.patch.object(
                title_codegen_plan, "_make_input_images", side_effect=with_title_scale_imports):
            title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=self.build_dir,
            )
        report_path = self.build_dir / "build-report.json"
        self.assertLess(report_path.stat().st_size, package_cache.MAX_BUILD_REPORT_JSON_BYTES)
        report = json.loads(report_path.read_text(encoding="utf-8"))
        imports = report["unsupported"]["imports"]
        self.assertEqual(set(report["unsupported"]), {"imports", "instructions", "regions"})
        self.assertEqual(len(imports), report["coverage"]["unsupported_import_distinct_count"])
        self.assertEqual(report["coverage"]["unsupported_import_rows_omitted"], 0)
        self.assertGreaterEqual(report["coverage"]["unsupported_import_count"], len(scale_rows))
        self.assertGreaterEqual(len(imports), 2364)
        scale_nids = {row["nid"] for row in scale_rows}
        listed_scale = [row for row in imports if row["nid"] in scale_nids]
        self.assertEqual(len(listed_scale), 2364)
        self.assertEqual({row["module_count"] for row in listed_scale}, {59})
        valid, reason = package_cache.validate_package_cache(self.build_dir)
        self.assertTrue(valid, reason)

    def test_package_builds_to_spaced_destination_via_short_path_provider(self):
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")
        self.skip_if_sdl3_toolchain_unavailable()
        safe_short_root = self.root / "SHORTP~1"
        safe_short_root.mkdir(parents=True)
        spaced_dest = self.root / "Spaced Destination Short"
        with shared_object_cache(), mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NK_BUILD_ROOT", None)
            with mock.patch("title_codegen_plan._windows_short_path", return_value=safe_short_root):
                title_codegen_plan.build_package(
                    self.manifest,
                    manifest_path=self.manifest_path,
                    game_elf=self.fixture_dir / "guest.prx",
                    psp_header=self.fixture_dir / "guest.psp",
                    output_dir=spaced_dest,
                )
        self.assertTrue((spaced_dest / "package.json").is_file())
        self.assertTrue((spaced_dest / "build-report.json").is_file())
        self.assertTrue((spaced_dest / "production_smoke.exe").is_file())
        package_text = (spaced_dest / "package.json").read_text(encoding="utf-8")
        report_text = (spaced_dest / "build-report.json").read_text(encoding="utf-8")
        self.assertNotIn(str(safe_short_root), package_text)
        self.assertNotIn(".build-", package_text)
        self.assertNotIn(str(safe_short_root), report_text)
        self.assertNotIn(".build-", report_text)
        scratch_dirs = list(safe_short_root.glob(".build-*"))
        self.assertEqual(len(scratch_dirs), 0)

    def test_package_builds_to_real_spaced_destination_without_mocks(self):
        # Unmocked: the real 8.3 alias must survive (Path.resolve() would expand it back).
        required = ("mingw32-make", "gcc", "pwsh")
        if os.name != "nt" or not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: real 8.3 short-path route needs Windows and the native toolchain")
        self.skip_if_sdl3_toolchain_unavailable()
        spaced_parent = self.root / "Real Spaced Parent"
        spaced_parent.mkdir(parents=True)
        short = title_codegen_plan._windows_short_path(spaced_parent)
        if short is None or title_codegen_plan._make_unsafe(short.as_posix()):
            self.skipTest("8.3 short names are unavailable on this volume")
        spaced_dest = spaced_parent / "pkg"
        with shared_object_cache(), mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("NK_BUILD_ROOT", None)
            title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=spaced_dest,
            )
        self.assertTrue((spaced_dest / "package.json").is_file())
        self.assertTrue((spaced_dest / "production_smoke.exe").is_file())
        self.assertNotIn(".build-", (spaced_dest / "package.json").read_text(encoding="utf-8"))

    def test_promotion_failure_leaves_no_partial_package(self):
        ws = self.root / "mock_ws"
        ws.mkdir()
        (ws / "package.json").write_text('{"mock": true}', encoding="utf-8")
        (ws / "production_smoke.exe").write_bytes(b"mock exe")

        # Test case A: destination did not exist prior to promotion
        spaced_dest = self.root / "Promo Fail Destination"
        with mock.patch("os.replace", side_effect=OSError("simulated disk full during atomic replace")):
            with self.assertRaises(OSError):
                title_codegen_plan._promote_package(ws, spaced_dest)
        self.assertFalse(spaced_dest.exists())
        stagings = list(self.root.glob(f".{spaced_dest.name}.staging-*"))
        self.assertEqual(len(stagings), 0)

        # Test case B: destination existed prior to promotion and should be restored
        spaced_dest_existing = self.root / "Promo Restore Destination"
        spaced_dest_existing.mkdir()
        (spaced_dest_existing / "original.txt").write_text("original content", encoding="utf-8")
        original_replace = os.replace
        def failing_replace_staging(src, dst):
            if str(spaced_dest_existing) in str(dst) and ".staging-" in str(src):
                raise OSError("simulated failure replacing target")
            return original_replace(src, dst)
        with mock.patch("os.replace", side_effect=failing_replace_staging):
            with self.assertRaises(OSError):
                title_codegen_plan._promote_package(ws, spaced_dest_existing)
        self.assertTrue(spaced_dest_existing.exists())
        self.assertTrue((spaced_dest_existing / "original.txt").is_file())
        self.assertFalse((spaced_dest_existing / "production_smoke.exe").exists())
        stagings = list(self.root.glob(f".{spaced_dest_existing.name}.staging-*"))
        backups = list(self.root.glob(f".{spaced_dest_existing.name}.backup-*"))
        self.assertEqual(len(stagings), 0)
        self.assertEqual(len(backups), 0)

    def test_package_builds_from_inputs_under_a_path_with_spaces(self):
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")
        spaced = self.root / "User Name" / "Downloads"
        spaced.mkdir(parents=True)
        executable = spaced / "guest.prx"
        shutil.copyfile(self.fixture_dir / "guest.prx", executable)
        command = self.package_command(executable=executable)
        header_at = command.index("--psp-header") + 1
        shutil.copyfile(self.fixture_dir / "guest.psp", spaced / "guest.psp")
        command[header_at] = str(spaced / "guest.psp")
        with shared_object_cache():
            run = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
        self.skip_if_toolchain_unusable(run)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
        package = json.loads((self.build_dir / "package.json").read_bytes())
        self.assertEqual(
            package["inputs"]["executable"]["sha256"],
            hashlib.sha256(executable.read_bytes()).hexdigest(),
        )

    def test_package_action_runs_production_smoke_and_emits_deterministic_contract(self):
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")

        # This test's subject is compilation: two independent cold builds compile every
        # object themselves and write the same package. A caller's cache would let them
        # take objects compiled elsewhere (#4190 review), so the child environment
        # carries none (setUpModule already removed them; this keeps the test whole
        # when it runs alone under another loader).
        env = without_caller_caches(dict(os.environ))
        selected_executable = self.root / "EBOOT.BIN"
        shutil.copyfile(self.fixture_dir / "guest.prx", selected_executable)
        command = self.package_command(executable=selected_executable)
        first = subprocess.run(
            command, cwd=ROOT, env=env, capture_output=True, text=True
        )
        self.skip_if_toolchain_unusable(first)
        self.assertEqual(first.returncode, 0, first.stdout + first.stderr)
        package_path = self.build_dir / "package.json"
        report_path = self.build_dir / "build-report.json"
        package_bytes = package_path.read_bytes()
        report_bytes = report_path.read_bytes()
        package = json.loads(package_bytes)
        report = json.loads(report_bytes)
        compiled_count = self.assert_compiled_every_object(first, report)

        def object_stamps() -> dict[str, tuple[int, int]]:
            return {path.relative_to(self.build_dir).as_posix(): (path.stat().st_mtime_ns,
                                                                   path.stat().st_size)
                    for path in sorted(self.build_dir.rglob("*.o"))}

        first_objects = object_stamps()
        self.assertEqual(len(first_objects), compiled_count)

        self.assertEqual(package["format"], "nakagawa-aot-package")
        self.assertEqual(package["schema_version"], 3)
        self.assertEqual(package["title"]["id"], self.manifest["id"])
        self.assertEqual(package["runtime"]["abi"], "CpuState")
        # The package's ABI is the one the runtime header defines, not a value read back from
        # the generator that wrote it (RuntimeAbiPinTests pins the flight schema the same way).
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        match = re.search(r"^#define SR_CPUSTATE_ABI_VERSION (\d+)u$", header, re.MULTILINE)
        self.assertIsNotNone(match, "recomp.h must define SR_CPUSTATE_ABI_VERSION <n>u")
        self.assertEqual(package["runtime"]["abi_version"], int(match.group(1)))
        self.assertEqual(package["executable"]["path"], "production_smoke.exe")
        self.assertTrue((self.build_dir / package["executable"]["path"]).is_file())
        self.assertEqual(
            package["inputs"]["executable"]["sha256"],
            hashlib.sha256((self.fixture_dir / "guest.prx").read_bytes()).hexdigest(),
        )
        self.assertEqual(package["generated_objects"], [])
        completion = json.loads(
            (self.build_dir / "completion-manifest.json").read_text(encoding="utf-8")
        )
        completion_paths = {record["path"] for record in completion["artifacts"]}
        self.assertTrue(any(path.endswith(".o") for path in completion_paths))
        # Schema 3 packages keep no objects, but the build report records every object
        # the build compiled (test_profile_zero_e2e reads it as the proof of AOT code).
        compiled = report["artifacts"]["compiled_objects"]
        self.assertTrue(compiled)
        for record in compiled:
            self.assertEqual(
                hashlib.sha256((self.build_dir / record["path"]).read_bytes()).hexdigest(),
                record["sha256"],
            )
        self.assertTrue(package["required_local_assets"])

        self.assertEqual(report["format"], "nakagawa-build-report")
        self.assertEqual(report["schema_version"], 1)
        self.assertTrue(report["tools"]["compiler"]["identity"])
        for field in (
            "analyzed_functions",
            "aot_entries",
            "fallback_entries",
            "unsupported_import_count",
            "ad_hoc_play_import_count",
        ):
            self.assertIsInstance(report["coverage"][field], int)
        self.assertEqual(
            set(report["unsupported"]), {"imports", "instructions", "regions"}
        )

        # The package action run again over its own package is an incremental build:
        # Make finds every object current and compiles none, and the package is the same.
        second = subprocess.run(
            command, cwd=ROOT, env=env, capture_output=True, text=True
        )
        self.assertEqual(second.returncode, 0, second.stdout + second.stderr)
        second_output = second.stdout + second.stderr
        self.assertNotIn("OBJECT_CACHE:", second_output)
        # Counted as the cold builds count (C and windres alike), and checked on disk too,
        # so a compile Make did not echo is caught as well (#4190 review). The report
        # still lists every object of the package, byte for byte as the first build's.
        self.assertEqual(self.echoed_objects(second), [], "the incremental repeat compiled")
        self.assertEqual(object_stamps(), first_objects, "the incremental repeat rewrote objects")
        self.assertEqual(package_path.read_bytes(), package_bytes)
        self.assertEqual(report_path.read_bytes(), report_bytes)

        # An independent cold build in a new folder compiles every object again, the
        # same number, and writes the same package and report byte for byte.
        independent_dir = self.root / "independent-package"
        independent = subprocess.run(
            self.package_command(executable=selected_executable, output_dir=independent_dir),
            cwd=ROOT, env=env, capture_output=True, text=True,
        )
        self.assertEqual(independent.returncode, 0, independent.stdout + independent.stderr)
        independent_report_bytes = (independent_dir / "build-report.json").read_bytes()
        self.assertEqual(
            self.assert_compiled_every_object(independent, json.loads(independent_report_bytes)),
            compiled_count,
        )
        self.assertEqual((independent_dir / "package.json").read_bytes(), package_bytes)
        self.assertEqual(independent_report_bytes, report_bytes)
        self.assertEqual(generator.verify(self.build_dir, mode="aot"), 0)
        self.assertEqual(generator.run(self.build_dir, mode="aot"), 0)

        # End-to-end discovery: put the production-smoke package at the
        # per-user path, bind it to a synthetic experimental profile, and use
        # the native player validator for both the accepted and tampered copy.
        user_root = self.root / "player-user-data"
        package_dir = user_root / "packages" / "ULUS99998"
        shutil.copytree(self.build_dir, package_dir)
        package_cache.write_local_title_input_identity(
            user_root, package["title_input_identity"]
        )
        executable_hash = hashlib.sha256((self.fixture_dir / "guest.prx").read_bytes()).hexdigest()
        profile_dir = user_root / "experimental" / "ULUS99998"
        profile_dir.mkdir(parents=True)
        profile = {
            "schema_version": 1,
            "manifest": self.manifest,
            "input_identity": {
                "disc_id": "ULUS99998",
                "selected_executable": "PSP_GAME/SYSDIR/EBOOT.BIN",
                "executable_sha256": executable_hash,
                "elf_sha256": executable_hash,
            },
        }
        (profile_dir / "profile.json").write_text(
            json.dumps(profile, sort_keys=True) + "\n", encoding="utf-8"
        )

        player_env = os.environ.copy()
        ucrt_bin = Path("C:/msys64/ucrt64/bin")
        if ucrt_bin.is_dir():
            player_env["PATH"] = str(ucrt_bin) + os.pathsep + player_env.get("PATH", "")
        native_build = subprocess.run(
            ["mingw32-make", "--no-print-directory", "player-state-test-bin",
             f"BUILD_ROOT={self.binary_dir.as_posix()}"],
            cwd=ROOT, env=player_env, capture_output=True, text=True,
        )
        self.assertEqual(native_build.returncode, 0, native_build.stdout + native_build.stderr)
        validator = self.binary_dir / "test_player_state.exe"
        args = [str(validator), "--validate-package", str(user_root),
                "ULUS99998", self.manifest["id"], "1", "EBOOT.BIN"]
        accepted = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(accepted.returncode, 0, accepted.stdout + accepted.stderr)
        self.assertIn("PACKAGE_STATUS=OK", accepted.stdout)

        executable_path = package_dir / package["executable"]["path"]
        executable_path.write_bytes(executable_path.read_bytes() + b"tampered")
        rejected = subprocess.run(args, cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(rejected.returncode, 0, rejected.stdout + rejected.stderr)
        self.assertIn("PACKAGE_STATUS=STALE", rejected.stdout)
        self.assertIn("executable hash is stale", rejected.stdout)

    def test_build_package_cli_refuses_encrypted_selected_executable(self):
        user_root = self.root / "cli-user-data"
        user_root.mkdir()
        iso_path = self.root / "synthetic.iso"
        create_test_iso_with_executables(
            iso_path, build_psp_container(), disc_id="ULUS99998"
        )
        library = {
            "schema_version": 1,
            "games": [{
                "disc_id": "ULUS99998",
                "title_id": "experimental-ulus99998",
                "iso_path": str(iso_path),
                "selected_executable": "EBOOT.BIN",
                "is_experimental": True,
            }],
        }
        (user_root / "library.json").write_text(json.dumps(library), encoding="utf-8")
        command = [sys.executable, str(TOOLS / "nk_cli.py"), "build-package",
                   "ULUS99998", "--user-data-root", str(user_root)]
        result = subprocess.run(command, cwd=ROOT, capture_output=True, text=True)
        self.assertNotEqual(result.returncode, 0)
        # The refusal names the per-title folder for user-supplied decrypted inputs.
        self.assertIn("ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and no decrypted "
                      "EBOOT.elf is in ", result.stderr)
        self.assertIn("The player decrypts it from your own disc when it checks the disc",
                      result.stderr)
        self.assertIn(str(Path("titles") / "ULUS99998" / "decrypted"), result.stderr)
        self.assertNotRegex(result.stderr, r"#[0-9]+")
        self.assertNotIn("key file", result.stderr)
        self.assertNotIn("automatic decryption is in the works", result.stderr.lower())
        # Nothing of the game is cached: at most the decryption tool the disc check built (#5697), with
        # the record of its folder (package_cache.make_folder_once).
        cached = {path.relative_to(user_root / "cache").parts[:2] + (path.stem,)
                  for path in (user_root / "cache").rglob("*") if path.is_file()}
        self.assertLessEqual(cached, {("build-shared", "tools", name) for name in ("nk_decrypt", ".complete")})

    def test_library_cli_extracts_plaintext_elf_before_named_build_boundary(self):
        required = ("mingw32-make", "gcc", "pwsh")
        if not all(shutil.which(name) for name in required):
            self.skipTest("WINDOWS_ONLY: the production package route requires mingw32-make, gcc, and pwsh")
        # The package route takes the DLL from the toolchain on PATH, then from the default folder, which a
        # hosted runner's MSYS2 does not use (#5734).
        toolchains = [Path(shutil.which("gcc") or "").resolve().parent, Path("C:/msys64/ucrt64/bin")]
        if os.name == "nt" and not any((folder / "SDL3.dll").is_file() for folder in toolchains):
            self.skipTest("the player package route requires the SDL3 runtime DLL")

        user_root = self.root / "cli-user-data"
        user_root.mkdir()
        iso_path = self.root / "synthetic-plain-elf.iso"
        executable = bytearray((self.fixture_dir / "guest.prx").read_bytes())
        # The pinned smoke guest intentionally uses load-relative zero
        # addresses. Make its source-owned ELF satisfy the ISO preflight's
        # alignment congruence while preserving its code/data bytes.
        phoff = struct.unpack_from("<I", executable, 28)[0]
        phnum = struct.unpack_from("<H", executable, 44)[0]
        for index in range(phnum):
            struct.pack_into("<I", executable, phoff + index * 32 + 28, 0x100)
        executable_bytes = bytes(executable)
        create_test_iso_with_executables(
            iso_path, executable_bytes, disc_id="ULUS99998"
        )
        executable_hash = hashlib.sha256(executable_bytes).hexdigest()
        profile_dir = user_root / "experimental" / "ULUS99998"
        profile_dir.mkdir(parents=True)
        profile = {
            "schema_version": 1,
            "manifest": self.manifest,
            "input_identity": {
                "disc_id": "ULUS99998",
                "selected_executable": "PSP_GAME/SYSDIR/EBOOT.BIN",
                "executable_sha256": executable_hash,
                "elf_sha256": executable_hash,
            },
        }
        (profile_dir / "profile.json").write_text(
            json.dumps(profile, sort_keys=True) + "\n", encoding="utf-8"
        )
        library = {
            "schema_version": 1,
            "games": [{
                "disc_id": "ULUS99998",
                "title_id": self.manifest["id"],
                "iso_path": str(iso_path),
                "selected_executable": "EBOOT.BIN",
                "is_experimental": True,
            }],
        }
        (user_root / "library.json").write_text(
            json.dumps(library, sort_keys=True) + "\n", encoding="utf-8"
        )

        env = without_caller_caches(dict(os.environ))
        for name in ("RECOMP_OPT", "RECOMP_FLAGS"):
            env.pop(name, None)
        # The module's object cache instead of the data folder's empty one (#4167); the
        # subject here is the ISO's ELF and the report, not compilation. A caller's shared
        # library cache is left out, so the CLI uses the test data folder's own.
        with shared_object_cache():
            env[package_cache.OBJECT_CACHE_DIR_ENV] = os.environ[package_cache.OBJECT_CACHE_DIR_ENV]
        ucrt_bin = Path("C:/msys64/ucrt64/bin")
        if ucrt_bin.is_dir():
            env["PATH"] = str(ucrt_bin) + os.pathsep + env.get("PATH", "")
        command = [sys.executable, str(TOOLS / "nk_cli.py"), "build-package",
                   "ULUS99998", "--user-data-root", str(user_root),
                   "--psp-header", str(self.fixture_dir / "guest.psp")]
        completed = subprocess.run(command, cwd=ROOT, env=env,
                                   capture_output=True, text=True)
        self.skip_if_toolchain_unusable(completed)
        cached_elf = user_root / "cache" / "packages" / "ULUS99998" / "selected.elf"
        self.assertEqual(cached_elf.read_bytes(), executable_bytes)
        package_dir = user_root / "packages" / "ULUS99998"
        self.assertEqual(completed.returncode, 0, completed.stdout + completed.stderr)
        self.assertNotIn("production PGF/PGD runtime backends", completed.stderr)
        self.assertTrue((package_dir / "package.json").is_file())
        self.assertTrue((package_dir / "build-report.json").is_file())
        report = json.loads((package_dir / "build-report.json").read_text(encoding="utf-8"))
        self.assertEqual(report.get("backends"), "public")
        # #1730: the package level, and no unit holds a body over the fallback budget.
        self.assertEqual(report.get("optimization"),
                         {"recomp_opt": package_cache.PACKAGE_RECOMP_OPT, "fallback_units": []})
        self.assertIn("fonts: import your own PSP fonts; the public PGF reader is available for supported inputs", report.get("limits", []))
        # #5096: the runtime reads PGD-protected files of the disc by itself, so nothing about them is a limit.
        self.assertNotIn("PGD", " ".join(report.get("limits", [])))

    def test_bad_executable_is_rejected_with_a_named_reason(self):
        bad_elf = self.root / "bad.elf"
        bad_elf.write_bytes(b"not-an-ELF")
        bad_output = self.root / "bad-package"
        completed = subprocess.run(
            self.package_command(executable=bad_elf, output_dir=bad_output),
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertNotEqual(completed.returncode, 0)
        self.assertIn("PACKAGE_INVALID_ELF:", completed.stderr)
        self.assertFalse((bad_output / "package.json").exists())
        self.assertFalse((bad_output / "build-report.json").exists())


class TestCodegenStageReuse(unittest.TestCase):
    """Bring-up generates each title's code once: the package compiles the codegen
    stage's output, but only after the checks the native-only reuse of a package's
    generated C performs, and any refusal regenerates under a named reason."""

    root: Path
    fixture_dir: Path
    manifest_path: Path
    manifest: dict[str, object]

    @classmethod
    def setUpClass(cls):
        # The borrowed skip helper builds its probe under the class scratch BUILD_ROOT,
        # the same way TestProductionSmokePackage does, never the checkout's build/.
        cls.binary_dir = _class_scratch_build_root(cls, "codegen-stage-reuse")

    setUp = TestProductionSmokePackage.setUp
    skip_if_toolchain_unusable = TestProductionSmokePackage.skip_if_toolchain_unusable
    skip_if_sdl3_toolchain_unavailable = (
        TestProductionSmokePackage.skip_if_sdl3_toolchain_unavailable
    )
    GAME = "production_smoke"

    def require_make(self):
        required = ("mingw32-make", "gcc", "pwsh") if os.name == "nt" else ("make", "gcc")
        if not all(shutil.which(name) for name in required):
            prefix = "WINDOWS_ONLY: " if "mingw32-make" in required else ""
            self.skipTest(prefix + "the package route requires " + ", ".join(required))

    def build(self, output_dir: Path, sink=None, **options):
        stdout = sink if sink is not None else io.StringIO()
        with contextlib.redirect_stdout(stdout):
            result = title_codegen_plan.build_package(
                self.manifest,
                manifest_path=self.manifest_path,
                game_elf=self.fixture_dir / "guest.prx",
                psp_header=self.fixture_dir / "guest.psp",
                output_dir=output_dir,
                funcs_per_chunk=1,
                **options,
            )
        return result, stdout.getvalue()

    def make_stage(self, name: str = "codegen-stage") -> Path:
        stage = self.root / name
        result, _output = self.build(stage, aot_stage=True)
        self.assertEqual(result["format"], "nakagawa-aot-stage")
        self.assertTrue((stage / package_cache.COMPLETION_MANIFEST).is_file())
        returned: Path = stage
        return returned

    def generated_code(self, directory: Path) -> dict[str, bytes]:
        if not directory.is_dir():
            return {}
        return {
            path.name: path.read_bytes()
            for path in directory.iterdir()
            if path.is_file() and title_codegen_plan._is_aot_output(path.name, self.GAME)
        }

    def attempt(self, stage: Path, output_dir: Path, *, environment=None):
        """Run the package route against ``stage`` with its Make call recorded, not run.

        Returns the Make targets the route ran, in order, with the NK_AOT_PREGENERATED
        they shared, and the route's printed output. Make never runs, so the package
        is incomplete.
        """
        real_run = subprocess.run
        targets = []
        pregenerated = set()
        sink = io.StringIO()

        def record_make(command, *args, **kwargs):
            if "--no-print-directory" in command and command[-1] in {"all", "pipeline", "compile"}:
                targets.append(command[-1])
                pregenerated.add(kwargs["env"]["NK_AOT_PREGENERATED"])
                return subprocess.CompletedProcess(command, 0)
            return real_run(command, *args, **kwargs)

        with (
            mock.patch.dict(os.environ, environment or {}),
            mock.patch.object(title_codegen_plan.subprocess, "run", side_effect=record_make),
            self.assertRaises(title_codegen_plan.PackageRouteError) as caught,
        ):
            self.build(output_dir, sink=sink, reuse_aot_stage=stage)
        self.assertEqual(caught.exception.code, "PACKAGE_BUILD_INCOMPLETE")
        self.assertEqual(len(pregenerated), 1, pregenerated)
        return (tuple(targets), pregenerated.pop()), sink.getvalue()

    def assert_refused(self, stage: Path, code: str, *, environment=None, name: str):
        output_dir = self.root / name
        make_call, output = self.attempt(stage, output_dir, environment=environment)
        lines = [line for line in output.splitlines() if line.startswith("AOT_STAGE_REUSE:")]
        self.assertEqual(len(lines), 1, output)
        self.assertTrue(lines[0].startswith(f"AOT_STAGE_REUSE: REFUSED {code}"), lines[0])
        # A refused stage is regenerated from source: the whole build (generation, then
        # compilation, as `make all` runs them), nothing copied.
        self.assertEqual(make_call, (("pipeline", "compile"), "0"))
        self.assertEqual(self.generated_code(output_dir), {})
        return lines[0]

    def test_stage_needs_an_empty_dedicated_directory(self):
        stage = self.root / "occupied-stage"
        stage.mkdir()
        (stage / f"{self.GAME}_recomp_9.c").write_bytes(b"left over from an earlier run")
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            self.build(stage, aot_stage=True)
        self.assertEqual(caught.exception.code, "PACKAGE_OUTPUT_CONFLICT")
        with self.assertRaises(title_codegen_plan.PackageRouteError) as caught:
            self.build(self.root / "both", aot_stage=True, reuse_aot_stage=stage)
        self.assertEqual(caught.exception.code, "PACKAGE_REUSE_INVALID")

    def test_accepted_stage_is_compiled_without_generating_again(self):
        self.require_make()
        stage = self.make_stage()
        output_dir = self.root / "accepted"
        make_call, output = self.attempt(stage, output_dir)
        self.assertIn("AOT_STAGE_REUSE: ACCEPTED AOT_STAGE_ACCEPTED", output)
        self.assertEqual(make_call, (("compile",), "1"))
        copied = self.generated_code(output_dir)
        self.assertEqual(copied, self.generated_code(stage))
        self.assertTrue(set(title_codegen_plan._aot_required_outputs(self.GAME)) <= set(copied))

    def test_every_mismatch_is_refused_by_name_and_regenerated(self):
        self.require_make()
        # A tampered stage output.
        tampered = self.make_stage("tampered-stage")
        chunk = sorted(tampered.glob(f"{self.GAME}_recomp_[0-9]*.c"))[0]
        chunk.write_bytes(chunk.read_bytes() + b"\n/* edited */\n")
        self.assert_refused(tampered, "AOT_STAGE_ARTIFACT_MISMATCH", name="tampered")

        # A missing completion record (an interrupted stage).
        unrecorded = self.make_stage("unrecorded-stage")
        (unrecorded / package_cache.COMPLETION_MANIFEST).unlink()
        self.assert_refused(unrecorded, "AOT_STAGE_RECORD_MISSING", name="unrecorded")

        stage = self.make_stage()
        # A changed input: the package is built from a manifest whose bytes differ.
        original_manifest = self.manifest_path.read_bytes()
        self.manifest_path.write_bytes(original_manifest + b"\n")
        try:
            line = self.assert_refused(stage, "AOT_STAGE_INPUT_CHANGED", name="input")
        finally:
            self.manifest_path.write_bytes(original_manifest)
        self.assertIn("aot:manifest_sha256", line)

        # Changed codegen flags.
        line = self.assert_refused(
            stage, "AOT_STAGE_OPTIONS_CHANGED",
            environment={"CODEGEN_USER_ARGS": "--nan-trap"}, name="flags",
        )
        self.assertIn("aot:codegen_options_sha256", line)

        # A changed code generator.
        real_sha256_file = package_cache.sha256_file

        def changed_generator(path):
            if Path(path).name == "codegen.py":
                return "c" * 64
            return real_sha256_file(path)

        with mock.patch.object(package_cache, "sha256_file", side_effect=changed_generator):
            line = self.assert_refused(stage, "AOT_STAGE_GENERATOR_CHANGED", name="generator")
        self.assertIn("aot:codegen_sha256", line)

        # The stage itself was never modified by any refusal and is still accepted.
        make_call, _output = self.attempt(stage, self.root / "still-accepted")
        self.assertEqual(make_call, (("compile",), "1"))

    def test_stage_changed_after_its_check_is_refused_and_leaves_nothing(self):
        self.require_make()
        stage = self.make_stage()
        real_evaluate = package_cache.evaluate_aot_stage

        def evaluate_then_edit(*args, **kwargs):
            decision = real_evaluate(*args, **kwargs)
            chunk = sorted(stage.glob(f"{self.GAME}_recomp_[0-9]*.c"))[-1]
            chunk.write_bytes(chunk.read_bytes() + b"\n/* edited after the check */\n")
            return decision

        destination = self.root / "raced"
        key = package_cache.read_bounded_json(
            stage / package_cache.COMPLETION_MANIFEST,
            max_bytes=package_cache.MAX_CACHE_JSON_BYTES,
            max_depth=package_cache.MAX_CACHE_JSON_DEPTH,
            max_members=package_cache.MAX_CACHE_JSON_MEMBERS,
            max_items=package_cache.MAX_CACHE_JSON_ITEMS,
            max_nodes=package_cache.MAX_CACHE_JSON_NODES,
        )["cache_key"]
        with mock.patch.object(package_cache, "evaluate_aot_stage", side_effect=evaluate_then_edit):
            decision = title_codegen_plan._accept_aot_stage(stage, key, destination, self.GAME)
        self.assertFalse(decision.accepted)
        self.assertEqual(decision.code, package_cache.AOT_STAGE_ARTIFACT_MISMATCH)
        self.assertIn("completion artifact digest mismatch", decision.detail)
        self.assertEqual(self.generated_code(destination), {})

    def test_compiled_stage_packages_the_bytes_regeneration_packages(self):
        """Failing-before: generation ran twice for one package (stage, then Make).

        The package built from an accepted stage holds the same generated C,
        objects and executable as the package built by generating again, at the
        same path, from the same inputs.
        """
        self.require_make()
        self.skip_if_sdl3_toolchain_unavailable()
        stage = self.make_stage()
        output_dir = self.root / "pkg"

        def built_bytes(directory: Path) -> dict[str, bytes]:
            return {
                path.relative_to(directory).as_posix(): path.read_bytes()
                for path in sorted(directory.rglob("*"))
                if path.is_file() and (
                    title_codegen_plan._is_aot_output(path.name, self.GAME)
                    or path.suffix in {".o", ".exe"}
                    or path.name in {"package.json", "build-report.json", self.GAME}
                )
            }

        # The regenerated package may take its objects from the module's object cache
        # (#4167); the package built from the stage compiles every object itself, so the
        # comparison below still holds a fresh compile against the regenerated bytes.
        with shared_object_cache():
            _package, regenerated_output = self.build(output_dir)
        self.assertNotIn("AOT_STAGE_REUSE:", regenerated_output)
        regenerated = built_bytes(output_dir)
        shutil.move(output_dir, self.root / "regenerated")

        with mock.patch.dict(os.environ, without_caller_caches(dict(os.environ)), clear=True):
            _package, reused_output = self.build(output_dir, reuse_aot_stage=stage)
        self.assertNotIn("OBJECT_CACHE:", reused_output)
        self.assertNotIn("SHARED_LIBRARY:", reused_output)
        self.assertIn("AOT_STAGE_REUSE: ACCEPTED AOT_STAGE_ACCEPTED", reused_output)
        reused = built_bytes(output_dir)
        self.assertEqual(sorted(reused), sorted(regenerated))
        for name, data in regenerated.items():
            self.assertEqual(reused[name], data, name)
        self.assertTrue(any(name.endswith(".o") for name in reused))
        valid, reason = package_cache.validate_package_cache(output_dir)
        self.assertTrue(valid, reason)


class TestSharedObjectCache(unittest.TestCase):
    """The objects this module's package builds share (#4167) are served only to the same
    compile: the same compiler, command and preprocessed source, headers included. A
    changed input finds nothing in the cache and is compiled again."""

    LINE = ("gcc -O2 -DSR_SMOKE=1 -Isrc/rt -MMD -MP -MF B/rt/unit.d "
            "-c src/rt/unit.c -o B/rt/unit.o")
    IDENTITY = "gcc.exe:" + "a" * 64 + "\ngcc version 16.2.0 (Rev6, Built by MSYS2 project)"

    def command(self, line: str) -> Any:
        command = package_cache.parse_compile_command(line)
        self.assertIsNotNone(command, line)
        return command

    def key(self, line: str, *, identity: str | None = None, build_dir: str = "B",
            preprocessed: bytes = b"int unit(void) { return 1; }\n") -> str:
        key: str = package_cache.object_cache_key(
            self.command(line),
            compiler_identity_text=self.IDENTITY if identity is None else identity,
            build_dir=build_dir,
            preprocessed=preprocessed,
        )
        return key

    def test_the_shared_cache_is_the_one_the_package_route_reads(self):
        with shared_object_cache():
            environment = dict(os.environ)
        cache = title_codegen_plan._object_cache_from_environment(
            environment, package_cache.OBJECT_CACHE_DIR_ENV)
        self.assertIsNotNone(cache)
        self.assertEqual(cache.root, _SHARED_OBJECT_CACHE[0])
        self.assertNotIn(package_cache.OBJECT_CACHE_DIR_ENV, environment)

    #: Each cache variable of the package route, named here and not read from the tuple
    #: under test, so dropping any one of them from ``CALLER_CACHE_VARIABLES`` fails.
    CACHE_NAMES = {
        "NK_OBJECT_CACHE_DIR": "OBJECT_CACHE_DIR_ENV",
        "NK_SHARED_LIBRARY_CACHE_DIR": "SHARED_LIBRARY_CACHE_DIR_ENV",
        "NK_OBJECT_CACHE_MAX_BYTES": "OBJECT_CACHE_LIMIT_ENV",
        "NK_AOT_CACHE_MAX_ENTRIES": "CACHE_LIMIT_ENV",
    }
    #: Variables that only look like them, and must pass through.
    KEPT = {
        "NK_SMOKE_UNRELATED": "kept",
        "NK_BUILD_ROOT": "kept",
        "NK_OBJECT_CACHE_DIR_NOTE": "kept",
        "XNK_OBJECT_CACHE_DIR": "kept",
    }

    def test_the_names_are_the_package_routes_own(self):
        for name, constant in self.CACHE_NAMES.items():
            with self.subTest(name=name):
                self.assertEqual(getattr(package_cache, constant), name)

    def test_each_cache_variable_is_removed_and_nothing_else(self):
        for name in self.CACHE_NAMES:
            for spelled in (name, name.lower()):
                with self.subTest(variable=spelled):
                    cold = without_caller_caches({spelled: "C:/caller", **self.KEPT})
                    self.assertEqual(sorted(cold), sorted(self.KEPT))
        every = {name: "C:/caller" for name in self.CACHE_NAMES}
        self.assertEqual(sorted(without_caller_caches({**every, **self.KEPT})), sorted(self.KEPT))

    def test_the_module_runs_with_no_cache_variable_of_the_caller(self):
        present = {name: name in os.environ for name in self.CACHE_NAMES}
        self.assertEqual(present, dict.fromkeys(self.CACHE_NAMES, False))

    def test_the_shared_context_pins_one_cache_and_removes_the_rest(self):
        caller = {**{name: "C:/caller" for name in self.CACHE_NAMES}, **self.KEPT}
        with mock.patch.dict(os.environ, caller, clear=True):
            with shared_object_cache():
                inside = {name: os.environ.get(name) for name in [*self.CACHE_NAMES, *self.KEPT]}
            after = {name: os.environ.get(name) for name in caller}
        expected = {name: None for name in self.CACHE_NAMES}
        expected["NK_OBJECT_CACHE_DIR"] = str(_SHARED_OBJECT_CACHE[0])
        expected.update(self.KEPT)
        self.assertEqual(inside, expected)
        self.assertEqual(after, caller)

    def test_a_changed_input_is_never_served_the_stored_object(self):
        cache = package_cache.ObjectCache(_SHARED_OBJECT_CACHE[0])
        stored_key = self.key(self.LINE)
        with tempfile.TemporaryDirectory(prefix="nk-smoke-object-key-") as temporary:
            work = Path(temporary)
            compiled = work / "compiled.o"
            compiled.write_bytes(b"object compiled from the first inputs")
            self.assertTrue(cache.store(stored_key, compiled))

            # The same compile in another package workspace is the same object.
            same = self.key(self.LINE.replace("B/", "C/"), build_dir="C")
            self.assertEqual(same, stored_key)
            fetched = work / "same.o"
            self.assertTrue(cache.fetch(same, fetched))
            self.assertEqual(fetched.read_bytes(), compiled.read_bytes())

            changed = {
                "source or header": self.key(
                    self.LINE, preprocessed=b"int unit(void) { return 2; }\n"),
                "optimization flag": self.key(self.LINE.replace("-O2", "-O0")),
                "define": self.key(self.LINE.replace("-DSR_SMOKE=1", "-DSR_SMOKE=2")),
                "include path": self.key(self.LINE.replace("-Isrc/rt", "-Isrc/core")),
                "source file": self.key(self.LINE.replace("src/rt/unit.c", "src/rt/other.c")),
                "compiler version": self.key(
                    self.LINE, identity=self.IDENTITY.replace("16.2.0", "16.3.0")),
                "compiler binary": self.key(
                    self.LINE, identity=self.IDENTITY.replace("a" * 64, "b" * 64)),
                "compiler": self.key(self.LINE.replace("gcc ", "clang ", 1)),
            }
            for name, key in changed.items():
                with self.subTest(changed=name):
                    self.assertNotEqual(key, stored_key)
                    destination = work / f"{len(name)}-{name.replace(' ', '_')}.o"
                    self.assertFalse(cache.fetch(key, destination))
                    self.assertFalse(destination.exists())

    def test_a_header_edit_changes_the_preprocessed_input_the_key_reads(self):
        compiler = shutil.which("gcc")
        if compiler is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc is required to preprocess")
        with tempfile.TemporaryDirectory(prefix="nk-smoke-object-header-") as temporary:
            work = Path(temporary)
            (work / "unit.h").write_text("#define UNIT_VALUE 1\n", encoding="ascii")
            (work / "unit.c").write_text(
                '#include "unit.h"\nint unit(void) { return UNIT_VALUE; }\n', encoding="ascii")
            command = self.command("gcc -O2 -c unit.c -o unit.o")

            def key() -> str:
                completed = subprocess.run(
                    package_cache.preprocess_command(command), cwd=work,
                    capture_output=True, check=False)
                self.assertEqual(completed.returncode, 0, completed.stderr)
                digest: str = package_cache.object_cache_key(
                    command, compiler_identity_text=self.IDENTITY, build_dir="",
                    preprocessed=completed.stdout)
                return digest

            before = key()
            self.assertEqual(key(), before)
            (work / "unit.h").write_text("#define UNIT_VALUE 2\n", encoding="ascii")
            self.assertNotEqual(key(), before)


class TestFlightSmokeProjection(unittest.TestCase):
    @staticmethod
    def _bundle(set_fb_args):
        events = [{"class": "ge", "kind": 20, "sequence": 1,
                   "arg0": 1, "arg1": 0, "arg2": 0, "arg3": 0}]
        for args in set_fb_args:
            events.append({"class": "present", "kind": 28, "sequence": len(events) + 1,
                           "arg0": args[0], "arg1": 3, "arg2": 512, "arg3": args[1]})
            events.append({"class": "present", "kind": 29, "sequence": len(events) + 1,
                           "arg0": 0, "arg1": 0, "arg2": 0, "arg3": 0})
        return {"events": events, "recorder": {"recorded": len(events), "dropped": 0},
                "terminal": {"sequence": len(events)}}

    @staticmethod
    def _count_bundle(frames, host_presents, extra_ticks=0):
        events = [
            {"class": "ge", "kind": kind}
            for kind in (20, 25, 26, 27)
        ]
        tick = 2
        for frame in range(frames):
            events.append({"class": "present", "kind": 28,
                           "arg0": 0x04000000, "arg1": 3, "arg2": 512, "arg3": tick})
            # The next fill can span extra VBLANKs before the second SetFrameBuf.
            for _ in range(1 + (extra_ticks if frame == 0 else 0)):
                tick += 1
                if host_presents:
                    events.append({"class": "present", "kind": 29, "arg3": tick})
                    host_presents -= 1
        for _ in range(host_presents):
            tick += 1
            events.append({"class": "present", "kind": 29, "arg3": tick})
        return {"events": events}

    def test_host_present_count_allows_changed_scanout_on_extra_vblanks(self):
        for count, extra in ((30, 0), (31, 0), (60, 0), (61, 1), (62, 2)):
            with self.subTest(count=count, extra=extra):
                self.assertEqual(
                    display_generator._require_flight_event_counts(
                        self._count_bundle(60, count, extra), 60, "measured"
                    ),
                    count,
                )
        for count, extra in ((29, 0), (61, 0), (62, 1)):
            with self.subTest(count=count, extra=extra), self.assertRaisesRegex(
                RuntimeError, rf"outside VBLANK range 30\.\.{60 + extra}$"
            ):
                display_generator._require_flight_event_counts(
                    self._count_bundle(60, count, extra), 60, "out-of-range"
                )

    def test_spare_vblanks_cannot_cover_a_duplicate_or_an_exit_present(self):
        bundle = self._count_bundle(60, 61, extra_ticks=2)
        presents = [e for e in bundle["events"] if e["kind"] == 29]
        presents[1]["arg3"] = presents[0]["arg3"]
        with self.assertRaisesRegex(RuntimeError, "host present at VBLANK"):
            display_generator._require_flight_event_counts(bundle, 60, "duplicate")

        bundle = self._count_bundle(60, 62, extra_ticks=2)
        events = bundle["events"]
        # Move the first present to a new tick after the final flip.
        first = next(e for e in events if e["kind"] == 29)
        events.remove(first)
        first["arg3"] = events[-1]["arg3"] + 1
        events.append(first)
        with self.assertRaisesRegex(RuntimeError, "after the final SetFrameBuf"):
            display_generator._require_flight_event_counts(bundle, 60, "exit")

    def test_a_host_present_before_the_first_set_framebuf_is_refused(self):
        """#4889: a present ahead of the first flip is refused, though the count is in range."""
        bundle = self._count_bundle(60, 31)
        events = bundle["events"]
        first_flip = next(index for index, event in enumerate(events)
                          if event["class"] == "present" and event["kind"] == 28)
        early = next(e for e in events if e["class"] == "present" and e["kind"] == 29)
        events.remove(early)
        early["arg3"] = events[first_flip]["arg3"] - 1
        events.insert(first_flip, early)
        with self.assertRaisesRegex(RuntimeError, "host present before the first SetFrameBuf$"):
            display_generator._require_flight_event_counts(bundle, 60, "startup")

    def test_guest_event_counts_and_set_framebuf_arguments_stay_exact(self):
        bundle = self._count_bundle(60, 31)
        set_framebuf = next(
            event for event in bundle["events"]
            if event["class"] == "present" and event["kind"] == 28
        )
        set_framebuf["arg2"] = 480
        with self.assertRaisesRegex(RuntimeError, "SetFrameBuf arguments"):
            display_generator._require_flight_event_counts(bundle, 60, "wrong-stride")

        bundle = self._count_bundle(59, 31)
        with self.assertRaisesRegex(RuntimeError, "deterministic GE/SetFrameBuf counts"):
            display_generator._require_flight_event_counts(bundle, 60, "missing-setfb")

    def test_full_present_ppm_checks_every_pixel_and_rejects_one_changed_channel(self):
        frame = 7
        pixels = display_generator._expected_present_pixels(frame)
        self.assertEqual(len(pixels), 480 * 272 * 3)
        self.assertEqual(pixels[:16 * 3], bytes((7, 248, 14)) * 16)
        self.assertEqual(pixels[16 * 3:32 * 3], bytes((8, 247, 16)) * 16)
        self.assertEqual(pixels[480 * 3:480 * 3 + 3], bytes((39, 216, 78)))

        header = b"P6" + bytes((10,)) + b"480 272" + bytes((10,)) + b"255" + bytes((10,))
        with tempfile.TemporaryDirectory(prefix="display-smoke-pixels-") as temp_dir:
            path = Path(temp_dir) / "frame.ppm"
            path.write_bytes(header + pixels)
            self.assertEqual(
                display_generator._require_exact_present_pixels(path, 60, "known"),
                frame,
            )

            changed = bytearray(pixels)
            changed[(1 * 480 + 17) * 3 + 1] ^= 1
            path.write_bytes(header + changed)
            with self.assertRaisesRegex(RuntimeError, r"pixel \(17,1\) G mismatch"):
                display_generator._require_exact_present_pixels(path, 60, "mutated")

    def test_set_framebuf_vblank_count_is_not_compared(self):
        """The VBLANK count at SetFrameBuf follows host pacing; two identical runs differ in it."""
        first = display_generator._without_host_present_events(
            self._bundle([(0x04000000, 32), (0x04088000, 33)]))
        second = display_generator._without_host_present_events(
            self._bundle([(0x04000000, 28), (0x04088000, 30)]))
        self.assertEqual(first, second)
        self.assertEqual([e["kind"] for e in first["events"]], [20, 28, 28])

    def test_set_framebuf_buffer_address_is_still_compared(self):
        first = display_generator._without_host_present_events(
            self._bundle([(0x04000000, 32)]))
        second = display_generator._without_host_present_events(
            self._bundle([(0x04088000, 32)]))
        self.assertNotEqual(first, second)


    def test_projection_leaves_ge_event_arguments_untouched(self):
        """The draw-count mutation check depends on arg3 surviving outside SetFrameBuf."""
        bundle = self._bundle([(0x04000000, 32)])
        bundle["events"][0].update({"kind": 25, "arg3": 7})
        projected = display_generator._without_host_present_events(bundle)
        self.assertEqual(projected["events"][0]["arg3"], 7)

    def test_a_stalled_vblank_count_is_refused(self):
        display_generator._require_vblank_progress(
            self._bundle([(0x04000000, 30), (0x04088000, 30), (0x04000000, 31)]), "healthy")
        for counts in ((30, 30, 30), (31, 30, 32)):
            with self.subTest(counts=counts):
                bundle = self._bundle([(0x04000000, count) for count in counts])
                with self.assertRaises(RuntimeError):
                    display_generator._require_vblank_progress(bundle, "stalled")


    def test_a_single_frame_run_is_not_blamed_on_the_vblank_clock(self):
        display_generator._require_vblank_progress(self._bundle([(0x04000000, 5)]), "one-frame")

    def test_flight_smoke_checks_vblank_progress_before_projecting(self):
        """Both runs are gated before the host-paced count is zeroed for the comparison."""
        source = DISPLAY_GENERATOR_PATH.read_text(encoding="utf-8")
        body = source[source.index("def flight_smoke("):source.index("def run_player(")]
        loop = body.index('for label, bundle, run_dir in (')
        gate = body.index("_require_vblank_progress(bundle, label)")
        counts = body.index("_require_flight_event_counts(bundle, frames, label)")
        pixels = body.index(
            '_require_exact_present_pixels(run_dir / "frame_first.ppm", frames, label)'
        )
        self.assertLess(loop, gate)
        # The gate is inside the loop over both runs: nothing but loop body lies between.
        self.assertNotIn("\n        kind_counts", body[loop:gate])
        projection = body.index("_without_host_present_events(source)")
        self.assertLess(gate, counts)
        self.assertLess(counts, pixels)
        self.assertLess(pixels, projection)


class TestPresenterContract(unittest.TestCase):
    def test_gdi_acceptance_requires_window_dc_and_positive_scanlines(self):
        """The headless suite cannot open GDI, so pin its acceptance contract in source."""
        source = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        presenter = source[source.index("int gui_present("):]
        accepted = presenter[:presenter.index("#else")]
        # The present accepts a GDI frame only when the blit drew it; a failed blit
        # resolves an armed capture as failed and reports the frame as not presented.
        self.assertRegex(
            accepted,
            r"if \(!gdi_blit\(\)\)\s*\{\s*sr_capture_fail\([^;]*\);\s*return 0;\s*\}",
        )
        gdi = source[source.index("static int gdi_blit(void)"):source.index("int gui_present(")]
        self.assertIn("if (!s_hwnd) return 0;", gdi)
        self.assertIn("HDC dc = GetDC(s_hwnd);", gdi)
        self.assertIn("if (!dc) return 0;", gdi)
        self.assertRegex(
            gdi,
            r"if \(!GetClientRect\(s_hwnd, &cr\)\)\s*\{\s*"
            r"ReleaseDC\(s_hwnd, dc\);\s*return 0;\s*\}",
        )
        self.assertLess(
            gdi.index("if (!GetClientRect(s_hwnd, &cr))"),
            gdi.index("int scanlines = StretchDIBits"),
        )
        self.assertIn("int scanlines = StretchDIBits", gdi)
        self.assertIn("return scanlines > 0;", gdi)

    def test_offscreen_frame_event_is_quiet_without_present_trace(self):
        source = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        presenter = source[source.index("int gui_present("):]
        offscreen = presenter[presenter.index("if (s_offscreen)"):presenter.index("int accepted")]
        # SR_PRESENT_TRACE is read once, on the first accepted frame, and gates every event.
        self.assertRegex(
            offscreen,
            r'if \(s_present_trace < 0\) s_present_trace = getenv\("SR_PRESENT_TRACE"\) != NULL;\s*'
            r'if \(s_present_trace\)\s*\{\s*'
            r'sr_gui_boot_event\("BOOT_EVENT phase=frame_present backend=offscreen',
        )

    def test_osk_frame_syncs_guest_vram_before_host_copy(self):
        """Source-shape check only (issue #827): no runtime is run. With the keyboard open the
        GPU fast path is skipped, so the SDL3 branch must make guest VRAM current before
        convert_fb reads it, and a failed sync must decline the frame instead of drawing the
        keyboard over stale pixels."""
        source = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        presenter = source[source.index("int gui_present("):]
        sdl = presenter[presenter.index("if (s_sdl3) {"):presenter.index("cpu_result = sdl3vk_present_rgba")]
        # One keyboard decision gates both the skipped fast path and the sync that replaces it,
        # so sync_sdl_input() cannot open or close the keyboard between the two.
        self.assertIn("int osk_open = sr_osk_overlay_active();", sdl)
        # Ace Mode's crisp keyboard (ace.h) may keep the GPU frame on for an open keyboard; it can
        # only clear the CPU-path decision, never set it, so an authentic run takes this path.
        self.assertIn("int osk_cpu = osk_open;", sdl)
        self.assertIn("if (s_ace_keyboard_now) osk_cpu = 0;", sdl)
        self.assertIn("int res = osk_cpu ? GEGPU_PRESENT_NOT_RESIDENT : gegpu_present(fbaddr, fmt, stride);", sdl)
        self.assertLess(sdl.index("if (osk_cpu) {"), sdl.index("gegpu_sync_guest_fb(&d)"))
        self.assertLess(sdl.index("gegpu_sync_guest_fb(&d)"), sdl.index("convert_fb(fbaddr, fmt, stride);"))
        # Only FAILED declines the frame; the failure is reported to the armed capture and the
        # branch jumps to pacing before any conversion or present happens.
        failed = sdl[sdl.index("GEGPU_SYNC_FAILED"):sdl.index("convert_fb(fbaddr, fmt, stride);")]
        self.assertIn("sr_capture_fail(", failed)
        self.assertIn("goto pace;", failed)
        self.assertLess(sdl.index("GEGPU_SYNC_FAILED"), sdl.index("convert_fb(fbaddr, fmt, stride);"))

    def test_target_failed_present_syncs_guest_vram_before_convert(self):
        """Source-shape check only (issue #827). gegpu_present() returns
        GEGPU_PRESENT_TARGET_FAILED when a GPU-valid target cannot be prepared or presented, so
        its newest pixels may exist only in the Vulkan image. The SDL3 branch must sync guest
        VRAM before the fall-through convert_fb, and decline the frame when that sync fails. The
        other -1 declines (not resident, no GPU-valid target) must not take that path. The
        present result is remapped only from -1; 0 (close) and 1 (shown) pass through."""
        root = ROOT / "src" / "rt"
        gui = (root / "gui.c").read_text(encoding="utf-8")
        presenter = gui[gui.index("int gui_present("):]
        sdl = presenter[presenter.index("if (s_sdl3) {"):presenter.index("cpu_result = sdl3vk_present_rgba")]
        # The fall-through convert_fb reads guest VRAM. The target-failed branch must sync it
        # first, and it must be the only branch that does so for the decline code.
        marker = "if (res == GEGPU_PRESENT_TARGET_FAILED) {"
        self.assertIn(marker, sdl)
        self.assertLess(sdl.index(marker), sdl.index("convert_fb(fbaddr, fmt, stride);"))
        branch = sdl[sdl.index(marker):sdl.index("convert_fb(fbaddr, fmt, stride);")]
        self.assertIn("GeGpuFbDescriptor d = { fbaddr, (uint32_t)fmt, stride, PSP_W, PSP_H };", branch)
        self.assertIn("if (gegpu_sync_guest_fb(&d) == GEGPU_SYNC_FAILED) {", branch)
        # FAILED declines the frame: the failure is reported to the armed capture and the branch
        # jumps to pacing before any conversion or present happens.
        failed = branch[branch.index("GEGPU_SYNC_FAILED"):]
        self.assertIn("sr_capture_fail(\"GPU present target failed: guest framebuffer sync failed\");", failed)
        self.assertIn("goto pace;", failed)
        self.assertIn("GPU present: target preparation or presentation FAILED", branch)
        header = (root / "gpu_sdl3vk" / "ge_gpu.h").read_text(encoding="utf-8")
        ge = (root / "gpu_sdl3vk" / "ge_gpu.c").read_text(encoding="utf-8")
        self.assertIn("#define GEGPU_PRESENT_TARGET_FAILED (-2)", header)
        self.assertIn(
            "GEGPU_PRESENT_TARGET_FAILED: a GPU-valid target exists, but preparing or presenting it failed,",
            header,
        )
        present = ge[ge.index("int gegpu_present("):ge.index("int gegpu_sync_guest_fb(")]
        # Only -1 from sdl3vk_present_image_ex is remapped; 0 (close) and 1 (shown) are returned
        # unchanged. The mapping is the last statement, after the present call. The image shown
        # is the target's own, or its host twin at the twin's scale while the twin is in step (#2050).
        # With widescreen Fill on, it is the composed picture (left wing, that image, right wing) at
        # the same scale; only a frame actually shown marks its wings shown (#1881).
        self.assertIn("VkImage shown = present_image(t);", present)
        self.assertIn("int show_w = DRAW_W * present_scale(t), show_h = FB_H * present_scale(t);", present)
        self.assertIn("VkImage wide = wide_compose(t, fbaddr, &show_w, &show_h);", present)
        self.assertIn("int pr = sdl3vk_present_image_ex((void *)(wide ? wide : shown), show_w, show_h);", present)
        self.assertIn("if (pr == GEGPU_PRESENT_SHOWN) ge_wide_shown(fbaddr);", present)
        self.assertLess(present.index("wide_compose(t, fbaddr"), present.index("sdl3vk_present_image_ex("))
        self.assertLess(present.index("sdl3vk_present_image_ex("), present.index("ge_wide_shown(fbaddr)"))
        self.assertIn("    if (pr == -1) return GEGPU_PRESENT_TARGET_FAILED;\n    return pr;\n}", present)
        # Only the four intended returns carry the code: the unprepared target, the failed present,
        # a target at another address whose pixels of the shown bytes could not be written back (#5936),
        # and a display buffer near the end of VRAM whose GPU-valid target could not be written back
        # (#3693). That buffer is presented by the CPU from guest VRAM, so a failed write-back leaves
        # the newest pixels only in the image: the gui.c branch above then declines the frame, since
        # its guest sync refuses rows past the end of VRAM (coherence case near-end-present).
        self.assertEqual(present.count("GEGPU_PRESENT_TARGET_FAILED"), 4)
        self.assertIn("!vram_box_settle(&screen, target_find_by_fba(fba)))\n        return GEGPU_PRESENT_TARGET_FAILED;",
                      present)
        self.assertIn("if (!target_prepare_present(t)) return GEGPU_PRESENT_TARGET_FAILED;", present)
        self.assertIn(
            "if (near_end && near_end->gpu_valid && !target_readback(near_end)) return GEGPU_PRESENT_TARGET_FAILED;",
            present,
        )
        self.assertIn("if (!is_vram(fbaddr)) { s_cnt_present_cpu++; return GEGPU_PRESENT_NOT_RESIDENT; }", present)
        # The GE selftest drives the present-failure path through the existing fault seam.
        selftest = (root / "gpu_sdl3vk" / "ge_gpu_selftest.inc").read_text(encoding="utf-8")
        self.assertIn("sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_DATE_KHR);", selftest)
        self.assertIn("failed_present != GEGPU_PRESENT_TARGET_FAILED", selftest)

    def test_display_smoke_offscreen_pins_inherited_sdl_selectors(self):
        inherited = {
            "SDL_VIDEO_DRIVER": "windows",
            "SDL_VIDEODRIVER": "windows",
            "SDL_AUDIO_DRIVER": "wasapi",
            "SDL_AUDIODRIVER": "wasapi",
        }
        ambient = dict(inherited)
        ambient["SR_NOVBPACE"] = "1"
        expected = f"0x{display_generator.final_frame_first_pixel(1):08x}"
        combined = (
            "BOOT_EVENT phase=init public_safe=1\n"
            "BOOT_EVENT phase=image_loaded entry=0x08810000\n"
            "BOOT_EVENT phase=runtime_registered entry=0x08810000\n"
            f"DRIVER_EXPECT_U32 addr=0x04000000 got={expected} "
            f"expected={expected} status=PASS\n"
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
            "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=3 stride=512\n"
        )
        captured = {}

        def fake_run(command, **kwargs):
            captured["env"] = dict(kwargs["env"])
            captured["cwd"] = kwargs["cwd"]
            return subprocess.CompletedProcess(command, 0, combined, "")

        with tempfile.TemporaryDirectory(prefix="display-smoke-env-") as temp_dir:
            build_dir = Path(temp_dir)
            fixture = build_dir / "fixture"
            fixture.mkdir()
            (fixture / "manifest.json").write_text('{"frames": 1}\n', encoding="ascii")
            suffix = ".exe" if os.name == "nt" else ""
            (build_dir / f"{display_generator.ARTIFACT_STEM}{suffix}").write_bytes(b"runtime")
            (build_dir / f"{display_generator.ARTIFACT_STEM}_image.bin").write_bytes(b"image")
            with mock.patch.dict(os.environ, ambient):
                with mock.patch.object(
                    display_generator.subprocess, "run", side_effect=fake_run
                ):
                    flight_dir = build_dir / "flight"
                    flight_output = flight_dir / "flight.json"
                    status = display_generator.run(
                        build_dir, gui=True, offscreen=True, flight_output=flight_output
                    )

        self.assertEqual(status, 0)
        for selector in inherited:
            self.assertEqual(captured["env"][selector], "dummy")
        self.assertEqual(captured["env"]["SR_VIDEO"], "offscreen")
        self.assertEqual(captured["env"]["SR_PRESENT_TRACE"], "1")
        self.assertEqual(captured["env"]["SR_FIRST_FRAME_DUMP"], "1")
        self.assertEqual(captured["env"]["SR_FPS_CAP"], "30")
        self.assertEqual(captured["env"]["SR_NOVBPACE"], "0")
        self.assertEqual(Path(captured["cwd"]), flight_dir)

    def test_display_smoke_routes_keep_separate_logs(self):
        expected = f"0x{display_generator.final_frame_first_pixel(1):08x}"
        combined = (
            "BOOT_EVENT phase=init public_safe=1\n"
            "BOOT_EVENT phase=image_loaded entry=0x08810000\n"
            "BOOT_EVENT phase=runtime_registered entry=0x08810000\n"
            f"DRIVER_EXPECT_U32 addr=0x04000000 got={expected} "
            f"expected={expected} status=PASS\n"
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
            "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=3 stride=512\n"
        )

        def fake_run(command, **kwargs):
            route = "offscreen" if kwargs["env"].get("SR_VIDEO") == "offscreen" else "headless"
            return subprocess.CompletedProcess(command, 0, f"{route}\n{combined}", "")

        with tempfile.TemporaryDirectory(prefix="display-smoke-logs-") as temp_dir:
            build_dir = Path(temp_dir)
            fixture = build_dir / "fixture"
            fixture.mkdir()
            (fixture / "manifest.json").write_text('{"frames": 1}\n', encoding="ascii")
            suffix = ".exe" if os.name == "nt" else ""
            (build_dir / f"{display_generator.ARTIFACT_STEM}{suffix}").write_bytes(b"runtime")
            (build_dir / f"{display_generator.ARTIFACT_STEM}_image.bin").write_bytes(b"image")
            with mock.patch.object(display_generator.subprocess, "run", side_effect=fake_run):
                self.assertEqual(display_generator.run(build_dir), 0)
                self.assertEqual(display_generator.run(build_dir, gui=True, offscreen=True), 0)
            stem = display_generator.ARTIFACT_STEM
            headless = (build_dir / f"{stem}.stdout.log").read_text(encoding="utf-8")
            offscreen = (build_dir / f"{stem}.gui-offscreen.stdout.log").read_text(encoding="utf-8")
        self.assertTrue(headless.startswith("headless\n"))
        self.assertTrue(offscreen.startswith("offscreen\n"))

    @staticmethod
    def _cheats_base0_output(cheats, frames=1, file_name="cheats-base0.ini"):
        """What the base-0 runtime prints when it models the layout (src/rt/cheats.c)."""
        image_end = display_generator.PSP_IMAGE_BASE + display_generator.IMAGE_SIZE - 1
        lines = [
            "BOOT_EVENT phase=init public_safe=1",
            "BOOT_EVENT phase=image_loaded entry=0x00000000",
        ]
        if cheats:
            lines += [
                "CHEATS: this game's image is at 0x00000000 here and at 0x08804000 on a PSP: a "
                f"cheat's address inside the image (0x08804000 to 0x{image_end:08X}) is moved with "
                "it, and a cheat that names any other address is refused",
                f"CHEATS: {file_name}: 1 on, 2 refused, 0 off, 0 for other discs",
                'CHEATS: refused "Code in the image" (line 3): line 4 writes 4 byte(s) at 0x08804000 '
                "(0x00000000 in this run), inside code the recompiler translated; a recompiled game "
                "does not read its code again at run time; no line of this cheat is applied",
                'CHEATS: refused "Outside the image" (line 5): line 6 names 4 byte(s) at 0x09000000, '
                "outside the game's image as a PSP loads it (0x08804000 to "
                f"0x{image_end:08X}); this run has the image at 0x00000000, and where other PSP "
                "addresses are in it is not known; no line of this cheat is applied",
                "CHEATS: the code forms are read as PPSSPP reads them (Core/CwCheat.cpp at "
                "c437463bc5cb78a0236312ad23f9c3b56fb9ae67): PPSSPP-derived, not PSP-measured",
            ]
        lines += [
            f"DRIVER_EXPECT_U32 addr=0x{address:08x} got=0x{value:08x} expected=0x{value:08x} status=PASS"
            for address, value in display_generator.cheats_base0_expectations(frames, cheats)
        ]
        return "\n".join(lines) + "\n"

    def test_cheats_base0_file_names_the_image_as_a_psp_has_it(self):
        gen = display_generator
        self.assertEqual(
            gen.cheats_base0_file(),
            "_C1 Data in the image\n_L 0x0000508F 0x000000A5\n"
            "_C1 Code in the image\n_L 0x20004000 0x03E00008\n"
            "_C1 Outside the image\n_L 0x20800000 0x12345678\n",
        )
        # The data byte is the image's last, in .bss; the third address is user memory past it.
        self.assertEqual(gen.IMAGE_SIZE, 0x1090)
        self.assertGreaterEqual(gen.IMAGE_SIZE - 1, gen.DATA_VADDR + gen.DATA_FILE_SIZE)
        self.assertGreaterEqual(gen.CHEATS_OUTSIDE_IMAGE, gen.PSP_IMAGE_BASE + gen.IMAGE_SIZE)
        # The two bases are the runtime's and the reader's.
        runtime = (ROOT / "src" / "rt" / "cheats.c").read_text(encoding="utf-8")
        reader = (ROOT / "src" / "core" / "nk_cheats.h").read_text(encoding="utf-8")
        self.assertIn(f"#define CHEATS_PSP_IMAGE_BASE 0x{gen.PSP_IMAGE_BASE:08X}u", runtime)
        self.assertIn(f"#define NK_CHEATS_ADDRESS_BASE 0x{gen.CWCHEAT_ADDRESS_BASE:08X}u", reader)
        with_cheats = dict(gen.cheats_base0_expectations(1, True))
        without = dict(gen.cheats_base0_expectations(1, False))
        self.assertEqual(with_cheats[0x108C], 0xA5000000)
        self.assertEqual(without[0x108C], 0)
        self.assertEqual(with_cheats[0x0880508C], 0)
        self.assertEqual(with_cheats[0], 0x27BDFFE0)
        self.assertEqual(with_cheats[0x08804000], 0)
        self.assertEqual(with_cheats[0x09000000], 0)

    def test_cheats_base0_judgement_accepts_only_the_modelled_layout(self):
        gen = display_generator
        on = self._cheats_base0_output(True)
        off = self._cheats_base0_output(False)
        self.assertIsNone(gen.cheats_base0_evidence_failure(on, off, 1, "cheats-base0.ini"))
        # What the runtime printed before the layout was modelled: every cheat on, the write at
        # the PSP address as written, the code patch and the outside write applied.
        before = (
            "BOOT_EVENT phase=init public_safe=1\n"
            "BOOT_EVENT phase=image_loaded entry=0x00000000\n"
            "CHEATS: cheats-base0.ini: 3 on, 0 refused, 0 off, 0 for other discs\n"
            "CHEATS: the code forms are read as PPSSPP reads them (Core/CwCheat.cpp at "
            "c437463bc5cb78a0236312ad23f9c3b56fb9ae67): PPSSPP-derived, not PSP-measured\n"
            "DRIVER_EXPECT_U32 addr=0x0000108c got=0x00000000 expected=0xa5000000 status=FAIL\n"
            "DRIVER_EXPECT_U32 addr=0x0880508c got=0xa5000000 expected=0x00000000 status=FAIL\n"
        )
        failure = gen.cheats_base0_evidence_failure(before, off, 1, "cheats-base0.ini")
        self.assertIsNotNone(failure)
        self.assertIn("cheats on: omits: CHEATS: this game's image is at 0x00000000 here", failure)
        self.assertIn("1 on, 2 refused", failure)
        # Each named refusal, the layout line and each guest word is required on its own.
        for line in on.splitlines():
            if line.startswith("BOOT_EVENT phase=init") or "PPSSPP-derived" in line:
                continue
            without_line = on.replace(line + "\n", "")
            self.assertIsNotNone(
                gen.cheats_base0_evidence_failure(without_line, off, 1, "cheats-base0.ini"), line
            )
        # A word that is right by its own account but is not the one the route expects.
        wrong = on.replace(
            "addr=0x0000108c got=0xa5000000 expected=0xa5000000",
            "addr=0x0000108c got=0x00000000 expected=0x00000000",
        )
        self.assertIn("omits", gen.cheats_base0_evidence_failure(wrong, off, 1, "cheats-base0.ini"))
        # The PPSSPP-derived line is said once: not never, not twice.
        origin = [line for line in on.splitlines() if "PPSSPP-derived" in line][0] + "\n"
        for text in (on.replace(origin, ""), on + origin):
            failure = gen.cheats_base0_evidence_failure(text, off, 1, "cheats-base0.ini")
            self.assertIn("the PPSSPP-derived line appears", failure)
        # With cheats off nothing is read or said, and the data byte is not written.
        said = off + "CHEATS: cheats-base0.ini: 1 on, 2 refused, 0 off, 0 for other discs\n"
        self.assertIn(
            "cheats off: the runtime read or reported cheats",
            gen.cheats_base0_evidence_failure(on, said, 1, "cheats-base0.ini"),
        )
        self.assertIn("cheats off: omits", gen.cheats_base0_evidence_failure(on, on, 1, "cheats-base0.ini"))
        self.assertIn(
            "contains: status=FAIL",
            gen.cheats_base0_evidence_failure(
                on + "DRIVER_EXPECT_U32 addr=0x00000004 got=0x1 expected=0x2 status=FAIL\n", off, 1,
                "cheats-base0.ini"),
        )

    def test_cheats_base0_runs_the_base_zero_image_with_applied_off_and_refused_cheats(self):
        gen = display_generator
        calls = []

        def fake_run(command, **kwargs):
            env = dict(kwargs["env"])
            calls.append((list(command), env, kwargs["cwd"]))
            refused = Path(env["SR_CHEATS_FILE"]).stem.endswith("-refused")
            output = self._cheats_base0_output(env["SR_CHEATS"] == "1" and not refused)
            if refused:
                output += "CHEATS: cheats-base0-refused.ini: 0 on, 2 refused, 0 off, 0 for other discs\n"
            return subprocess.CompletedProcess(command, 0, "", output)

        ambient = {
            "SR_DISC_ID": "ULUS-12345", "SR_RECORD": "run.nkrec", "SR_REPLAY": "run.nkrec",
            "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES": "3", "SR_VIDEO": "gdi", "SR_CHEATS": "1",
            "SR_CHEATS_FILE": "someone-elses.ini",
        }
        with tempfile.TemporaryDirectory(prefix="display-smoke-base0-") as temp_dir:
            build_dir = Path(temp_dir)
            (build_dir / "fixture").mkdir()
            (build_dir / "fixture" / "manifest.json").write_text('{"frames": 1}\n', encoding="ascii")
            suffix = ".exe" if os.name == "nt" else ""
            (build_dir / f"{gen.BASE0_ARTIFACT_STEM}{suffix}").write_bytes(b"runtime")
            (build_dir / f"{gen.BASE0_ARTIFACT_STEM}_image.bin").write_bytes(b"image")
            with mock.patch.dict(os.environ, ambient), mock.patch.object(
                gen.subprocess, "run", side_effect=fake_run
            ), mock.patch.object(gen, "_check_cheats_stamps") as stamps, \
                    contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(gen.cheats_base0(build_dir), 0)
            self.assertEqual([call.args[2] for call in stamps.call_args_list], [True, False, False])
            cheat_file = build_dir / "cheats-base0.ini"
            self.assertEqual(cheat_file.read_text(encoding="ascii"), gen.cheats_base0_file())
            logs = sorted(path.name for path in build_dir.glob("*.log"))
            # A run that exits non-zero, or whose evidence does not hold, fails the route.
            with mock.patch.object(
                gen.subprocess, "run",
                side_effect=lambda command, **kwargs: subprocess.CompletedProcess(command, 3, "", ""),
            ), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(gen.main(["cheats-base0", "--build-dir", str(build_dir)]), 1)
            with mock.patch.object(
                gen.subprocess, "run",
                side_effect=lambda command, **kwargs: subprocess.CompletedProcess(
                    command, 0, "", self._cheats_base0_output(False)),
            ), mock.patch.object(gen, "_check_cheats_stamps"), contextlib.redirect_stderr(io.StringIO()) as err:
                self.assertEqual(gen.main(["cheats-base0", "--build-dir", str(build_dir)]), 1)
            self.assertIn("DISPLAY_SMOKE_CHEATS-BASE0 status=FAIL: base-0 cheats evidence cheats on: omits",
                          err.getvalue())
        self.assertIn("DISPLAY_SMOKE_CHEATS-BASE0 status=PASS frames=1 on=1 refused=2", out.getvalue())
        self.assertEqual([env["SR_CHEATS"] for _, env, _ in calls], ["1", "0", "1"])
        self.assertEqual(logs, [
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-off.stderr.log",
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-off.stdout.log",
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-on.stderr.log",
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-on.stdout.log",
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-refused.stderr.log",
            f"{gen.BASE0_ARTIFACT_STEM}.cheats-refused.stdout.log",
        ])
        for (cheats, fixture), (command, env, cwd) in zip(
            ((True, cheat_file), (False, cheat_file), (False, build_dir / "cheats-base0-refused.ini")),
            calls, strict=True,
        ):
            self.assertEqual(command[1:9], [
                "--image", str((build_dir / f"{gen.BASE0_ARTIFACT_STEM}_image.bin").resolve()),
                "0x00000000", "0x00000000", "none", "none", "--sched", "--gui",
            ])
            self.assertEqual(command[9:], [
                f"--expect-u32=0x{address:08x}:0x{value:08x}"
                for address, value in gen.cheats_base0_expectations(1, cheats)
            ])
            self.assertEqual(Path(env["SR_CHEATS_FILE"]), fixture.resolve())
            self.assertEqual(env["SR_FLIGHT"], "ge,present;128")
            self.assertEqual(env["SR_VIDEO"], "offscreen")
            for selector in ("SDL_VIDEO_DRIVER", "SDL_VIDEODRIVER", "SDL_AUDIO_DRIVER", "SDL_AUDIODRIVER"):
                self.assertEqual(env[selector], "dummy")
            # Each of these would make the runtime refuse every cheat or pick another section.
            for refused in ("SR_DISC_ID", "SR_RECORD", "SR_REPLAY", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES"):
                self.assertNotIn(refused, env)
            self.assertEqual(Path(cwd), ROOT)

    @staticmethod
    def _cheats_route_build_dir(build_dir: Path, stem: str) -> None:
        (build_dir / "fixture").mkdir()
        (build_dir / "fixture" / "manifest.json").write_text('{"frames": 1}\n', encoding="ascii")
        suffix = ".exe" if os.name == "nt" else ""
        (build_dir / f"{stem}{suffix}").write_bytes(b"runtime")
        (build_dir / f"{stem}_image.bin").write_bytes(b"image")

    @staticmethod
    def _expect_lines(expectations, got=None):
        return "".join(
            f"DRIVER_EXPECT_U32 addr=0x{address:08x} got=0x{(got or {}).get(address, value):08x} "
            f"expected=0x{value:08x} status="
            f"{'PASS' if (got or {}).get(address, value) == value else 'FAIL'}\n"
            for address, value in expectations
        )

    def test_cheats_relocated_needs_the_refusal_and_no_word_written(self):
        """Audit 2026-11-17, F-86f47689: the manifest's 0x08810000 image refuses every cheat."""
        gen = display_generator
        expectations = gen.cheats_relocated_expectations(1)
        refusal = (
            "CHEATS: refused: this game's image is at 0x08810000, not at 0x08804000 where a PSP "
            "loads a relocatable main module, and this run does not say whether the image was moved "
            "here or is linked here, so where a cheat's PSP address lives is not known; nothing is "
            "applied\n"
        )
        refused = refusal + self._expect_lines(expectations)
        # What the runtime did before: the file read, its cheats applied at the addresses as written.
        applied = (
            "CHEATS: cheats-relocated.ini: 3 on, 0 refused, 0 off, 0 for other discs\n"
            + self._expect_lines(expectations, {0x0880508C: 0xA5000000, 0x08804000: 0x03E00008,
                                                0x09000000: 0x12345678})
        )
        calls = []
        with tempfile.TemporaryDirectory(prefix="display-smoke-relocated-") as temp_dir:
            build_dir = Path(temp_dir)
            self._cheats_route_build_dir(build_dir, gen.ARTIFACT_STEM)
            for output, code, want in ((refused, 0, 0), (applied, 0, 1), (applied, 1, 1)):
                def fake_run(command, output=output, code=code, **kwargs):
                    calls.append((list(command), dict(kwargs["env"])))
                    return subprocess.CompletedProcess(command, code, "", output)

                with mock.patch.object(gen.subprocess, "run", side_effect=fake_run), \
                        contextlib.redirect_stdout(io.StringIO()) as out, \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    self.assertEqual(gen.main(["cheats-relocated", "--build-dir", str(build_dir)]), want)
                if want == 0:
                    self.assertIn("DISPLAY_SMOKE_CHEATS-RELOCATED status=PASS frames=1 base=0x08810000",
                                  out.getvalue())
                else:
                    self.assertIn("DISPLAY_SMOKE_CHEATS-RELOCATED status=FAIL", err.getvalue())
        command, env = calls[0]
        self.assertEqual(command[1:9], [
            "--image", str((build_dir / f"{gen.ARTIFACT_STEM}_image.bin").resolve()),
            "0x08810000", "0x08810000", "none", "none", "--sched", "--gui",
        ])
        self.assertEqual(command[9:], [f"--expect-u32=0x{a:08x}:0x{v:08x}" for a, v in expectations])
        self.assertEqual((env["SR_CHEATS"], env["SR_VIDEO"]), ("1", "offscreen"))
        self.assertEqual(dict(expectations)[0x0880508C], 0)
        self.assertEqual(dict(expectations)[0x0881108C], 0)

    def test_cheats_windowed_needs_each_marker_refusal(self):
        """Audit 2026-11-17, F-9b4bb8a7: a window that cannot show the marker refuses cheats."""
        gen = display_generator
        expectations = gen.cheats_base0_expectations(1, False)
        counts = "CHEATS: cheats-windowed.ini: 1 on, 2 refused, 0 off, 0 for other discs\n"
        gdi_refusal = ("CHEATS: refused: the window cannot show the cheats marker (the GDI window has no "
                       "in-game UI), and cheats are not applied without it\n")
        ui_refusal = ("CHEATS: refused: the window cannot show the cheats marker (no font), and cheats "
                      "are not applied without it\n")
        written = self._expect_lines(expectations, {0x108C: 0xA5000000})
        kept = self._expect_lines(expectations)
        gdi_ok = "BOOT_EVENT phase=window_ready backend=gdi\n" + counts + gdi_refusal + kept
        vk_ok = "BOOT_EVENT phase=window_ready backend=vulkan\n" + counts + ui_refusal + kept
        no_vk = "gui_init: SDL3/Vulkan init failed\nBOOT_EVENT phase=window_ready backend=gdi\n" + counts
        cases = (
            # (GDI output, Vulkan output, win32, exit, what stdout or stderr says)
            (gdi_ok, vk_ok, True, 0, "gdi=PASS vulkan=PASS"),
            (gdi_ok, no_vk + gdi_refusal + kept, True, 0,
             "gdi=PASS vulkan=NOT_RUN(no_vulkan_device_or_window)"),
            (None, vk_ok, False, 0, "gdi=SKIP(no_win32_window) vulkan=PASS"),
            (gdi_ok.replace(gdi_refusal, ""), vk_ok, True, 1, "GDI-window cheats evidence omits"),
            (gdi_ok.replace(kept, written), vk_ok, True, 1, "GDI-window cheats evidence omits"),
            (gdi_ok, vk_ok.replace(ui_refusal, ""), True, 1,
             "Vulkan-window-without-UI cheats evidence omits"),
            (gdi_ok, vk_ok.replace(kept, written), True, 1,
             "Vulkan-window-without-UI cheats evidence omits"),
            (gdi_ok, vk_ok + gdi_refusal, True, 1, "Vulkan-window-without-UI cheats evidence contains"),
        )
        with tempfile.TemporaryDirectory(prefix="display-smoke-windowed-") as temp_dir, \
                mock.patch.dict(os.environ):
            os.environ.pop("SR_WINDOW_HIDDEN", None)
            build_dir = Path(temp_dir)
            self._cheats_route_build_dir(build_dir, gen.BASE0_ARTIFACT_STEM)
            for gdi, vulkan, win32, want, said in cases:
                envs = []

                def fake_run(command, gdi=gdi, vulkan=vulkan, envs=envs, **kwargs):
                    env = dict(kwargs["env"])
                    envs.append(env)
                    output = gdi if env.get("SR_VIDEO") == "gdi" else vulkan
                    return subprocess.CompletedProcess(command, 0, "", output)

                with mock.patch.object(gen.subprocess, "run", side_effect=fake_run), \
                        contextlib.redirect_stdout(io.StringIO()) as out, \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    try:
                        result = gen.cheats_windowed(build_dir, win32=win32)
                    except RuntimeError as error:
                        result = 1
                        err.write(str(error))
                self.assertEqual(result, want, said)
                self.assertIn(said, out.getvalue() if want == 0 else err.getvalue())
                gdi_failed = "GDI-window" in said
                self.assertEqual([env.get("SR_VIDEO") for env in envs],
                                 (["gdi"] if win32 else []) + ([] if gdi_failed else [None]))
                self.assertTrue(all(env["SR_CHEATS"] == "1" for env in envs))
                # Neither window is shown on the desktop of the machine running the gate (#3347).
                self.assertEqual([env.get("SR_WINDOW_HIDDEN") for env in envs], ["1"] * len(envs))
                if not gdi_failed:
                    vk_env = envs[-1]
                    self.assertEqual(vk_env["SR_WINDOW_HIDDEN"], "1")
                    self.assertNotIn("SDL_VIDEO_DRIVER", vk_env)
                    # The empty UI folder is the run's own and is gone after it.
                    self.assertFalse(Path(vk_env["SR_UI_ROOT"]).exists())

    #: The caller's SR_WINDOW_HIDDEN (None: unset) and the value a windowed display-smoke run gets.
    #: An empty value is a shown window, as sdl3vk.c, gui.c and the make default read it.
    WINDOW_HIDDEN_CASES = ((None, "1"), ("1", "1"), ("yes", "1"), ("0", "0"), ("", "0"))

    def test_windowed_cheats_runs_hide_their_window_unless_asked(self):
        """#3347: the GDI and Vulkan cheats runs make their window hidden; SR_WINDOW_HIDDEN=0 from
        the caller, and only that, shows it."""
        gen = display_generator
        kept = self._expect_lines(gen.cheats_base0_expectations(1, False))
        refusal = "CHEATS: refused: the window cannot show the cheats marker ("
        counts = "CHEATS: cheats-windowed.ini: 1 on, 2 refused, 0 off, 0 for other discs\n"
        gdi_out = ("BOOT_EVENT phase=window_ready backend=gdi\n" + counts + refusal
                   + "the GDI window has no in-game UI), and cheats are not applied without it\n" + kept)
        vk_out = ("BOOT_EVENT phase=window_ready backend=vulkan\n" + counts + refusal
                  + "no font), and cheats are not applied without it\n" + kept)
        for caller, want in self.WINDOW_HIDDEN_CASES:
            with self.subTest(caller=caller), mock.patch.dict(os.environ), \
                    tempfile.TemporaryDirectory(prefix="display-smoke-hidden-") as temp_dir:
                os.environ.pop("SR_WINDOW_HIDDEN", None)
                if caller is not None:
                    os.environ["SR_WINDOW_HIDDEN"] = caller
                build_dir = Path(temp_dir)
                self._cheats_route_build_dir(build_dir, gen.BASE0_ARTIFACT_STEM)
                envs = []

                def fake_run(command, envs=envs, **kwargs):
                    env = dict(kwargs["env"])
                    envs.append(env)
                    out = gdi_out if env.get("SR_VIDEO") == "gdi" else vk_out
                    return subprocess.CompletedProcess(command, 0, "", out)

                with mock.patch.object(gen.subprocess, "run", side_effect=fake_run), \
                        contextlib.redirect_stdout(io.StringIO()):
                    self.assertEqual(gen.cheats_windowed(build_dir, win32=True), 0)
                self.assertEqual([(env.get("SR_VIDEO"), env.get("SR_WINDOW_HIDDEN")) for env in envs],
                                 [("gdi", want), (None, want)])

    def test_mapped_recorder_control_hides_its_window_unless_asked(self):
        """#3347: the mapped recorder control (videorec --in-place --mapped) runs the default
        windowed presenter with its window hidden; SR_WINDOW_HIDDEN=0 from the caller shows it."""
        gen = display_generator
        for caller, want in self.WINDOW_HIDDEN_CASES:
            with self.subTest(caller=caller), mock.patch.dict(os.environ), \
                    tempfile.TemporaryDirectory(prefix="display-smoke-mapped-") as temp_dir:
                os.environ.pop("SR_WINDOW_HIDDEN", None)
                if caller is not None:
                    os.environ["SR_WINDOW_HIDDEN"] = caller
                build_dir = Path(temp_dir)
                (build_dir / "fixture").mkdir()
                (build_dir / "fixture" / "manifest.json").write_text('{"frames": 2}\n', encoding="ascii")
                fake_ffmpeg = build_dir / "videorec_fake_ffmpeg.exe"
                fake_ffmpeg.write_bytes(b"encoder")
                seen = []

                def stop_at_first_run(*args, seen=seen, **kwargs):
                    seen.append(dict(kwargs["extra_env"]))
                    raise RuntimeError("stop after the first run")

                with mock.patch.object(gen, "run", side_effect=stop_at_first_run), \
                        self.assertRaisesRegex(RuntimeError, "stop after the first run"):
                    gen.videorec_smoke(build_dir, fake_ffmpeg, in_place=True, mapped=True)
                self.assertEqual(seen[0].get("SR_WINDOW_HIDDEN"), want)
                self.assertIsNone(seen[0]["SR_VIDEO"])

    def test_quit_route_closes_the_programs_own_window(self):
        """#3347: the window the quit route closes, from (class, visible) in enumeration order.
        A visible one wins; among hidden ones a presenter's class (SDL_app, psp_recomp) wins over
        a driver's helper listed before it; without either the first window is closed."""
        choose = display_generator._window_to_close
        hidden_vulkan = [("temp_d3d_window_7", False), ("SDL_app", False), ("IME", False), ("IME", False)]
        self.assertEqual(choose(hidden_vulkan), 1, "a hidden Vulkan run's own window")
        self.assertEqual(choose([("psp_recomp", False), ("IME", False)]), 0, "a hidden GDI run's own window")
        self.assertEqual(choose([("IME", False), ("psp_recomp", False)]), 1)
        self.assertEqual(choose([("temp_d3d_window_7", False), ("SDL_app", False), ("Player", True)]), 2,
                         "a visible window wins over a hidden presenter window")
        self.assertEqual(choose([("SDL_app", True), ("Other", True)]), 0, "the first visible window")
        self.assertEqual(choose([("temp_d3d_window_7", False), ("IME", False)]), 0,
                         "without a presenter's class, the first window")
        with self.assertRaises(ValueError):
            choose([])

    def test_quit_route_hides_its_window_and_checks_it(self):
        """#3347: run_quit gives the runtime SR_WINDOW_HIDDEN as the other windowed routes do, and
        fails when the window it closed was shown although hidden was asked, or the other way."""
        gen = display_generator
        for caller, want in self.WINDOW_HIDDEN_CASES:
            for shown in (False, True):
                with self.subTest(caller=caller, shown=shown), mock.patch.dict(os.environ), \
                        tempfile.TemporaryDirectory(prefix="display-smoke-quit-") as temp_dir:
                    os.environ.pop("SR_WINDOW_HIDDEN", None)
                    if caller is not None:
                        os.environ["SR_WINDOW_HIDDEN"] = caller
                    build_dir = Path(temp_dir)
                    (build_dir / "fixture").mkdir()
                    (build_dir / "fixture" / "manifest.json").write_text('{"frames": 1800}\n', encoding="ascii")
                    envs: list[dict[str, str]] = []

                    class FakeRuntime:
                        pid = 4242
                        started = envs   # the child environment of each start

                        def __init__(self, command, *, env, stdout, stderr, **kwargs):
                            self.started.append(dict(env))
                            Path(env["SR_BOOT_EVENT_FILE"]).write_text(
                                "BOOT_EVENT phase=window_ready backend=vulkan\n"
                                "BOOT_EVENT phase=first_frame\nBOOT_EVENT phase=quit_requested\n",
                                encoding="utf-8")
                            stderr.write("SR_QUIT: the run stops at the scheduler's next boundary\n")
                            stdout.write("done (hit_hle=0)\n")
                            self.returncode = None

                        def poll(self):
                            return self.returncode

                        def wait(self, timeout=None):
                            self.returncode = 0
                            return 0

                        def kill(self):
                            self.returncode = -9

                    failure: str | None = None
                    result: int | None = None
                    with mock.patch.object(gen.subprocess, "Popen", FakeRuntime), \
                            mock.patch.object(gen, "_request_player_window_close", return_value=shown), \
                            contextlib.redirect_stdout(io.StringIO()) as out, \
                            contextlib.redirect_stderr(io.StringIO()):
                        try:
                            result = gen.run_quit(build_dir, win32=True)
                        except Exception as error:   # the environment is checked first, below
                            failure = f"{type(error).__name__}: {error}"
                    self.assertEqual([env.get("SR_WINDOW_HIDDEN") for env in envs], [want])
                    if shown == (want == "0"):
                        self.assertIsNone(failure)
                        self.assertEqual(result, 0)
                        self.assertIn("DISPLAY_SMOKE_QUIT status=PASS exit=0", out.getvalue())
                    else:
                        self.assertIsNotNone(failure, "a window in the wrong state was accepted")
                        self.assertIn(f"RuntimeError: the runtime's window was {'shown' if shown else 'hidden'}",
                                      str(failure))

    def test_display_smoke_run_ends_with_the_base_zero_cheats_route(self):
        makefile = read_makefile(ROOT)
        self.assertIn(
            f"DISPLAY_SMOKE_BASE0_NAME    := {display_generator.BASE0_ARTIFACT_STEM}\n", makefile)
        run_recipe = makefile.split("\ndisplay-smoke-run: display-smoke\n", 1)[1].split("\n\n", 1)[0]
        self.assertTrue(run_recipe.rstrip().endswith(
            "\t$(MAKE) display-smoke-cheats-base0\n\t$(MAKE) display-smoke-twin-refusal-run"
            "\n\t$(MAKE) display-smoke-display-refusal-run\n\t$(MAKE) display-smoke-glyphs-run"), run_recipe)
        recipe = makefile.split("\ndisplay-smoke-cheats-base0:\n", 1)[1].split("\n\n", 1)[0]
        for part in (
            "generate --out-dir $(DISPLAY_SMOKE_BASE0_FIXTURE)",
            "--frames $(DISPLAY_SMOKE_FRAMES)",
            "$(MAKE) all",
            "GAME_NAME=$(DISPLAY_SMOKE_BASE0_NAME)",
            "GAME_ELF=$(DISPLAY_SMOKE_BASE0_FIXTURE)/guest.prx",
            "GAME_BASE=0 ",
            "GAME_ENTRY=0 ",
            "GAME_PSP_HEADER=$(DISPLAY_SMOKE_BASE0_FIXTURE)/guest.psp",
            "GAME_EXTRA_ELFS= TITLE_MANIFEST=",
            "BUILD_DIR=$(DISPLAY_SMOKE_BASE0_DIR)",
            "FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1",
            "$(DISPLAY_SMOKE_GENERATOR) cheats-base0 --build-dir $(DISPLAY_SMOKE_BASE0_DIR)",
            "$(DISPLAY_SMOKE_GENERATOR) cheats-windowed --build-dir $(DISPLAY_SMOKE_BASE0_DIR)",
        ):
            self.assertIn(part, recipe)
        self.assertIn("$(DISPLAY_SMOKE_GENERATOR) cheats-relocated --build-dir $(DISPLAY_SMOKE_DIR)",
                      run_recipe)
        self.assertIn("\tdisplay-smoke-cheats-base0 \\\n", makefile)
        clean = makefile.split("\ndisplay-smoke-clean:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_BASE0_DIR) clean", clean)

    def test_twin_refusal_route_links_the_display_smoke_runtime_with_driver_main(self):
        """The route's link is the display-smoke title's runtime, driver.o (its main) included (#2150)."""
        makefile = read_makefile(ROOT)
        run = makefile.split("\ndisplay-smoke-twin-refusal-run:\n", 1)[1].split("\n\n", 1)[0]
        for part in ("twin-refusal-title --out $(DISPLAY_SMOKE_TWIN_TITLE).c",
                     "$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-twin-refusal-link",
                     "twin-refusal --build-dir $(DISPLAY_SMOKE_DIR)",
                     "DISPLAY_SMOKE_TWIN_REFUSAL status=SKIP"):
            self.assertIn(part, run)
        link = makefile.split("\ndisplay-smoke-twin-refusal-link:", 1)[1].split("\n\n", 1)[0]
        # The wrap is the conditional option gpu-coherence-selftest links with (no --wrap on a Mac).
        self.assertIn("$(GPU_COHERENCE_WRAP_CALLOC_LDFLAGS)", link)
        self.assertNotIn("--wrap", link)
        self.assertIn("$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS)", link)
        self.assertNotIn("filter-out", link)
        # The arguments are display-smoke's own, so its runtime objects are reused, not rebuilt.
        smoke = makefile.split("\ndisplay-smoke:\n", 1)[1].split("\n\n", 1)[0]
        args = makefile.split("\nDISPLAY_SMOKE_TITLE_ARGS = ", 1)[1].split("\ndisplay-smoke-twin-refusal:", 1)[0]
        def words(text: str) -> list[str]:
            return sorted(word for word in text.split() if word != chr(92))   # without line continuations

        self.assertEqual(words(args), words(smoke.split("$(MAKE) all", 1)[1].split("\n\t\"$(PYTHON)\"", 1)[0]))
        source = display_generator.twin_refusal_title_source()
        self.assertIn(f"sr_register(0x{display_generator.ENTRY:08x}u, twin_title_entry);", source)
        self.assertIn("count == 0x00100000u && size == 8u", source)
        self.assertNotIn("ge_set_twin_refusal_report", source)

    def test_twin_refusal_judgement_needs_exactly_the_allocation_event(self):
        """Only one allocation_failed refusal in the event file passes; none, or another reason, fails."""
        ok_output = ("TWIN_REFUSAL_TITLE ran=1 refused=1 twin_mode=0\n",
                     "TWIN: unavailable (the software renderer could not allocate its twin): native colour\n")
        cases = {
            "pass": ([display_generator.TWIN_REFUSAL_EVENT], ok_output, None),
            "no hook": ([], ok_output, "not exactly one"),
            "wrong reason": (["BOOT_EVENT phase=twin_refused reason=startup_failed"], ok_output,
                             "not exactly one"),
            "twice": ([display_generator.TWIN_REFUSAL_EVENT] * 2, ok_output, "not exactly one"),
            "not refused": ([display_generator.TWIN_REFUSAL_EVENT],
                            ("TWIN_REFUSAL_TITLE ran=1 refused=0 twin_mode=1\n", ""), "omits"),
        }
        for name, (events, (stdout, stderr), failure) in cases.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temp:
                envs: list[dict[str, str]] = []

                def fake_run(command, *, envs=envs, events=events, stdout=stdout, stderr=stderr, **kwargs):
                    envs.append(kwargs["env"])
                    lines = ["BOOT_EVENT phase=init public_safe=1", *events]
                    Path(kwargs["env"]["SR_BOOT_EVENT_FILE"]).write_text(
                        "".join(line + "\n" for line in lines), encoding="utf-8")
                    return subprocess.CompletedProcess(command, 0, stdout, stderr)

                with mock.patch.object(display_generator.subprocess, "run", fake_run), \
                        contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    if failure is None:
                        self.assertEqual(display_generator.twin_refusal(Path(temp)), 0)
                    else:
                        with self.assertRaisesRegex(RuntimeError, failure):
                            display_generator.twin_refusal(Path(temp))
                self.assertEqual(envs[0]["SR_ACE"], display_generator.TWIN_REFUSAL_ACE_LINE)
                self.assertNotIn("SR_GPU_TWIN_COLOR", envs[0])

    def test_display_refusal_route_links_the_display_smoke_runtime_with_the_format_query_wrapped(self):
        """#4545: the route's link is the display-smoke title's runtime, driver.o (its main) included,
        with only vkGetPhysicalDeviceSurfaceFormatsKHR wrapped, and it starts the title in a window."""
        makefile = read_makefile(ROOT)
        run = makefile.split("\ndisplay-smoke-display-refusal-run:\n", 1)[1].split("\n\n", 1)[0]
        for part in ("display-refusal-title --out $(DISPLAY_SMOKE_DISPLAY_REFUSAL_TITLE).c",
                     "$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-display-refusal-link",
                     "display-refusal --build-dir $(DISPLAY_SMOKE_DIR)",
                     "DISPLAY_SMOKE_DISPLAY_REFUSAL status=SKIP reason=no_link_wrap"):
            self.assertIn(part, run)
        link = makefile.split("\ndisplay-smoke-display-refusal-link:", 1)[1].split("\n\n", 1)[0]
        # The wrap is a host-conditional option (no --wrap in Apple's ld64), and the only one.
        self.assertIn("$(DISPLAY_SMOKE_SURFACE_FORMATS_WRAP_LDFLAGS) ", link)
        self.assertNotIn("--wrap", link)
        self.assertIn("DISPLAY_SMOKE_SURFACE_FORMATS_WRAP_LDFLAGS := "
                      "-Wl,--wrap=vkGetPhysicalDeviceSurfaceFormatsKHR\n", makefile)
        self.assertIn("$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS)", link)
        self.assertNotIn("filter-out", link)
        source = display_generator.display_refusal_title_source()
        self.assertIn(f"sr_register(0x{display_generator.ENTRY:08x}u, display_refusal_entry);", source)
        self.assertIn("VkResult VKAPI_CALL __wrap_vkGetPhysicalDeviceSurfaceFormatsKHR(", source)
        self.assertIn("formats[0].format = VK_FORMAT_B8G8R8A8_SRGB;", source)
        self.assertIn("return VK_INCOMPLETE;", source)

    def test_upscalers_need_a_clean_guest_and_a_named_device_refusal(self):
        # The fixture rewrites the active buffer. A host tick can split a stripe (#6272).
        failed = "gui_init: SDL3/Vulkan init failed\n"
        absent = "BOOT_EVENT phase=window_unavailable backend=none\n"
        guest = "DRIVER_EXPECT_U32 status=PASS\nVRAMDUMP enabled selections=8\n"
        with tempfile.TemporaryDirectory() as temp, mock.patch.dict(os.environ, {"SR_NOVBPACE": "0"}, clear=True), \
                mock.patch.object(display_generator, "_read_manifest", return_value={"frames": 60}), \
                mock.patch.object(display_generator.subprocess, "run") as run:
            root = Path(temp)
            for suffix in (".exe", "_image.bin"):
                (root / (display_generator.ARTIFACT_STEM + suffix)).touch()
            for smoke in (display_generator.fsr1_smoke, display_generator.anime4k_smoke):
                for reason in (absent, "BOOT_EVENT phase=window_ready backend=gdi\n"):
                    run.return_value = subprocess.CompletedProcess([], 0, guest + failed + reason, "")
                    with contextlib.redirect_stdout(io.StringIO()) as out:
                        self.assertEqual(smoke(root), 0)
                    self.assertIn("status=NOT_RUN reason=no_vulkan_device_or_window", out.getvalue())
                    env = run.call_args.kwargs["env"]
                    if os.name != "nt":
                        self.assertEqual(env["SDL_VIDEODRIVER"], "offscreen")
                    self.assertNotIn("SR_NOVBPACE", env)
                    self.assertEqual(env["SR_DETERMINISTIC_CLOCK"], "1")
                    self.assertEqual(env["SR_FPS_CAP"], "0")
                for rc, log in ((1, guest), (0, ""), (0, guest + "status=FAIL")):
                    run.return_value = subprocess.CompletedProcess([], rc, log + failed + absent, "")
                    with self.assertRaises(RuntimeError):
                        smoke(root)
                for log in (failed, absent, ""):
                    run.return_value = subprocess.CompletedProcess([], 0, guest + log, "")
                    with self.assertRaisesRegex(RuntimeError, "Vulkan window"):
                        smoke(root)

                window = guest + "BOOT_EVENT phase=window_ready backend=vulkan\n"
                event = {"class": "present", "kind": display_generator.FLIGHT_KIND_PRESENT_SET_FRAMEBUF, "arg3": 1}
                with mock.patch.object(Path, "read_text", return_value=json.dumps({"events": [event]})):
                    for why in ("this GPU's queue has no compute", "out of memory"):
                        run.side_effect = [subprocess.CompletedProcess([], 0, window + msg, "")
                                           for msg in ("", f"upscaling is unavailable ({why})")]
                        if why == "out of memory":
                            with self.assertRaisesRegex(RuntimeError, "did not upscale"):
                                smoke(root)
                        else:
                            with contextlib.redirect_stdout(io.StringIO()) as out:
                                self.assertEqual(smoke(root), 0)
                            self.assertIn("status=NOT_RUN reason=no_compute_queue", out.getvalue())
                    run.side_effect = None

    def test_glyph_scene_route_links_the_display_smoke_runtime_and_runs_both_clocks(self):
        """#2110: the scene title is the display-smoke title's runtime, driver.o (its main) included, and
        the route runs it on the turbo and the deterministic clock, Authentic, with no glyphs key,
        with glyphs=off and, where it does something, with glyphs=on."""
        makefile = read_makefile(ROOT)
        run = makefile.split("\ndisplay-smoke-glyphs-run: display-smoke-scene-title\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(DISPLAY_SMOKE_GENERATOR) glyph-scene --build-dir $(DISPLAY_SMOKE_DIR)", run)
        title = makefile.split("\ndisplay-smoke-scene-title:\n", 1)[1].split("\n\n", 1)[0]
        for part in ("ge-scene-title --out $(DISPLAY_SMOKE_SCENE_TITLE).c",
                     "$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-scene-link"):
            self.assertIn(part, title)
        link = makefile.split("\ndisplay-smoke-scene-link:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(RT_GE_O) $(RT_OBJS) $(ATRAC3P_OBJS)", link)
        self.assertNotIn("filter-out", link)
        self.assertNotIn("--wrap", link)
        source = display_generator.ge_scene_title_source()
        self.assertIn(f"sr_register(0x{display_generator.ENTRY:08x}u, ge_scene_entry);", source)
        self.assertIn("fold(s, sizeof *s);", source)

        groups: dict[str, dict[str, dict[str, str]]] = {}

        def no_device(build_dir, scene, temp, group, env_sets):
            groups[group] = env_sets
            raise display_generator._NoVulkanGe("no_vulkan_device_or_window")

        with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()) as out, \
                mock.patch.object(display_generator, "_ge_scene_runs", no_device):
            self.assertEqual(display_generator.glyph_scene(Path(temp)), 0)
        self.assertEqual(out.getvalue(),
                         "DISPLAY_SMOKE_GLYPHS status=NOT_RUN reason=no_vulkan_device_or_window\n")
        line = display_generator.GE_SCENE_ACE_LINE
        self.assertEqual(groups, {"turbo-1x": {
            name: {"SR_ACE": ace, "SR_NOVBPACE": "1", "SR_RESOLUTION_SCALE": "1"} for name, ace in (
                ("authentic", "off"), ("no-key", line), ("key-off", f"{line};glyphs=off"))}})

    @staticmethod
    def _ge_scene_run(**changes):
        """What one run of the scene title leaves, with these parts of it changed."""
        digests = {"frame": "8", "n": "4", "cpu.00000110": "a", "sched": "b", "ram.08800000": "c",
                   "vram.04000000": "d", **changes.get("digests", {})}
        events = [{"sequence": 1, "class": "hle", "kind": 1, "arg0": 7, "arg1": 0, "arg2": 0, "arg3": 0},
                  {"sequence": 2, "class": "present", "kind": 28, "arg0": 1, "arg1": 3, "arg2": 512,
                   "arg3": changes.get("vcount", 5)}]
        return display_generator._GeSceneRun(
            guest=changes.get("guest", "scene=glyphs calls=144 clock_us=5 cpu=0"),
            picture=changes.get("picture", "11"), readbacks=changes.get("readbacks", 24),
            checkpoints=[digests] * changes.get("vblanks", 1),
            flight={"events": events, "recorder": {"recorded": 2, "dropped": 0}, "terminal": {"sequence": 2}},
            log=changes.get("log", ""))

    def test_glyph_scene_lets_authentic_differ_in_vram_alone_and_above_1x_alone(self):
        """Enhanced filters finer than Authentic above 1x (#6099), which a game can read back. One pixel at 1x is a
        fault, and one between the two Enhanced lines at any scale; so is a register, main memory or the clock."""
        finer = {"picture": "22", "digests": {"vram.04000000": "x"}}
        drawn = {"picture": "33", "digests": {"vram.04000000": "y"},
                 "log": "GLYPHS: draws (bound=576, tiles_built=4, scale=4)\n"}
        usual = {("4x", "authentic"): finer, ("4x", "key-on"): drawn}

        # ge_scene_title_source's FB(n) and the lavapipe measurement in #6270.
        blank = bytes(2 * 1024 * 1024)
        end = 2 * 512 * 272 * 4

        def judged(planted, fault="", data=blank, device="llvmpipe"):
            def read(path):
                return data if fault and path.parent.name.endswith(fault) and path.name == "vram_20.bin" else blank

            def runs(_build_dir, _scene, _temp, group, env_sets):
                scale = group.rsplit("-", 1)[1]
                result = {}
                for name, settings in env_sets.items():
                    if scale == "4x":
                        self.assertEqual(settings["SR_VRAMDUMP"], "1,5,12,20,24")
                    run = self._ge_scene_run(**{**usual, **planted}.get((scale, name), {}))
                    result[name] = run._replace(log=f"sdl3vk: using {device} (test)\n" + run.log)
                return result

            with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()) as out, \
                    mock.patch.object(display_generator, "_ge_scene_runs", runs), \
                    mock.patch.object(Path, "read_bytes", read):
                self.assertEqual(display_generator.glyph_scene(Path(temp)), 0)
            return out.getvalue()

        self.assertIn("DISPLAY_SMOKE_GLYPHS status=PASS turbo-1x[", judged({}))
        self.assertIn("status=PASS", judged({("4x", "authentic"): {}}))   # it may differ, and need not
        for name in ("authentic", "key-on"):
            for offset in (end, len(blank) - 1):
                with self.subTest(name=name, offset=offset), self.assertRaisesRegex(RuntimeError, "outside"):
                    judged({}, name, blank[:offset] + b"x" + blank[offset + 1:])
            with self.subTest(short=name), self.assertRaisesRegex(RuntimeError, "size"):
                judged({}, name, blank[:-1])
        with self.subTest(mode="key-off"), self.assertRaisesRegex(RuntimeError, "changed VRAM"):
            judged({}, "key-off", b"x" + blank[1:])
        for offset in (0, end - 1):
            changed = blank[:offset] + bytes([3]) + blank[offset + 1:]
            with self.subTest(offset=offset), self.assertRaisesRegex(RuntimeError, "exceeds 2"):
                judged({}, "authentic", changed)
        self.assertIn("authentic_max=2", judged({}, "authentic", bytes([2]) + blank[1:]))
        self.assertIn("authentic_max=3 limit=unmeasured", judged({}, "authentic", changed, "Intel"))
        self.assertIn("glyphs_max=3", judged({}, "key-on", changed))
        pixel = {"digests": {"vram.04000000": "x"}}
        for where, planted, failure in (
            (("1x", "authentic"), pixel, r"Authentic on the turbo clock at 1x .*vram\.04000000"),
            (("1x", "authentic"), {"picture": "22"}, "at 1x changed the picture"),
            (("1x", "key-off"), pixel, r"at 1x .*vram\.04000000"),
            (("4x", "key-off"), pixel, r"glyphs=off on the turbo clock at 4x .*vram\.04000000"),
            (("4x", "authentic"), {**finer, "digests": {"cpu.00000110": "x"}}, r"at 4x .*cpu\.00000110"),
            (("4x", "authentic"), {**finer, "digests": {"ram.08800000": "x"}}, r"at 4x .*ram\.08800000"),
            (("4x", "authentic"), {**finer, "guest": "scene=glyphs calls=144 clock_us=6 cpu=0"}, "what the guest saw"),
            (("4x", "key-on"), {**drawn, "picture": "11"}, "did not change the picture"),
            (("4x", "key-on"), {**drawn, "log": ""}, "drew no glyph"),
        ):
            with self.subTest(where=where, planted=planted), self.assertRaisesRegex(RuntimeError, failure):
                judged({where: planted})

    def test_movie_scene_route_builds_the_guest_and_a_renderer_without_the_match(self):
        """#2111: the movie route runs the scene title, then the same objects with ge_gpu.c built without the
        provenance match, which must fail each way a movie reaches the GE."""
        makefile = read_makefile(ROOT)
        recipe = makefile.split("\ndisplay-smoke-movie: display-smoke\n", 1)[1].split("\n\n", 1)[0]
        for part in ("$(MAKE) display-smoke-scene-title",
                     "$(MAKE) $(DISPLAY_SMOKE_TITLE_ARGS) display-smoke-scene-mutant-link",
                     "movie-scene --build-dir $(DISPLAY_SMOKE_DIR)",
                     "movie-scene-mutant --build-dir $(DISPLAY_SMOKE_DIR)"):
            self.assertIn(part, recipe)
        link = makefile.split("\ndisplay-smoke-scene-mutant-link:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("-DNK_MOVIE_MUTANT_NO_MATCH -c src/rt/gpu_sdl3vk/ge_gpu.c", link)
        self.assertIn(f"/{display_generator.GE_SCENE_TITLE_STEM}{display_generator.MOVIE_MUTANT_SUFFIX}$(EXE_EXT)", link)
        self.assertIn("$(filter-out $(BUILD_DIR)/ge_gpu.o,$(RT_OBJS))", link)

        def scene(result, calls):
            def run(build_dir, title, scenes):
                calls.append((title, scenes))
                if result is not None:
                    raise result
                return 0
            return run

        with tempfile.TemporaryDirectory() as temp, contextlib.redirect_stdout(io.StringIO()) as out:
            build = Path(temp)
            calls: list[tuple[str, tuple[str, ...]]] = []
            killed = RuntimeError("no GE movie frame: the window's fsr1 upscaler took 0")
            with mock.patch.object(display_generator, "movie_scene", scene(killed, calls)):
                self.assertEqual(display_generator.movie_scene_mutant(build), 0)
            self.assertEqual(calls, [("-no-movie-match", ("movie-texture",)), ("-no-movie-match", ("movie-target",))])
            self.assertEqual(out.getvalue().count("DISPLAY_SMOKE_MOVIE_MUTANT status=PASS"), 2)
            for result, failure in ((None, "passed without the provenance match"),
                                    (RuntimeError("the runtime exited 1"), "the runtime exited 1")):
                with self.subTest(failure=failure), self.assertRaisesRegex(RuntimeError, failure), \
                        mock.patch.object(display_generator, "movie_scene", scene(result, calls)):
                    display_generator.movie_scene_mutant(build)
            missing = display_generator._NoVulkanGe("no_vulkan_device_or_window")
            with mock.patch.object(display_generator, "movie_scene", scene(missing, calls)):
                self.assertEqual(display_generator.movie_scene_mutant(build), 0)
            self.assertIn("DISPLAY_SMOKE_MOVIE_MUTANT status=NOT_RUN", out.getvalue())

    def test_the_display_generator_loads_without_a_sys_modules_entry(self):
        """Its loaders run it unregistered. Python 3.14's dataclass looks its class's module up in
        sys.modules and stops when it is not there; 3.15's does not, so the lookup is made here."""
        real = dataclasses.dataclass

        def strict(cls=None, /, **options):
            if cls is None:
                return lambda wrapped: strict(wrapped, **options)
            self.assertTrue(cls.__module__ in sys.modules,
                            f"{cls.__qualname__} is a dataclass of an unregistered module")
            return real(cls, **options)

        spec = importlib.util.spec_from_file_location("display_smoke_unregistered", DISPLAY_GENERATOR_PATH)
        module = importlib.util.module_from_spec(spec)
        with mock.patch.object(dataclasses, "dataclass", strict):
            spec.loader.exec_module(module)
        self.assertNotIn("display_smoke_unregistered", sys.modules)
        self.assertEqual(module.ARTIFACT_STEM, display_generator.ARTIFACT_STEM)

    def test_ge_scene_judgement_names_each_thing_a_feature_may_not_change(self):
        """What the guest saw, the readbacks, a register or RAM digest, the VBLANK count, a flight event:
        each difference fails by name. VRAM may differ only where the picture may, and there it must."""
        scene_run = self._ge_scene_run
        judge = display_generator._ge_scene_same_guest
        base = scene_run()
        judge("same", base, scene_run(), True)
        judge("picture", base, scene_run(picture="22", digests={"vram.04000000": "x"}), False)
        for name, changes, picture_same, failure in (
            ("clock", {"guest": "scene=glyphs calls=144 clock_us=6 cpu=0"}, True, "what the guest saw"),
            ("readback", {"readbacks": 25}, True, "readbacks: 24 against 25"),
            ("vblanks", {"vblanks": 2}, True, "the VBLANK count"),
            ("register", {"digests": {"cpu.00000110": "x"}, "picture": "22"}, False, r"cpu\.00000110"),
            ("memory", {"digests": {"ram.08800000": "x"}, "picture": "22"}, False, r"ram\.08800000"),
            ("thread", {"digests": {"cpu.00000111": "x"}}, True, r"cpu\.00000111"),
            ("vram", {"digests": {"vram.04000000": "x"}}, True, r"vram\.04000000"),
            ("event", {"vcount": 6}, True, "flight events"),
            ("picture changed", {"picture": "22"}, True, "changed the picture"),
            ("picture the same", {}, False, "did not change the picture"),
        ):
            with self.subTest(name=name), self.assertRaisesRegex(RuntimeError, failure):
                judge(name, base, scene_run(**changes), picture_same)

    def test_display_refusal_judgement_needs_a_named_stop_before_the_game(self):
        """#4545: a window launch whose surface format list never settles passes only with status 2,
        the DISPLAY_UNSUPPORTED line, one display-unsupported stop event and no start of the game
        or of a window; a run that never read the list (no Vulkan window) is NOT_RUN, not a pass.
        NOT_RUN needs the line saying the Vulkan presenter did not start, a window event of
        another presenter and a clean exit (#4724)."""
        stop = display_generator.DISPLAY_REFUSAL_STOP
        reads = "DISPLAY_REFUSAL_TITLE surface_formats=count\nDISPLAY_REFUSAL_TITLE surface_formats=read\n" * 8
        refused = (reads + "sdl3vk: no swapchain: ...; the list was still incomplete after 8 reads; "
                   "the game window does not open\n"
                   "DISPLAY_UNSUPPORTED: display-unsupported: the display's list of picture modes kept "
                   "changing while it was read, so ...; the game is not started\n")
        cases = {
            "pass": (2, [stop], "", refused, None),
            "no window on this host": (0, ["BOOT_EVENT phase=window_unavailable backend=none",
                                           "BOOT_EVENT phase=guest_start mode=scheduler"],
                                       "DISPLAY_REFUSAL_TITLE guest_started=1\n",
                                       "gui_init: SDL3/Vulkan init failed\n", "NOT_RUN"),
            # #4724: NOT_RUN only with the presenter's named line, another presenter's window
            # event and a clean exit.
            "a GDI window instead": (0, ["BOOT_EVENT phase=window_ready backend=gdi",
                                         "BOOT_EVENT phase=guest_start mode=scheduler"],
                                     "DISPLAY_REFUSAL_TITLE guest_started=1\n",
                                     "gui_init: SDL3/Vulkan init failed; falling back to GDI\n",
                                     "NOT_RUN"),
            "no image beside the title": (2, [], "", "cannot open display-smoke-v1_image.bin\n",
                                          "exited 2 without reading"),
            "a crash before the presenter": (-11, [], "", "", "exited -11 without reading"),
            "no window event": (0, ["BOOT_EVENT phase=guest_start mode=scheduler"],
                                "DISPLAY_REFUSAL_TITLE guest_started=1\n",
                                "gui_init: SDL3/Vulkan init failed\n", "exited 0 without reading"),
            "no named presenter line": (0, ["BOOT_EVENT phase=window_unavailable backend=none",
                                            "BOOT_EVENT phase=guest_start mode=scheduler"],
                                        "DISPLAY_REFUSAL_TITLE guest_started=1\n", "",
                                        "exited 0 without reading"),
            "no window, then a failed run": (1, ["BOOT_EVENT phase=window_unavailable backend=none",
                                                 "BOOT_EVENT phase=guest_start mode=scheduler"],
                                             "", "gui_init: SDL3/Vulkan init failed\n",
                                             "without a Vulkan window and then exited 1, not 0"),
            "no window, then a crash": (-11, ["BOOT_EVENT phase=window_unavailable backend=none",
                                              "BOOT_EVENT phase=guest_start mode=scheduler"],
                                          "", "gui_init: SDL3/Vulkan init failed\n",
                                          "without a Vulkan window and then exited -11, not 0"),
            "game ran without a window": (0, ["BOOT_EVENT phase=window_unavailable backend=none",
                                              "BOOT_EVENT phase=guest_start mode=scheduler"],
                                          "DISPLAY_REFUSAL_TITLE guest_started=1\n",
                                          reads + "gui_init: ... running without a window\n",
                                          "exited 0, not 2"),
            "no stop event": (2, [], "", refused, "not exactly one"),
            "a lost device instead": (2, [stop.replace("display-unsupported", "graphics-device-lost")],
                                      "", refused, "not exactly one"),
            "window ready first": (2, ["BOOT_EVENT phase=window_ready backend=vulkan", stop], "",
                                   refused, "and no start"),
            "no named line": (2, [stop], "", reads + "the list was still incomplete after 8 reads\n",
                              "omits"),
            "wrap never reached": (0, ["BOOT_EVENT phase=window_ready backend=vulkan",
                                       "BOOT_EVENT phase=guest_start mode=scheduler"],
                                   "DISPLAY_REFUSAL_TITLE guest_started=1\n", "", "tested nothing"),
        }
        for name, (code, events, stdout, stderr, failure) in cases.items():
            with self.subTest(name=name), tempfile.TemporaryDirectory() as temp:
                envs: list[dict[str, str]] = []
                commands: list[list[str]] = []

                def fake_run(command, *, envs=envs, commands=commands, events=events, code=code,
                             stdout=stdout, stderr=stderr, **kwargs):
                    envs.append(kwargs["env"])
                    commands.append(command)
                    lines = ["BOOT_EVENT phase=init public_safe=1", *events]
                    Path(kwargs["env"]["SR_BOOT_EVENT_FILE"]).write_text(
                        "".join(line + "\n" for line in lines), encoding="utf-8")
                    return subprocess.CompletedProcess(command, code, stdout, stderr)

                printed = io.StringIO()
                with mock.patch.object(display_generator.subprocess, "run", fake_run), \
                        contextlib.redirect_stdout(printed), contextlib.redirect_stderr(io.StringIO()):
                    if failure in (None, "NOT_RUN"):
                        self.assertEqual(display_generator.display_refusal(Path(temp)), 0)
                    else:
                        with self.assertRaisesRegex(RuntimeError, failure):
                            display_generator.display_refusal(Path(temp))
                if failure is None:
                    self.assertIn("DISPLAY_SMOKE_DISPLAY_REFUSAL status=PASS", printed.getvalue())
                if failure == "NOT_RUN":
                    self.assertIn("DISPLAY_SMOKE_DISPLAY_REFUSAL status=NOT_RUN", printed.getvalue())
                    self.assertNotIn("DISPLAY_SMOKE_DISPLAY_REFUSAL status=PASS", printed.getvalue())
                self.assertEqual(commands[0][-2:], ["--sched", "--gui"])
                self.assertNotIn("SR_VIDEO", envs[0])
                self.assertNotIn("SR_OFFSCREEN", envs[0])

    def test_the_sandboxed_player_finds_each_ui_font_beside_itself(self):
        """#4878: the player's sandbox holds every UI font the release player reads beside itself."""
        theme = (ROOT / "src" / "ui" / "nk_ui_theme.c").read_text(encoding="utf-8")
        table = theme[theme.index("g_font_paths[NK_UI_FONT_COUNT] = {"):]
        fonts = re.findall(r'"(assets/fonts/ui/[^"]+)"', table[:table.index("};")])
        self.assertEqual(len(fonts), 9)
        seen: dict[str, list[str]] = {}

        class Exited:
            pid = 4878
            returncode = 0

            def poll(self):
                return 0

        def fake_popen(command, **kwargs):
            player_dir = Path(command[0]).parent
            seen["missing"] = [font for font in fonts if not (player_dir / font).is_file()]
            return Exited()

        with tempfile.TemporaryDirectory() as temp:
            player = Path(temp) / "nakagawa_player"
            player.write_bytes(b"")
            build_dir = Path(temp) / "build"
            build_dir.mkdir()
            with mock.patch.object(display_generator, "_native_player_build", return_value=player), \
                    mock.patch.object(display_generator.subprocess, "Popen", fake_popen), \
                    contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaisesRegex(RuntimeError, "no child boot evidence"):
                    display_generator.run_player(build_dir)
        self.assertEqual(seen.get("missing"), [])

    def test_display_smoke_run_includes_the_timing_package_route(self):
        # #3946: hosted CI runs display-smoke-run, so the timing-package route is part of it.
        gen = display_generator
        makefile = read_makefile(ROOT)
        self.assertIn(f"DISPLAY_SMOKE_TIMING_NAME    := {gen.TIMING_ARTIFACT_STEM}\n", makefile)
        run_recipe = makefile.split("\ndisplay-smoke-run: display-smoke\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("\t$(MAKE) display-smoke-timing-package\n", run_recipe)
        recipe = makefile.split("\ndisplay-smoke-timing-package:\n", 1)[1].split("\n\n", 1)[0]
        for part in (
            "generate --out-dir $(DISPLAY_SMOKE_TIMING_FIXTURE)",
            "--frames $(DISPLAY_SMOKE_FRAMES) --timing-package",
            "$(MAKE) all",
            "GAME_NAME=$(DISPLAY_SMOKE_TIMING_NAME)",
            "GAME_ELF=$(DISPLAY_SMOKE_TIMING_FIXTURE)/guest.prx",
            "GAME_BASE=$(DISPLAY_SMOKE_BASE) ",
            "GAME_ENTRY=$(DISPLAY_SMOKE_BASE) ",
            "GAME_PSP_HEADER=$(DISPLAY_SMOKE_TIMING_FIXTURE)/guest.psp",
            "GAME_EXTRA_ELFS= TITLE_MANIFEST=",
            "BUILD_DIR=$(DISPLAY_SMOKE_TIMING_DIR)",
            "FUNCS_PER_CHUNK=1 PUBLIC_SAFE=1",
            "ENHANCEMENT_PACKAGE=$(DISPLAY_SMOKE_TIMING_FIXTURE)/timing.json",
            "$(DISPLAY_SMOKE_GENERATOR) timing-package --build-dir $(DISPLAY_SMOKE_TIMING_DIR)",
        ):
            self.assertIn(part, recipe)
        self.assertIn("\tdisplay-smoke-timing-package \\\n", makefile)
        clean = makefile.split("\ndisplay-smoke-clean:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_TIMING_DIR) clean", clean)
        # The refusal's exit code and the lines the route judges are the runtime's own.
        recomp_h = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        self.assertIn("#define SR_HEADLESS_ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE "
                      f"{gen.ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE}\n", recomp_h)

    def test_display_smoke_run_includes_the_direct_state_route(self):
        # #2146: hosted CI runs display-smoke-run, so the direct save state route is part of it, on a
        # guest with resume points and against the display-smoke build, which has none.
        makefile = read_makefile(ROOT)
        self.assertIn(f"DISPLAY_SMOKE_DIRECT_NAME    := {display_generator.DIRECT_BUILD_STEM}\n", makefile)
        run_recipe = makefile.split("\ndisplay-smoke-run: display-smoke\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("\t$(MAKE) display-smoke-direct-state-run\n", run_recipe)
        recipe = makefile.split("\ndisplay-smoke-direct-state-run:\n", 1)[1].split("\n\n", 1)[0]
        for part in (
            "generate-direct --out-dir $(DISPLAY_SMOKE_DIRECT_FIXTURE)",
            "GAME_ELF=$(DISPLAY_SMOKE_DIRECT_FIXTURE)/guest.prx",
            "BUILD_DIR=$(DISPLAY_SMOKE_DIRECT_DIR)",
            "CODEGEN_USER_ARGS=--state-resume",
            "direct-state --build-dir $(DISPLAY_SMOKE_DIRECT_DIR)",
            "--plain-build-dir $(DISPLAY_SMOKE_DIR)",
        ):
            self.assertIn(part, recipe)
        self.assertIn("\tdisplay-smoke-direct-state \\\n", makefile)
        clean = makefile.split("\ndisplay-smoke-clean:\n", 1)[1].split("\n\n", 1)[0]
        self.assertIn("$(MAKE) BUILD_DIR=$(DISPLAY_SMOKE_DIRECT_DIR) clean", clean)

    def test_timing_package_fixture_is_a_valid_timing_package_for_the_guest(self):
        gen = display_generator
        frames = 60
        with tempfile.TemporaryDirectory(prefix="display-smoke-timing-fixture-") as temp_dir:
            plain, timed = Path(temp_dir) / "plain", Path(temp_dir) / "timed"
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(gen.generate(plain, frames=frames), 0)
                self.assertEqual(gen.generate(timed, frames=frames, with_timing_package=True), 0)
            # Only the route that asks for the package gets one; the guest is the same guest.
            self.assertEqual(sorted(path.name for path in plain.iterdir()),
                             ["guest.prx", "guest.psp", "manifest.json"])
            prx = (timed / "guest.prx").read_bytes()
            self.assertEqual(prx, (plain / "guest.prx").read_bytes())
            package = json.loads((timed / "timing.json").read_text(encoding="ascii"))
            symbols = json.loads((timed / "timing.symbols.json").read_text(encoding="ascii"))
        self.assertEqual(package, gen.timing_package(prx, frames))
        enhancement_package.validate_package(copy.deepcopy(package))
        self.assertEqual(package["category"], "timing_frame_presentation")
        self.assertEqual(package["id"], gen.TIMING_PACKAGE_ID)
        self.assertEqual(package["target_title_id"], gen.TIMING_ARTIFACT_STEM)
        self.assertEqual(package["executable_sha256"], hashlib.sha256(prx).hexdigest())
        # The one site is the guest's frame-count compare: slti t9, s0, FRAMES.
        (site,) = package["sites"]
        self.assertEqual(symbols, {site["function"]: f"0x{gen.ENTRY:08x}"})
        stock = gen._entry_words(frames)[site["insn_offset"] // 4]
        self.assertEqual((stock >> 26, stock & 0xFFFF), (0x0A, frames))
        self.assertEqual(site["stock_digest"], enhancement_package.compute_stock_words_digest([stock]))
        # A halved odd count is not a frame count, and the recording guest has another layout.
        with self.assertRaisesRegex(ValueError, "is odd"):
            gen.timing_package(prx, 61)
        with tempfile.TemporaryDirectory(prefix="display-smoke-timing-fixture-") as temp_dir:
            with self.assertRaisesRegex(ValueError, "one-buffer guest"):
                gen.generate(Path(temp_dir), frames=frames, double_buffer=True, with_timing_package=True)

    @staticmethod
    def _timing_checkpoint_output(named: bool, activated: bool | None = None) -> str:
        """What the timing build prints when it is asked for the checkpoint without a window.

        ``named``: gui_init refused the checkpoint for the package (src/rt/gui.c); otherwise it
        went on to the no-window presenter's reason. ``activated``: the generated startup said the
        package is on (src/rt/hle_route.c); by default, exactly when the refusal names it.
        """
        gen = display_generator
        lines = ["BOOT_EVENT phase=init public_safe=1 t_ns=1"]
        if named if activated is None else activated:
            lines.append(f"BOOT_EVENT phase=timing_active package={gen.TIMING_PACKAGE_ID} t_ns=2")
        if named:
            lines += ["TIMING_PACKAGE: the acceptance checkpoint needs an authentic run; refused",
                      "BOOT_EVENT phase=headless_acceptance status=FAIL reason=timing_package t_ns=3"]
        else:
            lines.append("BOOT_EVENT phase=headless_acceptance status=FAIL reason=offscreen_presenter t_ns=3")
        lines.append("BOOT_EVENT phase=headless_acceptance status=FAIL reason=window_presenter_unavailable t_ns=4")
        return "\n".join(lines) + "\n"

    def test_timing_checkpoint_judgement_needs_the_refusal_to_follow_the_switch(self):
        gen = display_generator
        judge = gen.timing_checkpoint_evidence_failure
        refused = gen.ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE
        named, passed_on = self._timing_checkpoint_output(True), self._timing_checkpoint_output(False)
        self.assertIsNone(judge(True, refused, named))
        self.assertIsNone(judge(False, refused, passed_on))
        # A runtime whose checkpoint does not look at the package: the active run is passed on.
        unchecked = self._timing_checkpoint_output(False, activated=True)
        self.assertIn("omits: TIMING_PACKAGE:", judge(True, refused, unchecked))
        # A runtime that refuses the wrong way round: the disabled run is named instead.
        inverted = self._timing_checkpoint_output(True, activated=False)
        self.assertIn("omits: BOOT_EVENT phase=headless_acceptance status=FAIL reason=offscreen_presenter",
                      judge(False, refused, inverted))
        self.assertIn("contains: TIMING_PACKAGE:", judge(False, refused, passed_on + inverted))
        # Each line of the active refusal is required, and none of the disabled run's is allowed.
        for line in named.splitlines()[1:4]:
            with self.subTest(dropped=line):
                self.assertIn("omits", judge(True, refused, named.replace(line + "\n", "")))
        self.assertIn("contains", judge(True, refused, named + passed_on))
        self.assertIn("contains: phase=timing_active", judge(
            False, refused, self._timing_checkpoint_output(False, activated=True)))
        # A granted checkpoint is never accepted, whatever else the run printed.
        granted = "BOOT_EVENT phase=headless_acceptance status=PASS presented=1 t_ns=9\n"
        for active, output in ((True, named), (False, passed_on)):
            with self.subTest(active=active):
                self.assertIn("status=PASS", judge(active, refused, output + granted))
                self.assertIn("exited 42", judge(active, 42, output))
                self.assertIn("exited 0", judge(active, 0, output))
                # SR_HEADLESS_ACCEPTANCE_EXIT_NOT_REACHED (src/rt/recomp.h): a launch that never
                # reached the checkpoint exits above the refusal, and is never accepted either.
                self.assertIn("exited 44", judge(active, 44, output))

    @staticmethod
    def _timing_bundle_text(enhancements: dict | None) -> str:
        bundle = flight_bundle_fixture([flight_event_fixture(1, "sched", kind=3, arg1=0x110, version=3)],
                                       version=3)
        if enhancements is not None:
            bundle["runtime"]["enhancements"] = enhancements
        return json.dumps(bundle)

    def test_timing_bundle_judgement_needs_one_valid_block_naming_ace_and_the_package(self):
        gen = display_generator
        judge = gen.timing_bundle_evidence_failure
        both = {"ace": gen.TIMING_ACE_LINE, "timing": gen.TIMING_PACKAGE_ID}
        on, off = self._timing_bundle_text(both), self._timing_bundle_text(None)
        # The schema (assets/flight_recorder_schema.json) accepts the fixture's Ace line and package id.
        self.assertIsNone(judge(True, on))
        self.assertIsNone(judge(False, off))
        # What a writer with no separator between the two stamps leaves: not JSON at all.
        written = f'"ace": "{gen.TIMING_ACE_LINE}", "timing": "{gen.TIMING_PACKAGE_ID}"'
        self.assertEqual(on.count(written), 1)
        self.assertIn("is not JSON", judge(True, on.replace(written, written.replace('", "timing"', '""timing"'))))
        # Valid JSON that the schema refuses, and a schema-valid block that is not the run's.
        self.assertIn("does not pass the schema", judge(True, self._timing_bundle_text({**both, "timing": "Not An Id"})))
        for label, block in (("timing only", {"timing": gen.TIMING_PACKAGE_ID}),
                             ("ace only", {"ace": gen.TIMING_ACE_LINE}),
                             ("another package", {**both, "timing": "another.package"}),
                             ("no block", None)):
            with self.subTest(block=label):
                self.assertIn("expected", judge(True, self._timing_bundle_text(block)))
        # The disabled run's bundle carries no block: any stamp there is a failure.
        self.assertIn("expected None", judge(False, on))
        self.assertIn("expected None", judge(False, self._timing_bundle_text({"timing": gen.TIMING_PACKAGE_ID})))

    def test_timing_package_route_runs_the_timing_build_with_the_package_on_and_off(self):
        gen = display_generator
        frames = 60
        calls = []
        faults: dict[str, object] = {}

        def fake_run(command, **kwargs):
            env = dict(kwargs["env"])
            calls.append((list(command), env, kwargs["cwd"]))
            active = env.get("SR_EXPERIMENTAL_60HZ") == "1"
            if "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES" in env:
                named = faults.get("checkpoint", active)
                return subprocess.CompletedProcess(
                    command, gen.ACCEPTANCE_EXIT_PRESENTER_UNAVAILABLE, "",
                    self._timing_checkpoint_output(named, activated=active))
            pixel = gen.final_frame_first_pixel(faults.get("frames_on", frames // 2) if active else frames)
            block = {"ace": env["SR_ACE"], "timing": gen.TIMING_PACKAGE_ID} if active else None
            text = self._timing_bundle_text(block)
            Path(env["SR_FLIGHT_OUTPUT"]).write_text(faults.get("bundle", lambda t: t)(text), encoding="utf-8")
            lines = [f"BOOT_EVENT phase=timing_active package={gen.TIMING_PACKAGE_ID} t_ns=2"] if active else []
            lines.append(f"DRIVER_EXPECT_U32 addr=0x{gen.FRAMEBUFFER:08x} got=0x{pixel:08x} "
                         f"expected={command[-1].split(':')[1]} "
                         f"status={'PASS' if command[-1].endswith(f':0x{pixel:08x}') else 'FAIL'}")
            return subprocess.CompletedProcess(command, 0, "", "\n".join(lines) + "\n")

        ambient = {
            "SR_EXPERIMENTAL_60HZ": "1", "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES": "7", "SR_ACE": "off",
            "SR_FLIGHT": "hle;8", "SR_FLIGHT_OUTPUT": "elsewhere.json", "SR_FLIGHT_TRIGGER": "ge-draw:1",
            "SR_PRESENT_UPSCALE": "fsr1", "SR_QUIET": "1", "SR_BOOT_EVENT_FILE": "events.txt",
            "SR_VIDEO": "gdi", "SR_REPLAY": "run.nkrec", "SR_CHEATS": "1",
        }
        with tempfile.TemporaryDirectory(prefix="display-smoke-timing-") as temp_dir:
            build_dir = Path(temp_dir)
            (build_dir / "fixture").mkdir()
            (build_dir / "fixture" / "manifest.json").write_text(f'{{"frames": {frames}}}\n', encoding="ascii")
            suffix = ".exe" if os.name == "nt" else ""
            (build_dir / f"{gen.TIMING_ARTIFACT_STEM}{suffix}").write_bytes(b"runtime")
            (build_dir / f"{gen.TIMING_ARTIFACT_STEM}_image.bin").write_bytes(b"image")
            with mock.patch.dict(os.environ, ambient), mock.patch.object(
                gen.subprocess, "run", side_effect=fake_run
            ), contextlib.redirect_stdout(io.StringIO()) as out:
                self.assertEqual(gen.main(["timing-package", "--build-dir", str(build_dir)]), 0)
            logs = sorted(path.name for path in build_dir.glob("*.log"))
            passing_calls = list(calls)
            # Each way the runtime can be wrong fails the route by name.
            for fault, value, message in (
                ("checkpoint", False, "timing-package checkpoint evidence (checkpoint-on) omits: TIMING_PACKAGE:"),
                ("checkpoint", True, "timing-package checkpoint evidence (checkpoint-unset) omits: "
                 "BOOT_EVENT phase=headless_acceptance status=FAIL reason=offscreen_presenter"),
                ("bundle", lambda text: text.replace('", "timing"', '""timing"'),
                 "timing-package flight bundle (flight-on) is not JSON"),
                ("frames_on", frames, "timing-package run evidence (flight-on) omits: DRIVER_EXPECT_U32"),
            ):
                with self.subTest(fault=fault, value=value):
                    faults.clear()
                    faults[fault] = value
                    with mock.patch.dict(os.environ, ambient), mock.patch.object(
                        gen.subprocess, "run", side_effect=fake_run
                    ), contextlib.redirect_stderr(io.StringIO()) as err:
                        self.assertEqual(gen.main(["timing-package", "--build-dir", str(build_dir)]), 1)
                    self.assertIn(f"DISPLAY_SMOKE_TIMING-PACKAGE status=FAIL: {message}", err.getvalue())
        self.assertIn(
            f"DISPLAY_SMOKE_TIMING-PACKAGE status=PASS package={gen.TIMING_PACKAGE_ID} "
            "checkpoint_on=refused:timing_package checkpoint_off=3 bundle_on=ace+timing bundle_off=none "
            f"frames_on={frames // 2} frames_off={frames}", out.getvalue())
        stem = gen.TIMING_ARTIFACT_STEM
        self.assertEqual(logs, sorted(
            f"{stem}.{tag}.{stream}.log"
            for tag in ("checkpoint-on", "checkpoint-unset", "checkpoint-0", "checkpoint-01", "flight-on", "flight-off")
            for stream in ("stdout", "stderr")))
        # Four checkpoint launches (the switch on, unset, "0", "01"), then the two plain runs.
        self.assertEqual([env.get("SR_EXPERIMENTAL_60HZ") for _, env, _ in passing_calls],
                         ["1", None, "0", "01", "1", None])
        self.assertEqual([env.get("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES") for _, env, _ in passing_calls],
                         ["1", "1", "1", "1", None, None])
        self.assertEqual([env.get("SR_ACE") for _, env, _ in passing_calls],
                         [None, None, None, None, gen.TIMING_ACE_LINE, None])
        self.assertEqual([env.get("SR_FLIGHT") for _, env, _ in passing_calls],
                         [None, None, None, None, "ge,present;4096", "ge,present;4096"])
        image = str((build_dir / f"{stem}_image.bin").resolve())
        for index, (command, env, cwd) in enumerate(passing_calls):
            self.assertEqual(command[1:9], [
                "--image", image, f"0x{gen.BASE:08x}", f"0x{gen.ENTRY:08x}", "none", "none", "--sched", "--gui"])
            expected_frames = None if index < 4 else frames // 2 if index == 4 else frames
            self.assertEqual(command[9:], [] if expected_frames is None else [
                f"--expect-u32=0x{gen.FRAMEBUFFER:08x}:0x{gen.final_frame_first_pixel(expected_frames):08x}"])
            self.assertEqual(env["SR_VIDEO"], "offscreen")
            for selector in ("SDL_VIDEO_DRIVER", "SDL_VIDEODRIVER", "SDL_AUDIO_DRIVER", "SDL_AUDIODRIVER"):
                self.assertEqual(env[selector], "dummy")
            # Nothing inherited may decide the run, silence its lines or stamp its bundle.
            for inherited in ("SR_FLIGHT_TRIGGER", "SR_PRESENT_UPSCALE", "SR_QUIET", "SR_BOOT_EVENT_FILE",
                              "SR_REPLAY", "SR_CHEATS"):
                self.assertNotIn(inherited, env)
            if index >= 4:
                self.assertNotEqual(env["SR_FLIGHT_OUTPUT"], "elsewhere.json")
            self.assertEqual(Path(cwd), ROOT)

    def test_display_smoke_offscreen_without_gui_is_a_usage_error(self):
        with self.assertRaises(SystemExit) as raised, contextlib.redirect_stderr(None):
            display_generator.parse_args(["run", "--build-dir", "x", "--offscreen"])
        self.assertEqual(raised.exception.code, 2)

    def test_offscreen_present_evidence_rejects_malformed_submission_marker(self):
        combined = (
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
            "HOST_PRESENT_SUBMITTED nonsense\n"
        )
        failure = display_generator.offscreen_present_evidence_failure(combined)
        self.assertIsNotNone(failure)
        self.assertIn("malformed HOST_PRESENT_SUBMITTED marker", failure)

    def test_offscreen_present_evidence_rejects_malformed_frame_marker(self):
        combined = (
            "BOOT_EVENT phase=frame_present backend=offscreen BROKEN\n"
            "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=3 stride=512\n"
        )
        failure = display_generator.offscreen_present_evidence_failure(combined)
        self.assertIsNotNone(failure)
        self.assertIn("malformed offscreen frame_present marker", failure)


class TestSanitizedBringup(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nk-bringup-report-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        executable, _stub = build_synthetic_import_prx(b"sceSynthetic", 0)
        executable = bytearray(executable)
        # Keep the import fixture as its source PRX. A zero-address ET_EXEC is
        # an unbound executable and is covered by a separate fail-closed case.
        phoff = struct.unpack_from("<I", executable, 28)[0]
        struct.pack_into("<I", executable, phoff + 28, 0x100)
        self.iso = self.root / "synthetic.iso"
        create_test_iso_with_executables(
            self.iso, bytes(executable), disc_id="ULUS99998",
            title="Synthetic Bring-up",
        )

    def _run_case(
        self, failure=None, *, launch_code=0, launch_output="", timeout=False,
        flight_events=None, flight_dropped=0, instruction_trace=False,
        unsupported_opcodes=None, analyzer_error=None, launch_bytes=None,
        package_document=None, package_executable=True, case_name=None,
        launch_script=None, launch_timeout=1,
    ):
        case_root = self.root / (case_name or failure or "success")
        report_path = case_root / "bringup.json"
        args = argparse.Namespace(
            iso=str(self.iso),
            work_dir=str(case_root / "work"),
            report=str(report_path),
            launch_timeout=launch_timeout,
            instruction_trace=instruction_trace,
            private_sweep_import_report=str(case_root / "work" / "sweep-imports.json"),
        )
        globals_timeout = timeout
        launch_commands = []
        launch_envs = []

        class FakeProcess:
            def __init__(self, output):
                self.returncode = launch_code
                self.output = output
                # The bring-up reads the output as it arrives: all of it is there at once.
                self.stdout = io.StringIO(output)

            def wait(self, timeout=None):
                if timeout is not None and globals_timeout:
                    raise subprocess.TimeoutExpired("synthetic-runtime", timeout)
                return self.returncode

            def kill(self):
                self.returncode = -9

        def fake_package_build(build_args, stage_observer=None):
            self.last_build_arguments = build_args
            # The package build runs the codegen stage first (into build_args.aot_stage_dir).
            stage_observer("codegen", "START", 0)
            if failure == "codegen":
                stage_observer("codegen", "FAIL", 3)
                build_args.aot_stage_result = {"status": "NOT_RUN", "reason": "NONE"}
                return 1
            stage_observer("codegen", "PASS", 3)
            build_args.aot_stage_result = {"status": "REUSED", "reason": "NONE"}
            if failure == "compile":
                stage_observer("compile", "FAIL", 3)
                return 1
            if failure == "build_package":
                return 1
            stage_observer("compile", "PASS", 3)
            package_dir = build_args.user_data_root / "packages" / "ULUS99998"
            package_dir.mkdir(parents=True, exist_ok=True)
            if package_executable:
                (package_dir / "runtime.exe").write_bytes(b"synthetic runtime marker")
            (package_dir / "runtime_image.bin").write_bytes(b"synthetic runtime image")
            (package_dir / "package.json").write_text(
                package_document if package_document is not None else json.dumps({
                    "executable": {"path": "runtime.exe"},
                    "runtime": {"run_entry": "0x08800100"},
                    "required_local_assets": [{"path": "data"}],
                }),
                encoding="utf-8",
            )
            stage_observer("build_package", "PASS", 2)
            return 0

        real_popen = subprocess.Popen

        def fake_popen(command, **kwargs):
            launch_commands.append(list(command))
            launch_envs.append(dict(kwargs.get("env", {})))
            flight_path = kwargs.get("env", {}).get("SR_FLIGHT_OUTPUT")
            if flight_path:
                events = flight_events
                if events is None:
                    events = [{"class": "hle", "kind": 1, "arg0": 0x289D82FE}]
                Path(flight_path).write_text(json.dumps({
                    "recorder": {"dropped": flight_dropped},
                    "events": events,
                }), encoding="utf-8")
            if launch_bytes is not None:
                # A real child, so the launch's own pipe settings decode what it prints.
                return real_popen(
                    [sys.executable, "-c",
                     f"import sys; sys.stdout.buffer.write({launch_bytes!r})"],
                    **kwargs,
                )
            if launch_script is not None:
                # A real child that prints as a runtime does, over time, until it ends or
                # the launch's time limit stops it.
                return real_popen([sys.executable, "-c", launch_script], **kwargs)
            output = launch_output
            if not output and launch_code == 0:
                output = (
                    "BOOT_EVENT phase=window_ready backend=offscreen\n"
                    "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
                    "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
                )
            return FakeProcess(output)

        completed = subprocess.CompletedProcess(["synthetic-codegen"], 1 if failure == "codegen" else 0, "", "")
        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(nk_cli.subprocess, "run", return_value=completed))
            stack.enter_context(mock.patch.object(
                nk_cli.subprocess, "Popen", side_effect=fake_popen
            ))
            stack.enter_context(mock.patch.object(
                nk_cli, "cmd_build_package", side_effect=fake_package_build
            ))
            if unsupported_opcodes is not None:
                stack.enter_context(mock.patch.object(
                    nk_cli, "_count_unsupported_opcodes", return_value=unsupported_opcodes
                ))
            if failure == "prepare_import":
                stack.enter_context(mock.patch.object(
                    nk_cli, "write_experimental_profile", side_effect=RuntimeError("synthetic refusal")
                ))
            if failure == "analyze":
                stack.enter_context(mock.patch.object(
                    title_codegen_plan, "_make_input_images",
                    side_effect=analyzer_error or RuntimeError("synthetic refusal"),
                ))
            if failure == "inspect":
                broken_iso = case_root / "broken.iso"
                broken_iso.parent.mkdir(parents=True, exist_ok=True)
                broken_iso.write_bytes(b"invalid synthetic image")
                args.iso = str(broken_iso)
            with contextlib.redirect_stdout(io.StringIO()) as stdout:
                status = nk_cli.cmd_bringup(args)
            self.last_stdout = stdout.getvalue()
        self.last_launch_command = launch_commands[-1] if launch_commands else None
        self.last_launch_env = launch_envs[-1] if launch_envs else None
        return status, json.loads(report_path.read_text(encoding="utf-8"))

    def test_unsupported_opcodes_describe_the_packaged_stub_report(self):
        """The report counts the stub report that shipped, not a separate codegen run."""
        counted = []

        def count(path, _sources):
            counted.append(Path(path))
            return {"SPECIAL": 1}

        with mock.patch.object(nk_cli, "_count_unsupported_opcodes", side_effect=count):
            status, report = self._run_case()
        self.assertEqual(status, 0, report)
        build_args = self.last_build_arguments
        package_dir = build_args.user_data_root / "packages" / "ULUS99998"
        self.assertEqual(counted, [package_dir / "runtime_recomp_stubs.txt"])
        self.assertEqual(report["counts"]["unsupported_opcodes"], {"SPECIAL": 1})
        # The codegen stage is handed to the package build, which reports its decision.
        self.assertEqual(build_args.aot_stage_dir.name, "codegen-stage")
        self.assertEqual(report["codegen_reuse"], {"status": "REUSED", "reason": "NONE"})
        nk_cli.validate_bringup_report(report)

        counted.clear()
        with mock.patch.object(nk_cli, "_count_unsupported_opcodes", side_effect=count):
            status, report = self._run_case("compile")
        self.assertEqual(status, 1, report)
        self.assertEqual(report["failure_class"], "COMPILE_FAILED")
        # Nothing was packaged, so the generated stage output is what is described.
        self.assertEqual(len(counted), 1)
        self.assertEqual(counted[0].parent, self.last_build_arguments.aot_stage_dir)
        self.assertTrue(counted[0].name.endswith("_recomp_stubs.txt"))
        nk_cli.validate_bringup_report(report)

    def test_synthetic_consumer_stages_succeed_and_report_is_sanitized(self):
        status, report = self._run_case()
        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["reached_stage"], "launch")
        self.assertTrue(all(stage["status"] == "PASS" for stage in report["stages"].values()))
        self.assertGreater(report["counts"]["functions"], 0)
        self.assertGreater(report["counts"]["instructions"], 0)
        command = self.last_launch_command
        self.assertIsNotNone(command)
        self.assertEqual(command[1], "--image")
        self.assertTrue(command[2].endswith("runtime_image.bin"))
        self.assertRegex(command[3], r"^(?:0|0x[0-9a-f]{8})$")
        self.assertRegex(command[4], r"^0x[0-9a-f]{8}$")
        self.assertEqual(command[5:], ["none", "none", "--sched", "--gui"])
        self.assertEqual(self.last_launch_env.get("SR_PRESENT_TRACE"), "1")
        for selector in (
            "SDL_VIDEO_DRIVER",
            "SDL_VIDEODRIVER",
            "SDL_AUDIO_DRIVER",
            "SDL_AUDIODRIVER",
        ):
            self.assertEqual(self.last_launch_env.get(selector), "dummy")
        self.assertEqual(self.last_launch_env.get("SR_VIDEO"), "offscreen")
        self.assertNotIn("SR_GEWATCH", self.last_launch_env)
        self.assertEqual(report["presentation"], {
            "status": "FRAME_SUBMITTED",
            "frame_submissions": 1,
            "backend": "offscreen",
        })
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("offscreen presenter accepted 1 frame submission(s)", summary)
        self.assertIn("Visual contents are not verified", summary)
        self.assertFalse(self.last_build_arguments.instruction_trace)
        nk_cli.validate_bringup_report(report)

    def test_invalid_selected_boot_sources_write_schema_valid_unsupported_report(self):
        invalid_sources = (".", "..", "BAD/NAME", "BAD\x01NAME", "A" * 256)
        for index, source in enumerate(invalid_sources):
            with self.subTest(source=repr(source)):
                case_root = self.root / f"invalid-boot-source-{index}"
                report_path = case_root / "bringup.json"
                args = argparse.Namespace(
                    iso=str(self.iso),
                    work_dir=str(case_root / "work"),
                    report=str(report_path),
                    launch_timeout=1,
                    instruction_trace=False,
                )
                preflight = {
                    "checks": [
                        {"code": "DISC_SFO", "status": "OK", "issues": []},
                        {"code": "EXECUTABLE", "status": "OK", "issues": []},
                    ],
                    "selected_executable": "EBOOT.BIN",
                    "selected_executable_source": source,
                    "modified_dump_cfw_loader": False,
                }
                with (
                    mock.patch.object(
                        nk_cli, "inspect_compatibility_preflight", return_value=preflight
                    ),
                    mock.patch("builtins.print"),
                ):
                    status = nk_cli.cmd_bringup(args)

                self.assertEqual(status, 1)
                report = json.loads(report_path.read_text(encoding="utf-8"))
                nk_cli.validate_bringup_report(report)
                self.assertEqual(report["reached_stage"], "inspect")
                self.assertEqual(report["stages"]["inspect"]["status"], "FAIL")
                self.assertEqual(report["failure_class"], "EXECUTABLE_UNSUPPORTED")
                self.assertEqual(report["issue_numbers"], [])

    def test_pbp_package_keeps_its_named_boundary_in_the_report(self):
        from test_iso_parity import build_pbp_package

        case_root = self.root / "pbp-package"
        package = case_root / "store-package.iso"
        case_root.mkdir(parents=True)
        build_pbp_package(package, disc_id="ULUS99997", title="Store Package")
        report_path = case_root / "bringup.json"
        args = argparse.Namespace(
            iso=str(package),
            work_dir=str(case_root / "work"),
            report=str(report_path),
            launch_timeout=1,
            instruction_trace=False,
        )
        with mock.patch("builtins.print"):
            status = nk_cli.cmd_bringup(args)

        self.assertEqual(status, 1)
        report = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(report)
        self.assertEqual(report["reached_stage"], "inspect")
        self.assertEqual(report["stages"]["inspect"]["status"], "FAIL")
        self.assertEqual(report["failure_class"], "PBP_PACKAGE_UNSUPPORTED")

    def test_every_identify_boundary_code_is_a_schema_failure_class(self):
        # The sweep and the bring-up report only carry failure classes the schema
        # enumerates; an unlisted identify boundary is silently replaced by
        # INVALID_ISO, which hides the named refusal from every downstream reader.
        schema = json.loads(nk_cli.BRINGUP_SCHEMA_PATH.read_text(encoding="utf-8"))
        enumerated = set(schema["properties"]["failure_class"]["enum"])
        # The expected set is the emitter's own registry, never a copy of it here.
        self.assertTrue(PBP_BOUNDARY_CODES)
        self.assertEqual(set(PBP_BOUNDARY_CODES) - enumerated, set())
        for code in PBP_BOUNDARY_CODES:
            with self.subTest(code=code):
                report = nk_cli._new_bringup_report()
                report["reached_stage"] = "inspect"
                report["stages"]["inspect"] = {"status": "FAIL", "duration_ms": 0}
                report["failure_class"] = code
                nk_cli.validate_bringup_report(report)

    def test_sanitized_report_preserves_offscreen_backend_with_perf_timestamp(self):
        output = (
            "BOOT_EVENT phase=window_ready backend=offscreen t_ns=100\n"
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1 t_ns=101\n"
            "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
        )
        with mock.patch.dict(os.environ, {"SR_PERF": "1"}):
            status, report = self._run_case(launch_output=output)

        self.assertEqual(status, 0, report)
        self.assertEqual(report["presentation"], {
            "status": "FRAME_SUBMITTED",
            "frame_submissions": 1,
            "backend": "offscreen",
        })
        nk_cli.validate_bringup_report(report)

    def test_headless_bringup_overrides_inherited_sdl3_selectors(self):
        inherited = {
            "SDL_VIDEO_DRIVER": "windows",
            "SDL_VIDEODRIVER": "windows",
            "SDL_AUDIO_DRIVER": "wasapi",
            "SDL_AUDIODRIVER": "wasapi",
        }
        with mock.patch.dict(os.environ, inherited):
            status, report = self._run_case()

        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        for selector in inherited:
            self.assertEqual(self.last_launch_env.get(selector), "dummy")

    def test_headless_bringup_overrides_inherited_video_presenter(self):
        with mock.patch.dict(os.environ, {"SR_VIDEO": "windows"}):
            status, report = self._run_case()

        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(self.last_launch_env.get("SR_VIDEO"), "offscreen")

    def test_zero_exit_with_unrecognized_presenter_backend_is_not_success(self):
        output = (
            "BOOT_EVENT phase=window_ready backend=unknown-host\n"
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
            "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
        )
        status, report = self._run_case(launch_output=output)

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "NO_FRAME_SUBMISSIONS")
        self.assertEqual(report["presentation"], {
            "status": "NO_FRAME_SUBMISSIONS",
            "frame_submissions": 0,
            "backend": "unknown",
        })
        nk_cli.validate_bringup_report(report)

    def test_zero_exit_with_submission_before_frame_is_not_success(self):
        output = (
            "BOOT_EVENT phase=window_ready backend=offscreen\n"
            "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
            "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
        )
        status, report = self._run_case(launch_output=output)

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "NO_FRAME_SUBMISSIONS")
        self.assertEqual(report["presentation"], {
            "status": "NO_FRAME_SUBMISSIONS",
            "frame_submissions": 0,
            "backend": "offscreen",
        })
        nk_cli.validate_bringup_report(report)

    def test_zero_exit_with_malformed_frame_marker_is_not_success(self):
        output = (
            "BOOT_EVENT phase=window_ready backend=offscreen\n"
            "BOOT_EVENT phase=frame_present backend=offscreen BROKEN\n"
            "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
        )
        status, report = self._run_case(launch_output=output)

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "NO_FRAME_SUBMISSIONS")
        self.assertEqual(report["presentation"], {
            "status": "NO_FRAME_SUBMISSIONS",
            "frame_submissions": 0,
            "backend": "offscreen",
        })
        nk_cli.validate_bringup_report(report)

    def test_zero_exit_with_framebuffer_setup_but_no_gui_submission_is_not_success(self):
        status, report = self._run_case(launch_output="synthetic runtime had no GUI submission\n")

        self.assertEqual(status, 1)
        self.assertEqual(report["presentation"], {
            "status": "NO_FRAME_SUBMISSIONS",
            "frame_submissions": 0,
            "backend": "unknown",
        })
        self.assertEqual(report["failure_class"], "NO_FRAME_SUBMISSIONS")
        self.assertEqual(report["issue_numbers"], [])
        self.assertIn("no validated framebuffer was submitted",
                      nk_cli._bringup_human_summary(report))
        nk_cli.validate_bringup_report(report)

    def test_dummy_video_driver_message_does_not_mask_named_runtime_boundary(self):
        output = (
            "Vulkan support is not available in current SDL video driver (dummy)\n"
            "unsupported instruction: DIV.S at 0x08801234\n"
        )
        status, report = self._run_case(launch_code=1, launch_output=output)

        self.assertEqual(status, 1)
        self.assertEqual(report["runtime_output_kind"], "UNSUPPORTED_INSTRUCTION")
        self.assertEqual(report["failure_class"], "UNSUPPORTED_INSTRUCTION")
        self.assertEqual(report["issue_numbers"], [])

    def test_dummy_video_driver_message_remains_headless_fallback(self):
        output = "Vulkan support is not available in current SDL video driver (dummy)\n"
        status, report = self._run_case(launch_code=1, launch_output=output)

        self.assertEqual(status, 1)
        self.assertEqual(report["runtime_output_kind"], "VIDEO_UNAVAILABLE")
        self.assertEqual(report["failure_class"], "HEADLESS_UNAVAILABLE")

    def test_instruction_trace_is_opt_in_and_stays_under_private_work_dir(self):
        status, report = self._run_case(instruction_trace=True)

        self.assertEqual(status, 0, report)
        command = self.last_launch_command
        trace_path = Path(command[6])
        self.assertEqual(command[5], "none")
        self.assertTrue(self.last_build_arguments.instruction_trace)
        self.assertEqual(
            trace_path,
            self.root / "success" / "work" / "instructions.trace",
        )
        self.assertEqual(command[7:], ["--sched", "--gui"])
        self.assertNotIn(str(trace_path), json.dumps(report))

    def test_instruction_trace_uses_make_trace_flag(self):
        with mock.patch.dict(os.environ, {"TRACE": "0"}):
            env = nk_cli._runtime_build_environment(instruction_trace=True)

        self.assertEqual(env["TRACE"], "1")

    def test_zero_exit_before_first_hle_is_a_named_boundary(self):
        status, report = self._run_case(flight_events=[])

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "EXITED_ZERO_BEFORE_HLE")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(report["issue_numbers"], [])
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("before its first PSP kernel import", summary)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_run_budget_detection_needs_the_runtime_budget_event(self):
        self.assertTrue(nk_cli._runtime_run_budget_ended(
            "BOOT_EVENT phase=window_ready backend=offscreen\n"
            "BOOT_EVENT phase=exit_at_vblank vblanks=6700 (SR_EXIT_AT_VBLANK=6700)\n"))
        self.assertFalse(nk_cli._runtime_run_budget_ended(
            "note: BOOT_EVENT phase=exit_at_vblank vblanks=6700 (SR_EXIT_AT_VBLANK=6700)"))
        self.assertFalse(nk_cli._runtime_run_budget_ended(""))
        self.assertFalse(nk_cli._runtime_run_budget_ended(None))

    def test_budget_ended_live_guest_is_not_labelled_as_an_exit(self):
        status, report = self._run_case(
            flight_events=[{"class": "hle", "kind": 1, "arg0": 0x446D8DE6}],
            launch_output=(
                "BOOT_EVENT phase=window_ready backend=offscreen\n"
                "BOOT_EVENT phase=exit_at_vblank vblanks=6700 (SR_EXIT_AT_VBLANK=6700)\n"
            ),
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP")
        self.assertEqual(report["exit_classification"], "RUN_BUDGET_ENDED")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(report["issue_numbers"], [])
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("run budget ended", summary)
        self.assertNotIn("exited zero", summary.casefold())
        nk_cli.validate_bringup_report(report)

    def test_budget_ended_before_any_hle_is_not_labelled_as_an_exit(self):
        status, report = self._run_case(
            flight_events=[],
            launch_output="BOOT_EVENT phase=exit_at_vblank vblanks=6700 (SR_EXIT_AT_VBLANK=6700)\n",
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "RUN_BUDGET_ENDED_BEFORE_FRAMEBUFFER_SETUP")
        self.assertEqual(report["exit_classification"], "RUN_BUDGET_ENDED")
        nk_cli.validate_bringup_report(report)

    def test_bounded_launch_output_keeps_both_ends_and_names_the_elision(self):
        text = "HEAD" + ("x" * 1000) + "TAIL"
        bounded = nk_cli._bounded_launch_output(text, 300)

        self.assertLessEqual(len(bounded), 300)
        self.assertTrue(bounded.startswith(b"HEAD"))
        self.assertTrue(bounded.endswith(b"TAIL"))
        self.assertIn(b"bytes elided", bounded)
        short = nk_cli._bounded_launch_output("small\n", 300)
        self.assertEqual(short, b"small\n")

    def test_a_launch_that_prints_bytes_that_are_not_utf8_still_reports(self):
        """A game can print bytes that are not UTF-8; the launch keeps its report, with them replaced."""
        status, report = self._run_case(launch_bytes=(
            b"BOOT_EVENT phase=window_ready backend=offscreen\n"
            b"guest text \xff\x82\n"
            b"BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
            b"HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
        ))

        self.assertEqual(status, 0, report)
        self.assertEqual(report["presentation"]["frame_submissions"], 1)
        log = self.root / "success" / "work" / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        self.assertIn("guest text \ufffd\ufffd".encode(), log.read_bytes())
        nk_cli.validate_bringup_report(report)

    def test_bringup_keeps_the_launch_log_in_the_work_dir(self):
        self._run_case(launch_output="LAUNCH-LOG-MARKER\n")

        log = self.root / "success" / "work" / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        self.assertIn(b"LAUNCH-LOG-MARKER", log.read_bytes())

    def test_bringup_launch_log_is_bounded(self):
        with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", 512):
            self._run_case(launch_output="y" * 4000 + "LAUNCH-LOG-END\n")

        log = self.root / "success" / "work" / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        data = log.read_bytes()
        self.assertLessEqual(len(data), 512)
        self.assertIn(b"LAUNCH-LOG-END", data)

    def test_timed_out_launch_still_keeps_its_output(self):
        self._run_case(timeout=True, launch_output="TIMEOUT-LOG-MARKER\n")

        log = self.root / "success" / "work" / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        self.assertIn(b"TIMEOUT-LOG-MARKER", log.read_bytes())

    def test_zero_exit_with_dropped_flight_events_is_unverified(self):
        status, report = self._run_case(flight_events=[], flight_dropped=1)

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "GUEST_ACTIVITY_UNVERIFIED")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(report["issue_numbers"], [])
        self.assertIn("telemetry did not verify a PSP kernel import",
                      nk_cli._bringup_human_summary(report))
        nk_cli.validate_bringup_report(report)

    _CLEAN_END_FRAMES = (
        "BOOT_EVENT phase=window_ready backend=offscreen\n"
        "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
        "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
    )

    def test_a_clean_exit_after_frames_is_named_by_how_it_ended(self):
        """#3382: a run that presented frames and exited with status 0 says why, from the
        runtime's own line, instead of passing with no cause named."""
        cases = (
            ("GAMELOG: Guest requested exit (sceKernelExitGame()) uid=0x111 ra=0x08800010 "
             "pc=0x08800020 sp=0x09fbfac0\n", "GUEST_EXIT_REQUESTED", "the game asked to exit"),
            ("GUEST_THREADS_ENDED: every guest thread has ended; nothing is left to run\n",
             "GUEST_THREADS_ENDED", "every one of the game's threads ended"),
            ("GUEST_THREADS_ASLEEP: 1 guest thread(s) sleep and nothing left can wake one; "
             "nothing is left to run\n", "GUEST_THREADS_ASLEEP", "went to sleep"),
        )
        for index, (line, code, words) in enumerate(cases):
            with self.subTest(code=code):
                status, report = self._run_case(case_name=f"clean-end-{index}",
                                                launch_output=self._CLEAN_END_FRAMES + line)
                self.assertEqual(status, 1)
                self.assertEqual(report["failure_class"], code)
                self.assertEqual(report["exit_classification"], "EXITED_ZERO")
                self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
                self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
                self.assertEqual(report["issue_numbers"], [])
                summary = nk_cli._bringup_human_summary(report)
                self.assertIn(words, summary)
                self.assertNotRegex(summary, r"#[0-9]+")
                nk_cli.validate_bringup_report(report)
        # A clean exit after frames that names none of these still passes.
        status, report = self._run_case(case_name="clean-end-plain",
                                        launch_output=self._CLEAN_END_FRAMES)
        self.assertEqual((status, report["failure_class"]), (0, "NONE"))
        # A run its budget ended was still live: it passes as before.
        status, report = self._run_case(
            case_name="clean-end-budget",
            launch_output=(self._CLEAN_END_FRAMES
                           + "GUEST_THREADS_ENDED: every guest thread has ended; nothing is left to run\n"
                           + "BOOT_EVENT phase=exit_at_vblank vblanks=600 (SR_EXIT_AT_VBLANK=600)\n"),
        )
        self.assertEqual((status, report["failure_class"], report["exit_classification"]),
                         (0, "NONE", "RUN_BUDGET_ENDED"))
        # Before the display was set up, the earlier boundary keeps its name.
        status, report = self._run_case(
            case_name="clean-end-before-display",
            launch_output="GUEST_THREADS_ENDED: every guest thread has ended; nothing is left to run\n",
            flight_events=[{"class": "hle", "kind": 1, "arg0": 0x446D8DE6}],
        )
        self.assertEqual(report["failure_class"], "EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP")

    def test_a_guest_deadlock_is_a_named_runtime_stop(self):
        """#3382: the scheduler's GUEST_DEADLOCK ends the run with a failure status and is read
        through the named-stop grammar, after frames or before any."""
        line = ("GUEST_DEADLOCK: 2 guest thread(s) wait and nothing the runtime runs can wake one; "
                "the run stops here (#3382)\n"
                "--- threads (2) cur=-1 tick=7 ---\n")
        for index, output in enumerate((self._CLEAN_END_FRAMES + line, line)):
            with self.subTest(frames=index == 0):
                status, report = self._run_case(case_name=f"deadlock-{index}", launch_code=12,
                                                launch_output=output)
                self.assertEqual(status, 1)
                self.assertEqual(report["failure_class"], "RUNTIME_SEMANTIC_BOUNDARY")
                self.assertEqual(report["runtime_boundary"], "GUEST_DEADLOCK")
                self.assertEqual(report["exit_classification"], "EXITED_NONZERO")
                summary = nk_cli._bringup_human_summary(report)
                self.assertIn("the game deadlocked", summary)
                self.assertNotIn("not supported yet", summary)
                nk_cli.validate_bringup_report(report)

    def test_the_scheduler_end_lines_are_the_ones_the_bringup_reads(self):
        """The runtime's own format strings (src/rt/sched.c), rendered, are what the bring-up
        names: a change to either side that breaks the other fails here."""
        source = (ROOT / "src" / "rt" / "sched.c").read_text(encoding="utf-8")
        rendered: dict[str, list[str]] = {}
        for match in re.finditer(r'fprintf\(stderr,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)', source):
            text = "".join(re.findall(r'"((?:[^"\\]|\\.)*)"', match.group(1)))
            tag = text.split(":", 1)[0]
            if tag not in {"GUEST_DEADLOCK", "GUEST_THREADS_ENDED", "GUEST_THREADS_ASLEEP"}:
                continue
            text = text.replace("\\n", "\n")
            text = re.sub(r"%[-0-9.]*[dus]",
                          lambda conversion: "live" if conversion.group().endswith("s") else "2",
                          text)
            rendered.setdefault(tag, []).append(text)
        self.assertEqual({tag: len(lines) for tag, lines in rendered.items()},
                         {"GUEST_DEADLOCK": 3, "GUEST_THREADS_ENDED": 1, "GUEST_THREADS_ASLEEP": 1})
        for text in rendered["GUEST_DEADLOCK"]:
            self.assertEqual(nk_cli.runtime_stop(text), ("BOUNDARY", "GUEST_DEADLOCK"), text)
        self.assertEqual(nk_cli._runtime_guest_end(rendered["GUEST_THREADS_ENDED"][0]), "ended")
        self.assertEqual(nk_cli._runtime_guest_end(rendered["GUEST_THREADS_ASLEEP"][0]), "asleep")
        for tag in ("GUEST_THREADS_ENDED", "GUEST_THREADS_ASLEEP"):
            self.assertIsNone(nk_cli.runtime_stop(rendered[tag][0]), tag)
        self.assertIn('"GAMELOG: Guest requested exit (sceKernelExitGame()) uid=', hle_sources.text())

    def test_zero_exit_after_hle_before_framebuffer_setup_is_a_named_boundary(self):
        status, report = self._run_case(
            flight_events=[{"class": "hle", "kind": 1, "arg0": 0x446D8DE6}],
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "EXITED_ZERO_BEFORE_FRAMEBUFFER_SETUP")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(report["issue_numbers"], [])
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("before PSP display framebuffer setup", summary)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_zero_exit_after_self_unload_names_module_lifecycle_boundary(self):
        status, report = self._run_case(
            flight_events=[{"class": "hle", "kind": 1, "arg0": 0x8F2DF740}],
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "MODULE_SELF_UNLOAD_BEFORE_FRAMEBUFFER_SETUP")
        self.assertEqual(report["exit_classification"], "EXITED_ZERO")
        self.assertEqual(report["issue_numbers"], [])
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("unloaded itself before PSP display framebuffer setup", summary)
        self.assertNotIn("related support is in the works", summary)
        self.assertIn("still needs investigation", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_zero_exit_with_lost_framebuffer_evidence_is_display_unverified(self):
        status, report = self._run_case(
            flight_events=[{"class": "hle", "kind": 1, "arg0": 0x446D8DE6}],
            flight_dropped=1,
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "DISPLAY_PROGRESS_UNVERIFIED")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(report["issue_numbers"], [])
        self.assertIn("did not verify PSP display framebuffer setup",
                      nk_cli._bringup_human_summary(report))
        nk_cli.validate_bringup_report(report)

    def _run_module_fixture(
        self, iso_path: Path, work_root: Path, *,
        user_decrypted_eboot: bytes | None = None,
        user_decrypted_modules: dict[str, bytes] | None = None,
        catalog_manifest: dict | None = None,
        forbid_iso_executable: bool = False,
        package_modules: bool = False,
        launch_envs: list | None = None,
        user_manifest: dict | None = None,
        native_stager=None,
        package_build=None,
        data_root: Path | None = None,
        decrypt_with_disc_check: bool = False,
        no_decrypt: bool = False,
        printed: list[str] | None = None,
    ):
        work_dir = work_root / "work"
        report_path = work_root / "bringup.json"
        user_data = data_root if data_root is not None else work_dir / "user-data"
        if user_manifest is not None:
            manifest_dir = user_data / "manifests"
            manifest_dir.mkdir(parents=True, exist_ok=True)
            (manifest_dir / "user-title.json").write_text(
                json.dumps(user_manifest), encoding="utf-8"
            )
        if user_decrypted_modules:
            decrypted_dir = user_data / "titles" / "ULUS99998" / "decrypted"
            decrypted_dir.mkdir(parents=True, exist_ok=True)
            for name, module_bytes in user_decrypted_modules.items():
                (decrypted_dir / name).write_bytes(module_bytes)
        if user_decrypted_eboot is not None:
            decrypted_dir = user_data / "titles" / "ULUS99998" / "decrypted"
            decrypted_dir.mkdir(parents=True, exist_ok=True)
            (decrypted_dir / "EBOOT.elf").write_bytes(user_decrypted_eboot)
        args = argparse.Namespace(
            iso=str(iso_path),
            work_dir=str(work_dir),
            report=str(report_path),
            launch_timeout=1,
        )
        if data_root is not None:
            args.user_data_root = str(data_root)
        if decrypt_with_disc_check:
            args.decrypt_with_disc_check = True
        if no_decrypt:
            args.no_decrypt = True

        class FakeProcess:
            returncode = 0

            def __init__(self):
                self.stdout = io.StringIO(
                    "BOOT_EVENT phase=window_ready backend=offscreen\n"
                    "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
                    "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
                )

            def wait(self, timeout=None):
                return self.returncode

        real_run, real_popen = subprocess.run, subprocess.Popen

        def run_only_the_decryption_boundary(command, *run_args, **run_kwargs):
            # The disc check's engine is the real one; every other child stays synthetic.
            if Path(str(command[0])).stem == "nk_decrypt":
                with mock.patch.object(subprocess, "Popen", real_popen):
                    return real_run(command, *run_args, **run_kwargs)
            return completed

        def fake_package_build(build_args, stage_observer=None):
            self.last_build_args = build_args
            self.last_build_module_dir = build_args.module_dir
            # The bring-up removes its staged module copies when it ends: keep what
            # the package build was given.
            self.last_build_module_files = (
                {path.name: path.read_bytes()
                 for path in Path(build_args.module_dir).iterdir()}
                if build_args.module_dir is not None else None
            )
            stage_observer("codegen", "START", 0)
            stage_observer("codegen", "PASS", 1)
            build_args.aot_stage_result = {"status": "REUSED", "reason": "NONE"}
            stage_observer("compile", "PASS", 1)
            package_dir = build_args.user_data_root / "packages" / "ULUS99998"
            package_dir.mkdir(parents=True, exist_ok=True)
            (package_dir / "runtime.exe").write_bytes(b"synthetic runtime")
            if package_modules:
                (package_dir / "modules").mkdir(exist_ok=True)
            (package_dir / "runtime_image.bin").write_bytes(b"synthetic runtime image")
            (package_dir / "package.json").write_text(
                json.dumps({
                    "executable": {"path": "runtime.exe"},
                    "runtime": {"run_entry": "0x08800100"},
                    "required_local_assets": [{"path": "data"}],
                }),
                encoding="utf-8",
            )
            stage_observer("build_package", "PASS", 1)
            return 0

        def fake_popen(_command, **kwargs):
            if launch_envs is not None:
                launch_envs.append(dict(kwargs["env"]))
            self.last_launch_env = dict(kwargs["env"])
            Path(kwargs["env"]["SR_FLIGHT_OUTPUT"]).write_text(json.dumps({
                "recorder": {"dropped": 0},
                "events": [{"class": "hle", "kind": 1, "arg0": 0x289D82FE}],
            }), encoding="utf-8")
            return FakeProcess()

        completed = subprocess.CompletedProcess(["synthetic-codegen"], 0, "", "")
        with contextlib.ExitStack() as stack:
            if catalog_manifest is not None:
                inspect_iso = nk_cli.inspect_iso

                def inspect_catalog_iso(path, **kwargs):
                    metadata = inspect_iso(path, **kwargs)
                    profile = TitleProfile(
                        id=catalog_manifest["id"],
                        name=catalog_manifest.get("game_name", catalog_manifest["display_name"]),
                        disc_ids=[metadata.disc_id],
                        regions=[metadata.region],
                    )
                    return replace(metadata, matched_profile=profile)

                stack.enter_context(mock.patch.object(
                    nk_cli, "inspect_iso", side_effect=inspect_catalog_iso
                ))
                stack.enter_context(mock.patch.object(
                    nk_cli, "_find_public_manifest",
                    return_value=(self.root / "synthetic-manifest.json", catalog_manifest),
                ))
            # Every bring-up runs the disc check (#5127): its engine is the real one.
            stack.enter_context(mock.patch.object(
                nk_cli.subprocess, "run", side_effect=run_only_the_decryption_boundary
            ))
            stack.enter_context(mock.patch.object(
                nk_cli.subprocess, "Popen", side_effect=fake_popen
            ))
            stack.enter_context(mock.patch.object(
                nk_cli, "cmd_build_package", side_effect=package_build or fake_package_build
            ))
            if forbid_iso_executable:
                stack.enter_context(mock.patch.object(
                    nk_cli, "_extract_iso_executable",
                    side_effect=AssertionError("CFW loader was selected for analysis"),
                ))
            if native_stager is not None:
                stack.enter_context(mock.patch.object(
                    nk_cli, "NativeTitleStager", side_effect=native_stager
                ))
            with mock.patch("builtins.print") as print_mock:
                status = nk_cli.cmd_bringup(args)
            if printed is not None:
                printed.extend(" ".join(str(part) for part in call.args)
                               for call in print_mock.call_args_list)
            return status, json.loads(report_path.read_text(encoding="utf-8"))

    def test_multi_module_iso_modules_are_placed_by_the_guest_allocator(self):
        work_root = self.root / "multi-module-case"
        work_root.mkdir(parents=True)
        module_bytes = build_synthetic_decrypted_prx()
        main_bytes = build_synthetic_iso_elf()
        iso_path = work_root / "multi-module.iso"
        create_test_iso_with_modules(
            iso_path,
            bytes(main_bytes),
            sysdir_modules={"alpha.prx": module_bytes},
            usrdir_modules={"beta.elf": module_bytes},
            disc_id="ULUS99998",
            title="Synthetic Multi Module",
        )
        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertEqual(status, 0, report)
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["failure_class"], "NONE")
        self.assertTrue(all(stage["status"] == "PASS" for stage in report["stages"].values()))
        self.assertEqual(report["counts"]["modules"], 2)
        self.assertEqual(report["counts"]["encrypted_modules"], 0)
        serialized = json.dumps(report)
        self.assertNotIn("alpha.prx", serialized)
        self.assertNotIn("beta.elf", serialized)
        profile_dir = (
            work_root / "work" / "user-data" / "experimental" / "ULUS99998"
        )
        self.assertEqual(Path(self.last_build_module_dir).parent, profile_dir)
        self.assertEqual(sorted(self.last_build_module_files), ["alpha.prx", "beta.elf"])
        # The staged copies are removed when the bring-up ends.
        self.assertEqual(list(profile_dir.glob("module-stage-*")), [])
        profile = json.loads((profile_dir / "profile.json").read_text(encoding="utf-8"))
        modules = profile["manifest"]["modules"]
        self.assertEqual([module["name"] for module in modules], ["alpha.prx", "beta.elf"])
        # No build-time address: each module is translated position-independently and
        # laid out by the guest allocator when the game loads it (#704).
        self.assertTrue(all(module["placement"] == "runtime" for module in modules))
        self.assertTrue(all("load_address" not in module for module in modules))
        self.assertTrue(all(module["required"] and module["role"] == "guest-prx" for module in modules))
        nk_cli.validate_bringup_report(report)

    def test_a_module_layout_failure_leaves_no_staged_module_copies(self):
        work_root = self.root / "module-layout-failure-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "multi-module.iso"
        create_test_iso_with_modules(
            iso_path,
            bytes(build_synthetic_iso_elf()),
            sysdir_modules={"alpha.prx": build_synthetic_decrypted_prx()},
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic Module Layout Failure",
        )
        profile_dir = work_root / "work" / "user-data" / "experimental" / "ULUS99998"
        full = OSError(28, "No space left on device", str(profile_dir / "profile.json"))
        for step, error, failure in (
                ("plan_guest_module_layout", OSError("synthetic layout failure"),
                 "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE"),
                ("_write_experimental_module_bindings", full, "GUEST_MODULE_STAGE_FAILED")):
            with self.subTest(step=step), mock.patch.object(nk_cli, step, side_effect=error):
                printed: list[str] = []
                status, report = self._run_module_fixture(iso_path, work_root, printed=printed)
                self.assertEqual(status, 1, report)
                self.assertEqual(report["failure_class"], failure)
                self.assertEqual(list(profile_dir.glob("module-stage-*")), [])
                if error is full:  # its reason, without the path, and nothing after what stopped (#6165)
                    self.assertEqual(printed[-2:], [
                        "No space left on device",
                        "Bring-up stopped at prepare_import: GUEST_MODULE_STAGE_FAILED. "
                        "Nakagawa couldn't set up the game's program files."])

    def test_disc_whose_modules_the_runtime_serves_translates_no_guest_module(self):
        """A disc module the runtime replaces completely is left out of translation.

        When that leaves no module to place, the title continues exactly like a
        disc without modules instead of handing code generation a module
        folder with nothing selected from it.
        """
        work_root = self.root / "runtime-served-module-case"
        work_root.mkdir(parents=True)
        served_nids = sorted(runtime_registered_nids())[:4]
        iso_path = work_root / "runtime-served-module.iso"
        create_test_iso_with_modules(
            iso_path,
            build_synthetic_iso_elf(),
            sysdir_modules={},
            usrdir_modules={
                "served.prx": build_module_elf(
                    [SYSLIB_EXPORT, ("SynthServed", 0x0001, served_nids, [])]
                ),
            },
            disc_id="ULUS99998",
            title="Synthetic Runtime Served Module",
        )
        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertEqual(status, 0, report)
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["failure_class"], "NONE")
        self.assertTrue(all(stage["status"] == "PASS" for stage in report["stages"].values()))
        self.assertEqual(report["counts"]["modules"], 1)
        profile_dir = work_root / "work" / "user-data" / "experimental" / "ULUS99998"
        profile = json.loads((profile_dir / "profile.json").read_text(encoding="utf-8"))
        self.assertEqual(profile["manifest"]["modules"], [])
        self.assertIsNone(self.last_build_module_dir)
        nk_cli.validate_bringup_report(report)

    def test_cfw_loader_without_decrypted_original_stops_with_named_finding(self):
        work_root = self.root / "cfw-loader-no-original-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "cfw-loader.iso"
        patch_module, _stub = build_synthetic_import_prx(b"KUBridge", 0)
        patch_module = bytearray(patch_module)
        phoff = struct.unpack_from("<I", patch_module, 28)[0]
        struct.pack_into("<I", patch_module, phoff + 28, 1)
        create_test_iso_with_modules(
            iso_path,
            build_synthetic_cfw_loader(),
            sysdir_modules={"prometheus.prx": bytes(patch_module)},
            usrdir_modules={},
            old_eboot=build_psp_container(),
            disc_id="ULUS99998",
            title="Synthetic CFW Loader",
        )

        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertEqual(status, 1)
        self.assertEqual(report["reached_stage"], "inspect")
        self.assertEqual(report["failure_class"], "MODIFIED_DUMP_CFW_LOADER")
        self.assertEqual(report["issue_numbers"], [])
        self.assertEqual(report["stages"]["prepare_import"]["status"], "NOT_RUN")
        self.assertIn(
            "MODIFIED_DUMP_CFW_LOADER",
            {check["code"] for check in report["preflight_checks"]},
        )
        preflight = nk_cli.inspect_compatibility_preflight(
            iso_path,
            metadata=nk_cli.inspect_iso(iso_path),
            runtime_root=work_root / "inspect-user-data",
        )
        self.assertEqual(preflight["selected_executable_source"], "EBOOT.OLD")
        self.assertIsNone(preflight["selected_executable"])
        cfw_check = next(
            check for check in preflight["checks"]
            if check["code"] == "MODIFIED_DUMP_CFW_LOADER"
        )
        self.assertIn("EBOOT.OLD is the game executable", cfw_check["message"])
        with mock.patch("builtins.print") as printed:
            self.assertEqual(nk_cli.cmd_inspect(argparse.Namespace(
                iso=str(iso_path), root=str(work_root / "inspect-user-data"), json=False,
            )), 2)
        inspection_output = "\n".join(
            str(call.args[0]) for call in printed.call_args_list
        )
        self.assertIn("Game executable: EBOOT.OLD", inspection_output)
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("custom-firmware patch", summary)
        self.assertIn("EBOOT.OLD (encrypted)", summary)
        self.assertIn("decrypted/EBOOT.elf", summary)
        self.assertIn("does not provide decrypted executables", summary)
        self.assertIn("unmodified copy of your disc", summary)
        nk_cli.validate_bringup_report(report)

    def test_invalid_program_stays_invalid_without_an_issue(self):
        for name, program, decrypted in (("empty", bytes(512), None),
                                    ("invalid-copy", build_psp_container(), b"not an ELF")):
            with self.subTest(name=name):
                root = self.root / name
                root.mkdir()
                iso = root / "invalid.iso"
                create_test_iso_with_executables(iso, program, disc_id="ULUS99998", title="Invalid")
                status, report = self._run_module_fixture(iso, root, user_decrypted_eboot=decrypted)
                self.assertEqual(status, 1)
                self.assertEqual(report["failure_class"], "INVALID_ISO")
                self.assertEqual(report["issue_numbers"], [])

    def test_encrypted_disc_bringup_advice_works_with_the_players_data_folder(self):
        """The advice for an encrypted program is true: --user-data-root finds the decrypted file.

        Failing before: the advice said to open the disc in the player and run this again,
        but a plain re-run builds into its own work-folder data folder, so it stopped at
        inspect the same way. The player's decrypted program is found only through the
        data folder it wrote to, which the advice now names."""
        work_root = self.root / "encrypted-disc-advice-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "encrypted.iso"
        create_test_iso_with_executables(
            iso_path, build_psp_container(), disc_id="ULUS99998",
            title="Synthetic Encrypted Disc",
        )

        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertEqual(status, 1)
        self.assertEqual(report["failure_class"], "EXECUTABLE_UNSUPPORTED")
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("--user-data-root", summary)
        # A plain re-run, as the old advice said, stops the same way.
        again_root = self.root / "encrypted-disc-advice-again"
        again_root.mkdir(parents=True)
        status, report = self._run_module_fixture(iso_path, again_root)
        self.assertEqual(report["failure_class"], "EXECUTABLE_UNSUPPORTED")
        # With the player's data folder, which holds the program the player decrypted.
        player_data = self.root / "players-data-folder"
        with_flag_root = self.root / "encrypted-disc-advice-flag"
        with_flag_root.mkdir(parents=True)
        status, report = self._run_module_fixture(
            iso_path, with_flag_root, data_root=player_data,
            user_decrypted_eboot=build_synthetic_original_elf(),
        )
        self.assertEqual(report["stages"]["inspect"]["status"], "PASS", report)
        self.assertNotEqual(report["failure_class"], "EXECUTABLE_UNSUPPORTED", report)

    def _sealed_disc(self, work_root: Path, *, eboot_tag: int | None = None):
        """A synthetic disc whose program and one module are sealed for the built-in table.

        Returns the image, the plain program and the plain module. The sealing recipe is
        read at run time from the public table (test_psp_decrypt.seal_with_builtin_table);
        no sealed bytes are stored. ``eboot_tag`` makes the program claim another tag.
        """
        from test_psp_decrypt import CC, seal_with_builtin_table
        if not CC:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        nk_cli.decrypt_tool.find_or_build_tool(nk_cli.ROOT)
        work_root.mkdir(parents=True)
        program = bytes(build_synthetic_iso_elf())
        module = bytes(build_synthetic_decrypted_prx())
        sealed_program = (seal_with_builtin_table(program) if eboot_tag is None
                          else seal_with_builtin_table(program, header_tag=eboot_tag))
        iso_path = work_root / "sealed.iso"
        create_test_iso_with_modules(
            iso_path, sealed_program,
            sysdir_modules={"sealed.prx": seal_with_builtin_table(module)},
            usrdir_modules={"plain.elf": module},
            disc_id="ULUS99998", title="Synthetic Sealed Disc",
        )
        return iso_path, program, module

    def test_bringup_disc_check_decrypts_the_disc_and_continues(self):
        """Every bring-up runs the player's disc check, then goes on, with no switch (#5127).

        Failing before: the disc check ran only with --decrypt-with-disc-check, so an
        encrypted disc stopped at inspect as EXECUTABLE_UNSUPPORTED. The engine here is the
        real nk_decrypt; only the package build and the launch are synthetic."""
        iso_path, program, module = self._sealed_disc(self.root / "disc-check-case")
        disc_folder = sorted(path.name for path in iso_path.parent.iterdir())

        printed: list[str] = []
        work_root = self.root / "disc-check-default"
        status, report = self._run_module_fixture(iso_path, work_root, printed=printed)
        self.assertEqual(status, 0, (report, printed))
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["counts"]["encrypted_modules"], 1)
        # The decrypted files are in this run's own per-title folder and nowhere else.
        decrypted = work_root / "work" / "user-data" / "titles" / "ULUS99998" / "decrypted"
        self.assertEqual((decrypted / "EBOOT.elf").read_bytes(), program)
        self.assertEqual((decrypted / "sealed.prx").read_bytes(), module)
        self.assertEqual(sorted(path.name for path in decrypted.iterdir()),
                         ["EBOOT.elf", "EBOOT.elf.source", "sealed.prx", "sealed.prx.source"])
        self.assertEqual(self.last_build_module_files["sealed.prx"], module)
        self.assertEqual(sorted(path.name for path in iso_path.parent.iterdir()), disc_folder)
        self.assertIn("The disc check decrypted 2 of 2 encrypted file(s) on this disc.", printed)
        nk_cli.validate_bringup_report(report)

        # build-package runs the same check: with the decrypted folder gone, its preflight
        # decrypts the library's disc again before it reads the program.
        shutil.rmtree(decrypted)
        user_data = work_root / "work" / "user-data"
        st = nk_cli._PackageBuild(
            args=argparse.Namespace(user_data_root=user_data, iso_path=None),
            stage_observer=None, reporter=nk_cli._BuildProgressReporter(None, None))
        st.disc_id, st.register_local_identity = "ULUS99998", False
        stderr = io.StringIO()
        with mock.patch.object(sys, "stderr", stderr):
            try:
                nk_cli._package_preflight(st)
            except nk_cli.PackageBuildError:
                pass  # a later step of the preflight; the check has already run
        self.assertEqual((decrypted / "EBOOT.elf").read_bytes(), program, stderr.getvalue())
        self.assertEqual((decrypted / "sealed.prx").read_bytes(), module)
        self.assertIn("The disc check decrypted 2 of 2 encrypted file(s) on this disc.",
                      stderr.getvalue())

        # The old switch is still accepted, and changes nothing.
        printed = []
        status, report = self._run_module_fixture(
            iso_path, self.root / "disc-check-switch", decrypt_with_disc_check=True,
            printed=printed,
        )
        self.assertEqual((status, report["failure_class"]), (0, "NONE"), (report, printed))
        command = ["nk_cli.py", "bringup", str(iso_path), "--work-dir", str(work_root),
                   "--report", str(work_root / "bringup.json"), "--decrypt-with-disc-check"]
        with mock.patch.object(sys, "argv", command), \
                mock.patch.object(nk_cli, "cmd_bringup", return_value=0) as bringup:
            self.assertEqual(nk_cli.main(), 0)
        bringup.assert_called_once()

    def test_no_decrypt_reaches_the_package_step_and_the_module_stop(self):
        """--no-decrypt decrypts nothing at any step, and the stop names no check (#5957).

        A disc with a plain program goes on past the inspection, so its package build has a
        disc check of its own to leave out."""
        from test_psp_decrypt import CC, seal_with_builtin_table
        if not CC:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
        case = self.root / "no-decrypt-package-case"
        case.mkdir()
        program = bytes(build_synthetic_iso_elf())
        iso_path = case / "plain-boot.iso"
        create_test_iso_with_executables(
            iso_path, seal_with_builtin_table(program), program,
            disc_id="ULUS99998", title="Synthetic Plain Boot")
        work_root = self.root / "no-decrypt-package"
        printed: list[str] = []
        status, report = self._run_module_fixture(
            iso_path, work_root, no_decrypt=True, printed=printed)
        self.assertEqual((status, report["failure_class"]), (0, "NONE"), (report, printed))
        self.assertIs(self.last_build_args.no_decrypt, True)
        user_data = work_root / "work" / "user-data"
        program_file = user_data / "titles" / "ULUS99998" / "decrypted" / "EBOOT.elf"

        def preflight(no_decrypt: bool) -> None:
            st = nk_cli._PackageBuild(
                args=argparse.Namespace(user_data_root=user_data, iso_path=None,
                                        no_decrypt=no_decrypt),
                stage_observer=None, reporter=nk_cli._BuildProgressReporter(None, None))
            st.disc_id, st.register_local_identity = "ULUS99998", False
            with mock.patch.object(sys, "stderr", io.StringIO()), \
                    contextlib.suppress(nk_cli.PackageBuildError):
                nk_cli._package_preflight(st)

        preflight(no_decrypt=True)
        self.assertFalse(program_file.exists())
        preflight(no_decrypt=False)  # the same disc, checked: there was something to decrypt
        self.assertEqual(program_file.read_bytes(), program)

        module_iso = case / "sealed-module.iso"
        create_test_iso_with_modules(
            module_iso, program,
            sysdir_modules={"sealed.prx": seal_with_builtin_table(
                bytes(build_synthetic_decrypted_prx()))},
            usrdir_modules={}, disc_id="ULUS99998", title="Synthetic Sealed Module")
        printed = []
        status, report = self._run_module_fixture(
            module_iso, self.root / "no-decrypt-module", no_decrypt=True, printed=printed)
        self.assertEqual((status, report["failure_class"]),
                         (1, "GUEST_MODULE_DECRYPTION_REQUIRED"))
        self.assertIn("this run decrypted nothing (--no-decrypt)", printed[-1])
        self.assertNotIn("named above", "\n".join(printed))

    def test_a_plain_copy_already_there_is_used_and_kept(self):
        """A plain program the user placed in the title's folder is not replaced (#5127)."""
        iso_path, program, module = self._sealed_disc(self.root / "placed-copy-case")
        placed = program + b"\0" * 16  # still a plain ELF, but not the disc's own bytes
        printed: list[str] = []
        work_root = self.root / "placed-copy"
        status, report = self._run_module_fixture(
            iso_path, work_root, user_decrypted_eboot=placed, printed=printed,
        )
        self.assertEqual(status, 0, (report, printed))
        decrypted = work_root / "work" / "user-data" / "titles" / "ULUS99998" / "decrypted"
        self.assertEqual((decrypted / "EBOOT.elf").read_bytes(), placed)
        self.assertEqual((decrypted / "sealed.prx").read_bytes(), module)
        # The closing line counts the kept program apart from the module decrypted now,
        # not as two files decrypted (#5127 review).
        closing = [line for line in printed if line.startswith("The disc check decrypted")]
        self.assertEqual(len(closing), 1, printed)
        self.assertIn("decrypted 1 of 2 ", closing[0])
        self.assertIn("kept 1 ", closing[0])

    def test_inspect_runs_the_disc_check_and_keeps_its_json_clean(self):
        """nk_cli inspect decrypts the disc's program by default, its lines on stderr (#5127)."""
        iso_path, program, module = self._sealed_disc(self.root / "inspect-case")
        user_root = self.root / "inspect-data"
        stdout, stderr = io.StringIO(), io.StringIO()
        args = argparse.Namespace(iso=str(iso_path), json=True, root=str(user_root))
        with mock.patch.object(sys, "stdout", stdout), mock.patch.object(sys, "stderr", stderr):
            nk_cli.cmd_inspect(args)
        payload = json.loads(stdout.getvalue())
        self.assertEqual(payload["compatibility_preflight"]["selected_executable"], "EBOOT.elf",
                         stderr.getvalue())
        decrypted = user_root / "titles" / "ULUS99998" / "decrypted"
        self.assertEqual((decrypted / "EBOOT.elf").read_bytes(), program)
        self.assertEqual((decrypted / "sealed.prx").read_bytes(), module)
        self.assertIn("The disc check decrypted 2 of 2 encrypted file(s) on this disc.",
                      stderr.getvalue())

    def test_a_disc_check_that_cannot_build_its_tool_is_named_and_inspect_goes_on(self):
        """A failed nk_decrypt build is "could not run", not a traceback (#5127 review).

        Every route that reads the disc's program now runs the disc check, so the tool's
        build failing (no C compiler, say) must end the check with a named line and leave the
        route to its own boundary. The tool function raises the RuntimeError that
        find_or_build_tool raises when the build fails; the disc check reaches it because the
        disc's program is sealed and no decrypted copy is there."""
        iso_path, _program, _module = self._sealed_disc(self.root / "no-tool-case")
        user_root = self.root / "no-tool-data"
        stdout, stderr = io.StringIO(), io.StringIO()
        args = argparse.Namespace(iso=str(iso_path), json=True, root=str(user_root))
        with mock.patch.object(nk_cli.decrypt_tool, "find_or_build_tool",
                               side_effect=RuntimeError("nk_decrypt build failed")) as build, \
                mock.patch.object(sys, "stdout", stdout), mock.patch.object(sys, "stderr", stderr):
            nk_cli.cmd_inspect(args)
        build.assert_called_once()
        lines = stderr.getvalue().splitlines()
        named = [line for line in lines if "could not run" in line]
        self.assertEqual(len(named), 1, stderr.getvalue())
        self.assertIn("nk_decrypt build failed", named[0])
        self.assertFalse(any(line.startswith("The disc check decrypted") for line in lines))
        # The JSON still comes, and the program is still the sealed one: nothing was written.
        payload = json.loads(stdout.getvalue())
        self.assertNotEqual(payload["compatibility_preflight"]["selected_executable"], "EBOOT.elf")
        decrypted = user_root / "titles" / "ULUS99998" / "decrypted"
        self.assertFalse((decrypted / "EBOOT.elf").exists())

    def test_bringup_disc_check_names_a_refusal_and_stops_at_the_boundary(self):
        """A file the decryption boundary refuses stays encrypted and is named.

        The program claims a system-software tag, so the boundary refuses it as
        FIRMWARE_OUT_OF_SCOPE before any key is read; the bring-up then stops at its own
        boundary for an encrypted program and decrypts nothing itself."""
        iso_path, _program, module = self._sealed_disc(
            self.root / "disc-check-refusal-case", eboot_tag=0x380290F0)
        printed: list[str] = []
        work_root = self.root / "disc-check-refusal"
        status, report = self._run_module_fixture(
            iso_path, work_root, decrypt_with_disc_check=True, printed=printed,
        )
        self.assertEqual(status, 1, (report, printed))
        self.assertEqual(report["reached_stage"], "inspect")
        self.assertEqual(report["failure_class"], "EXECUTABLE_UNSUPPORTED")
        refusals = [line for line in printed if line.startswith("The disc check did not decrypt")]
        self.assertEqual(len(refusals), 1, printed)
        self.assertIn("EBOOT.elf [FIRMWARE_OUT_OF_SCOPE]", refusals[0])
        self.assertIn("the disc's program file is not usable yet", "\n".join(printed))
        self.assertIn("The disc check decrypted 1 of 2 encrypted file(s) on this disc.", printed)
        decrypted = work_root / "work" / "user-data" / "titles" / "ULUS99998" / "decrypted"
        self.assertEqual(sorted(path.name for path in decrypted.iterdir()),
                         ["sealed.prx", "sealed.prx.source"])
        self.assertEqual((decrypted / "sealed.prx").read_bytes(), module)
        nk_cli.validate_bringup_report(report)

    def test_cfw_loader_uses_user_original_and_excludes_patch_module(self):
        work_root = self.root / "cfw-loader-original-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "cfw-loader.iso"
        patch_module, _stub = build_synthetic_import_prx(b"KUBridge", 0)
        patch_module = bytearray(patch_module)
        phoff = struct.unpack_from("<I", patch_module, 28)[0]
        struct.pack_into("<I", patch_module, phoff + 28, 1)
        create_test_iso_with_modules(
            iso_path,
            build_synthetic_cfw_loader(),
            sysdir_modules={"prometheus.prx": bytes(patch_module)},
            usrdir_modules={},
            old_eboot=build_psp_container(),
            disc_id="ULUS99998",
            title="Synthetic CFW Loader",
        )
        decrypted_eboot = build_synthetic_original_elf()

        status, report = self._run_module_fixture(
            iso_path,
            work_root,
            user_decrypted_eboot=decrypted_eboot,
            forbid_iso_executable=True,
        )

        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["counts"]["modules"], 0)
        self.assertEqual(report["counts"]["encrypted_modules"], 0)
        self.assertIn(
            "MODIFIED_DUMP_CFW_LOADER",
            {check["code"] for check in report["preflight_checks"]},
        )
        preflight = nk_cli.inspect_compatibility_preflight(
            iso_path,
            metadata=nk_cli.inspect_iso(iso_path),
            runtime_root=work_root / "work" / "user-data",
        )
        self.assertEqual(preflight["selected_executable_source"], "EBOOT.OLD")
        self.assertEqual(preflight["selected_executable"], "EBOOT.elf")
        self.assertEqual(
            nk_cli._psp_boot_path(preflight["selected_executable_source"]),
            "disc0:/PSP_GAME/SYSDIR/EBOOT.OLD",
        )
        self.assertIsNone(nk_cli._psp_boot_path("../outside.elf"))
        cfw_check = next(
            check for check in preflight["checks"]
            if check["code"] == "MODIFIED_DUMP_CFW_LOADER"
        )
        self.assertIn("EBOOT.OLD is the game executable", cfw_check["message"])
        self.assertIn("decrypted EBOOT.elf", cfw_check["message"])
        self.assertIn(
            "Custom-firmware-patched dump: using the original executable",
            cfw_check["message"],
        )
        self.assertIn("in the works.", cfw_check["message"])
        selected_elf = work_root / "work" / "selected.elf"
        self.assertEqual(selected_elf.read_bytes(), decrypted_eboot)
        profile = json.loads(
            (work_root / "work" / "user-data" / "experimental" / "ULUS99998" / "profile.json")
            .read_text(encoding="utf-8")
        )
        self.assertEqual(profile["manifest"]["modules"], [])
        self.assertEqual(
            profile["input_identity"]["selected_executable"].rsplit("/", 1)[-1],
            "EBOOT.BIN",
        )
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn(
            "Custom-firmware-patched dump: using the original executable",
            summary,
        )
        self.assertIn("Broader CFW dump support is in the works.", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        library = json.loads(
            (work_root / "work" / "user-data" / "library.json")
            .read_text(encoding="utf-8")
        )
        self.assertEqual(library["games"][0]["selected_executable"], "EBOOT.BIN")
        self.assertEqual(library["games"][0]["boot_executable"], "EBOOT.OLD")
        nk_cli.validate_bringup_report(report)

    def test_relocatable_main_entry_is_rebased_to_guest_address(self):
        work_root = self.root / "relocatable-main-entry-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "relocatable-main-entry.iso"
        create_test_iso_with_modules(
            iso_path,
            build_synthetic_cfw_loader(),
            sysdir_modules={},
            usrdir_modules={},
            old_eboot=build_psp_container(),
            disc_id="ULUS99998",
            title="Synthetic Relocatable Main Entry",
        )

        status, report = self._run_module_fixture(
            iso_path,
            work_root,
            user_decrypted_eboot=build_synthetic_decrypted_prx(),
            forbid_iso_executable=True,
        )

        self.assertEqual(status, 0, report)
        profile = json.loads(
            (work_root / "work" / "user-data" / "experimental" / "ULUS99998" / "profile.json")
            .read_text(encoding="utf-8")
        )
        executable = profile["manifest"]["executable"]
        self.assertEqual(executable["base"], 0x08804000)
        self.assertEqual(executable["entry"], 0x08804000)

    def test_launch_points_the_runtime_at_the_packaged_modules(self):
        # The package ships its guest modules in <package>/modules; the bring-up
        # launch must hand the runtime that directory (as a player launch does),
        # never an inherited or development path.
        work_root = self.root / "packaged-modules-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "packaged-modules.iso"
        create_test_iso_with_modules(
            iso_path,
            bytes(build_synthetic_iso_elf()),
            sysdir_modules={"alpha.prx": build_synthetic_decrypted_prx()},
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic Packaged Modules",
        )
        launch_envs: list = []
        with mock.patch.dict(os.environ, {"SR_MODULE_DIR": str(work_root / "inherited")}):
            status, report = self._run_module_fixture(
                iso_path, work_root, package_modules=True, launch_envs=launch_envs)
        self.assertEqual(status, 0, report)
        self.assertEqual(len(launch_envs), 1)
        package_dir = work_root / "work" / "user-data" / "packages" / "ULUS99998"
        self.assertEqual(launch_envs[0]["SR_MODULE_DIR"], str(package_dir / "modules"))

        launch_envs.clear()
        other_root = self.root / "unpackaged-modules-case"
        other_root.mkdir(parents=True)
        with mock.patch.dict(os.environ, {"SR_MODULE_DIR": str(other_root / "inherited")}):
            status, report = self._run_module_fixture(
                iso_path, other_root, launch_envs=launch_envs)
        self.assertEqual(status, 0, report)
        self.assertNotIn("SR_MODULE_DIR", launch_envs[0])

    def test_main_image_leaving_little_memory_still_plans_its_modules(self):
        # Nothing is reserved at build time: a main image that leaves little user
        # memory gets its modules planned, and whether one fits is the guest
        # allocator's answer when the game loads it (#704).
        work_root = self.root / "little-memory-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "little-memory.iso"
        create_test_iso_with_modules(
            iso_path,
            build_plain_mips_elf(e_type=2, vaddr=0x09E00000, memsz=0x10000),
            sysdir_modules={
                "module.prx": build_plain_mips_elf(e_type=0xFFA0, vaddr=0, memsz=0x100),
            },
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic Little Memory",
        )
        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertNotEqual(report["failure_class"], "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE")
        self.assertEqual(report["stages"]["prepare_import"]["status"], "PASS", report)
        profile = json.loads(
            (work_root / "work" / "user-data" / "experimental" / "ULUS99998" / "profile.json")
            .read_text(encoding="utf-8")
        )
        self.assertEqual(profile["manifest"]["modules"], [{
            "name": "module.prx", "required": True, "role": "guest-prx",
            "placement": "runtime", "guest_path": "disc0:/PSP_GAME/SYSDIR/module.prx",
        }])
        nk_cli.validate_bringup_report(report)

    def test_main_image_past_user_memory_is_named(self):
        work_root = self.root / "no-module-range-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "no-module-range.iso"
        create_test_iso_with_modules(
            iso_path,
            build_plain_mips_elf(e_type=2, vaddr=0x0BFF0000, memsz=0x20000),
            sysdir_modules={
                "module.prx": build_plain_mips_elf(e_type=0xFFA0, vaddr=0, memsz=0x100),
            },
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic No Module Range",
        )
        status, report = self._run_module_fixture(iso_path, work_root)

        self.assertEqual(status, 1)
        self.assertEqual(report["reached_stage"], "prepare_import")
        self.assertEqual(report["failure_class"], "GUEST_MODULE_LOAD_ADDRESS_LAYOUT_UNAVAILABLE")
        self.assertIsNone(
            report["counts"]["modules"],
            "the fixed main image is refused before disc-module discovery",
        )
        self.assertEqual(report["stages"]["analyze"]["status"], "NOT_RUN")
        self.assertEqual(report["issue_numbers"], [])
        nk_cli.validate_bringup_report(report)

    def test_encrypted_iso_module_is_counted_at_crypto_boundary(self):
        work_root = self.root / "encrypted-module-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "encrypted-module.iso"
        create_test_iso_with_modules(
            iso_path,
            build_plain_mips_elf(e_type=2),
            sysdir_modules={"encrypted.prx": build_psp_container()},
            usrdir_modules={"plain.prx": build_plain_mips_elf(e_type=0xFFA0)},
            disc_id="ULUS99998",
            title="Synthetic Encrypted Module",
        )
        status, report = self._run_module_fixture(iso_path, work_root)
        self.assertEqual(status, 1)
        self.assertEqual(report["reached_stage"], "prepare_import")
        self.assertEqual(report["failure_class"], "GUEST_MODULE_DECRYPTION_REQUIRED")
        self.assertEqual(report["issue_numbers"], [])
        self.assertEqual(report["counts"]["modules"], 2)
        self.assertEqual(report["counts"]["encrypted_modules"], 1)
        nk_cli.validate_bringup_report(report)

    def test_user_decrypted_prx_replaces_encrypted_iso_module(self):
        work_root = self.root / "decrypted-module-case"
        work_root.mkdir(parents=True)
        module_bytes = build_synthetic_decrypted_prx()
        main_bytes = build_synthetic_iso_elf()
        iso_path = work_root / "encrypted-module.iso"
        create_test_iso_with_modules(
            iso_path,
            bytes(main_bytes),
            sysdir_modules={"encrypted.prx": build_psp_container()},
            usrdir_modules={"plain.elf": bytes(module_bytes)},
            disc_id="ULUS99998",
            title="Synthetic Decrypted Module",
        )

        status, report = self._run_module_fixture(
            iso_path,
            work_root,
            user_decrypted_modules={"encrypted.prx": bytes(module_bytes)},
        )

        self.assertEqual(status, 0, report)
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["counts"]["modules"], 2)
        self.assertEqual(report["counts"]["encrypted_modules"], 1)
        self.assertEqual(self.last_build_module_files["encrypted.prx"], bytes(module_bytes))
        profile = json.loads(
            (work_root / "work" / "user-data" / "experimental" / "ULUS99998" / "profile.json")
            .read_text(encoding="utf-8")
        )
        self.assertEqual([module["name"] for module in profile["manifest"]["modules"]],
                         ["encrypted.prx", "plain.elf"])
        nk_cli.validate_bringup_report(report)

    def test_invalid_user_decrypted_prx_stays_at_crypto_boundary(self):
        work_root = self.root / "invalid-decrypted-module-case"
        work_root.mkdir(parents=True)
        iso_path = work_root / "encrypted-module.iso"
        create_test_iso_with_modules(
            iso_path,
            build_plain_mips_elf(e_type=2),
            sysdir_modules={"encrypted.prx": build_psp_container()},
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic Invalid Decrypted Module",
        )

        status, report = self._run_module_fixture(
            iso_path,
            work_root,
            user_decrypted_modules={"encrypted.prx": build_psp_container()},
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["reached_stage"], "prepare_import")
        # A still-encrypted "decrypted" copy is not a usable module, and
        # and the command-line build decrypts nothing (#308).
        self.assertEqual(report["failure_class"], "GUEST_MODULE_DECRYPTION_REQUIRED")
        self.assertEqual(report["issue_numbers"], [])
        nk_cli.validate_bringup_report(report)

    def test_catalog_bringup_stages_user_decrypted_prx(self):
        work_root = self.root / "catalog-decrypted-module-case"
        work_root.mkdir(parents=True)
        module_bytes = build_synthetic_decrypted_prx()
        main_bytes = build_synthetic_iso_elf()
        iso_path = work_root / "catalog-encrypted-module.iso"
        create_test_iso_with_modules(
            iso_path,
            bytes(main_bytes),
            sysdir_modules={"encrypted.prx": build_psp_container()},
            usrdir_modules={},
            disc_id="ULUS99998",
            title="Synthetic Catalog Decrypted Module",
        )
        catalog_manifest = nk_cli.title_manifest.load_manifest(
            ROOT / "assets" / "titles" / "synthetic-title2.json"
        )
        catalog_manifest["executable"]["base"] = 0x08804000
        catalog_manifest["executable"]["entry"] = 0x08804000
        catalog_manifest["modules"] = [{
            "name": "encrypted.prx",
            "load_address": 0x08810000,
            "required": True,
            "role": "guest-prx",
            "guest_path": "disc0:/PSP_GAME/SYSDIR/encrypted.prx",
        }]
        catalog_manifest = nk_cli.title_manifest.validate_manifest(catalog_manifest)

        status, report = self._run_module_fixture(
            iso_path,
            work_root,
            user_decrypted_modules={"encrypted.prx": bytes(module_bytes)},
            catalog_manifest=catalog_manifest,
        )

        self.assertEqual(status, 0, report)
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["stages"]["prepare_import"]["status"], "PASS")
        self.assertEqual(report["stages"]["codegen"]["status"], "PASS")
        self.assertEqual(report["stages"]["build_package"]["status"], "PASS")
        staged_module = (
            work_root / "work" / "user-data" / "cache" / "bringup" /
            "ULUS99998" / "modules" / "encrypted.prx"
        )
        self.assertEqual(staged_module.read_bytes(), bytes(module_bytes))
        nk_cli.validate_bringup_report(report)

    def _archive_bringup_fixture(self, case: str):
        """A source-owned archive disc and its user manifest, as the sweep stages them."""
        from test_iso_parity import archive_title_manifest, create_archive_title_iso

        work_root = self.root / case
        work_root.mkdir(parents=True)
        iso_path = work_root / "archive.iso"
        create_archive_title_iso(iso_path, disc_id="ULUS99998", title="Synthetic Archive",
                                 executable=bytes(build_synthetic_iso_elf()))
        # No game_name, as in a typical user manifest: the package naming rule
        # (the title id) applies.
        manifest = archive_title_manifest("ULUS99998", "archive-ulus99998")
        manifest["executable"]["base"] = 0x08804000
        manifest["executable"]["entry"] = 0x08804000
        manifest["executable"]["bss_metadata_source"] = "elf"
        return work_root, iso_path, manifest

    def test_archive_disc_bringup_stages_through_the_player_and_launches_from_it(self):
        """Failing-before: bring-up never staged an archive disc's files.

        A title known only from the user's manifest, whose data ships in archives,
        had its SR_DATAROOT resolved inside the source tree, where the disc's
        data never is. Bring-up now loads the user's manifests, sets the files up
        through the player's staging transaction in its own user-data root, and
        launches with the staged data root and loose-content anchor.
        """
        from nk_core import PreparationResult

        work_root, iso_path, manifest = self._archive_bringup_fixture("archive-bringup")
        user_root = work_root / "work" / "user-data"
        staged = user_root / "games" / "ULUS99998"
        calls = []

        def stager_factory(root, *args, **kwargs):
            def stage(iso, disc_id, progress):
                calls.append((Path(root), Path(iso), disc_id))
                (staged / "xbdata").mkdir(parents=True, exist_ok=True)
                return PreparationResult(success=True, disc_id=disc_id, prepared_root=staged)
            return stage

        status, report = self._run_module_fixture(
            iso_path, work_root, user_manifest=manifest, native_stager=stager_factory,
        )

        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(report["stages"]["prepare_import"]["status"], "PASS")
        self.assertEqual(len(calls), 1)
        root, iso, disc_id = calls[0]
        self.assertEqual(root.resolve(), user_root.resolve())
        self.assertEqual(iso, iso_path.resolve())
        self.assertEqual(disc_id, "ULUS99998")
        env = self.last_launch_env
        self.assertEqual(Path(env["SR_DATAROOT"]).resolve(), (staged / "xbdata").resolve())
        # The launcher gets the native host path; MSYS2's Python prints a Path with forward slashes.
        staged_host = str(staged.resolve())
        if os.name == "nt":
            staged_host = staged_host.replace("/", "\\")
        self.assertIn(staged_host, env["SR_LOOSE_CONTENT_ROOTS"])
        nk_cli.validate_bringup_report(report)

    def test_bringup_codegen_reads_bss_from_the_disc_psp_header(self):
        """Failing-before: a psp-header manifest stopped bring-up at codegen.

        build-package reads the disc's own ~PSP header when the manifest takes
        BSS metadata from it, but bring-up's code generation did not, so such a
        title (the encrypted-executable case, with a user-supplied EBOOT.elf)
        failed with "psp_header is required" hidden behind CODEGEN_FAILED.
        Bring-up's codegen stage now runs inside the package build, through the
        same planner command as the package itself, so it is handed the disc
        header the package build resolves.
        """
        from nk_core import PreparationResult
        from test_iso_parity import archive_title_manifest, create_archive_title_iso

        work_root = self.root / "archive-psp-header"
        work_root.mkdir(parents=True)
        iso_path = work_root / "archive.iso"
        create_archive_title_iso(iso_path, disc_id="ULUS99998", title="Synthetic Archive",
                                 executable=build_psp_container())
        manifest = archive_title_manifest("ULUS99998", "archive-ulus99998")
        manifest["executable"]["base"] = 0x08804000
        manifest["executable"]["entry"] = 0x08804000
        manifest["executable"]["bss_metadata_source"] = "psp-header"
        staged = work_root / "work" / "user-data" / "games" / "ULUS99998"
        real_package_build = nk_cli.cmd_build_package
        planner_commands = []

        def stager_factory(root, *args, **kwargs):
            def stage(iso, disc_id, progress):
                (staged / "xbdata").mkdir(parents=True, exist_ok=True)
                return PreparationResult(success=True, disc_id=disc_id, prepared_root=staged)
            return stage

        def record_planner(command, **_kwargs):
            command = [str(part) for part in command]
            if not any(part.endswith("title_codegen_plan.py") for part in command):
                return subprocess.CompletedProcess(command, 0, "", "")
            planner_commands.append(command)
            # The stage succeeds; the package compile is refused so no package is needed.
            code = 0 if "--aot-stage" in command else 2
            return subprocess.CompletedProcess(command, code, "", "")

        def package_build(build_args, stage_observer=None):
            with mock.patch.object(nk_cli.subprocess, "run", side_effect=record_planner):
                return real_package_build(build_args, stage_observer=stage_observer)

        status, report = self._run_module_fixture(
            iso_path, work_root, user_manifest=manifest, native_stager=stager_factory,
            user_decrypted_eboot=bytes(build_synthetic_iso_elf()),
            package_build=package_build,
        )

        self.assertEqual(report["stages"]["codegen"]["status"], "PASS", report)
        self.assertEqual(report["stages"]["compile"]["status"], "FAIL", report)
        self.assertEqual(status, 1, report)
        stage, package = planner_commands
        self.assertIn("--aot-stage", stage)
        self.assertEqual(stage[stage.index("--output-dir") + 1],
                         str(work_root.resolve() / "work" / "codegen-stage"))
        header = Path(stage[stage.index("--psp-header") + 1])
        self.assertEqual(header.read_bytes()[:4], b"~PSP")
        # The package build is the same planner command, pointed at the stage.
        self.assertEqual(package[package.index("--psp-header") + 1], str(header))
        self.assertEqual(package[package.index("--reuse-aot-stage") + 1],
                         stage[stage.index("--output-dir") + 1])
        # Both planner runs hand Make the interpreter running this build, not whatever
        # `python` is on PATH (#3505). Windows keeps the planner's default, which resolves
        # to this interpreter through the PATH nk_cli sets there.
        expected = [] if os.name == "nt" else ["--python-command", sys.executable]
        for command in (stage, package):
            at = command.index("--python-command") if "--python-command" in command else len(command)
            self.assertEqual(command[at:at + 2], expected, command)
        nk_cli.validate_bringup_report(report)

    def test_the_planner_python_command_is_this_interpreter_off_windows_only(self):
        """#3505: off Windows the planner is handed the interpreter running the build; on
        Windows, or when Python cannot name its own interpreter, the planner keeps its default
        rather than being handed an empty command."""
        with mock.patch.object(nk_cli.sys, "executable", "/opt/python3.15/bin/python3.15"):
            with mock.patch.object(nk_cli.os, "name", "posix"):
                self.assertEqual(nk_cli._planner_python_args(),
                                 ["--python-command", "/opt/python3.15/bin/python3.15"])
            with mock.patch.object(nk_cli.os, "name", "nt"):
                self.assertEqual(nk_cli._planner_python_args(), [])
        for executable in ("", None):
            with self.subTest(executable=executable), \
                    mock.patch.object(nk_cli.sys, "executable", executable), \
                    mock.patch.object(nk_cli.os, "name", "posix"):
                self.assertEqual(nk_cli._planner_python_args(), [])

    def test_archive_disc_staging_failure_is_a_named_bringup_boundary(self):
        from nk_core import PreparationResult

        work_root, iso_path, manifest = self._archive_bringup_fixture("archive-bringup-fail")
        def stager_factory(root, *args, **kwargs):
            def stage(iso, disc_id, progress):
                return PreparationResult(
                    success=False, disc_id=disc_id, error_code="STAGE_DATA_FOLDER_MISSING",
                    error_message="[STAGE_DATA_FOLDER_MISSING] This disc image has no "
                                  "'xbdata' folder, which this game needs.",
                )
            return stage

        status, report = self._run_module_fixture(
            iso_path, work_root, user_manifest=manifest, native_stager=stager_factory,
        )

        self.assertEqual(status, 1)
        self.assertEqual(report["reached_stage"], "prepare_import")
        self.assertEqual(report["failure_class"], "DISC_FILES_STAGE_FAILED")
        self.assertEqual(report["stages"]["analyze"]["status"], "NOT_RUN")
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("could not be set up", summary)
        self.assertNotIn("xbdata", json.dumps(report))
        nk_cli.validate_bringup_report(report)

    def test_each_stage_failure_is_named_in_the_report(self):
        expected = {
            "inspect": ("INVALID_ISO", "Nakagawa couldn't read this PSP disc image."),
            "prepare_import": ("EXPERIMENTAL_IMPORT_FAILED", "Nakagawa couldn't import this game."),
            "analyze": ("ANALYZER_INTERNAL_ERROR", "The analyzer stopped on an internal error."),
            "codegen": ("CODEGEN_FAILED", "Nakagawa couldn't translate the game into C."),
            "compile": ("COMPILE_FAILED", "The game's code didn't compile."),
            "build_package": ("BUILD_PACKAGE_FAILED", "Nakagawa couldn't put the game package together."),
            "launch": ("UNSUPPORTED_INSTRUCTION", "The game used an instruction Nakagawa can't run."),
        }
        self.assertEqual(tuple(expected), nk_cli.BRINGUP_STAGES)
        for stage, (failure_class, sentence) in expected.items():
            with self.subTest(stage=stage):
                output, report = self._run_case(
                    stage,
                    launch_code=1 if stage == "launch" else 0,
                    launch_output="unsupported instruction" if stage == "launch" else "",
                )
                self.assertNotEqual(output, 0)
                self.assertEqual(report["reached_stage"], stage)
                self.assertEqual(report["failure_class"], failure_class)
                self.assertEqual(report["stages"][stage]["status"], "FAIL")
                self.assertIn(f"Bring-up stopped at {stage}: {failure_class}", self.last_stdout)
                self.assertIn(sentence, self.last_stdout)
                if stage == "analyze":
                    summary = nk_cli._bringup_human_summary(report)
                    self.assertIn("ANALYZER_INTERNAL_ERROR", summary)
                    self.assertIn("defect in Nakagawa", summary)
                    self.assertNotRegex(summary, r"#[0-9]+")
                nk_cli.validate_bringup_report(report)

    def test_analyzer_import_boundary_is_named_and_says_not_supported_yet(self):
        boundary = title_codegen_plan.PackageRouteError(
            "ANALYZER_IMPORT_NID_TABLE_MISSING",
            "synthetic import entry has no NID table",
        )
        status, report = self._run_case("analyze", analyzer_error=boundary)

        self.assertNotEqual(status, 0)
        self.assertEqual(report["reached_stage"], "analyze")
        self.assertEqual(report["failure_class"], "ANALYZER_IMPORT_NID_TABLE_MISSING")
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("ANALYZER_IMPORT_NID_TABLE_MISSING", summary)
        self.assertIn("not supported yet", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        sidecar = json.loads(
            (self.root / "analyze" / "work" / "sweep-imports.json").read_text(
                encoding="utf-8"
            )
        )
        self.assertTrue(sidecar["analyzer_diagnostic"].startswith(
            "ANALYZER_IMPORT_NID_TABLE_MISSING: PackageRouteError:"
        ))
        nk_cli.validate_bringup_report(report)

    def test_analyze_stage_route_boundaries_are_named(self):
        # The package route's analyze-stage boundaries carry their own analyzer class;
        # none of them reaches the report as ANALYZER_INTERNAL_ERROR.
        cases = {
            "PACKAGE_INVALID_ELF": "ANALYZER_ELF_INVALID",
            "PACKAGE_INVALID_IMPORT_TABLE": "ANALYZER_IMPORT_TABLE_INVALID",
            "PACKAGE_NO_EXECUTABLE_REGIONS": "ANALYZER_NO_EXECUTABLE_REGIONS",
            "PACKAGE_INPUT_MISSING": "ANALYZER_INPUT_MISSING",
            "PACKAGE_MODULE_DIR_REQUIRED": "ANALYZER_INPUT_MISSING",
        }
        for code, failure_class in cases.items():
            with self.subTest(code=code):
                boundary = title_codegen_plan.PackageRouteError(code, "synthetic analyze boundary")
                status, report = self._run_case("analyze", analyzer_error=boundary)
                self.assertNotEqual(status, 0)
                self.assertEqual(report["failure_class"], failure_class)
                self.assertIn(failure_class, nk_cli._bringup_human_summary(report))
                nk_cli.validate_bringup_report(report)

    def test_runtime_unimplemented_nid_is_reported_as_unsupported_import(self):
        status, report = self._run_case(
            "launch",
            launch_code=7,
            launch_output=(
                "HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x1)\n"
                "guest detail at 0x08800000 must not be copied to the report\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "UNSUPPORTED_IMPORT")
        self.assertEqual(report["runtime_imports"], [{
            "library": "sceSynthetic",
            "nid": "0x12345678",
            "nid_name": None,
        }])
        self.assertEqual(report["runtime_output_kind"], "UNIMPLEMENTED_IMPORT")
        self.assertEqual(report["process_exit_code"], 7)
        self.assertNotIn("08800000", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("UNSUPPORTED_IMPORT (sceSynthetic, NID 0x12345678)", summary)
        self.assertNotIn("related support is in the works", summary)
        self.assertEqual(report["issue_numbers"], [])
        self.assertNotRegex(summary, r"#[0-9]+")
        self.assertNotIn("#71", summary)
        nk_cli.validate_bringup_report(report)

    def test_saved_import_issues_follow_public_names_and_nids(self):
        # Use a name from tools/nid_corpus.json with no registered HLE handler.
        http_nid = int.from_bytes(hashlib.sha1(b"sceHttpAbortRequest").digest()[:4], "little")
        http_imports = [("sceHttp", [http_nid])]
        other_imports = [("sceSynthetic", [0x12345678])]
        missing_http = f"HLE: unimplemented nid 0x{http_nid:08x} (unknown) (thread uid 0x1)\n"
        missing_other = "HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x1)\n"

        def refusal(name, cited_issue):
            return (f"UNSUPPORTED_IMPORT: {name} detail at 0x08800000; "
                    f"the run stops here (#{cited_issue})\n")

        cases = (
            ("named-stop", [], refusal("sceNetInetInit", 4323), "sceNetInetInit", [4323]),
            ("known-nid", [], missing_http, None, [4323]),
            ("adhoc", [], refusal("sceNetAdhocctlInit", 1139), "sceNetAdhocctlInit", []),
            ("unrelated", [], refusal("sceKernelAllocMemoryBlock", 4323),
             "sceKernelAllocMemoryBlock", []),
            ("network-analysis", http_imports, refusal("sceSslInit", 308), "sceSslInit", [4323]),
            ("mixed-analysis", http_imports + other_imports, refusal("sceNetAdhocctlInit", 9999),
             "sceNetAdhocctlInit", [4323]),
            ("mixed-runtime", [], missing_http * 2 + missing_other + refusal("sceNetAdhocctlInit", 4323),
             "sceNetAdhocctlInit", [4323]),
            ("untracked", [], "UNSUPPORTED_IMPORT: sceExample unsupported; the run stops here\n", "sceExample", []),
            ("legacy-nid", [], "HLE: unknown nid\n", None, []),
            ("legacy-import", [], "HLE: unimplemented import\n", None, []),
        )
        for case, imports, output, boundary, issues in cases:
            with self.subTest(case=case):
                # Keep an import stub in the fixture even when analysis should find no gap.
                fixture_imports = imports or [("sceNetInet", [0x17943399])]
                create_test_iso_with_executables(
                    self.iso, build_module_elf([SYSLIB_EXPORT], imports=fixture_imports),
                    disc_id="ULUS99998", title="Synthetic Bring-up",
                )
                status, report = self._run_case(case, launch_code=7, launch_output=output)
                self.assertEqual(status, 1, report)
                self.assertEqual(report["stages"]["launch"]["status"], "FAIL", report["failure_class"])
                self.assertEqual(report["failure_class"], "UNSUPPORTED_IMPORT")
                self.assertEqual(report["runtime_boundary"], boundary)
                self.assertIn({"code": "EXPERIMENTAL", "status": "IN_PROGRESS", "issue_numbers": []},
                              report["preflight_checks"])
                self.assertEqual(
                    report["unsupported_imports"],
                    ([{"library": "sceHttp", "nid_name": "sceHttpAbortRequest"}] if imports else [])
                    + ([{"library": "sceSynthetic", "nid_name": None}] if case == "mixed-analysis" else []),
                )
                self.assertNotIn("08800000", json.dumps(report))
                nk_cli.validate_bringup_report(report)
                self.assertEqual(report["issue_numbers"], issues)
                self.assertEqual("related support is in the works" in nk_cli._bringup_human_summary(report),
                                 bool(issues))

    def test_missing_runtime_entry_is_named_without_reporting_address(self):
        status, report = self._run_case(
            "launch",
            launch_code=2,
            launch_output=(
                "no recompiled function at entry 0x08800000 "
                "(no title fallback entry is configured)\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "ENTRY_NOT_COMPILED")
        self.assertEqual(report["runtime_output_kind"], "ENTRY_NOT_COMPILED")
        self.assertEqual(report["process_exit_code"], 2)
        self.assertNotIn("08800000", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_empty_runtime_exit_reports_process_status(self):
        status, report = self._run_case("launch", launch_code=3)
        self.assertNotEqual(status, 0)
        self.assertEqual(report["runtime_output_kind"], "EMPTY")
        self.assertEqual(report["process_exit_code"], 3)
        self.assertIn("runtime emitted no diagnostic; exit code 3", nk_cli._bringup_human_summary(report))
        nk_cli.validate_bringup_report(report)

    def test_runtime_input_read_failure_hides_the_path(self):
        status, report = self._run_case(
            "launch",
            launch_code=2,
            launch_output="cannot open C:/synthetic/private-title.elf\n",
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "RUNTIME_INPUT_UNAVAILABLE")
        self.assertEqual(report["runtime_output_kind"], "DRIVER_INPUT_READ_FAILURE")
        self.assertNotIn("synthetic/private-title", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_runtime_trace_failure_hides_the_path(self):
        status, report = self._run_case(
            "launch",
            launch_code=2,
            launch_output="no '# init' in C:/synthetic/reference.trace\n",
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "RUNTIME_TRACE_UNAVAILABLE")
        self.assertEqual(report["runtime_output_kind"], "DRIVER_TRACE_INPUT_FAILURE")
        self.assertNotIn("reference.trace", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_runtime_unimplemented_instruction_hides_address_and_reason(self):
        status, report = self._run_case(
            "launch",
            launch_code=1,
            launch_output=(
                "sr_unimplemented: function 0x08800000: unsupported guest form\n"
                "private retail detail must not be copied to the report\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "UNSUPPORTED_INSTRUCTION")
        self.assertEqual(report["runtime_output_kind"], "UNSUPPORTED_INSTRUCTION")
        self.assertNotIn("08800000", json.dumps(report))
        self.assertNotIn("private retail detail", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_runtime_dispatch_miss_is_named_without_guest_addresses(self):
        status, report = self._run_case(
            "launch",
            launch_code=1,
            launch_output=(
                "DISPATCH_MISS_NEW[1]: target=0x08800000 caller_pc=0x08800004 "
                "ra=0x08800008 uid=0x1\n"
                "--- UNIQUE DISPATCH MISSES SUMMARY (1 entries) ---\n"
                "  target=0x08800000 pc=0x08800004 ra=0x08800008\n"
                "--- END UNIQUE DISPATCH MISSES SUMMARY ---\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "UNRESOLVED_DISPATCH_TARGET")
        self.assertEqual(report["runtime_output_kind"], "DISPATCH_MISS")
        self.assertEqual(report["issue_numbers"], [])
        self.assertNotIn("08800000", json.dumps(report))
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("unresolved dispatch target", summary)
        self.assertNotIn("related support is in the works", summary)
        self.assertNotRegex(summary, r"#[0-9]+")
        nk_cli.validate_bringup_report(report)

    def test_a_dispatch_miss_without_the_exit_summary_is_still_named(self):
        """The summary block is printed only from atexit; a run that aborts after a miss
        (or is killed) leaves only the per-miss line, which still names the miss."""
        status, report = self._run_case(
            "launch", launch_code=134,
            launch_output=(
                "DISPATCH_MISS_NEW[1]: target=0x08800000 caller_pc=0x08800004 "
                "ra=0x08800008 uid=0x1\n"
                "guest_interp: unsupported form; aborting\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["runtime_output_kind"], "DISPATCH_MISS")
        self.assertEqual(report["failure_class"], "UNRESOLVED_DISPATCH_TARGET")
        self.assertNotIn("08800000", json.dumps(report))
        nk_cli.validate_bringup_report(report)
        # A line that only begins like one is not a miss.
        self.assertEqual(nk_cli.runtime_output_kind("DISPATCH_MISS_NEW[1]: nothing\n", []), "OTHER")

    def test_a_timed_out_launch_keeps_what_its_runtime_printed(self):
        """The runtime ran until the limit: the report classifies its output, it does not
        claim the runtime never ran."""
        cases = (
            ("  SEMANTIC_BOUNDARY: target-not-executable; in the works: #308\n",
             "SEMANTIC_BOUNDARY", "target-not-executable"),
            ("DISPATCH_MISS_NEW[1]: target=0x08800000 caller_pc=0x08800004 "
             "ra=0x08800008 uid=0x1\n", "DISPATCH_MISS", None),
            ("BOOT_EVENT phase=window_ready backend=offscreen\n", "OTHER", None),
        )
        for index, (output, kind, boundary) in enumerate(cases):
            with self.subTest(kind=kind):
                status, report = self._run_case(
                    case_name=f"timeout-kind-{index}", timeout=True, launch_output=output)
                self.assertNotEqual(status, 0)
                # No frame at all: the limit stopped a game that never presented (#3382).
                self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_NO_NEW_FRAMES")
                self.assertEqual(report["time_limit"]["state"], "NO_NEW_FRAMES")
                self.assertIsNone(report["time_limit"]["seconds_since_last_frame"])
                self.assertEqual(report["time_limit"]["refusal_since_last_frame"], boundary)
                self.assertEqual(report["exit_classification"], "TIMED_OUT")
                self.assertEqual(report["runtime_output_kind"], kind)
                self.assertEqual(report["runtime_boundary"], boundary)
                self.assertEqual(report["runtime_imports"], [])
                nk_cli.validate_bringup_report(report)

    def test_a_package_the_launch_cannot_use_is_a_reported_launch_failure(self):
        """A missing executable or a damaged package.json is recorded as LAUNCH_FAILED in a
        written report, not a traceback that leaves none."""
        cases = {
            "missing-executable": {"package_executable": False},
            "missing-runtime-key": {"package_document": json.dumps(
                {"executable": {"path": "runtime.exe"}})},
            "wrong-shape": {"package_document": json.dumps(
                {"executable": {"path": "runtime.exe"}, "runtime": None})},
            "replaced-after-build": {},
        }
        # An executable path that leaves the package folder is refused before it runs, even
        # when the program it names exists (audit 2026-11-17).
        outside = self.root / "outside-runtime.exe"
        outside.write_bytes(b"synthetic program outside the package")
        for label, path in (("absolute", str(outside)),
                            ("parent", "../../../../../outside-runtime.exe")):
            cases[f"escaping-executable-{label}"] = {"package_document": json.dumps({
                "executable": {"path": path},
                "runtime": {"run_entry": "0x08800100"},
                "required_local_assets": [{"path": "data"}],
            })}
        real_stub_report = nk_cli._packaged_stub_report

        def replace_after_build(package_dir):
            # Another bring-up sharing the data folder replaced the package between the
            # build and the launch.
            stub_report = real_stub_report(package_dir)
            (package_dir / "package.json").write_text("{not json", encoding="utf-8")
            return stub_report

        for name, options in cases.items():
            with self.subTest(case=name), contextlib.ExitStack() as stack:
                if name == "replaced-after-build":
                    stack.enter_context(mock.patch.object(
                        nk_cli, "_packaged_stub_report", side_effect=replace_after_build))
                status, report = self._run_case(case_name=f"package-{name}", **options)
                self.assertEqual(status, 1)
                self.assertEqual(report["failure_class"], "LAUNCH_FAILED")
                self.assertEqual(report["stages"]["launch"]["status"], "FAIL")
                self.assertIsNone(self.last_launch_command)
                nk_cli.validate_bringup_report(report)

    def test_launch_timeout_is_a_bounded_reported_exit(self):
        status, report = self._run_case(timeout=True)
        self.assertNotEqual(status, 0)
        # Its one frame arrived at once, well inside the window (#3382).
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_PRESENTING")
        self.assertEqual(report["exit_classification"], "TIMED_OUT")
        self.assertEqual(report["stages"]["launch"]["status"], "FAIL")

    def test_a_launch_stopped_at_its_limit_counts_the_frames_it_finished(self):
        frames = "".join(
            f"BOOT_EVENT phase=frame_present backend=offscreen frame={n}\n"
            f"HOST_PRESENT_SUBMITTED f={n} buf=0x04000000 fmt=3 stride=512\n"
            for n in (1, 2, 3)
        )
        window = "BOOT_EVENT phase=window_ready backend=offscreen\n"
        # The kill lands after a frame's present event, before its submission line, and
        # again part-way through writing a line.
        for index, cut in enumerate((
                "BOOT_EVENT phase=frame_present backend=offscreen frame=4\n",
                "BOOT_EVENT phase=frame_present backend=offscreen frame=4\nHOST_PRES")):
            with self.subTest(cut=cut):
                status, report = self._run_case(
                    f"timeout-{index}", timeout=True, launch_output=window + frames + cut)
                self.assertNotEqual(status, 0)
                self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_PRESENTING")
                self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
                self.assertEqual(report["presentation"]["frame_submissions"], 3)
                nk_cli.validate_bringup_report(report)

        # A run that ended on its own keeps the strict pairing.
        report = nk_cli.new_bringup_report()
        self.assertFalse(nk_cli.set_bringup_presentation(
            report, window + frames + "BOOT_EVENT phase=frame_present backend=offscreen frame=4\n"))
        self.assertEqual(report["presentation"]["frame_submissions"], 0)

    # A runtime's frame lines, as a child process prints them (src/rt/gui.c, hle_display.c).
    _TIME_LIMIT_FRAMES = (
        "import sys, time\n"
        "def frame(n):\n"
        "    print('BOOT_EVENT phase=frame_present backend=offscreen frame=%d' % n)\n"
        "    print('HOST_PRESENT_SUBMITTED f=%d buf=0x04000000 fmt=3 stride=512' % n)\n"
        "    sys.stdout.flush()\n"
        "print('BOOT_EVENT phase=window_ready backend=offscreen', flush=True)\n"
    )

    def test_a_launch_its_time_limit_stops_while_presenting_is_named_so(self):
        """#3382: a game still presenting new frames at the limit is not a hang. The frames
        reach the bring-up over host time, as a runtime's do."""
        script = self._TIME_LIMIT_FRAMES + (
            "n = 0\n"
            "while True:\n"
            "    n += 1\n"
            "    frame(n)\n"
            "    time.sleep(0.05)\n"
        )
        status, report = self._run_case(case_name="time-limit-presenting",
                                        launch_script=script, launch_timeout=3)
        self.assertNotEqual(status, 0)
        self.assertEqual(report["exit_classification"], "TIMED_OUT")
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_PRESENTING")
        self.assertEqual(report["presentation"]["status"], "FRAME_SUBMITTED")
        self.assertGreater(report["presentation"]["frame_submissions"], 1)
        record = report["time_limit"]
        self.assertEqual(record["state"], "PRESENTING")
        self.assertEqual(record["frame_window_seconds"], 1.5)
        self.assertLessEqual(record["seconds_since_last_frame"], 1.5)
        self.assertNotIn("watchdog", record)
        nk_cli.validate_bringup_report(report)
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("still presenting new frames", summary)

    def test_a_launch_that_stopped_presenting_names_what_its_threads_waited_on(self):
        """#3382: frames stop, the runtime refuses a call and prints its no-new-frame watchdog
        record, and the limit comes later. The report names the refusal and each thread's
        wait, never the game's own object names."""
        rows = (
            "  uid=0x110 entry=0x08804000 pc=0x08804000 DORMANT    pri=32 wait_obj=0x0 wake=0 "
            "why=- in=- cb=0 wakeups=0 join=0x0 susp=0 deleted=0",
            "  uid=0x111 entry=0x088040bc pc=0x0880fbf4 WAIT_DELAY pri=32 wait_obj=0x0 "
            "wake=20085556 why=delay in=82236us cb=1 wakeups=0 join=0x0 susp=0 deleted=0",
            "    uid=0x111 waits in sceKernelDelayThreadCB; last import sceIoPollAsync -> "
            "0x80010086 (x1)",
            "  uid=0x118 entry=0x089d2048 pc=0x089c7b48 WAIT_OBJ   pri=24 wait_obj=0x117 "
            "wake=18446744073709551615 why=object in=INF cb=1 wakeups=0 join=0x0 susp=0 deleted=0",
            "    uid=0x118 waits on semaphore 0x117 'PrivateSemaName; x' count=0 max=1 in "
            "sceKernelWaitSema; last import sceKernelSignalSema -> 0x00000000 (x3)",
        )
        stalled = (
            "frame(1)\n"
            "frame(2)\n"
            "print('HLE: controlled refusal: sceUtilityLoadNetModule (NID 0x1579a159) returned "
            "0x80110001; in the works (#341)')\n"
            "print('WATCHDOG: no new frame presented for 600 vblanks (~10s) - neutral "
            "NO-NEW-FLIP observation, not by itself a hang/stall verdict')\n"
            "print('BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=600 "
            "seconds=10 ready=0 delay=1 wait=1 spin=0 running=0')\n"
            "print('WATCHDOG_DISPLAY: calls=2 immediate=2 latched=0 rejected=0')\n"
            "print('--- threads (3) cur=-1 tick=99 ---')\n"
            + "".join(f"print({row!r})\n" for row in rows)
            + "print('WATCHDOG_MPEG: put=0 getavc=0 avcdec=0 nodata=0')\n"
            "sys.stdout.flush()\n"
            "time.sleep(60)\n"
        )
        status, report = self._run_case(case_name="time-limit-stalled",
                                        launch_script=self._TIME_LIMIT_FRAMES + stalled,
                                        launch_timeout=6)
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_NO_NEW_FRAMES")
        self.assertEqual(report["presentation"]["frame_submissions"], 2)
        record = report["time_limit"]
        self.assertEqual(record["state"], "NO_NEW_FRAMES")
        # The state is decided on the exact time and the record rounds it: 3.04 s of 3.0 s reads 3.0.
        self.assertGreaterEqual(record["seconds_since_last_frame"], record["frame_window_seconds"])
        self.assertEqual(record["refusal_since_last_frame"], "sceUtilityLoadNetModule")
        self.assertEqual(record["watchdog"], {
            "no_frame_vblanks": 600, "ready": 0, "delay": 1, "wait": 1, "spin": 0,
            "running": 0, "busy_import": None, "busy_import_result": None, "busy_repeats": None,
        })
        threads = {thread["uid"]: thread for thread in record["threads"]}
        self.assertEqual(sorted(threads), ["0x110", "0x111", "0x118"])
        self.assertEqual(threads["0x111"], {
            "uid": "0x111", "state": "WAIT_DELAY", "why": "delay", "wait_forever": False,
            "waits_on": None, "blocked_in": "sceKernelDelayThreadCB",
            "last_import": "sceIoPollAsync", "last_import_result": "0x80010086",
            "last_import_repeats": 1,
        })
        self.assertEqual(threads["0x118"], {
            "uid": "0x118", "state": "WAIT_OBJ", "why": "object", "wait_forever": True,
            "waits_on": "semaphore", "blocked_in": "sceKernelWaitSema",
            "last_import": "sceKernelSignalSema", "last_import_result": "0x00000000",
            "last_import_repeats": 3,
        })
        self.assertEqual(threads["0x110"]["why"], "-")
        self.assertEqual(record["threads_omitted"], 0)
        self.assertNotIn("PrivateSemaName", json.dumps(report))
        nk_cli.validate_bringup_report(report)
        summary = nk_cli._bringup_human_summary(report)
        self.assertIn("refused sceUtilityLoadNetModule", summary)
        self.assertIn("0x118 object on a semaphore in sceKernelWaitSema", summary)
        self.assertNotIn("PrivateSemaName", summary)

    def test_a_guest_that_stops_without_a_watchdog_record_is_timed_by_the_host(self):
        """#3382: a guest that stops returning to the scheduler stops the VBLANKs the runtime's
        watchdog counts, so it prints no record. Host time still says the frames stopped."""
        script = self._TIME_LIMIT_FRAMES + "frame(1)\nframe(2)\ntime.sleep(60)\n"
        status, report = self._run_case(case_name="time-limit-silent",
                                        launch_script=script, launch_timeout=6)
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_NO_NEW_FRAMES")
        record = report["time_limit"]
        # The state is decided on the exact time and the record rounds it: 3.04 s of 3.0 s reads 3.0.
        self.assertGreaterEqual(record["seconds_since_last_frame"], record["frame_window_seconds"])
        self.assertIsNone(record["watchdog"])
        self.assertEqual(record["threads"], [])
        self.assertIsNone(record["refusal_since_last_frame"])
        nk_cli.validate_bringup_report(report)
        self.assertIn("printed no watchdog record", nk_cli._bringup_human_summary(report))

    def test_a_time_limit_record_reads_only_what_came_after_the_last_frame(self):
        """A watchdog record and a refusal from a stall the game recovered from are not the
        reason for a later one; a record that never presented reads the whole output."""
        frame = ("BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
                 "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n")
        old_stall = (
            "SEMANTIC_BOUNDARY: IO_RAW_DEVICE_OPERATION: sceIoReadAsync on raw device 'umd0:' "
            "is not supported yet (0x80010086)\n"
            "BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=600 seconds=10 "
            "ready=0 delay=1 wait=0 spin=0 running=1 busy_uid=0x111 busy_pri=32 "
            "busy_import=sceIoPollAsync busy_import_ret=0x80010086 busy_repeats=812\n"
        )
        record = nk_cli.bringup_time_limit_record(old_stall + frame, 12.0, 10.0, True)
        self.assertEqual(record["state"], "NO_NEW_FRAMES")
        self.assertIsNone(record["refusal_since_last_frame"])
        self.assertIsNone(record["watchdog"])
        record = nk_cli.bringup_time_limit_record(old_stall, None, 10.0, False)
        self.assertEqual(record["refusal_since_last_frame"], "IO_RAW_DEVICE_OPERATION")
        self.assertEqual(record["watchdog"]["busy_import"], "sceIoPollAsync")
        self.assertEqual(record["watchdog"]["busy_import_result"], "0x80010086")
        self.assertEqual(record["watchdog"]["busy_repeats"], 812)
        self.assertEqual(record["watchdog"]["running"], 1)
        self.assertIn("kept calling sceIoPollAsync, 812 time(s) in a row",
                      nk_cli._time_limit_stall_words(record))
        # A recent frame whose pairing the presentation check refused is not presenting.
        self.assertEqual(nk_cli.bringup_time_limit_record(frame, 0.1, 10.0, False)["state"],
                         "NO_NEW_FRAMES")
        self.assertEqual(nk_cli.bringup_time_limit_record(frame, 0.1, 10.0, True),
                         {"state": "PRESENTING", "frame_window_seconds": 10.0,
                          "seconds_since_last_frame": 0.1})

    def test_a_wait_on_a_uid_with_no_kernel_object_reads_as_an_unknown_object(self):
        """#3551: the runtime prints a wait on a uid no kernel object has as `on uid 0x...`;
        that is an unknown object, not a kind of object called "uid"."""
        threads, omitted = nk_cli._runtime_thread_waits([
            "--- threads (1) cur=0 tick=1 ---",
            "uid=0x117 entry=0x08804000 pc=0x08804000 WAIT_OBJ   pri=32 wait_obj=0x117 wake=0 "
            "why=object in=INF cb=0 wakeups=0 join=0x0 susp=0 deleted=0",
            "uid=0x117 waits on uid 0x117 (no kernel object has this uid) in sceKernelWaitSema; "
            "no import returned yet",
        ])
        self.assertEqual(omitted, 0)
        self.assertEqual([(t["waits_on"], t["blocked_in"]) for t in threads],
                         [("unknown object", "sceKernelWaitSema")])

    _TIME_LIMIT_FRAME_LINES = (
        "BOOT_EVENT phase=frame_present backend=offscreen frame={n}\n"
        "HOST_PRESENT_SUBMITTED f={n} buf=0x04000000 fmt=3 stride=512\n"
    )

    @staticmethod
    def _time_limit_stall(vblanks: int, import_name: str, repeats: int) -> str:
        return ("BOOT_EVENT phase=stalled observation=no_new_flip "
                f"no_frame_vblanks={vblanks} seconds=10 ready=0 delay=1 wait=0 spin=0 running=1 "
                f"busy_uid=0x111 busy_pri=32 busy_import={import_name} "
                f"busy_import_ret=0x80010086 busy_repeats={repeats}\n")

    def test_a_time_limit_record_starts_after_the_last_of_several_frames(self):
        """The game presented, stalled, recovered and presented again: the stall before the
        second frame is not the reason the launch ran out of time."""
        first, second = (self._TIME_LIMIT_FRAME_LINES.format(n=n) for n in (1, 2))
        recovered_stall = (
            "SEMANTIC_BOUNDARY: IO_RAW_DEVICE_OPERATION: sceIoReadAsync on raw device 'umd0:' "
            "is not supported yet (0x80010086)\n"
            + self._time_limit_stall(600, "sceIoPollAsync", 812)
        )
        record = nk_cli.bringup_time_limit_record(
            first + recovered_stall + second, 12.0, 10.0, True)
        self.assertEqual(record["state"], "NO_NEW_FRAMES")
        self.assertIsNone(record["refusal_since_last_frame"])
        self.assertIsNone(record["watchdog"])
        # The same stall after the second frame is the reason.
        record = nk_cli.bringup_time_limit_record(
            first + second + recovered_stall, 12.0, 10.0, True)
        self.assertEqual(record["refusal_since_last_frame"], "IO_RAW_DEVICE_OPERATION")
        self.assertEqual(record["watchdog"]["busy_import"], "sceIoPollAsync")

    def test_a_time_limit_record_names_the_last_refusal_and_watchdog_record(self):
        """Several refusals and watchdog records came after the last frame: the record names the
        latest of each, the state the game was in when the time limit stopped it."""
        output = (
            self._TIME_LIMIT_FRAME_LINES.format(n=1)
            + "SEMANTIC_BOUNDARY: IO_RAW_DEVICE_OPERATION: sceIoReadAsync on raw device 'umd0:' "
              "is not supported yet (0x80010086)\n"
            + self._time_limit_stall(600, "sceIoPollAsync", 812)
            + "HLE: controlled refusal: sceUtilityLoadNetModule (NID 0x1579a159) "
              "returned 0x80110103;\n"
            + self._time_limit_stall(1200, "sceKernelDelayThread", 1624)
        )
        record = nk_cli.bringup_time_limit_record(output, 12.0, 10.0, True)
        self.assertEqual(record["state"], "NO_NEW_FRAMES")
        self.assertEqual(record["refusal_since_last_frame"], "sceUtilityLoadNetModule")
        self.assertEqual(record["watchdog"]["no_frame_vblanks"], 1200)
        self.assertEqual(record["watchdog"]["busy_import"], "sceKernelDelayThread")
        self.assertEqual(record["watchdog"]["busy_repeats"], 1624)

    @staticmethod
    def _time_limit_thread_row(uid: int, why: str = "object", deadline: str = "INF") -> str:
        state = "WAIT_DELAY" if why == "delay" else "WAIT_OBJ"
        return (f"  uid=0x{uid:x} entry=0x08804000 pc=0x08804000 {state}   pri=32 wait_obj=0x0 "
                f"wake=0 why={why} in={deadline} cb=0 wakeups=0 join=0x0 susp=0 deleted=0\n")

    def test_a_frame_exactly_one_window_old_is_still_presenting(self):
        """The window is the last `window_seconds` of the launch, its far end included."""
        frame = self._TIME_LIMIT_FRAME_LINES.format(n=1)
        self.assertEqual(nk_cli.bringup_time_limit_record(frame, 10.0, 10.0, True)["state"],
                         "PRESENTING")
        self.assertEqual(nk_cli.bringup_time_limit_record(frame, 10.05, 10.0, True)["state"],
                         "NO_NEW_FRAMES")

    def test_a_busy_import_that_is_not_an_import_name_is_left_out(self):
        """The watchdog's busy import is kept only when it reads as an import's name or NID:
        anything else is not named, nor its result or repeat count."""
        stall = self._time_limit_stall(600, "Private'Name", 812)
        record = nk_cli.bringup_time_limit_record(stall, None, 10.0, False)
        self.assertEqual(record["watchdog"]["no_frame_vblanks"], 600)
        self.assertIsNone(record["watchdog"]["busy_import"])
        self.assertIsNone(record["watchdog"]["busy_import_result"])
        self.assertIsNone(record["watchdog"]["busy_repeats"])
        self.assertNotIn("Private", json.dumps(record))

    def test_a_time_limit_record_keeps_the_first_sixteen_threads_and_counts_the_rest(self):
        table = ("--- threads (17) cur=-1 tick=99 ---\n"
                 + "".join(self._time_limit_thread_row(0x100 + n) for n in range(17)))
        record = nk_cli.bringup_time_limit_record(
            self._time_limit_stall(600, "sceKernelDelayThread", 1) + table, None, 10.0, False)
        self.assertEqual([thread["uid"] for thread in record["threads"]],
                         [f"0x{0x100 + n:x}" for n in range(nk_cli.BRINGUP_TIME_LIMIT_THREADS_MAX)])
        self.assertEqual(record["threads_omitted"], 17 - nk_cli.BRINGUP_TIME_LIMIT_THREADS_MAX)

    def test_a_thread_table_ends_at_its_first_line_that_is_not_its_own(self):
        """The table's rows, their detail lines and its `live` register lines belong to it; the
        first other line ends it, and a row-shaped line after that is not one of its threads."""
        output = (self._time_limit_stall(600, "sceKernelDelayThread", 1)
                  + "--- threads (1) cur=0 tick=99 ---\n"
                  + "  live uid=0x110 pc=0x08804000 ra=0x08804008 sp=0x09ff0000 a0=0x00000000 "
                    "a1=0x00000000 a2=0x00000000 a3=0x00000000\n"
                  + self._time_limit_thread_row(0x110)
                  + "WATCHDOG_MPEG: put=0 getavc=0 avcdec=0 nodata=0\n"
                  + self._time_limit_thread_row(0x200))
        record = nk_cli.bringup_time_limit_record(output, None, 10.0, False)
        self.assertEqual([thread["uid"] for thread in record["threads"]], ["0x110"])
        self.assertEqual(record["threads_omitted"], 0)

    def test_a_time_limit_summary_names_four_waits_says_which_are_timed_and_counts_the_rest(self):
        table = ("--- threads (6) cur=-1 tick=99 ---\n"
                 + self._time_limit_thread_row(0x110, why="-", deadline="-")
                 + self._time_limit_thread_row(0x111, why="delay", deadline="82236us")
                 + "".join(self._time_limit_thread_row(0x112 + n) for n in range(4)))
        record = nk_cli.bringup_time_limit_record(
            self._time_limit_stall(600, "sceKernelDelayThread", 1) + table, None, 10.0, False)
        words = nk_cli._time_limit_stall_words(record)
        self.assertIn("; waiting: 0x111 delay (timed); 0x112 object; 0x113 object; "
                      "0x114 object; 1 more", words)
        self.assertNotIn("0x115", words)
        self.assertNotIn("0x110", words)

    def test_a_watchdog_record_whose_table_lists_no_waiting_thread_says_so(self):
        table = ("--- threads (1) cur=0 tick=99 ---\n"
                 + self._time_limit_thread_row(0x110, why="-", deadline="-"))
        record = nk_cli.bringup_time_limit_record(
            self._time_limit_stall(600, "sceKernelDelayThread", 1) + table, None, 10.0, False)
        self.assertTrue(nk_cli._time_limit_stall_words(record).endswith(
            "; the runtime's thread table lists no waiting thread"))

    def test_every_kind_of_runtime_refusal_is_named_after_the_last_frame(self):
        """Each line the runtime prints when it refuses an operation or reaches a boundary names
        it, as a time-limit record reads them."""
        cases = (
            ("MPEG_CONTRACT: scePsmfPlayerStart: the stream's video is not decoded yet\n",
             "scePsmfPlayerStart"),
            ("GUEST_MODULE_BOUNDARY: libfont-init the translated module stops here\n",
             "libfont-init"),
            ("UNSUPPORTED_IMPORT: sceKernelAllocMemoryBlock placement kind 1 is not supported "
             "yet; the run stops here (#308)\n", "sceKernelAllocMemoryBlock"),
            ("LIBFONT_STARTUP_UNAVAILABLE: the translated libfont image was refused at load; "
             "the run stops at libfont-startup-unavailable\n", "LIBFONT_STARTUP_UNAVAILABLE"),
        )
        for line, name in cases:
            with self.subTest(name=name):
                output = self._TIME_LIMIT_FRAME_LINES.format(n=1) + line
                record = nk_cli.bringup_time_limit_record(output, 12.0, 10.0, True)
                self.assertEqual(record["refusal_since_last_frame"], name)

    def test_the_launch_output_pump_times_frame_submissions_alone(self):
        """Only a checked frame-submission line moves the last frame's time: the lines after it
        do not."""
        lines = [self._TIME_LIMIT_FRAME_LINES.format(n=1).splitlines(keepends=True)[1],
                 "WATCHDOG: no new frame presented for 600 vblanks\n",
                 "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=9 stride=512\n"]
        ticks = iter(range(100, 200))
        pump = nk_cli._LaunchOutputPump(io.StringIO("".join(lines)), clock=lambda: next(ticks))
        self.assertEqual(pump.finish(), "".join(lines))
        self.assertEqual(pump.last_frame_at, 100)

    def test_launch_output_pump_bounds_hostile_runtime_text_before_finish(self):
        """Guest-controlled output is bounded while it is read, not only when the log is written."""
        text = "OUTPUT-HEAD\n" + ("synthetic guest text\n" * 1000) + "OUTPUT-TAIL\n"

        with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", 512):
            pump = nk_cli._LaunchOutputPump(io.StringIO(text))
            output = pump.finish()

        self.assertLessEqual(len(output.encode("utf-8")), 512)
        self.assertTrue(output.startswith("OUTPUT-HEAD\n"))
        self.assertTrue(output.endswith("OUTPUT-TAIL\n"))
        self.assertIn("bytes elided", output)

    def test_bringup_classifies_runtime_events_elided_from_the_log(self):
        noise = "ordinary runtime text\n" * 100
        events = (
            self._CLEAN_END_FRAMES
            + "HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x117)\n"
            + "SEMANTIC_BOUNDARY: TEST_BOUNDARY; synthetic runtime stop.\n"
            + self._time_limit_stall(600, "sceIoPollAsync", 812)
            + "--- threads (1) cur=0 tick=1 ---\n"
            + self._time_limit_thread_row(0x117)
        )
        pump_type = nk_cli._LaunchOutputPump

        def start_pump(stream):
            return pump_type(stream, clock=lambda: nk_cli.time.monotonic() - 20.0)

        with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", 512), \
                mock.patch.object(nk_cli, "_LaunchOutputPump", side_effect=start_pump):
            status, report = self._run_case(timeout=True, launch_output=noise + events + noise)

        self.assertEqual(status, 1)
        log = self.root / "success" / "work" / nk_cli.BRINGUP_LAUNCH_LOG_NAME
        self.assertLessEqual(log.stat().st_size, 512)
        self.assertNotIn("TEST_BOUNDARY", log.read_text(encoding="utf-8"))
        self.assertEqual(report["presentation"]["frame_submissions"], 1)
        self.assertEqual(report["runtime_output_kind"], "UNIMPLEMENTED_IMPORT")
        self.assertEqual(report["runtime_imports"][0]["nid"], "0x12345678")
        self.assertEqual(report["runtime_boundary"], "TEST_BOUNDARY")
        self.assertEqual(report["time_limit"]["refusal_since_last_frame"], "TEST_BOUNDARY")
        self.assertEqual(report["time_limit"]["watchdog"]["busy_repeats"], 812)
        self.assertEqual(report["time_limit"]["threads"][0]["uid"], "0x117")

    # Every line a classifier of the launch output knows (#3644), each kind in more than one
    # form where the forms read differently.
    _DIGEST_MARKER_LINES = (
        "BOOT_EVENT phase=window_ready backend=offscreen",
        "BOOT_EVENT phase=window_ready backend=vulkan",
        "BOOT_EVENT phase=window_ready backend=private-sink",
        "BOOT_EVENT phase=frame_present backend=offscreen frame=1",
        "BOOT_EVENT phase=frame_present backend=offscreen frame=2 t_ns=1234",
        "BOOT_EVENT phase=frame_present backend=offscreen frame=x",
        "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512",
        "HOST_PRESENT_SUBMITTED f=2 buf=0x04000000 fmt=9 stride=512",
        "HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x117)",
        "HLE: unimplemented nid 0x12345678 (sceSyntheticCall) (thread uid 0x117)",
        "HLE: unimplemented nid 0xABCDEF01 (unknown) (thread uid 0x118)",
        "DISPATCH_MISS_NEW[1]: target=0x08801234 from=0x08800000",
        "--- UNIQUE DISPATCH MISSES SUMMARY (1 entries) ---",
        "unsupported instruction at 0x08800000",
        "codegen: AOT-GAP at 0x08800010",
        "sr_unimplemented: function 0x08800020: opcode",
        "no recompiled function at entry 0x08800100",
        "invalid read_file params",
        "cannot open runtime_image.bin",
        "not an ELF or truncated header",
        "image guest span invalid: 0x0",
        "no '# init' in trace.txt",
        "usage: driver image",
        "=== PSP RECOMPILER CRASH REPORT ===",
        "SEMANTIC_BOUNDARY: IO_RAW_DEVICE_OPERATION: sceIoReadAsync on raw device 'umd0:'",
        "UNSUPPORTED_IMPORT: sceKernelAllocMemoryBlock placement kind 1; the run stops here (#308)",
        "LIBFONT_STARTUP_UNAVAILABLE: refused at load; the run stops at libfont-startup-unavailable",
        "HLE: controlled refusal: sceUtilityLoadNetModule (NID 0x1579a159) returned 0x80110103;",
        "GUEST_MODULE_BOUNDARY: libfont-init the translated module stops here",
        "MPEG_CONTRACT: scePsmfPlayerStart: the stream's video is not decoded yet",
        "SDL: no available video device",
        "Video driver dummy",
        "an unknown NID was called",
        "Unimplemented import sceSynthetic",
        "BOOT_EVENT phase=exit_at_vblank vblanks=600 (SR_EXIT_AT_VBLANK=600)   ",
        "GAMELOG: Guest requested exit (sceKernelExitGame()) uid=0x111",
        "GUEST_THREADS_ENDED: every thread ended",
        "GUEST_THREADS_ASLEEP: nothing can wake a thread",
        "  CODE_CAPTURE: wrote code_capture_08800000_1234567890abcdef.nkcap [0x0,0x20)",
        "CODE_CAPTURE: already holds code_capture_08800040_fedcba0987654321.nkcap [0x40,0x60)",
        "BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=600 seconds=10 ready=0 "
        "delay=1 wait=0 spin=0 running=1 busy_uid=0x111 busy_pri=32 busy_import=sceIoPollAsync "
        "busy_import_ret=0x80010086 busy_repeats=812",
        "BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=1200 seconds=20 "
        "ready=0 delay=1 wait=1 spin=0",
        "WATCHDOG_MPEG: put=0 getavc=0 avcdec=0 nodata=0",
        "--- threads (2) cur=-1 tick=99 ---",
        "  uid=0x110 entry=0x08804000 pc=0x08804000 WAIT_OBJ   pri=32 wait_obj=0x0 wake=0 why=object "
        "in=INF cb=0",
        "    uid=0x110 waits on sema 0x4 in sceKernelWaitSema; last import sceKernelWaitSema -> "
        "0x00000000 (x3)",
        "  live uid=0x110 pc=0x08804000 ra=0x08804008 sp=0x09ff0000 a0=0x00000000",
        "  uid=0x111 entry=0x08804000 pc=0x08804000 WAIT_DELAY   pri=32 wait_obj=0x0 wake=0 "
        "why=delay in=82236us cb=0",
        "ordinary runtime text",
        "   ",
        "",
    )
    _DIGEST_IMPORTS = [{"nid": "0x12345678", "library": "sceSynthetic"}]
    _DIGEST_LOG_LIMIT = 4096

    def _classified(self, output, stopped, *, timing=None):
        """What the bring-up reads from one launch output, by the functions that read it."""
        report = {}
        presented = nk_cli.set_bringup_presentation(report, output, stopped=stopped)
        rows = nk_cli._runtime_import_rows(output, self._DIGEST_IMPORTS)
        folded = output.casefold()
        return {
            "presentation": (presented, report["presentation"]),
            # Rows of one NID are in the set order of _runtime_import_rows, whatever reads them.
            "imports": sorted(rows, key=lambda row: (row["nid"], row["nid_name"] or "")),
            "kind": nk_cli.runtime_output_kind(output, rows),
            "stop": nk_cli.runtime_stop(output),
            "budget": nk_cli._runtime_run_budget_ended(output),
            "guest_end": nk_cli._runtime_guest_end(output),
            "words": [word in folded for word in (
                "unknown nid", "unimplemented import", "unsupported instruction", "aot-gap")],
            "capture": nk_cli._bringup_capture_stop(output),
        }

    def _assert_digest_reads_as_the_whole_output(self, text, label):
        """The pump's digest gives each classification the whole output gives, the log is the
        whole output's bounded log, and frame submissions are timed as the whole output's."""
        ticks = iter(range(1, 1 << 30))
        with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", self._DIGEST_LOG_LIMIT):
            pump = nk_cli._LaunchOutputPump(io.StringIO(text), clock=lambda: next(ticks))
            pump.finish()
        digest = pump.digest
        submissions = [index for index, line in enumerate(io.StringIO(text), 1)
                       if nk_cli._HOST_PRESENT_SUBMITTED.fullmatch(line.strip())]
        timed = list(range(1, len(submissions) + 1))
        self.assertEqual(pump.last_frame_at, timed[-1] if timed else None, label)
        self.assertEqual(digest.log_bytes(),
                         nk_cli._bounded_launch_output(text, self._DIGEST_LOG_LIMIT), label)
        self.assertEqual(
            nk_cli.bringup_time_limit_record(digest.time_limit_output(), 12.0, 10.0, False),
            nk_cli.bringup_time_limit_record(text, 12.0, 10.0, False), label)
        output = digest.output()
        for stopped in (False, True):
            expected = self._classified(text, stopped)
            actual = self._classified(output, stopped)
            report = {}
            actual["presentation"] = (digest.set_presentation(report, stopped=stopped),
                                      report["presentation"])
            self.assertEqual(actual, expected, f"{label} stopped={stopped}")

    def test_launch_output_digest_classifies_as_the_whole_output(self):
        """#3644: the bring-up reads what the pump keeps, not the whole output; every reading it
        makes is the whole output's, for every marker alone, every ordered pair, shuffles with
        noise and other line ends, long lines and a long launch."""
        import random
        markers = self._DIGEST_MARKER_LINES
        cases = []
        for line in markers:
            cases += [(line, f"alone {line!r}"), (line + "\n", f"alone ended {line!r}")]
        for first in markers:
            for second in markers:
                if first != second:
                    cases.append((f"{first}\n{second}", f"pair {first!r} {second!r}"))
        ends = ("\n", "\n", "\n", "\r\n", "\x0c\n", "\r", "\u2028", "\x85\n", " \n")
        for seed in range(60):
            chosen = random.Random(seed)
            lines = list(markers) * chosen.choice((1, 2))
            chosen.shuffle(lines)
            lines = lines[:chosen.randrange(1, len(lines) + 1)]
            noisy = []
            for line in lines:
                noisy += ["ordinary runtime text"] * chosen.randrange(3)
                noisy.append(line)
            text = "".join(line + chosen.choice(ends) for line in noisy)
            cases.append((text if chosen.random() < 0.5 else text.rstrip("\n"), f"shuffle {seed}"))
        long_noise = "x" * 3000 + " " + "y" * 9000
        cases += [
            (long_noise + "\n" + markers[0] + "\n", "long noise"),
            ("a" * 5000 + " aot-gap " + "b" * 5000 + "\n", "long line marker in the middle"),
            ("a" * 5000 + "=== PSP RECOMPILER CRASH REPORT ===" + "b" * 5000, "long crash banner"),
            ("c" * 6000 + "  CODE_CAPTURE: wrote code_capture_08800000_1234567890abcdef.nkcap "
             + "d" * 6000 + "\n" + markers[39] + "\n", "long line capture then a later one"),
            (markers[39] + "\n" + "c" * 6000 + " CODE_CAPTURE: wrote "
             "code_capture_08800080_0000000000000001.nkcap " + "d" * 6000, "long line capture last"),
            ("LIBFONT_STARTUP_UNAVAILABLE: " + "detail " * 2000 + "the run stops at libfont-x\n",
             "long named stop"),
            ("UNSUPPORTED_IMPORT: sceX " + "z" * 9000 + "; the run stops here (#308)\n",
             "long import stop"),
            ("cannot open " + "p" * 9000 + "\n", "long driver path"),
            ("HOST_PRESENT_SUBMITTED " + "f" * 9000 + "\n", "long malformed submission"),
            (markers[3] + "\n" + markers[6] + "\n" + markers[42] + "\n" + "w" * 9000 + "\n"
             + markers[43] + "\n", "long line in the watchdog window"),
            ("\x0c" + markers[34] + "\n", "budget line after a form feed"),
            ("x" * 4096, "a line exactly at the read size"),
            ("x" * 4097 + "\n" + markers[24], "a line one past the read size"),
            # Split across the first two reads of a long line (4097 characters each), and past
            # both its kept head and tail: found only through the carry between reads.
            ("x" * 4090 + "Unsupported instruction at 0x08804000" + "y" * 3000 + "\n",
             "long line folded marker across two reads"),
            ("x" * 4085 + "=== PSP RECOMPILER CRASH REPORT ===" + "y" * 3000 + "\n",
             "long line crash banner across two reads"),
            ("x" * 4080 + "CODE_CAPTURE: wrote code_capture_0880a000_0123456789abcdef.nkcap "
             + "y" * 6000 + "\n", "long line capture across two reads"),
            ("x" * 8190 + "aot-gap" + "y" * 3000 + "\n", "long line marker across the second read"),
            # Whitespace alone, longer than one read: still a blank line.
            (" " * 5000 + "\n", "long blank line"),
            ("\t" * 9000, "long blank line, unended"),
            (" " * 5000 + "\n" + "\t" * 9000 + "\n", "two long blank lines"),
            # A marker in the first read, then only blank reads: not a blank line (third review:
            # deciding "blank" from the last read alone made this EMPTY).
            ("Unsupported instruction at 0x08804000" + " " * 9000 + "\n",
             "long line marker then a blank remainder"),
        ]
        rounds = []
        for index in range(4000):
            rounds.append(f"ordinary runtime text {index} \u00e9\u4e2d")
            if index % 97 == 0:
                rounds.append(markers[index % len(markers)])
        cases.append(("\n".join(rounds) + "\n", "long launch"))
        for text, label in cases:
            with self.subTest(label=label[:120]):
                self._assert_digest_reads_as_the_whole_output(text, label[:120])

    def test_the_digest_keeps_runtime_output_kinds_in_their_order(self):
        """runtime_output_kind names the first kind of its order that the output holds, wherever
        each line is: read whole and read from the pump's digest (#3644)."""
        order = (
            ("UNIMPLEMENTED_IMPORT", "HLE: unimplemented nid 0x12345678 (unknown) (thread uid 0x117)"),
            ("DISPATCH_MISS", "DISPATCH_MISS_NEW[1]: target=0x08801234 from=0x08800000"),
            ("UNSUPPORTED_INSTRUCTION", "codegen: AOT-GAP at 0x08800010"),
            ("ENTRY_NOT_COMPILED", "no recompiled function at entry 0x08800100"),
            ("DRIVER_INPUT_READ_FAILURE", "cannot open runtime_image.bin"),
            ("DRIVER_ELF_REJECTION", "not an ELF or truncated header"),
            ("DRIVER_TRACE_INPUT_FAILURE", "no '# init' in trace.txt"),
            ("DRIVER_ARGUMENT_FAILURE", "usage: driver image"),
            ("NATIVE_CRASH_REPORT", "=== PSP RECOMPILER CRASH REPORT ==="),
            ("SEMANTIC_BOUNDARY", "SEMANTIC_BOUNDARY: IO_RAW_DEVICE_OPERATION: raw device"),
            ("VIDEO_UNAVAILABLE", "SDL: no available video device"),
            ("OTHER", "ordinary runtime text"),
        )
        for high in range(len(order)):
            for low in range(high + 1, len(order)):
                for lines in ((order[high][1], order[low][1]), (order[low][1], order[high][1])):
                    text = "\n".join(lines) + "\n"
                    with self.subTest(lines=lines):
                        pump = nk_cli._LaunchOutputPump(io.StringIO(text))
                        pump.finish()
                        for output in (text, pump.digest.output()):
                            rows = nk_cli._runtime_import_rows(output, [])
                            self.assertEqual(nk_cli.runtime_output_kind(output, rows),
                                             order[high][0])

    class _GeneratedOutput:
        """A runtime's output made as it is read, so the test holds none of it."""

        def __init__(self, rounds, round_text):
            self._rounds = rounds
            self._round_text = round_text
            self._index = 0
            self._buffer = ""
            self.total_bytes = 0

        def readline(self, size=-1):
            while "\n" not in self._buffer and self._index < self._rounds:
                self._buffer += self._round_text(self._index)
                self._index += 1
            end = self._buffer.find("\n") + 1 or len(self._buffer)
            if size >= 0:
                end = min(end, size)
            line, self._buffer = self._buffer[:end], self._buffer[end:]
            self.total_bytes += len(line.encode("utf-8"))
            return line

        def close(self):
            pass

    @staticmethod
    def _chatty_round(index):
        frame = (f"BOOT_EVENT phase=frame_present backend=offscreen frame={index}\n"
                 f"HOST_PRESENT_SUBMITTED f={index} buf=0x04000000 fmt=3 stride=512\n")
        stall = ("BOOT_EVENT phase=stalled observation=no_new_flip no_frame_vblanks=600 seconds=10 "
                 "ready=0 delay=1 wait=0 spin=0\n--- threads (9) cur=-1 tick=99 ---\n")
        # Every 600th round's table is far longer than any runtime's.
        rows = 3000 if index % 600 == 599 else 9
        table = "".join(f"  uid=0x{index:x}{row:04x} entry=0x08804000 pc=0x08804000 WAIT_OBJ   "
                        "pri=32 wait_obj=0x0 wake=0 why=object in=INF cb=0\n" for row in range(rows))
        return (frame + f"HLE: unimplemented nid 0x{index:08x} (unknown) (thread uid 0x117)\n"
                + f"SEMANTIC_BOUNDARY: BOUNDARY_{index:05d}; synthetic\n"
                + f"CODE_CAPTURE: wrote code_capture_{index:08x}_1234567890abcdef.nkcap \n"
                + stall + table + "z" * 5000 + f" aot-gap {index}\n"
                + "ordinary runtime text\n" * 20)

    def _pump_generated(self, rounds):
        stream = self._GeneratedOutput(rounds, self._chatty_round)
        with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", self._DIGEST_LOG_LIMIT), \
                mock.patch.object(nk_cli, "_LAUNCH_IMPORT_RECORDS_MAX", 100):
            pump = nk_cli._LaunchOutputPump(stream)
            log = pump.finish(timeout=600)
        return pump, stream, log

    def test_launch_output_pump_keeps_a_bounded_part_however_long_the_launch(self):
        """#3644: what the pump keeps stops growing with the output: the digest's lines, the
        watchdog table, the unknown-NID records and the log's head and tail are each bounded,
        and the log names every byte it dropped."""
        import tracemalloc
        retained = []
        for rounds in (600, 1200):
            tracemalloc.start()
            try:
                pump, stream, log = self._pump_generated(rounds)
                _current, peak = tracemalloc.get_traced_memory()
            finally:
                tracemalloc.stop()
            with self.subTest(rounds=rounds):
                # Each round prints about 6.8 KB, so the whole output is 4 or 8 MB, of which the
                # pump held less than 2 MiB at any time.
                self.assertGreater(stream.total_bytes, rounds * 6500)
                self.assertLess(peak, 2 * 1024 * 1024)
                # The log is the output's head and tail, and names every byte it dropped.
                self.assertLessEqual(len(log.encode("utf-8")), self._DIGEST_LOG_LIMIT)
                kept = self._DIGEST_LOG_LIMIT - 128
                self.assertIn("[... %d bytes elided to keep the launch log bounded ...]"
                              % (stream.total_bytes - kept), log)
                digest = pump.digest
                self.assertIsNotNone(pump.last_frame_at)
                self.assertEqual(digest._imports, 100)
                self.assertLess(len(digest.output()), 64 * 1024)
                # The last round's table is cut at the limit: its stall record, header and rows.
                self.assertEqual(len(digest._watchdog), 2 + nk_cli._LAUNCH_THREAD_TABLE_LINES_MAX)
                self.assertLessEqual(len(digest._log_head), self._DIGEST_LOG_LIMIT)
                self.assertLess(len(digest._log_tail),
                                2 * self._DIGEST_LOG_LIMIT + 4 * (nk_cli._LAUNCH_LINE_MAX_CHARS + 1))
                self.assertEqual(digest.output().count("CODE_CAPTURE"), 1)
                self.assertIn(f"BOUNDARY_{rounds - 1:05d};", digest.output())
            retained.append((digest.retained_chars(), len(digest._lines)))
        # Twice the output, held in the same space: past the import records' limit nothing grows.
        self.assertEqual(retained[0], retained[1])

    def test_the_log_tail_costs_bytes_not_objects_on_tiny_lines(self):
        """#3644: a runtime printing two-byte lines makes one read per line; the log's tail
        holds their bytes, not an object per read, so it stays near twice its byte limit."""
        import tracemalloc
        limit = 64 * 1024
        stream = self._GeneratedOutput(256 * 1024, lambda _index: "a\n")
        tracemalloc.start()
        try:
            with mock.patch.object(nk_cli, "BRINGUP_LAUNCH_LOG_MAX_BYTES", limit):
                pump = nk_cli._LaunchOutputPump(stream)
                log = pump.finish(timeout=600)
            _current, peak = tracemalloc.get_traced_memory()
        finally:
            tracemalloc.stop()
        self.assertEqual(stream.total_bytes, 512 * 1024)
        self.assertLessEqual(len(pump.digest._log_tail), 2 * limit)
        # The head, the tail and the log made from them take under 6 times the limit; an object
        # per read held the last 64 KiB as 32768 objects, more than 1 MiB.
        self.assertLess(peak, 8 * limit)
        self.assertLessEqual(len(log.encode("utf-8")), limit)
        self.assertTrue(log.endswith("a\na\n"), log[-8:])
        self.assertIn("[... %d bytes elided to keep the launch log bounded ...]"
                      % (512 * 1024 - (limit - 128)), log)

    def test_frames_the_presentation_check_refuses_do_not_make_a_launch_presenting(self):
        """#3382: submission lines that keep arriving without their present events are not
        presented frames, so the limit names the launch as no longer presenting."""
        script = self._TIME_LIMIT_FRAMES + (
            "n = 0\n"
            "while True:\n"
            "    n += 1\n"
            "    print('HOST_PRESENT_SUBMITTED f=%d buf=0x04000000 fmt=3 stride=512' % n)\n"
            "    sys.stdout.flush()\n"
            "    time.sleep(0.05)\n"
        )
        status, report = self._run_case(case_name="time-limit-unpaired",
                                        launch_script=script, launch_timeout=3)
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "LAUNCH_TIMEOUT_NO_NEW_FRAMES")
        self.assertEqual(report["time_limit"]["state"], "NO_NEW_FRAMES")
        self.assertLessEqual(report["time_limit"]["seconds_since_last_frame"],
                             report["time_limit"]["frame_window_seconds"])

    def test_a_named_runtime_stop_is_its_own_failure_and_names_the_boundary(self):
        cases = (
            ("SEMANTIC_BOUNDARY: AOT_RETURN_TARGET_MISMATCH: linked call at 0x08800000 resumed at "
             "0x08800008 but its guest jr $ra target was 0x08800100; stopping before the AOT "
             "continuation\n", "RUNTIME_SEMANTIC_BOUNDARY", "AOT_RETURN_TARGET_MISMATCH"),
            ("  SEMANTIC_BOUNDARY: target-not-executable; in the works: #308\n",
             "RUNTIME_SEMANTIC_BOUNDARY", "target-not-executable"),
            ("LIBFONT_STARTUP_UNAVAILABLE: the translated libfont image was refused at load; "
             "translated guest libfont startup is not supported yet on this route; refusing to "
             "synthesize readiness, so the run stops at libfont-startup-unavailable\n",
             "RUNTIME_SEMANTIC_BOUNDARY", "LIBFONT_STARTUP_UNAVAILABLE"),
            ("UNSUPPORTED_IMPORT: sceKernelAllocMemoryBlock placement kind 1 is not supported "
             "yet; the run stops here\n", "UNSUPPORTED_IMPORT", "sceKernelAllocMemoryBlock"),
        )
        for index, (output, failure, boundary) in enumerate(cases):
            with self.subTest(boundary=boundary):
                status, report = self._run_case(
                    f"stop-{index}", launch_code=1,
                    launch_output="GE: unhandled command 0xf7 (unknown) data=0x000000\n" + output,
                )
                self.assertNotEqual(status, 0)
                self.assertEqual(report["failure_class"], failure)
                self.assertEqual(report["runtime_output_kind"], "SEMANTIC_BOUNDARY")
                self.assertEqual(report["runtime_boundary"], boundary)
                self.assertEqual(report["issue_numbers"], [])
                self.assertNotIn("08800000", json.dumps(report))
                summary = nk_cli._bringup_human_summary(report)
                self.assertIn(boundary, summary)
                self.assertIn("not supported yet", summary)
                self.assertNotRegex(summary, r"#[0-9]+")
                nk_cli.validate_bringup_report(report)

    def test_a_dispatch_miss_keeps_its_class_and_records_the_stop_after_it(self):
        status, report = self._run_case(
            "launch", launch_code=1,
            launch_output=(
                "DISPATCH_MISS_NEW[1]: target=0x08800000 caller_pc=0x08800004 ra=0x08800008 uid=0x1\n"
                "  SEMANTIC_BOUNDARY: incomplete-executable-span; in the works: #308\n"
                "--- UNIQUE DISPATCH MISSES SUMMARY (1 entries) ---\n"
                "  target=0x08800000 pc=0x08800004 ra=0x08800008\n"
                "--- END UNIQUE DISPATCH MISSES SUMMARY ---\n"
            ),
        )
        self.assertNotEqual(status, 0)
        self.assertEqual(report["failure_class"], "UNRESOLVED_DISPATCH_TARGET")
        self.assertEqual(report["runtime_output_kind"], "DISPATCH_MISS")
        self.assertEqual(report["runtime_boundary"], "incomplete-executable-span")
        nk_cli.validate_bringup_report(report)

    def test_the_last_named_stop_is_the_one_reported(self):
        self.assertIsNone(nk_cli.runtime_stop("ordinary output\nthe run stops here\n"))
        self.assertEqual(nk_cli.runtime_stop(
            "SEMANTIC_BOUNDARY: VRAM_DEPTH_STRIDE_UNSUPPORTED; depth stride is not supported yet.\n"
            "VTIMER_HANDLER: fn=0x08800000 uid=0x10 has no nested guest-call frame; "
            "the run stops here\n"),
            ("BOUNDARY", "VTIMER_HANDLER"))

    def test_an_adhocctl_handler_fault_is_a_named_boundary(self):
        # The exact line src/rt/hle_network.c prints when a sceNetAdhocctl handler faults on the
        # library's thread (hle_thread_selftest checks the runtime prints it).
        line = ("SEMANTIC_BOUNDARY: adhocctl-handler-fault; handler 0x089e0100 (id 0, event 1) "
                "faulted at 0x089e0100 on the ad hoc control thread; the run stops here\n")
        self.assertEqual(nk_cli.runtime_stop(line), ("BOUNDARY", "adhocctl-handler-fault"))
        self.assertEqual(nk_cli.runtime_output_kind(line, []), "SEMANTIC_BOUNDARY")
        # The form it replaced carries no code the classifier can name.
        old = ("SEMANTIC_BOUNDARY: sceNetAdhocctl handler 0x089e0100 (id 0, event 1) faulted at "
               "0x089e0100 on the ad hoc control thread; the run stops here\n")
        self.assertIsNone(nk_cli.runtime_stop(old))
        self.assertEqual(nk_cli.runtime_output_kind(old, []), "OTHER")

    def test_report_schema_rejects_unwhitelisted_and_address_shaped_values(self):
        report = nk_cli._new_bringup_report()
        report["guest_pc"] = "0x08800000"
        with self.assertRaisesRegex(ValueError, "guest_pc.*not allowed"):
            nk_cli.validate_bringup_report(report)
        report = nk_cli._new_bringup_report()
        report["unsupported_imports"] = [{"library": "sceKernel", "nid_name": "0x08800000"}]
        with self.assertRaises(ValueError):
            nk_cli.validate_bringup_report(report)

    def test_report_schema_is_read_once_and_reports_the_violating_path(self):
        nk_cli.validate_bringup_report(nk_cli._new_bringup_report())
        original = nk_cli.BRINGUP_SCHEMA_PATH
        nk_cli.BRINGUP_SCHEMA_PATH = Path(tempfile.gettempdir()) / "nk-cli-missing-bringup-schema.json"
        try:
            nk_cli.validate_bringup_report(nk_cli._new_bringup_report())
            nk_cli._minimal_valid_bringup_report(nk_cli._new_bringup_report())
        finally:
            nk_cli.BRINGUP_SCHEMA_PATH = original
        bad = nk_cli._new_bringup_report()
        bad["reached_stage"] = "no such stage"
        with self.assertRaisesRegex(ValueError, r"^report\.reached_stage: expected one of"):
            nk_cli.validate_bringup_report(bad)

    def test_illegal_opcode_key_never_crashes_the_route_or_loses_the_report(self):
        status, report = self._run_case(unsupported_opcodes={"REGIMM-OTHER": 1})
        self.assertNotEqual(status, 0)
        nk_cli.validate_bringup_report(report)
        self.assertEqual(report["reached_stage"], "launch")
        self.assertEqual(report["counts"]["unsupported_opcodes"], {})
        self.assertTrue(
            all(stage["status"] == "PASS" for stage in report["stages"].values())
        )


def _synthetic_capture(target: int) -> tuple[str, bytes]:
    """A synthetic code capture at ``target`` (made-up words, no game bytes) and the name the
    runtime gives those bytes, which the build's capture check requires (#4010)."""
    import code_capture

    capture = code_capture.Capture(load=target, target=target, pc=target, ra=0,
                                   data=(0x03E00008).to_bytes(4, "little") + bytes(4))
    return code_capture.capture_file_name(capture), code_capture.capture_bytes(capture)


class TestBringupCaptureRounds(unittest.TestCase):
    """The bring-up's code-capture rounds (#1933), on synthetic captures with the package build
    and the launch faked: no game, PSP or network."""

    CAPTURE_A, CAPTURE_A_BYTES = _synthetic_capture(0x08A10000)
    CAPTURE_B, CAPTURE_B_BYTES = _synthetic_capture(0x08A20000)
    CAPTURE_BYTES = {CAPTURE_A: CAPTURE_A_BYTES, CAPTURE_B: CAPTURE_B_BYTES}

    setUp = TestSanitizedBringup.setUp

    def _run(self, launches, *, capture_rounds=None, case_root=None, before_build=None):
        """Run cmd_bringup with one entry of ``launches`` per launch: None runs to a presented
        frame; ("wrote" | "already holds" | "names", NAME) stops at capture NAME, writing it to
        the run's SR_CODE_CAPTURE folder unless it says "names" (a capture it did not write).
        ``before_build(capture_dir)`` runs as each package build starts, after the round's own
        capture check."""
        if case_root is None:
            case_root = self.root / f"case-{len(list(self.root.iterdir()))}"
        self.case_root = case_root
        report_path = case_root / "bringup.json"
        args = argparse.Namespace(
            iso=str(self.iso), work_dir=str(case_root / "work"), report=str(report_path),
            launch_timeout=1, instruction_trace=False,
            private_sweep_import_report=str(case_root / "work" / "sweep-imports.json"),
        )
        if capture_rounds is not None:
            args.capture_rounds = capture_rounds
        self.build_user_args = []
        self.launch_envs = []
        pending = list(launches)

        def fake_package_build(build_args, stage_observer=None):
            if before_build is not None:
                before_build(build_args.user_data_root / "cache" / "bringup" / "ULUS99998"
                             / "captures")
            # The package build's own capture step (its preflight) and codegen arguments: the
            # set bring-up hands over, or else the title's folder read again.
            build = argparse.Namespace(args=build_args, disc_id="ULUS99998",
                                       reporter=argparse.Namespace(log=lambda _text: None))
            captures = nk_cli._package_code_captures(build, build_args.user_data_root)
            with nk_cli._code_captures_in_codegen_args(captures):
                args = os.environ.get("CODEGEN_USER_ARGS")
                listing = Path(args.removeprefix("--code-capture-list=")) if args else None
                self.build_user_args.append(listing.read_text(encoding="utf-8").splitlines() if listing else None)
            stage_observer("codegen", "START", 0)
            stage_observer("codegen", "PASS", 3)
            build_args.aot_stage_result = {"status": "REUSED", "reason": "NONE"}
            stage_observer("compile", "PASS", 3)
            package_dir = build_args.user_data_root / "packages" / "ULUS99998"
            package_dir.mkdir(parents=True, exist_ok=True)
            (package_dir / "runtime.exe").write_bytes(b"synthetic runtime marker")
            (package_dir / "runtime_image.bin").write_bytes(b"synthetic runtime image")
            (package_dir / "package.json").write_text(json.dumps({
                "executable": {"path": "runtime.exe"},
                "cache": {"codegen_options": {"code_captures": len(captures)}},
                "runtime": {"run_entry": "0x08800100"},
            }), encoding="utf-8")
            stage_observer("build_package", "PASS", 2)
            return 0

        class FakeProcess:
            def __init__(self, returncode, output):
                self.returncode = returncode
                self.output = output
                self.stdout = io.StringIO(output)

            def wait(self, timeout=None):
                return self.returncode

            def kill(self):
                self.returncode = -9

        def fake_popen(command, **kwargs):
            env = dict(kwargs.get("env", {}))
            self.launch_envs.append(env)
            Path(env["SR_FLIGHT_OUTPUT"]).write_text(json.dumps({
                "recorder": {"dropped": 0},
                "events": [{"class": "hle", "kind": 1, "arg0": 0x289D82FE}],
            }), encoding="utf-8")
            step = pending.pop(0)
            if step is None:
                return FakeProcess(0, (
                    "BOOT_EVENT phase=window_ready backend=offscreen\n"
                    "BOOT_EVENT phase=frame_present backend=offscreen frame=1\n"
                    "HOST_PRESENT_SUBMITTED f=1 buf=0x04000000 fmt=3 stride=512\n"
                ))
            verb, name = step
            if verb != "names":
                (Path(env["SR_CODE_CAPTURE"]) / name).write_bytes(self.CAPTURE_BYTES[name])
            target = name.split("_")[2]
            return FakeProcess(1, (
                f"DISPATCH_STOP reason=target-not-executable target=0x{target}\n"
                f"  CODE_CAPTURE: {'wrote' if verb == 'names' else verb} {name} "
                f"[0x{target},0x{target}) target=0x{target}; translate it with "
                "tools/code_capture.py (#1933)\n"
            ))

        printed = []
        completed = subprocess.CompletedProcess(["synthetic-codegen"], 0, "", "")
        with contextlib.ExitStack() as stack:
            stack.enter_context(mock.patch.object(nk_cli.subprocess, "run", return_value=completed))
            stack.enter_context(mock.patch.object(nk_cli.subprocess, "Popen", side_effect=fake_popen))
            stack.enter_context(mock.patch.object(
                nk_cli, "cmd_build_package", side_effect=fake_package_build
            ))
            stack.enter_context(mock.patch.dict(os.environ, {}, clear=False))
            os.environ.pop("CODEGEN_USER_ARGS", None)
            os.environ.pop("SR_CODE_CAPTURE", None)
            stack.enter_context(mock.patch(
                "builtins.print", side_effect=lambda *a, **_k: printed.append(" ".join(map(str, a)))
            ))
            status = nk_cli.cmd_bringup(args)
            self.assertNotIn("CODEGEN_USER_ARGS", os.environ, "the rounds restore the variable")
        self.assertEqual(pending, [], "every planned launch ran")
        self.printed = "\n".join(printed)
        self.capture_dir = case_root / "work" / "user-data" / "cache" / "bringup" / "ULUS99998" / "captures"
        report = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(report)
        return status, report

    def _translated(self, build_index):
        return self.build_user_args[build_index] or []

    def test_a_run_without_a_capture_takes_one_round_unchanged(self):
        status, report = self._run([None])
        self.assertEqual(status, 0, report)
        self.assertEqual(report["failure_class"], "NONE")
        self.assertEqual(len(self.launch_envs), 1)
        self.assertEqual(self.build_user_args, [None])
        self.assertFalse(report["seeded"])
        self.assertNotIn("code_capture", report)
        self.assertNotIn("Code capture rounds", self.printed)
        # The run is told the title's capture folder, beside its bring-up cache.
        self.assertEqual(Path(self.launch_envs[0]["SR_CODE_CAPTURE"]), self.capture_dir)
        self.assertTrue(self.capture_dir.is_dir())

    def test_a_new_capture_is_translated_by_a_second_round(self):
        status, report = self._run([("wrote", self.CAPTURE_A), None])
        self.assertTrue(report["seeded"])
        self.assertEqual(status, 0, report)
        self.assertEqual(len(self.launch_envs), 2)
        self.assertEqual(self._translated(0), [])
        self.assertEqual(self._translated(1), [(self.capture_dir / self.CAPTURE_A).as_posix()])
        self.assertEqual(report["failure_class"], "NONE")
        capture = report["code_capture"]
        self.assertEqual(capture["round_limit"], nk_cli.BRINGUP_CAPTURE_ROUNDS_DEFAULT)
        self.assertEqual(capture["stop"], "NONE")
        self.assertEqual([(row["round"], row["captures_translated"], row["outcome"])
                          for row in capture["rounds"]],
                         [(1, 0, "NEW_CAPTURE"), (2, 1, "NO_CAPTURE_STOP")])
        self.assertNotEqual(capture["rounds"][0]["failure_class"], "NONE")
        self.assertEqual(capture["rounds"][1]["failure_class"], "NONE")
        self.assertIn("round 1: translated 0 capture(s); the run stopped at a new capture",
                      self.printed)
        self.assertIn("round 2: translated 1 capture(s); the run did not stop at a capture",
                      self.printed)
        # The public report names no capture: its name carries a guest address and a hash.
        self.assertNotIn("code_capture_", json.dumps(report))

    def test_a_capture_left_by_an_earlier_run_is_translated_in_the_first_round(self):
        status, report = self._run([("wrote", self.CAPTURE_A), None])
        self.assertEqual(status, 0, report)
        # A second bring-up into the same data folder (or after a player run wrote the
        # capture) translates it from the start and launches once.
        status, report = self._run([None], case_root=self.case_root)
        self.assertEqual(status, 0, report)
        self.assertEqual(len(self.launch_envs), 1)
        self.assertEqual(self._translated(0), [(self.capture_dir / self.CAPTURE_A).as_posix()])
        self.assertEqual(report["code_capture"], {
            "round_limit": nk_cli.BRINGUP_CAPTURE_ROUNDS_DEFAULT,
            "stop": "NONE",
            "rounds": [{"round": 1, "captures_translated": 1, "outcome": "NO_CAPTURE_STOP",
                        "failure_class": "NONE"}],
        })

    def test_the_round_limit_is_a_named_non_zero_stop(self):
        status, report = self._run([("wrote", self.CAPTURE_A), ("wrote", self.CAPTURE_B)],
                                   capture_rounds=2)
        self.assertEqual(status, 1)
        self.assertEqual(len(self.launch_envs), 2)
        self.assertEqual(report["code_capture"]["stop"], "BRINGUP_CAPTURE_BOUND")
        self.assertEqual(report["code_capture"]["round_limit"], 2)
        self.assertEqual([row["outcome"] for row in report["code_capture"]["rounds"]],
                         ["NEW_CAPTURE", "NEW_CAPTURE"])
        self.assertNotEqual(report["failure_class"], "NONE")
        self.assertIn(f"BRINGUP_CAPTURE_BOUND: 2 rounds reached; last capture {self.CAPTURE_B}",
                      self.printed)

    def test_a_capture_its_own_build_translated_is_a_named_stop_not_a_loop(self):
        status, report = self._run([("wrote", self.CAPTURE_A), ("already holds", self.CAPTURE_A)])
        self.assertEqual(status, 1)
        self.assertEqual(len(self.launch_envs), 2)
        self.assertEqual(self._translated(1), [(self.capture_dir / self.CAPTURE_A).as_posix()])
        self.assertEqual(report["code_capture"]["stop"], "BRINGUP_CAPTURE_NOT_BOUND")
        self.assertEqual([row["outcome"] for row in report["code_capture"]["rounds"]],
                         ["NEW_CAPTURE", "CAPTURE_ALREADY_TRANSLATED"])
        self.assertIn(f"BRINGUP_CAPTURE_NOT_BOUND: round 2 stopped at {self.CAPTURE_A}, which "
                      "its build translated; the translation did not bind", self.printed)

    def test_a_capture_the_folder_does_not_hold_is_a_named_stop(self):
        status, report = self._run([("names", self.CAPTURE_A)])
        self.assertEqual(status, 1)
        self.assertEqual(len(self.launch_envs), 1)
        self.assertEqual(report["code_capture"]["stop"], "BRINGUP_CAPTURE_MISSING")
        self.assertIn("BRINGUP_CAPTURE_MISSING: round 1 stopped at", self.printed)

    def test_a_capture_folder_needs_no_short_name(self):
        case_root = self.root / "data $x & # 雪" / "case"
        with mock.patch.object(title_codegen_plan, "_windows_short_path", return_value=None):
            status, report = self._run([("wrote", self.CAPTURE_A), None], case_root=case_root)
        self.assertEqual(status, 0, report)
        self.assertEqual(self._translated(1), [(self.capture_dir / self.CAPTURE_A).as_posix()])

    def test_a_damaged_capture_is_a_named_codegen_failure_not_a_build(self):
        """Bring-up checks its captures with the player's build rule (#4010): a file that does
        not hold the bytes its name records is refused by name before any build."""
        case_root = self.root / "damaged-case"
        capture_dir = case_root / "work" / "user-data" / "cache" / "bringup" / "ULUS99998" / "captures"
        capture_dir.mkdir(parents=True)
        (capture_dir / self.CAPTURE_A).write_bytes(self.CAPTURE_B_BYTES)
        status, report = self._run([], case_root=case_root)
        self.assertEqual(status, 1)
        self.assertEqual(self.build_user_args, [], "no build ran")
        self.assertEqual(self.launch_envs, [])
        self.assertEqual(report["failure_class"], "CODEGEN_FAILED")
        self.assertEqual(report["stages"]["codegen"]["status"], "FAIL")
        self.assertIn(f"PACKAGE_CODE_CAPTURE_INVALID: Recorded code capture {self.CAPTURE_A} does "
                      "not hold the bytes its name records", self.printed)

    def test_a_rounds_build_translates_the_set_the_round_checked_and_reported(self):
        """Bring-up hands its round's checked captures to the package build (#4010), so the
        build translates the set the round's report counts, even when the folder gains a
        capture after the round's check."""
        def capture_arrives(folder):
            folder.mkdir(parents=True, exist_ok=True)
            (folder / self.CAPTURE_B).write_bytes(self.CAPTURE_B_BYTES)

        status, report = self._run([None], before_build=capture_arrives)
        self.assertEqual(status, 0, report)
        self.assertEqual(self.build_user_args, [None],
                         "the build translates the round's checked set (none), not the folder")
        self.assertTrue((self.capture_dir / self.CAPTURE_B).is_file())
        self.assertNotIn("code_capture", report)

    def test_the_round_limit_option_is_checked(self):
        self.assertEqual(nk_cli._capture_rounds_argument("3"), 3)
        for value in ("0", str(nk_cli.BRINGUP_CAPTURE_ROUNDS_MAX + 1), "two"):
            with self.assertRaises(argparse.ArgumentTypeError):
                nk_cli._capture_rounds_argument(value)

    def test_a_launch_timeout_outside_its_range_is_refused_not_clamped(self):
        # It used to run 600 as 120 and 0 as 1 without a word (audit 2026-11-17).
        for value in ("0", "-5", str(nk_cli.BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS + 1), "600"):
            argv = ["nk_cli.py", "bringup", "x.iso", "--launch-timeout", value]
            with self.subTest(value=value), mock.patch.object(sys, "argv", argv):
                with mock.patch("sys.stderr", new_callable=io.StringIO) as stderr:
                    with self.assertRaises(SystemExit) as raised:
                        nk_cli.main()
                self.assertEqual(raised.exception.code, 2)
                self.assertIn(f"must be 1..{nk_cli.BRINGUP_LAUNCH_TIMEOUT_MAX_SECONDS}", stderr.getvalue())
        self.assertEqual(nk_cli._launch_timeout_argument("120"), 120)


class TestBringupReportOpcodeNames(unittest.TestCase):
    """A bring-up report must always land, with schema-legal opcode keys.

    The library sweep classifies a title from that report, so a report rejected by
    its own schema hides the stage and class the run reached.  The
    ``counts.unsupported_opcodes`` keys come from analyzer opcode identities, and
    some identities (``regimm-other``) carry characters the schema's
    ``^[A-Z][A-Z0-9_.]*$`` key pattern forbids.
    """

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="nk-bringup-opcodes-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)

    def _key_pattern(self) -> str:
        schema: object = json.loads(nk_cli.BRINGUP_SCHEMA_PATH.read_text(encoding="utf-8"))
        assert isinstance(schema, dict)
        properties = schema.get("properties")
        assert isinstance(properties, dict)
        counts = properties.get("counts")
        assert isinstance(counts, dict)
        count_properties = counts.get("properties")
        assert isinstance(count_properties, dict)
        unsupported = count_properties.get("unsupported_opcodes")
        assert isinstance(unsupported, dict)
        property_names = unsupported.get("propertyNames")
        assert isinstance(property_names, dict)
        pattern = property_names.get("pattern")
        assert isinstance(pattern, str)
        return pattern

    def test_every_cfg_opcode_identity_normalizes_to_a_schema_legal_name(self):
        pattern = self._key_pattern()
        names = set()
        for op in range(64):
            rs_values = range(32) if op in (0x11, 0x12) else range(1)
            for rs in rs_values:
                for rt in range(32):
                    for funct in range(64):
                        word = (op << 26) | (rs << 21) | (rt << 16) | funct
                        mnemonic = analyze._cfg_opcode_identity(word)["mnemonic"]
                        name = nk_cli._opcode_identity_report_name(mnemonic)
                        if re.fullmatch(pattern, name) is None:
                            self.fail(
                                f"opcode identity {mnemonic!r} reports as {name!r}, "
                                f"which is outside {pattern}"
                            )
                        names.add(name)
        self.assertIn("REGIMM_OTHER", names)
        self.assertIn("OP_3F", names)

    def test_regimm_other_opcode_word_produces_a_valid_report(self):
        word = 0x041F0000  # REGIMM with an unhandled rt: identity "regimm-other"

        class FakeElf:
            def read_at_vaddr(self, address, size):
                return word.to_bytes(4, "little")

        sources = [{
            "name": "executable region",
            "ranges": [(0x08800000, 0x08800040)],
            "elf": FakeElf(),
        }]
        stubs = self.root / "synthetic_recomp_stubs.txt"
        stubs.write_text("08800000 unsupported opcode at 0x08800004\n", encoding="ascii")

        counts = nk_cli._count_unsupported_opcodes(stubs, sources)
        self.assertEqual(counts, {"REGIMM_OTHER": 1})

        report = nk_cli._new_bringup_report()
        report["counts"]["unsupported_opcodes"] = counts
        report_path = self.root / "bringup.json"
        self.assertTrue(nk_cli._write_bringup_report(report, report_path))
        written = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(written)
        self.assertEqual(written["counts"]["unsupported_opcodes"], {"REGIMM_OTHER": 1})

    def test_forced_schema_violation_still_writes_a_valid_minimal_report(self):
        report = nk_cli._new_bringup_report()
        report["counts"]["functions"] = 4
        report["counts"]["unsupported_opcodes"] = {"REGIMM-OTHER": 1}
        nk_cli._fail_bringup(report, "codegen", "CODEGEN_FAILED", [4323], 12)
        report_path = self.root / "schema-invalid.json"
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            written = nk_cli._write_bringup_report(report, report_path)

        self.assertFalse(written)
        message = stdout.getvalue()
        self.assertIn("REPORT_SCHEMA_INVALID", message)
        self.assertIn("report.counts.unsupported_opcodes property name", message)
        payload = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(payload)
        self.assertEqual(payload["reached_stage"], "codegen")
        self.assertEqual(payload["stages"]["codegen"], {"status": "FAIL", "duration_ms": 12})
        self.assertEqual(payload["failure_class"], "CODEGEN_FAILED")
        self.assertEqual(payload["issue_numbers"], [4323])

    def test_each_stage_has_its_own_fallback(self):
        expected = {
            "inspect": "INVALID_ISO",
            "prepare_import": "EXPERIMENTAL_IMPORT_FAILED",
            "analyze": "ANALYZER_INTERNAL_ERROR",
            "codegen": "CODEGEN_FAILED",
            "compile": "COMPILE_FAILED",
            "build_package": "BUILD_PACKAGE_FAILED",
            "launch": "LAUNCH_FAILED",
        }
        self.assertEqual(set(expected), set(nk_cli.BRINGUP_STAGES))
        self.assertEqual(nk_cli._STAGE_FAILURE_CLASS, expected)
        for stage, failure in expected.items():
            with self.subTest(stage=stage):
                report = nk_cli.new_bringup_report()
                nk_cli._fail_bringup(report, stage, "SYNTHETIC_UNREPRESENTABLE_CLASS")
                minimal = nk_cli._minimal_valid_bringup_report(report)
                nk_cli.validate_bringup_report(minimal)
                self.assertEqual(minimal["failure_class"], failure)

    def test_every_report_failure_has_an_explanation(self):
        schema = json.loads(nk_cli.BRINGUP_SCHEMA_PATH.read_text(encoding="utf-8"))
        codes = json.loads((ROOT / "assets/failure_codes.json").read_text(encoding="utf-8"))
        for failure in schema["properties"]["failure_class"]["enum"]:
            if failure == "NONE":
                continue
            with self.subTest(failure=failure):
                stage = codes["report_stages"][codes["codes"][failure]["stage"]]
                report = nk_cli.new_bringup_report()
                nk_cli._fail_bringup(report, stage, failure)
                if stage == "launch":
                    report["process_exit_code"] = 1
                if failure == "RUNTIME_SEMANTIC_BOUNDARY":
                    report["runtime_boundary"] = "LIBFONT_STARTUP_UNAVAILABLE"
                summary = nk_cli._bringup_human_summary(report)
                prefix = f"Bring-up stopped at {stage}: "
                self.assertTrue(summary.startswith(prefix), summary)
                words = summary.removeprefix(prefix).removeprefix(failure)
                self.assertRegex(words, r"[a-z]+ [a-z]+ [a-z]+.*\.$", summary)

    def test_specific_stop_keeps_its_own_explanation(self):
        for failure, fields, detail in (
            ("UNSUPPORTED_IMPORT", {"runtime_boundary": "sceExample"}, "sceExample was called"),
            ("UNSUPPORTED_IMPORT", {"runtime_imports": [
                {"library": "sceExample", "nid": "0x12345678", "nid_name": None}
            ]}, "sceExample, NID 0x12345678"),
            ("LAUNCH_FAILED", {"runtime_output_kind": "EMPTY"}, "runtime emitted no diagnostic"),
            ("LAUNCH_FAILED", {"runtime_output_kind": "OTHER"}, "runtime output did not match"),
        ):
            with self.subTest(detail=detail):
                report = nk_cli.new_bringup_report()
                nk_cli._fail_bringup(report, "launch", failure)
                report["process_exit_code"] = 3
                report.update(fields)
                summary = nk_cli._bringup_human_summary(report)
                self.assertIn(detail, summary)
                self.assertTrue(summary.endswith(")."), summary)

    def test_unknown_failure_class_is_named_and_replaced_by_a_stage_class(self):
        report = nk_cli._new_bringup_report()
        nk_cli._fail_bringup(report, "launch", "SYNTHETIC_UNREPRESENTABLE_CLASS", [297], 5)
        report_path = self.root / "unknown-class.json"
        stdout = io.StringIO()
        with contextlib.redirect_stdout(stdout):
            written = nk_cli._write_bringup_report(report, report_path)

        self.assertFalse(written)
        self.assertIn("REPORT_SCHEMA_INVALID", stdout.getvalue())
        self.assertIn("SYNTHETIC_UNREPRESENTABLE_CLASS", stdout.getvalue())
        payload = json.loads(report_path.read_text(encoding="utf-8"))
        nk_cli.validate_bringup_report(payload)
        self.assertEqual(payload["reached_stage"], "launch")
        self.assertEqual(payload["stages"]["launch"]["status"], "FAIL")
        self.assertEqual(payload["failure_class"], "LAUNCH_FAILED")


class TestProductStatusCopy(unittest.TestCase):
    """Product status copy must match what the shipped build actually does.

    The player builds runtime packages from the library (#465/#469) and the
    clean-room public PGF reader landed in #474, closing #349, so wizard,
    checklist and completion-manifest text that still described those as
    missing was a false product claim. A boundary that really is unavailable
    stays named with its tracking issue: encrypted executables the built-in
    tables cannot decrypt (#308).
    """

    def _source(self, relative: str) -> str:
        return (ROOT / relative).read_text(encoding="utf-8")

    def _assert_ui_copy(self, screen: str, draw: str, key: str, expected: str,
                        english: dict[str, str]) -> None:
        self.assertRegex(screen, draw + rf"\s*NK_UI_STR\({key}\)\s*,")
        self.assertEqual(english[key], f'"{expected}"')

    def test_about_screen_carries_the_licence_and_no_endorsement_notice(self):
        # The launcher's notices page (Settings > Third-party notices) and its About page. The
        # licence words are the maintainer's (2026-11-19): the program is GNU GPL version 3,
        # since two included parts are version 3 only; its own code also allows later versions.
        english = launcher_english_catalog(ROOT)
        settings = launcher_c_source(ROOT / "src/player/ui/scr_settings.c")
        notices = settings.split("case PLAYER_UI_SETTINGS_PAGE_NOTICES:", 1)[1].split("\n    case ", 1)[0]
        self._assert_ui_copy(
            notices, r"\bnk_ui_text_role\(ui,\s*FLOW_ID_LEAD,", "SETTINGS_NOTICES_LICENCE_SUMMARY",
            "Nakagawa Recomp is free software under the GNU GPL version 3. Its own "
            "code also allows later versions; see LICENSE and NOTICE.md. Not "
            "affiliated with or endorsed by Sony Interactive Entertainment; "
            "PlayStation and PSP are its trademarks.", english,
        )
        about = launcher_c_source(ROOT / "src/player/ui/scr_about.c")
        self._assert_ui_copy(
            about, r"\bnk_ui_text_role\(ui,\s*ABOUT_ID_LEAD,", "ABOUT_INTRO",
            "A new, recompiled life for your PSP games.", english,
        )
        self._assert_ui_copy(
            about, r"\bnk_ui_text_role\(ui,\s*0x50000201u,", "ABOUT_LICENCE_VERSION",
            "GNU GPL version 3", english,
        )
        self._assert_ui_copy(
            about, r"\bnk_ui_text_role\(ui,\s*0x50000202u,", "ABOUT_LICENCE_SUMMARY",
            "Free and open source. Third-party parts keep their own licenses. "
            "Read the license, notices and credits in Third-party notices.", english,
        )
        self._assert_ui_copy(
            about, r"\bnk_ui_text_role\(ui,\s*ABOUT_ID_NOTICE,", "ABOUT_TRADEMARK_NOTICE",
            "Not affiliated with or endorsed by Sony Interactive Entertainment. "
            "PSP is a trademark of its owner. No game data is included.", english,
        )

    def test_first_start_choices(self):
        english = launcher_english_catalog(ROOT)
        self.assertEqual(english.get("WELCOME_HEADING"), '"Welcome to Nakagawa"')
        welcome = launcher_c_source(ROOT / "src/player/ui/scr_welcome.c")
        for key in ("WELCOME_HEADING", "ABOUT_INTRO", "WELCOME_ADD", "WELCOME_DEMO", "WELCOME_LOOK"):
            self.assertIn(f"NK_UI_STR({key})", welcome)

    def test_wizard_states_the_open_boundaries(self):
        wizard = launcher_c_source(ROOT / "src/player/ui/scr_wizard.c")
        english = launcher_english_catalog(ROOT)
        # The disc card explains what happens to a picked file and a local disc.
        disc = launcher_c_source(ROOT / "src/player/ui/scr_disc.c")
        for key in ("DISC_PRIVACY_NOTE", "DISC_COPY_NOTE", "DISC_COPY_NOTE_FORMAT"):
            self.assertIn(f"NK_UI_STR({key})", disc)
            self.assertIn("Nothing is uploaded.", english[key])
        for key in ("ABOUT_INTRO", "WIZARD_CHOOSE_DISC_INTRO"):
            with self.subTest(key=key):
                self.assertNotIn("never uploads", english[key])
                self.assertNotIn("only the build tools", english[key])
        wizard_copy = re.sub(r"\bNK_UI_STR\((\w+)\)", lambda match: english[match[1]], wizard)
        self.assertNotIn("key file", wizard_copy)
        self.assertNotIn("or create runtime packages", wizard_copy)
        self.assertNotIn("draw_issue_links", wizard_copy)

    def test_library_checklist_points_at_the_library_package_builder(self):
        inspect = self._source("tools/nk_core/iso_inspect.py")
        self.assertIn("build it from the library.", inspect)

    def test_public_build_limits_report_the_font_reader_as_available(self):
        cli_source = self._source("tools/nk_cli.py")
        self.assertIn(
            "Fonts: import your own PSP fonts; the public PGF reader is "
            "available for supported inputs.",
            cli_source,
        )
        self.assertNotIn("PGD-protected data: unavailable", cli_source)
        report_source = self._source("tools/title_codegen_plan.py")
        self.assertIn(
            "fonts: import your own PSP fonts; the public PGF reader is "
            "available for supported inputs",
            report_source,
        )
        self.assertNotIn("PGD-protected data: unavailable", report_source)
        self.assertNotIn("public font reader in the works (#349)", report_source)


# The display-smoke VRAM capture check judges the capture run on its own trace (#2200).
# generate.py vramdump runs the fixture twice: once for a reference first frame and once with
# SR_VRAMDUMP asking for the first eight vblanks. Which vblank a run presents first is not pinned
# (on the host clock it moved with machine load), so the second run is not required to present the
# vblank the first one did; it must still prove that what it dumped was a presented frame.


def _vramdump_output(presented, passed=(), failed=(), extra=""):
    lines = [f"HOST_PRESENT_SUBMITTED f={vblank} buf=0x04000000 fmt=3 stride=512"
             for vblank in presented]
    lines += [f"VRAMDUMP vblank={vblank} PASS" for vblank in passed]
    lines += [f"VRAMDUMP vblank={vblank} FAIL (see diagnostic above)" for vblank in failed]
    return "\n".join(lines) + extra


class DisplaySmokeFirstFrameSidecarTests(unittest.TestCase):
    """first_frame_vram_sidecar proves the first presented vblank's own VRAM capture (#2200)."""

    WIDTH, HEIGHT, STRIDE = 480, 272, display_generator.STRIDE

    def setUp(self):
        self._temp = tempfile.TemporaryDirectory()
        self.addCleanup(self._temp.cleanup)
        self.dir = Path(self._temp.name)
        self.rgb = bytes((x * 7 + y * 3) & 0xFF for y in range(self.HEIGHT)
                         for x in range(self.WIDTH) for _ in range(3))

    def _write(self, vblank, *, rgb=None, stride=None, addr=None):
        """vram_<vblank>.json + .bin holding ``rgb`` (the expected picture by default)."""
        rgb = self.rgb if rgb is None else rgb
        raw = bytearray(self.STRIDE * 4 * self.HEIGHT)
        for y in range(self.HEIGHT):
            for x in range(self.WIDTH):
                at = (y * self.STRIDE + x) * 4
                src = (y * self.WIDTH + x) * 3
                raw[at:at + 3] = rgb[src:src + 3]
                raw[at + 3] = 255
        (self.dir / f"vram_{vblank}.bin").write_bytes(raw)
        (self.dir / f"vram_{vblank}.json").write_text(json.dumps({
            "display_framebuffer": {
                "addr": addr or f"0x{display_generator.FRAMEBUFFER:08x}",
                "stride": self.STRIDE if stride is None else stride,
                "format_code": display_generator.PIXEL_FORMAT,
            },
            "vram": {"image_file": f"vram_{vblank}.bin"},
        }), encoding="utf-8")

    def _differing(self):
        changed = bytearray(self.rgb)
        changed[(100 * self.WIDTH + 200) * 3 + 1] ^= 0x40
        return bytes(changed)

    def check(self, first, passes):
        return display_generator.first_frame_vram_sidecar(self.dir, first, passes, self.rgb)

    def test_the_first_presented_vblanks_matching_sidecar_is_returned(self):
        self._write(3)
        self._write(5, rgb=self._differing())
        self.assertEqual(self.check(3, 2), self.dir / "vram_3.json")

    def test_another_vblanks_matching_sidecar_does_not_stand_in(self):
        # The old check accepted any sidecar that matched; here only vblank 5 does.
        self._write(3, rgb=self._differing())
        self._write(5)
        with self.assertRaisesRegex(RuntimeError, "first presented vblank 3 .*does not match"):
            self.check(3, 2)

    def test_one_differing_pixel_in_the_first_sidecar_is_refused(self):
        self._write(2, rgb=self._differing())
        with self.assertRaisesRegex(RuntimeError, "does not match the offscreen presented PPM at row 100"):
            self.check(2, 1)

    def test_a_sidecar_count_that_differs_from_the_reported_passes_is_refused(self):
        self._write(2)
        self._write(3)
        with self.assertRaisesRegex(RuntimeError, "3 vblanks reported PASS but 2 VRAM sidecars"):
            self.check(2, 3)
        with self.assertRaisesRegex(RuntimeError, "1 vblanks reported PASS but 2 VRAM sidecars"):
            self.check(2, 1)

    def test_a_first_vblank_without_a_sidecar_is_refused(self):
        self._write(4)
        with self.assertRaisesRegex(RuntimeError, "first presented vblank 2 has no VRAM sidecar"):
            self.check(2, 1)

    def test_no_sidecars_is_refused(self):
        with self.assertRaisesRegex(RuntimeError, "no selected vblank produced a VRAM sidecar"):
            self.check(2, 0)

    def test_the_display_framebuffer_metadata_must_match(self):
        self._write(2, addr="0x04200000")
        with self.assertRaisesRegex(RuntimeError, "metadata mismatch"):
            self.check(2, 1)
        self._write(2, stride=256)
        with self.assertRaisesRegex(RuntimeError, "metadata mismatch"):
            self.check(2, 1)


class DisplaySmokeRecordingTests(unittest.TestCase):
    @staticmethod
    def _bgrx(rgb: bytes) -> bytes:
        bgrx = bytearray(len(rgb) // 3 * 4)
        bgrx[0::4], bgrx[1::4], bgrx[2::4] = rgb[2::3], rgb[1::3], rgb[0::3]
        return bytes(bgrx)

    def test_alternating_buffer_has_a_distinct_guest_and_keeps_legacy_bytes(self):
        original = display_generator.build_prx(60)
        self.assertEqual(display_generator.sha256(original),
                         "135f06eae8b91fa7ff2075c55009ea306d26c1adbfac90bc93b11f32e8a1de4f")
        alternating = display_generator.build_prx(60, double_buffer=True)
        self.assertNotEqual(alternating, original)
        manifest = json.loads(display_generator.manifest_bytes(
            alternating, display_generator.build_psp_header(), 60, double_buffer=True))
        self.assertEqual(manifest["back_buffer"], "0x04100000")
        self.assertEqual(manifest["prx_sha256"], display_generator.sha256(alternating))

    def test_in_place_recording_checks_actual_presents_and_rejects_stale_or_wrong_images(self):
        g = display_generator
        previous = g._expected_present_pixels(0)
        upcoming = g._expected_present_pixels(1)
        split = 25335 * 3
        partial = upcoming[:split] + previous[split:]
        near_partial = upcoming[:split+3] + previous[split+3:]
        hdr = b"P6\n480 272\n255\n"
        bundle = {"events": [
            {"class": "present", "kind": g.FLIGHT_KIND_PRESENT_FRAME, "arg3": 2},
            {"class": "present", "kind": g.FLIGHT_KIND_PRESENT_FRAME, "arg3": 3},
            {"class": "present", "kind": g.FLIGHT_KIND_PRESENT_SET_FRAMEBUF, "arg3": 3},
        ]}
        with tempfile.TemporaryDirectory() as temporary:
            folder = Path(temporary)
            video = folder / "video.bgr0"
            (folder / "frame_v2.ppm").write_bytes(hdr + previous)
            captured = folder / "frame_v3.ppm"
            captured.write_bytes(hdr + partial)
            sound_video = self._bgrx(previous) + 2 * self._bgrx(partial)
            video.write_bytes(sound_video)
            self.assertEqual(g._recorded_present_images(video, [2, 3, 4], folder, bundle), [2, 3, 3])
            video.write_bytes(3 * self._bgrx(previous))
            with self.assertRaisesRegex(RuntimeError, "VBLANK 3 does not match"):
                g._recorded_present_images(video, [2, 3, 4], folder, bundle)
            video.write_bytes(sound_video)
            captured.write_bytes(hdr + near_partial)
            with self.assertRaisesRegex(RuntimeError, "VBLANK 3 does not match"):
                g._recorded_present_images(video, [2, 3, 4], folder, bundle)
            captured.write_bytes(hdr + previous)
            with self.assertRaisesRegex(RuntimeError, "no submitted picture is a partial draw"):
                g._recorded_present_images(video, [2, 3, 4], folder, bundle)
            captured.write_bytes(hdr + partial[:-3] + upcoming[-3:])
            with self.assertRaisesRegex(RuntimeError, "VBLANK 3 capture is not an exact partial draw"):
                g._recorded_present_images(video, [2, 3, 4], folder, bundle)
            captured.unlink()
            with self.assertRaisesRegex(RuntimeError, "do not match the accepted VBLANKs"):
                g._recorded_present_images(video, [2, 3, 4], folder, bundle)

    def test_offscreen_smoke_compares_a_second_recording(self):
        """#6109: the raw run changes one sample without changing the length of the sound."""
        g = display_generator
        pixels = [g._expected_present_pixels(i) for i in range(2)]
        video = b"".join(map(self._bgrx, pixels))
        audio = bytes(44 + 4 * (2 * 44144100 // 60000))
        bundle = flight_bundle_fixture([
            flight_event_fixture(i, "present", g.FLIGHT_KIND_PRESENT_SET_FRAMEBUF,
                                 arg0=buffer, arg3=i, version=4)
            for i, buffer in enumerate((g.FRAMEBUFFER, g.BACK_BUFFER), 1)
        ], version=4)

        def run(build, *, flight_output, extra_env, **kwargs):
            flight_output.write_text(json.dumps(bundle), encoding="utf-8")
            (flight_output.parent / "frame_first.ppm").write_bytes(b"P6\n480 272\n255\n" + pixels[0])
            if "SR_VIDEOREC_DIR" not in extra_env:
                return
            out = Path(extra_env["SR_VIDEOREC_DIR"])
            out.mkdir()
            (out / "frames.csv").write_bytes(b"frame,vblank,time,kind,flips\n0,1,0,new,1\n1,2,1,new,1\n")
            if extra_env["SR_VIDEOREC_CODEC"] == "raw":
                (out / "video.bgr0").write_bytes(video)
                (out / "audio.wav").write_bytes(audio[:-1] + b"\1")
                return
            (out / "audio.wav").write_bytes(audio)
            (out / "video.mkv").write_bytes(video)
            (out / "recording.mkv").write_bytes(video)
            (out / "record.json").write_text(json.dumps({
                "status": "PASS", "encoder": "ffv1", "muxed": True, "clock": "deterministic",
                "run_end": "the run returned to the driver", "exit_status": 0, "width": 480,
                "height": 272, "frames": 2, "encoder_write_ms": 80, "new_frames": 2, "guest_flips": 2,
            }), encoding="utf-8")
            (build / f"{g.ARTIFACT_STEM}.gui-offscreen.stderr.log").write_text("VIDEOREC: PASS", encoding="utf-8")

        with tempfile.TemporaryDirectory() as temporary, mock.patch.object(g, "run", run), \
                mock.patch.object(g, "_videorec_stalls", return_value=(2, 2, 80)):
            build = Path(temporary)
            (build / "fixture").mkdir()
            (build / "fixture/manifest.json").write_text('{"frames":2,"back_buffer":1}', encoding="ascii")
            with self.assertRaisesRegex(RuntimeError, r"two recordings of one run differ .* \(audio.wav\)"):
                g.videorec_smoke(build, Path(__file__))

    def test_two_recordings_of_one_run_must_hold_the_same_bytes(self):
        """#6109: a picture written one VBLANK late in one of two recordings is named by its frame."""
        g = display_generator
        size = 480 * 272 * 4
        with tempfile.TemporaryDirectory() as temporary:
            stalled, unstalled = Path(temporary) / "stalled", Path(temporary) / "unstalled"
            pictures = bytes(size) + b"\1" * size + b"\2" * size

            def write(folder, video, content, rows=b"frame\n0,1\n", sound=b"RIFF"):
                folder.mkdir(exist_ok=True)
                (folder / video).write_bytes(content)
                (folder / "frames.csv").write_bytes(rows)
                (folder / "audio.wav").write_bytes(sound)

            write(stalled, "video.mkv", pictures)
            write(unstalled, "video.bgr0", pictures)
            g._require_same_recording(stalled, unstalled)
            late = bytes(size) * 2 + b"\2" * size
            for changed, message in (
                    ({"content": late}, "recorded frame 1 (video.bgr0)"),
                    ({"content": pictures[:-size]}, "recorded frame 2 (video.bgr0)"),
                    ({"content": pictures, "rows": b"frame\n0,2\n"}, "their content (frames.csv)"),
                    ({"content": pictures, "sound": b"RIFX"}, "their content (audio.wav)")):
                with self.subTest(message=message):
                    write(unstalled, "video.bgr0", **changed)
                    with self.assertRaisesRegex(RuntimeError, re.escape(message)):
                        g._require_same_recording(stalled, unstalled)

    def test_the_stall_is_the_encoders_own_count_not_the_recorders_write_time(self):
        """#3481: the videorec step proves its encoder stalled from the encoder's report.

        The old bound on encoder_write_ms (half the stalls' time) failed on a loaded host with
        nothing wrong; 1568 ms for 111 frames is one of #3481's runs. A Linux pipe holds less than
        the rest of a 480x272 frame, so every stall held the recorder and its write time must cover
        the stalls; a pipe that holds the frame (Windows) holds it in none.
        """
        g = display_generator
        frame_bytes = 480 * 272 * 4
        stalled_us = 111 * g.VIDEOREC_STALL_MS * 1000 + 4321
        with tempfile.TemporaryDirectory() as temporary:
            report = Path(temporary) / "stalls.txt"

            def check(text, write_ms, pipe_bytes):
                if text is None:
                    report.unlink(missing_ok=True)
                else:
                    report.write_text(text, encoding="ascii")
                with mock.patch.object(g, "_new_pipe_bytes", return_value=pipe_bytes):
                    return g._videorec_stalls(report, 111, frame_bytes, write_ms)

            held_all = f"stalls=111 held=111 stalled_us={stalled_us}\n"
            held_none = f"stalls=111 held=0 stalled_us={stalled_us}\n"
            self.assertEqual(check(held_all, 4500, 65536), (111, 111, stalled_us // 1000))
            self.assertEqual(check(held_none, 1568, 0), (111, 0, stalled_us // 1000))
            failures = (
                (None, 4500, 65536, "wrote no stall report"),
                ("stalls=111 held=111\n", 4500, 65536, "is not 'stalls=N held=N stalled_us=N'"),
                (f"stalls=110 held=110 stalled_us={stalled_us}\n", 4500, 65536, "stalled 110 times"),
                ("stalls=111 held=111 stalled_us=4439999\n", 4500, 65536, "the stall did not happen"),
                (held_none, 4500, 65536, "0 of the fake encoder's 111 stalls held the recorder"),
                (held_all, 4500, 0, "111 of the fake encoder's 111 stalls held the recorder"),
                (held_all, 1568, 65536, "encoder writes took 1568 ms, though the encoder held them"),
            )
            for text, write_ms, pipe_bytes, message in failures:
                with self.subTest(message=message), self.assertRaisesRegex(RuntimeError, re.escape(message)):
                    check(text, write_ms, pipe_bytes)


class DisplaySmokeVramdumpCaptureTests(unittest.TestCase):
    #: The capture run asks for the first eight vblanks whatever the baseline run did.
    WINDOW = range(display_generator.VRAMDUMP_FIRST_VBLANK,
                   display_generator.VRAMDUMP_FIRST_VBLANK + display_generator.VRAMDUMP_WINDOW)

    def failure(self, output):
        return display_generator.vramdump_capture_failure(output, self.WINDOW)

    def test_a_capture_that_presents_from_the_first_vblank_passes(self):
        self.assertIsNone(self.failure(_vramdump_output([1, 3, 5], passed=[1, 3, 5])))

    def test_a_capture_run_whose_first_present_is_later_than_the_baselines_passes(self):
        # The hosted failure: the baseline presented vblank 2 first and the old check demanded
        # "VRAMDUMP vblank=2 PASS"; under load the capture run presented vblank 3 first and
        # vblank 2 was never presented.
        output = _vramdump_output([3, 5, 7], passed=[3, 5, 7])
        self.assertNotIn("VRAMDUMP vblank=2 PASS", output)
        self.assertIsNone(self.failure(output))

    def test_a_first_frame_that_was_not_captured_is_refused(self):
        # Later frames were dumped, but frame_first.ppm is the frame of vblank 3.
        message = self.failure(_vramdump_output([3, 5], passed=[5]))
        self.assertIn("first presented vblank 3 produced no VRAM capture", message)

    def test_a_pass_for_a_vblank_that_was_not_presented_is_refused(self):
        message = self.failure(_vramdump_output([3, 5], passed=[3, 4]))
        self.assertIn("vblank 4", message)
        self.assertIn("did not present", message)

    def test_a_pass_outside_the_requested_window_is_refused(self):
        message = self.failure(_vramdump_output([3, 12], passed=[3, 12]))
        self.assertIn("vblank 12", message)
        self.assertIn("not requested", message)

    def test_a_reported_failure_is_refused_even_beside_a_pass(self):
        message = self.failure(_vramdump_output([3, 5], passed=[3], failed=[5]))
        self.assertIn("FAIL at vblank 5", message)

    def test_presented_frames_with_no_capture_are_refused(self):
        message = self.failure(_vramdump_output([3, 5]))
        self.assertIn("no VRAM capture", message)

    def test_a_run_whose_first_present_is_outside_the_window_is_refused(self):
        message = self.failure(_vramdump_output([20, 22], passed=[]))
        self.assertIn("is not in the requested window 1..8", message)

    def test_a_run_that_presents_nothing_is_refused(self):
        message = self.failure(_vramdump_output([]))
        self.assertIn("first presented vblank", message)
        self.assertIn("is not in the requested window 1..8", message)

    def test_a_late_first_present_inside_the_window_passes_when_it_was_captured(self):
        # #3650: on a loaded host the capture run presented its first frame at vblank 6. Which
        # vblank that is depends on the host, so it is not a failure; the capture is still
        # judged on what it proves. The window's last vblank is the latest a capture can hold.
        for late in (6, self.WINDOW[-1]):
            with self.subTest(first_present=late):
                self.assertIsNone(self.failure(_vramdump_output([late], passed=[late])))
        # A late first frame that was not captured is still refused, as at any vblank.
        message = self.failure(_vramdump_output([6, 8], passed=[8]))
        self.assertIn("first presented vblank 6 produced no VRAM capture", message)
        # The window's upper edge holds: a first present one vblank past it is refused by name.
        past = self.WINDOW[-1] + 1
        message = self.failure(_vramdump_output([past], passed=[]))
        self.assertIn(f"first presented vblank ({past}) is not in the requested window 1..8", message)

    def test_the_pass_line_names_the_first_presented_vblank(self):
        # First presented at vblank 2 with three captures: the line reports 2, not the count or
        # the last vblank.
        output = _vramdump_output([2, 5, 7], passed=[2, 5, 7])
        line = display_generator.vramdump_pass_line(output, "PASS")
        self.assertIn(" first_present_vblank=2 ", line)
        self.assertTrue(line.startswith("DISPLAY_SMOKE_VRAMDUMP status=PASS "))

    def _run_vramdump(self, baseline_presents, capture_presents, captured, *, capture_frame=0,
                      launches=None):
        """run_vramdump on a stand-in runtime whose baseline and capture runs present differently.

        ``captured`` lists the vblanks the capture run dumps (one matching sidecar each). The
        baseline run presents ``baseline_presents`` and the capture run ``capture_presents``. The
        baseline publishes frame 0 of the stripe pattern and the capture run ``capture_frame``
        (0 unless a test says otherwise; the guest runs two frames). When ``launches`` is a list,
        the environment of each runtime launch with --gui is appended to it. Returns what
        run_vramdump printed. The Vulkan presenter is absent, so its cache step says SKIP.
        """
        gen = display_generator
        rgb = gen._expected_present_pixels(0)
        header = f"P6\n{gen.DISPLAY_WIDTH} {gen.DISPLAY_HEIGHT}\n255\n".encode("ascii")
        ppm = header + rgb
        capture_ppm = header + gen._expected_present_pixels(capture_frame)
        trace = "".join(f"HOST_PRESENT_SUBMITTED f={v} buf=0x04000000 fmt=3 stride=512\n"
                        for v in capture_presents)

        def png_of(pixels):
            rows = b"".join(
                b"\0" + b"".join(pixels[at:at + 3] + b"\xff"
                                 for at in range(y * gen.DISPLAY_WIDTH * 3,
                                                 (y + 1) * gen.DISPLAY_WIDTH * 3, 3))
                for y in range(gen.DISPLAY_HEIGHT))

            def chunk(kind, data):
                return (struct.pack(">I", len(data)) + kind + data
                        + struct.pack(">I", zlib.crc32(kind + data)))
            header = struct.pack(">IIBBBBB", gen.DISPLAY_WIDTH, gen.DISPLAY_HEIGHT, 8, 6, 0, 0, 0)
            return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                    + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))

        def fake_run(command, **kwargs):
            env, cwd = kwargs.get("env") or {}, Path(kwargs["cwd"])
            if command[0] == sys.executable:  # nk_cli vram --from-sidecar
                out_dir = Path(command[command.index("--out-dir") + 1])
                out_dir.mkdir(parents=True)
                (out_dir / "display_framebuffer.png").write_bytes(png_of(rgb))
                return subprocess.CompletedProcess(command, 0, "", "")
            if "SR_EXIT_AT_VBLANK" in env:  # pipeline-cache orderly exits: no Vulkan here
                return subprocess.CompletedProcess(
                    command, 0, "gui_init: SDL3/Vulkan init failed\n"
                    "BOOT_EVENT phase=exit_at_vblank\n", "")
            if "--gui" not in command:  # no presenter: nothing presented, nothing captured
                return subprocess.CompletedProcess(command, 0, "", "")
            if launches is not None:
                launches.append(dict(env))
            (cwd / "frame_first.ppm").write_bytes(capture_ppm if "SR_VRAMDUMP" in env else ppm)
            if "SR_VRAMDUMP" not in env:
                return subprocess.CompletedProcess(command, 0, "".join(
                    f"HOST_PRESENT_SUBMITTED f={v} buf=0x04000000 fmt=3 stride=512\n"
                    for v in baseline_presents), "")
            capture_dir = Path(env["SR_VRAMDUMP_DIR"])
            for vblank in captured:
                raw = bytearray(gen.STRIDE * 4 * gen.DISPLAY_HEIGHT)
                for y in range(gen.DISPLAY_HEIGHT):
                    for x in range(gen.DISPLAY_WIDTH):
                        at, src = (y * gen.STRIDE + x) * 4, (y * gen.DISPLAY_WIDTH + x) * 3
                        raw[at:at + 4] = rgb[src:src + 3] + b"\xff"
                (capture_dir / f"vram_{vblank}.bin").write_bytes(raw)
                (capture_dir / f"vram_{vblank}.json").write_text(json.dumps({
                    "display_framebuffer": {"addr": f"0x{gen.FRAMEBUFFER:08x}",
                                            "stride": gen.STRIDE,
                                            "format_code": gen.PIXEL_FORMAT},
                    "vram": {"image_file": f"vram_{vblank}.bin"},
                }), encoding="utf-8")
            return subprocess.CompletedProcess(command, 0, trace + "".join(
                f"VRAMDUMP vblank={v} PASS\n" for v in captured), "")

        with tempfile.TemporaryDirectory(prefix="display-smoke-vramdump-caller-") as temp_dir:
            build_dir = Path(temp_dir)
            fixture = build_dir / "fixture"
            fixture.mkdir()
            (fixture / "manifest.json").write_text('{"frames": 2}\n', encoding="ascii")
            (build_dir / gen.ARTIFACT_STEM).write_bytes(b"runtime")
            (build_dir / f"{gen.ARTIFACT_STEM}_image.bin").write_bytes(b"image")
            printed = io.StringIO()
            with mock.patch.object(gen.subprocess, "run", side_effect=fake_run), \
                    contextlib.redirect_stdout(printed):
                gen.run_vramdump(build_dir)
        return printed.getvalue()

    def test_the_step_reports_the_capture_runs_first_present_not_the_baselines(self):
        # #3650 review: the baseline is another process and presented vblank 2 first; the capture
        # run presented vblank 3 first and that is the frame it proved. The step's own PASS line
        # must name 3, the capture's vblank.
        printed = self._run_vramdump([2, 4], [3, 5], captured=[3, 5])
        line = [text for text in printed.splitlines()
                if text.startswith("DISPLAY_SMOKE_VRAMDUMP ")]
        self.assertEqual(len(line), 1, printed)
        self.assertIn(" first_present_vblank=3 ", line[0])
        self.assertIn(" pipeline_cache_exit=SKIP", line[0])

    def test_the_step_refuses_a_capture_that_passes_outside_the_window(self):
        # The capture's first frame (3) was captured and matches, so only the window check
        # refuses its extra PASS at vblank 12, which nobody requested.
        with self.assertRaisesRegex(RuntimeError, "PASS for vblank 12, which was not requested"):
            self._run_vramdump([2, 4], [3, 12], captured=[3, 12])

    def test_both_runs_use_the_deterministic_clock_whatever_the_caller_set(self):
        # #3650: the baseline and the capture run both run on the deterministic clock, unpaced,
        # even when the caller's environment asks for turbo or turns the deterministic one off.
        launches: list[dict[str, str]] = []
        caller = {"SR_NOVBPACE": "1", "SR_DETERMINISTIC_CLOCK": "0"}
        with mock.patch.dict(os.environ, caller):
            self._run_vramdump([2, 4], [3, 5], captured=[3, 5], launches=launches)
        self.assertEqual(len(launches), 2)
        self.assertNotIn("SR_VRAMDUMP", launches[0])
        self.assertIn("SR_VRAMDUMP", launches[1])
        for env in launches:
            self.assertEqual(env.get("SR_DETERMINISTIC_CLOCK"), "1")
            self.assertNotIn("SR_NOVBPACE", env)

    def test_a_capture_run_that_presents_another_first_frame_is_refused(self):
        # #3650: on the deterministic clock both runs present the same first guest frame. A
        # capture run whose first picture is another frame is refused by name, though each
        # picture is a whole frame of the pattern and the capture itself passed.
        with self.assertRaisesRegex(RuntimeError, "capture run's first presented picture is guest "
                                                  "frame 1, but the baseline run's is guest frame 0"):
            self._run_vramdump([2, 4], [3, 5], captured=[3, 5], capture_frame=1)

    def test_a_vblank_that_passes_twice_is_refused(self):
        self.assertIn("twice", self.failure(_vramdump_output([3], passed=[3, 3])))

    def test_the_window_is_the_runtimes_vramdump_limit(self):
        limit = (ROOT / "src" / "rt" / "hle_internal.h").read_text(encoding="utf-8")
        self.assertIn(f"#define SR_VRAMDUMP_MAX_VBLANKS {display_generator.VRAMDUMP_WINDOW}", limit)


if __name__ == "__main__":
    unittest.main()
