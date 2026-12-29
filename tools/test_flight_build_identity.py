#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Reproducible build identity of the flight recorder's ``build`` block.

``src/rt/flight_recorder.c`` used to stamp ``__DATE__``/``__TIME__`` into every
runtime binary, which made two builds of identical inputs differ in the compile
clock.  This module pins the replacement contract:

* two compilations of ``src/rt/flight_recorder.c`` with identical inputs and
  different explicit ``SOURCE_DATE_EPOCH`` values produce byte-identical objects,
  so the compile clock cannot hide in the object;
* the written bundle records the reproducible identity the *build* forwarded --
  ``SOURCE_DATE_EPOCH`` as ``build.source_date_epoch`` (the
  reproducible-builds.org convention) and the source commit as
  ``build.build_id`` -- and never a wall clock;
* an ad-hoc compile that forwards no identity records nulls, and the sanitizer
  in ``tools/flight_diff.py`` refuses an identity-less bundle fail closed.

The identity is transported the way the Makefile already transports build
identity into the compile: a ``-D`` define
(``SOURCE_DATE_EPOCH`` -> ``-DSR_SOURCE_DATE_EPOCH``, the source commit
``git rev-parse HEAD`` -> ``-DSR_BUILD_ID``).
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest import mock
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from makefile_text import read_makefile  # noqa: E402

try:
    import flight_diff
except ModuleNotFoundError:
    from tools import flight_diff
try:
    import scratch_dir
except ModuleNotFoundError:
    from tools import scratch_dir
try:
    from test_build_truth import _scratch_build_root
except ModuleNotFoundError:
    from tools.test_build_truth import _scratch_build_root

ROOT = Path(__file__).resolve().parent.parent
SRC_RT = ROOT / "src" / "rt"
RECORDER = SRC_RT / "flight_recorder.c"

# A fixed synthetic identity: a 40-hex source commit and a fixed epoch. No clock
# value is used anywhere in this module.
FAKE_COMMIT = "0123456789abcdef0123456789abcdef01234567"
FAKE_EPOCH = "1758742400"

HARNESS_MAIN = (
    '#include "flight_recorder.h"\n'
    "\n"
    "int main(void) {\n"
    "    uint64_t sequence;\n"
    "    sr_flight_init();\n"
    "    sequence = sr_flight_hle_import(0x1234u, 0u, 0u, 0u, 0u);\n"
    "    sr_flight_hle_arguments(sequence, 1u, 2u, 3u, 4u);\n"
    "    sr_flight_hle_return(sequence, 0u);\n"
    "    sr_flight_exit(0u);\n"
    "    return 0;\n"
    "}\n"
)


def _find_compiler() -> str:
    for candidate in (os.environ.get("CC", ""), "gcc", "cc", "clang"):
        word = candidate.split()[0] if candidate.strip() else ""
        if not word:
            continue
        resolved = shutil.which(word)
        if resolved:
            return resolved
    return ""


COMPILER = _find_compiler()

# A hang fails by name (subprocess.TimeoutExpired) instead of holding the whole run.
COMPILE_TIMEOUT_S = 300
RUN_TIMEOUT_S = 120


# flight_recorder.c notes an armed SR_WATCH in the store instruments' armed word (debug.h,
# #3978), which a runtime defines beside its watch count (debug.c). These harnesses link the
# recorder alone, so each link adds that one definition.
ARMED_WORD_C = '#include "debug.h"\n\natomic_uint_least32_t g_sr_store_armed;\n'


def _armed_word_source(directory: Path) -> str:
    path = directory / "store_armed_word.c"
    path.write_text(ARMED_WORD_C, encoding="utf-8")
    return str(path)


# Recorder switches a developer may have exported (the documented SR_FLIGHT*, SR_WATCH and
# SR_TRACE* runtime switches). Every harness run starts without them and sets only what
# its test arms, so an ambient trigger or watch never changes a bundle under test.
_RECORDER_SWITCHES = ("SR_FLIGHT", "SR_FLIGHT_OUTPUT", "SR_FLIGHT_TRIGGER", "SR_WATCH")


def _recorder_env() -> dict[str, str]:
    return {key: value for key, value in os.environ.items()
            if key not in _RECORDER_SWITCHES and not key.startswith("SR_TRACE")}
requires_compiler = unittest.skipUnless(COMPILER, "no C compiler on PATH")


def _find_make() -> str:
    return shutil.which("mingw32-make") or shutil.which("make") or ""


def _compiler_info(*overrides: str) -> dict[str, str]:
    """Query the Makefile's ``compiler-info`` without side effects."""
    make = _find_make()
    if not make:
        raise AssertionError("GNU Make is required to read Makefile build flags")
    with scratch_dir.TemporaryDirectory() as tmp:
        result = subprocess.run(
            [
                make,
                "--no-print-directory",
                "NK_INFO_ONLY=1",
                f"BUILD_ROOT={Path(tmp).as_posix()}",
                *overrides,
                "compiler-info",
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=COMPILE_TIMEOUT_S,
            check=False,
        )
    if result.returncode != 0:
        raise AssertionError(result.stdout + result.stderr)
    info: dict[str, str] = {}
    for line in result.stdout.splitlines():
        if "=" in line:
            key, value = line.split("=", 1)
            info[key.strip()] = value.strip()
    return info


def _reproducible_flags(compiler: str) -> tuple[list[str], list[str]]:
    """Return the Makefile's reproducible compile and link flags for ``compiler``."""
    info = _compiler_info(f"CC={Path(compiler).as_posix()}")
    return (
        shlex.split(info.get("REPRODUCIBLE_COMPILE_FLAG", "")),
        shlex.split(info.get("REPRODUCIBLE_LINK_FLAG", "")),
    )


def _coff_timestamp(data: bytes) -> int:
    """Return COFF ImageFileHeader.TimeDateStamp (little-endian uint32 at offset 4)."""
    if len(data) < 8:
        raise AssertionError(f"object file too short for COFF header ({len(data)} bytes)")
    return int(struct.unpack_from("<I", data, 4)[0])


def _pe_timestamp(data: bytes) -> int:
    """Return PE ImageFileHeader.TimeDateStamp from a Windows executable."""
    if len(data) < 0x40 or data[:2] != b"MZ":
        raise AssertionError("linked output is not a valid PE image (missing MZ header)")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if len(data) < pe_offset + 12 or data[pe_offset:pe_offset + 4] != b"PE\x00\x00":
        raise AssertionError("linked output is missing the PE signature")
    return int(struct.unpack_from("<I", data, pe_offset + 8)[0])


class RecorderObjectTests(unittest.TestCase):
    """Two compiles of identical inputs must produce identical objects."""

    def _compile(
        self, output: Path, *, source_date_epoch: int, extra_flags: list[str]
    ) -> None:
        env = os.environ.copy()
        env["SOURCE_DATE_EPOCH"] = str(source_date_epoch)
        result = subprocess.run(
            [
                COMPILER,
                "-std=c99",
                "-O0",
                *extra_flags,
                "-I",
                str(SRC_RT),
                "-DSR_FLIGHT_RECORDER_LINKED",
                "-c",
                "src/rt/flight_recorder.c",
                "-o",
                str(output),
            ],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=COMPILE_TIMEOUT_S,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def _link_small_executable(
        self,
        output: Path,
        *,
        source_date_epoch: int,
        compile_flags: list[str],
        link_flags: list[str],
    ) -> None:
        env = os.environ.copy()
        env["SOURCE_DATE_EPOCH"] = str(source_date_epoch)
        result = subprocess.run(
            [
                COMPILER,
                "-std=c11",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(SRC_RT),
                *compile_flags,
                *link_flags,
                "tests/native/strbuf_selftest.c",
                "-o",
                str(output),
            ],
            cwd=ROOT,
            env=env,
            capture_output=True,
            text=True,
            timeout=COMPILE_TIMEOUT_S,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    @requires_compiler
    def test_two_compilations_produce_identical_objects(self):
        if not _find_make():
            self.skipTest("GNU Make is not on PATH")
        compile_flags, _ = _reproducible_flags(COMPILER)
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            first = tmp_path / "first.o"
            second = tmp_path / "second.o"
            # Give the compiler two explicit, different timestamps. This exercises
            # __DATE__/__TIME__ without depending on a wall-clock delay or tick.
            self._compile(first, source_date_epoch=1_700_000_000, extra_flags=compile_flags)
            self._compile(second, source_date_epoch=1_700_000_001, extra_flags=compile_flags)
            left = first.read_bytes()
            right = second.read_bytes()
            self.assertEqual(
                hashlib.sha256(left).hexdigest(),
                hashlib.sha256(right).hexdigest(),
                "two compiles of identical inputs produced different objects; "
                "flight_recorder.c still embeds the compile clock",
            )
            if os.name == "nt":
                self.assertEqual(
                    _coff_timestamp(left),
                    0,
                    "COFF object header still carries a non-zero wall-clock TimeDateStamp",
                )

    @requires_compiler
    def test_two_links_produce_identical_executables(self):
        if not _find_make():
            self.skipTest("GNU Make is not on PATH")
        compile_flags, link_flags = _reproducible_flags(COMPILER)
        suffix = ".exe" if os.name == "nt" else ""
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            first_dir = tmp_path / "first"
            second_dir = tmp_path / "second"
            first_dir.mkdir()
            second_dir.mkdir()
            first = first_dir / f"strbuf_selftest{suffix}"
            second = second_dir / f"strbuf_selftest{suffix}"
            self._link_small_executable(
                first,
                source_date_epoch=1_700_000_000,
                compile_flags=compile_flags,
                link_flags=link_flags,
            )
            self._link_small_executable(
                second,
                source_date_epoch=1_700_000_001,
                compile_flags=compile_flags,
                link_flags=link_flags,
            )
            left = first.read_bytes()
            right = second.read_bytes()
            self.assertEqual(
                hashlib.sha256(left).hexdigest(),
                hashlib.sha256(right).hexdigest(),
                "two links of identical inputs produced different executables",
            )
            if os.name == "nt":
                self.assertEqual(
                    _pe_timestamp(left),
                    0,
                    "PE image header still carries a non-zero link TimeDateStamp",
                )


@requires_compiler
class RecorderBundleTests(unittest.TestCase):
    """The bundle's build block records the build's reproducible identity."""

    def _build_and_dump(
        self, tmp_path: Path, name: str, defines: list[str], *, source: str = HARNESS_MAIN,
        classes: str = "hle", limit: int = 4,
    ) -> tuple[dict, str, str]:
        main_c = tmp_path / f"{name}.c"
        main_c.write_text(source, encoding="utf-8")
        exe = tmp_path / f"{name}{'.exe' if os.name == 'nt' else ''}"
        bundle_path = tmp_path / f"{name}.json"
        compile_result = subprocess.run(
            [
                COMPILER,
                "-std=c99",
                "-O0",
                "-I",
                str(SRC_RT),
                "-DSR_FLIGHT_RECORDER_LINKED",
                *defines,
                str(main_c),
                "src/rt/flight_recorder.c",
                _armed_word_source(tmp_path),
                "-o",
                str(exe),
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=COMPILE_TIMEOUT_S,
            check=False,
        )
        self.assertEqual(
            compile_result.returncode, 0, compile_result.stdout + compile_result.stderr
        )
        env = _recorder_env()
        env["SR_FLIGHT"] = f"{classes};{limit}"
        env["SR_FLIGHT_OUTPUT"] = str(bundle_path)
        run_result = subprocess.run(
            [str(exe)],
            cwd=tmp_path,
            env=env,
            capture_output=True,
            text=True,
            timeout=RUN_TIMEOUT_S,
            check=False,
        )
        self.assertEqual(run_result.returncode, 0, run_result.stdout + run_result.stderr)
        raw = bundle_path.read_text(encoding="utf-8")
        return json.loads(raw), raw, run_result.stderr

    def test_named_refusals_from_the_c_recorder_are_events_until_the_real_terminal(self):
        """Schema 7 written by the production C recorder: a refusal is counted, then the end wins."""
        refusal_then_fatal = (
            '#include "flight_recorder.h"\n'
            "\n"
            "int main(void) {\n"
            "    uint64_t sequence;\n"
            "    sr_flight_init();\n"
            "    sequence = sr_flight_hle_import(0x1579a159u, 0u, 0u, 0x08900100u, 0u);\n"
            "    sr_flight_hle_arguments(sequence, 1u, 2u, 3u, 4u);\n"
            "    sr_flight_hle_return(sequence, 0x80110001u);\n"
            "    sr_flight_unsupported(0x1579a159u, 0x80110001u, 0u, 0x08900100u);\n"
            "    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_RAW_SYSCALL, 0x08900200u, 0x0cu, 0u);\n"
            "    return 0;\n"
            "}\n"
        )
        refusal_then_exit = (
            '#include "flight_recorder.h"\n'
            "\n"
            "int main(void) {\n"
            "    sr_flight_init();\n"
            "    sr_flight_unsupported(0x1579a159u, 0x80110001u, 0u, 0x08900100u);\n"
            "    sr_flight_exit(3u);\n"
            "    return 0;\n"
            "}\n"
        )
        with scratch_dir.TemporaryDirectory() as tmp:
            identity = [f'-DSR_BUILD_ID="{FAKE_COMMIT}"']
            fatal_bundle, _, _ = self._build_and_dump(
                Path(tmp), "refusal_fatal", identity, source=refusal_then_fatal,
                classes="hle,unsupported,fatal", limit=8,
            )
            exit_bundle, _, _ = self._build_and_dump(
                Path(tmp), "refusal_exit", identity, source=refusal_then_exit,
                classes="unsupported", limit=8,
            )
        self.assertEqual(fatal_bundle["schema_version"], 7)
        # The recorder links without the scheduler here: no thread source, an empty block.
        self.assertEqual(fatal_bundle["threads"], [])
        self.assertEqual(fatal_bundle["terminal"]["reason"], "fatal")
        self.assertEqual(fatal_bundle["terminal"]["kind"], 12)
        self.assertEqual(fatal_bundle["refusals"]["count"], 1)
        self.assertEqual(fatal_bundle["refusals"]["first_nid"], 0x1579A159)
        self.assertEqual(fatal_bundle["refusals"]["first_pc"], 0x08900100)
        self.assertEqual(
            fatal_bundle["refusals"]["nids"], [{"nid": 0x1579A159, "count": 1}]
        )
        flight_diff.validate_bundle(fatal_bundle)
        self.assertEqual(exit_bundle["terminal"]["reason"], "exit")
        self.assertEqual(exit_bundle["terminal"]["arg0"], 3)
        self.assertEqual(exit_bundle["recorder"]["triggers"]["fired"], 0)
        self.assertEqual(exit_bundle["refusals"]["count"], 1)
        flight_diff.validate_bundle(exit_bundle)

    def test_an_enhanced_line_keeps_its_fixed_shape_and_passes_the_checker(self):
        """#5913: wideshape=21:9 was stored as 21?9, which the bundle's own checker refuses.

        The line is the longest one ace.c's key table can format, so every key and character the
        runtime writes goes through the recorder. A character outside them never reaches the file."""
        ace_c = (SRC_RT / "ace.c").read_text(encoding="utf-8")
        table = re.search(r"\} k_ace_keys\[\] = \{(.*?)\n\};", ace_c, re.S)
        assert table is not None
        rows = re.findall(r'\{"([a-z0-9]+)", ACE_KEY_\w+, [01], "([^"]+)"\}', table.group(1))
        self.assertIn(("wideshape", "21:9"), rows)
        line = "v1" + "".join(f";{name}={value}" for name, value in rows)

        def dump(tmp: str, name: str, text: str) -> tuple[dict, str]:
            source = (
                '#include "flight_recorder.h"\n'
                "int main(void) {\n"
                "    sr_flight_init();\n"
                f"    sr_flight_set_enhancements({json.dumps(text)});\n"
                "    sr_flight_exit(0u);\n"
                "    return 0;\n"
                "}\n"
            )
            bundle, raw, _ = self._build_and_dump(
                Path(tmp), name, [f'-DSR_BUILD_ID="{FAKE_COMMIT}"'], source=source)
            return bundle, raw

        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, _ = dump(tmp, "shape", line)
            odd, raw = dump(tmp, "odd", 'v1;wideshape=2"1\t9\n')
        self.assertEqual(bundle["runtime"]["enhancements"], {"ace": line})
        flight_diff.validate_bundle(bundle)
        self.assertEqual(odd["runtime"]["enhancements"], {"ace": "v1;wideshape=2?1?9?"})
        self.assertNotIn("\\", raw)

    def test_port_pages_stamp_the_run(self):
        source = HARNESS_MAIN.replace("sr_flight_init();", "sr_flight_init(); sr_flight_note_port_menu();")
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, _, _ = self._build_and_dump(
                Path(tmp), "menu", ["-DNK_PORT_API=2", f'-DSR_BUILD_ID="{FAKE_COMMIT}"'], source=source)
        self.assertEqual(bundle["runtime"]["enhancements"], {"port_menu": True})
        flight_diff.validate_bundle(bundle)

    def test_the_first_fatal_record_stays_the_reason(self):
        """#5913: a stop that is recorded again on its way out keeps its first record."""
        source = (
            '#include "flight_recorder.h"\n'
            "int main(void) {\n"
            "    sr_flight_init();\n"
            "    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_DISPATCH, 0x08900100u, 0x08a00500u, 0x08900108u);\n"
            "    sr_flight_fatal(SR_FLIGHT_KIND_FATAL_HOST, 0x08900200u, 0x08900208u, 0u);\n"
            "    return 0;\n"
            "}\n"
        )
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, _, _ = self._build_and_dump(
                Path(tmp), "first_fatal", [f'-DSR_BUILD_ID="{FAKE_COMMIT}"'], source=source,
                classes="fatal", limit=8)
        self.assertEqual([event["arg1"] for event in bundle["events"]], [0x08A00500])
        self.assertEqual((bundle["terminal"]["kind"], bundle["terminal"]["arg0"]), (13, 0x08A00500))
        flight_diff.validate_bundle(bundle)

    def test_source_date_epoch_and_build_id_are_recorded(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, raw, _ = self._build_and_dump(
                Path(tmp),
                "both",
                [
                    f"-DSR_SOURCE_DATE_EPOCH={FAKE_EPOCH}",
                    f'-DSR_BUILD_ID="{FAKE_COMMIT}"',
                ],
            )
        build = bundle["build"]
        self.assertEqual(bundle["schema_version"], 7)
        self.assertEqual(bundle["threads"], [])
        self.assertEqual(build["source_date_epoch"], int(FAKE_EPOCH))
        self.assertEqual(build["build_id"], FAKE_COMMIT)
        self.assertNotIn("compiled_date", build)
        self.assertNotIn("compiled_time", build)
        self.assertNotIn("compiled_date", raw)
        self.assertNotIn("compiled_time", raw)
        flight_diff.validate_bundle(bundle)

    def test_bundles_ignore_an_exported_trigger_and_watch(self):
        # SR_FLIGHT_TRIGGER and SR_WATCH are documented runtime switches a developer may
        # have exported; the harness pins the recorder's environment instead of inheriting them.
        ambient = {"SR_FLIGHT_TRIGGER": "watch", "SR_WATCH": "0x08800000:4"}
        with scratch_dir.TemporaryDirectory() as tmp, mock.patch.dict(os.environ, ambient):
            bundle, _, _ = self._build_and_dump(
                Path(tmp), "ambient", [f'-DSR_BUILD_ID="{FAKE_COMMIT}"']
            )
        self.assertEqual(bundle["recorder"]["triggers"]["mode"], "none")
        self.assertEqual(bundle["recorder"]["triggers"]["fired"], 0)
        self.assertIsNone(bundle["recorder"]["watch_range"])
        flight_diff.validate_bundle(bundle)

    def test_build_id_alone_is_a_valid_identity(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, _, _ = self._build_and_dump(
                Path(tmp), "commit", [f'-DSR_BUILD_ID="{FAKE_COMMIT}"']
            )
        self.assertIsNone(bundle["build"]["source_date_epoch"])
        self.assertEqual(bundle["build"]["build_id"], FAKE_COMMIT)
        flight_diff.validate_bundle(bundle)

    def test_unidentified_build_records_nulls_and_fails_closed(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, raw, _ = self._build_and_dump(Path(tmp), "bare", [])
        build = bundle["build"]
        self.assertIsNone(build["source_date_epoch"])
        self.assertIsNone(build["build_id"])
        self.assertNotIn("compiled_date", raw)
        self.assertNotIn("compiled_time", raw)
        with self.assertRaisesRegex(
            flight_diff.FlightDiffError, "reproducible build identity"
        ):
            flight_diff.validate_bundle(bundle)

    def test_non_numeric_source_date_epoch_fails_closed_to_null(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, raw, stderr = self._build_and_dump(
                Path(tmp),
                "bad-epoch",
                ["-DSR_SOURCE_DATE_EPOCH=not-a-number", f'-DSR_BUILD_ID="{FAKE_COMMIT}"'],
            )
        self.assertIsNone(bundle["build"]["source_date_epoch"])
        self.assertEqual(bundle["build"]["build_id"], FAKE_COMMIT)
        self.assertNotIn("not-a-number", raw)
        self.assertIn("SR_FLIGHT", stderr)
        flight_diff.validate_bundle(bundle)

    def test_epoch_beyond_the_schema_maximum_fails_closed_to_null(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, raw, stderr = self._build_and_dump(
                Path(tmp),
                "huge-epoch",
                ["-DSR_SOURCE_DATE_EPOCH=253402300800", f'-DSR_BUILD_ID="{FAKE_COMMIT}"'],
            )
        self.assertIsNone(bundle["build"]["source_date_epoch"])
        self.assertNotIn("253402300800", raw)
        self.assertIn("SR_FLIGHT", stderr)
        flight_diff.validate_bundle(bundle)

    def test_epoch_with_a_leading_zero_fails_closed_to_null(self):
        # JSON has no leading zeros, and the text is emitted verbatim as a number.
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, raw, stderr = self._build_and_dump(
                Path(tmp),
                "zero-epoch",
                [f"-DSR_SOURCE_DATE_EPOCH=0{FAKE_EPOCH}", f'-DSR_BUILD_ID="{FAKE_COMMIT}"'],
            )
        self.assertIsNone(bundle["build"]["source_date_epoch"])
        self.assertNotIn(f"0{FAKE_EPOCH}", raw)
        self.assertIn("SR_FLIGHT", stderr)
        flight_diff.validate_bundle(bundle)

    def test_uppercase_build_id_is_recorded_lowercase(self):
        with scratch_dir.TemporaryDirectory() as tmp:
            bundle, _, _ = self._build_and_dump(
                Path(tmp), "upper", [f'-DSR_BUILD_ID="{FAKE_COMMIT.upper()}"']
            )
        self.assertEqual(bundle["build"]["build_id"], FAKE_COMMIT.lower())
        flight_diff.validate_bundle(bundle)

    def test_flight_diff_localizes_first_change_in_c_recorder_bundles(self):
        """The production C writer and diff CLI agree on first divergence."""
        harness = r'''#include "flight_recorder.h"

#ifdef SR_TEST_INJECT_DIVERGENCE
#define TEST_NID 0x12345678u
#else
#define TEST_NID 0x50f0c1ecu
#endif

int main(void) {
    uint64_t sequence;
    sr_flight_init();
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_PICK,
                     0x10u, 0x20u, 0u, 0u);
    sequence = sr_flight_hle_import(TEST_NID, 0x55u, 0x66u, 0x100u, 0x104u);
    sr_flight_hle_arguments(sequence, 0x77u, 2u, 3u, 4u);
    sr_flight_hle_return(sequence, 0u);
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK,
                     0x10u, 0x20u, 0x30u, 0u);
    sr_flight_exit(0u);
    return 0;
}
'''
        with scratch_dir.TemporaryDirectory() as tmp:
            temp_path = Path(tmp)
            source = temp_path / "flight_diff_recorder_fixture.c"
            source.write_text(harness, encoding="utf-8")
            bundles: dict[str, Path] = {}
            for name, extra_defines in (
                ("baseline", []),
                ("injected", ["-DSR_TEST_INJECT_DIVERGENCE"]),
            ):
                executable = temp_path / f"{name}{'.exe' if os.name == 'nt' else ''}"
                bundle_path = temp_path / f"{name}.json"
                compile_result = subprocess.run(
                    [
                        COMPILER,
                        "-std=c99",
                        "-O0",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-I",
                        str(SRC_RT),
                        "-DSR_FLIGHT_RECORDER_LINKED",
                        f'-DSR_BUILD_ID="{FAKE_COMMIT}"',
                        *extra_defines,
                        str(source),
                        "src/rt/flight_recorder.c",
                        _armed_word_source(temp_path),
                        "-o",
                        str(executable),
                    ],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=COMPILE_TIMEOUT_S,
                    check=False,
                )
                self.assertEqual(
                    compile_result.returncode,
                    0,
                    compile_result.stdout + compile_result.stderr,
                )
                env = _recorder_env()
                env["SR_FLIGHT"] = "hle,sched,prx;8"
                env["SR_FLIGHT_OUTPUT"] = str(bundle_path)
                run_result = subprocess.run(
                    [str(executable)],
                    cwd=temp_path,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=RUN_TIMEOUT_S,
                    check=False,
                )
                self.assertEqual(run_result.returncode, 0, run_result.stderr)
                bundles[name] = bundle_path

            baseline = flight_diff.load_bundle(bundles["baseline"])
            injected = flight_diff.load_bundle(bundles["injected"])
            self.assertEqual(
                [event["class"] for event in baseline["events"]],
                ["sched", "hle", "prx", "sched"],
            )
            self.assertEqual(
                [event["class"] for event in injected["events"]],
                ["sched", "hle", "sched"],
            )
            self.assertEqual(baseline["events"][1]["arg0"], 0x50F0C1EC)
            self.assertEqual(injected["events"][1]["arg0"], 0x12345678)
            result = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools" / "flight_diff.py"),
                    str(bundles["baseline"]),
                    str(bundles["injected"]),
                ],
                capture_output=True,
                text=True,
                timeout=RUN_TIMEOUT_S,
                check=False,
            )
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("DIVERGENCE: sequence 2", result.stdout)
        self.assertIn(f'"arg0":{0x50F0C1EC}', result.stdout)
        self.assertIn(f'"arg0":{0x12345678}', result.stdout)

    def test_flight_diff_localizes_first_media_change_in_mixed_recorder_bundles(self):
        """A source-owned media milestone diverges before the later symptom.

        The limit-4 capture slides both rings, so that pair is INCOMPARABLE
        under the #320 comparability contract: identical retained windows
        cannot vouch for the dropped events. The same programs re-captured
        under a limit that retains every event are comparable, and the CLI
        still names the media milestone as the first divergence.
        """
        harness = r'''#include "flight_recorder.h"

#ifdef SR_TEST_INJECT_MEDIA
#define MEDIA_MARK 0x2222u
#else
#define MEDIA_MARK 0x1111u
#endif

int main(void) {
    uint64_t sequence;
    sr_flight_init();
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_PICK,
                     0x10u, 0x20u, 0u, 0u);
    sequence = sr_flight_hle_import(0x50f0c1ecu, 0x55u, 0x66u, 0x100u, 0x104u);
    sr_flight_hle_arguments(sequence, 0x77u, 2u, 3u, 4u);
    sr_flight_hle_return(sequence, 0u);
    sr_flight_record(SR_FLIGHT_CLASS_MEDIA, SR_FLIGHT_KIND_MEDIA_TEST_MILESTONE,
                     SR_FLIGHT_MEDIA_TEST_AU_READY, MEDIA_MARK, 0u, 1u);
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK,
                     0x10u, 0x20u, 0x30u, 0u);
    sr_flight_exit(0u);
    return 0;
}
'''
        with scratch_dir.TemporaryDirectory() as tmp:
            temp_path = Path(tmp)
            source = temp_path / "flight_media_recorder_fixture.c"
            source.write_text(harness, encoding="utf-8")
            bundles: dict[str, Path] = {}
            executables: dict[str, Path] = {}
            for name, extra_defines in (
                ("baseline", []),
                ("injected", ["-DSR_TEST_INJECT_MEDIA"]),
            ):
                executable = temp_path / f"{name}{'.exe' if os.name == 'nt' else ''}"
                bundle_path = temp_path / f"{name}.json"
                compile_result = subprocess.run(
                    [
                        COMPILER,
                        "-std=c99",
                        "-O0",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-I",
                        str(SRC_RT),
                        "-DSR_FLIGHT_RECORDER_LINKED",
                        f'-DSR_BUILD_ID="{FAKE_COMMIT}"',
                        *extra_defines,
                        str(source),
                        "src/rt/flight_recorder.c",
                        _armed_word_source(temp_path),
                        "-o",
                        str(executable),
                    ],
                    cwd=ROOT,
                    capture_output=True,
                    text=True,
                    timeout=COMPILE_TIMEOUT_S,
                    check=False,
                )
                self.assertEqual(
                    compile_result.returncode,
                    0,
                    compile_result.stdout + compile_result.stderr,
                )
                env = _recorder_env()
                env["SR_FLIGHT"] = "hle,sched,prx,media;4"
                env["SR_FLIGHT_OUTPUT"] = str(bundle_path)
                run_result = subprocess.run(
                    [str(executable)],
                    cwd=temp_path,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=RUN_TIMEOUT_S,
                    check=False,
                )
                self.assertEqual(run_result.returncode, 0, run_result.stderr)
                executables[name] = executable
                bundles[name] = bundle_path

            baseline = flight_diff.load_bundle(bundles["baseline"])
            injected = flight_diff.load_bundle(bundles["injected"])
            self.assertEqual(
                [event["class"] for event in baseline["events"]],
                ["hle", "prx", "media", "sched"],
            )
            self.assertEqual(
                [event["sequence"] for event in baseline["events"]],
                [2, 3, 4, 5],
            )
            self.assertEqual(baseline["recorder"]["limit"], 4)
            self.assertEqual(baseline["recorder"]["recorded"], 5)
            self.assertEqual(baseline["recorder"]["dropped"], 1)
            self.assertEqual(baseline["events"][2]["arg1"], 0x1111)
            self.assertEqual(injected["events"][2]["arg1"], 0x2222)
            # Both limit-4 runs slid their ring: sequence 1 is gone on both
            # sides. Even though the retained windows agree, the comparator
            # must refuse the pair (#320): the dropped events could differ.
            with self.assertRaises(flight_diff.BundleIncomparable):
                flight_diff.diff_bundles(baseline, injected, "sequence")

            # Re-capture the same executables under a limit that retains every
            # event: no drops on either side, so the pair is comparable and
            # the media milestone is still the first reported divergence.
            bundles_full: dict[str, Path] = {}
            for name in ("baseline", "injected"):
                bundle_path = temp_path / f"{name}-full.json"
                env = _recorder_env()
                env["SR_FLIGHT"] = "hle,sched,prx,media;8"
                env["SR_FLIGHT_OUTPUT"] = str(bundle_path)
                run_result = subprocess.run(
                    [str(executables[name])],
                    cwd=temp_path,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=RUN_TIMEOUT_S,
                    check=False,
                )
                self.assertEqual(run_result.returncode, 0, run_result.stderr)
                bundles_full[name] = bundle_path

            baseline_full = flight_diff.load_bundle(bundles_full["baseline"])
            injected_full = flight_diff.load_bundle(bundles_full["injected"])
            self.assertEqual(baseline_full["recorder"]["dropped"], 0)
            self.assertEqual(injected_full["recorder"]["dropped"], 0)
            self.assertEqual(
                [event["sequence"] for event in baseline_full["events"]],
                [1, 2, 3, 4, 5],
            )
            divergence = flight_diff.diff_bundles(baseline_full, injected_full, "sequence")
            self.assertIsNotNone(divergence)
            self.assertEqual(divergence[0], "sequence 4")
            self.assertEqual(divergence[1]["arg1"], 0x1111)
            self.assertEqual(divergence[2]["arg1"], 0x2222)
            result = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "tools" / "flight_diff.py"),
                    str(bundles_full["baseline"]),
                    str(bundles_full["injected"]),
                ],
                capture_output=True,
                text=True,
                timeout=RUN_TIMEOUT_S,
                check=False,
            )
            self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
            self.assertIn("DIVERGENCE: sequence 4", result.stdout)
            self.assertIn('"arg1":4369', result.stdout)
            self.assertIn('"arg1":8738', result.stdout)


# ---- Schema 7 trigger modes and the watch class (#320, folded from #1433) ----
#
# One source-owned harness drives the production recorder through the same entry points the
# runtime calls (HLE import/arguments/return, sr_flight_record, sr_watch_store, sr_flight_fatal,
# sr_flight_exit). argv[1] picks the scenario; the environment arms SR_FLIGHT, SR_FLIGHT_TRIGGER
# and SR_WATCH exactly as a player run would.

TRIGGER_HARNESS = r'''#include "flight_recorder.h"

#include <string.h>

#define PC_B 0x08804010u
#define PC_A (PC_B - 8u) /* A's return address is PC_B: the pc mode must not match an ra */
#ifdef SR_TEST_INJECT_DIVERGENCE
#define FIRST_ARGUMENT 0x99u
#else
#define FIRST_ARGUMENT 0x01u
#endif

static void hle(uint32_t nid, uint32_t pc, uint32_t argument, uint32_t result) {
    uint64_t sequence = sr_flight_hle_import(nid, 0x10u, argument, pc, pc + 8u);
    sr_flight_hle_arguments(sequence, argument, 2u, 3u, 4u);
    sr_flight_hle_return(sequence, result);
}

static void pick(uint32_t uid) {
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_PICK, uid, uid, 0u, 0u);
}

static void block(uint32_t uid) {
    sr_flight_record(SR_FLIGHT_CLASS_SCHED, SR_FLIGHT_KIND_SCHED_BLOCK, uid, uid, 0u, 0u);
}

/* A store as recomp.h's store helpers report it: the context of a thread with ra and sp,
 * or (has_cpu 0) a store with no current register file and no current thread. */
static uint32_t watch_uid;
static uint32_t current_uid(void) { return watch_uid; }

static void watch(uint32_t pc, uint32_t addr, uint32_t value, uint32_t width, uint32_t old,
                  int has_cpu) {
    SrWatchHit hit;
    memset(&hit, 0, sizeof hit);
    hit.pc = pc;
    hit.addr = addr;
    hit.value = value;
    hit.width = width;
    hit.old_value = old;
    hit.has_cpu = has_cpu ? 1u : 0u;
    hit.ra = has_cpu ? 0x08804abcu : 0u;
    hit.sp = has_cpu ? 0x09ffe0c0u : 0u;
    hit.thread = 0xdeadu; /* the recorder takes the thread from its source, never the caller */
    watch_uid = has_cpu ? 0x0415u : 0u;
    sr_watch_store(&hit);
}

static void draw(uint32_t list, uint32_t vertices) {
    sr_flight_record(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_DRAW, list, list + 4u * vertices, 3u,
                     vertices);
}

int main(int argc, char **argv) {
    const char *scenario = argc > 1 ? argv[1] : "";
    sr_flight_init();
    sr_watch_set_thread_source(current_uid);
    if (strcmp(scenario, "pc") == 0) {
        pick(0x10u);
        hle(0x12345678u, PC_A, FIRST_ARGUMENT, 0u);
        pick(0x11u);
        hle(0x23456789u, PC_B, 7u, 0x80000000u);
        hle(0x23456789u, PC_B, 8u, 0u);
        pick(0x12u);
    } else if (strcmp(scenario, "ge-draw") == 0) {
        sr_flight_record(SR_FLIGHT_CLASS_GE, SR_FLIGHT_KIND_GE_LIST_ENQUEUE, 0x08900000u, 0u, 1u, 0u);
        draw(0x08900000u, 3u);
        draw(0x08900000u, 4u);
        draw(0x08900000u, 5u);
        sr_flight_record(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_PRESENT_SET_FRAMEBUF,
                         0x04000000u, 3u, 512u, 1u);
    } else if (strcmp(scenario, "repoint") == 0) {
        /* While the watch class records, the watch stays where it was. */
        int moved = sr_watch_repoint(0x08a00100u, 8u);
        watch(0x08800100u, 0x08a00000u, 0x11u, 1u, 0u, 1);
        watch(0x08800104u, 0x08a00100u, 0x22u, 1u, 0u, 1);
        printf("moved=%d\n", moved);
    } else if (strcmp(scenario, "watch") == 0) {
        watch(0x08800100u, 0x08a00000u, 0x11223344u, 4u, 0u, 1); /* first write */
        watch(0x08800104u, 0x08a00000u, 0x11223344u, 4u, 0x11223344u, 1); /* same bytes: nothing */
        watch(0x08800108u, 0x08a00010u, 0x55u, 1u, 0u, 1);       /* outside the range */
        watch(0x0880010cu, 0x08a00002u, 0x99u, 1u, 0x22u, 1);    /* 0x22 -> 0x99 */
        watch(0x08800110u, 0x08a00006u, 0xaabbccddu, 4u, 0u, 0); /* straddles the end; no cpu */
    } else if (strcmp(scenario, "checkpoint") == 0) {
        for (uint32_t uid = 1u; uid <= 4u; ++uid) {
            pick(uid);
            block(uid);
        }
    } else if (strcmp(scenario, "checkpoint-fatal") == 0) {
        pick(1u);
        pick(2u);
        sr_flight_fatal(SR_FLIGHT_KIND_FATAL_RAW_SYSCALL, 0x08800200u, 0x0cu, 0u);
        pick(3u);
    } else if (strcmp(scenario, "problem-mark") == 0) {
        pick(1u);
        sr_flight_record(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_PROBLEM_MARK, SR_FLIGHT_MARK_VIDEO,
                         1234u, 20500u, 1u);
        SrFlightMark newest;
        if (sr_flight_class_enabled(SR_FLIGHT_CLASS_PRESENT) &&
            (!sr_flight_mark(&newest) || newest.kind != SR_FLIGHT_KIND_PROBLEM_MARK ||
             newest.occurrence != 1u)) return 3;
        pick(2u);
    } else if (strcmp(scenario, "refusal") == 0) {
        pick(1u);
        sr_flight_unsupported(0x1579a159u, 0x80110001u, 0u, 0x08900100u);
        pick(2u);
    } else {
        return 2;
    }
    sr_flight_exit(0u);
    return 0;
}
'''

TRIGGER_PC_A = 0x08804008
TRIGGER_PC_B = 0x08804010


@requires_compiler
class RecorderTriggerModeTests(unittest.TestCase):
    """Each SR_FLIGHT_TRIGGER mode fires exactly at its event in a C-recorder bundle."""

    @classmethod
    def setUpClass(cls):
        cls._scratch = scratch_dir.TemporaryDirectory()
        cls.tmp = Path(cls._scratch.name)
        cls.executables = {}
        for name, defines in (("baseline", []), ("injected", ["-DSR_TEST_INJECT_DIVERGENCE"])):
            source = cls.tmp / "flight_trigger_fixture.c"
            source.write_text(TRIGGER_HARNESS, encoding="utf-8")
            executable = cls.tmp / f"trigger_{name}{'.exe' if os.name == 'nt' else ''}"
            result = subprocess.run(
                [COMPILER, "-std=c99", "-O0", "-Wall", "-Wextra", "-Werror", "-I", str(SRC_RT),
                 "-DSR_FLIGHT_RECORDER_LINKED", f'-DSR_BUILD_ID="{FAKE_COMMIT}"', *defines,
                 str(source), "src/rt/flight_recorder.c", _armed_word_source(cls.tmp),
                 "-o", str(executable)],
                cwd=ROOT, capture_output=True, text=True, timeout=COMPILE_TIMEOUT_S, check=False,
            )
            if result.returncode != 0:
                cls._scratch.cleanup()
                raise AssertionError(result.stdout + result.stderr)
            cls.executables[name] = executable

    @classmethod
    def tearDownClass(cls):
        cls._scratch.cleanup()

    def _run(self, scenario, flight, trigger=None, watch=None, *, name="baseline",
             tag=None, output=None):
        bundle_path = self.tmp / f"{tag or scenario}-{name}.json"
        if bundle_path.exists():
            bundle_path.unlink()
        env = _recorder_env()
        env["SR_FLIGHT"] = flight
        env["SR_FLIGHT_OUTPUT"] = str(bundle_path)
        if trigger is not None:
            env["SR_FLIGHT_TRIGGER"] = trigger
        if watch is not None:
            env["SR_WATCH"] = watch
        result = subprocess.run([str(self.executables[name]), scenario], cwd=self.tmp, env=env,
                                capture_output=True, text=True, timeout=RUN_TIMEOUT_S, check=False)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        if output is not None:
            self.assertEqual(result.stdout, output)
        bundle = (json.loads(bundle_path.read_text(encoding="utf-8"))
                  if bundle_path.exists() else None)
        return bundle, bundle_path, result.stderr

    def _assert_trigger(self, bundle, *, kind, arg0, sequence, recorded):
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["schema_version"], 7)
        self.assertEqual(bundle["terminal"],
                         {"reason": "trigger", "sequence": sequence, "kind": kind, "arg0": arg0})
        self.assertEqual(bundle["recorder"]["triggers"]["fired"], 1)
        self.assertEqual(bundle["recorder"]["recorded"], recorded)

    def test_untriggered_bundle_records_mode_none(self):
        bundle, _, _ = self._run("pc", "hle,sched;16")
        flight_diff.validate_bundle(bundle)
        triggers = bundle["recorder"]["triggers"]
        self.assertEqual((triggers["mode"], triggers["pc"], triggers["ge_draw"],
                          triggers["checkpoint"]), ("none", None, None, None))
        self.assertIsNone(bundle["recorder"]["watch_range"])
        self.assertEqual(bundle["terminal"]["reason"], "exit")
        self.assertEqual(bundle["recorder"]["recorded"], 6)

    def test_pc_mode_fires_at_the_first_event_at_that_pc_not_its_return_address(self):
        bundle, _, _ = self._run("pc", "hle,sched;16", f"pc:0x{TRIGGER_PC_B:08x}")
        self._assert_trigger(bundle, kind=1, arg0=TRIGGER_PC_B, sequence=4, recorded=4)
        self.assertEqual(bundle["recorder"]["triggers"]["pc"], TRIGGER_PC_B)
        matched = bundle["events"][-1]
        self.assertEqual((matched["arg2"], matched["arg3"]), (TRIGGER_PC_B, TRIGGER_PC_B + 8))
        # The freeze caught the import mid-call; the final rewrite carries its arguments and
        # its return value.
        self.assertEqual(matched["arguments"], [7, 2, 3, 4])
        self.assertEqual(matched["return_value"], 0x80000000)

    def test_ge_draw_mode_fires_at_the_nth_draw(self):
        bundle, _, _ = self._run("ge-draw", "ge,present;16", "ge-draw:2")
        self._assert_trigger(bundle, kind=25, arg0=2, sequence=3, recorded=3)
        self.assertEqual(bundle["events"][-1]["arg3"], 4)

    def test_a_problem_mark_is_a_present_event_a_checkpoint_can_stop_at(self):
        """#3404: the pause menu's mark is recorded with the present class, and a run can keep the
        events around it."""
        bundle, _, _ = self._run("problem-mark", "sched,present;16")
        flight_diff.validate_bundle(bundle)
        mark = bundle["events"][1]
        self.assertEqual((mark["class"], mark["kind"]), ("present", 38))
        self.assertEqual([mark[f"arg{i}"] for i in range(4)], [2, 1234, 20500, 1])
        bundle, _, _ = self._run("problem-mark", "sched,present;16", "checkpoint:38:1:1",
                                 tag="problem-mark-checkpoint")
        self._assert_trigger(bundle, kind=38, arg0=1, sequence=2, recorded=3)
        bundle, _, _ = self._run("problem-mark", "sched;16", tag="problem-mark-off")
        self.assertEqual([event["kind"] for event in bundle["events"]], [3, 3],
                         "a recorder without the present class takes no mark")

    def test_watch_class_records_value_changes_only(self):
        bundle, _, stderr = self._run("watch", "watch;16", watch="0x08a00000:8")
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["recorder"]["watch_range"], {"address": 0x08A00000, "length": 8})
        stores = [(event["arg0"], event["arg1"], event["arg2"], event["arg3"])
                  for event in bundle["events"]]
        self.assertEqual(stores, [
            (0x08800100, 0x08A00000, 4, 0x11223344),
            (0x0880010C, 0x08A00002, 1 | flight_diff.WATCH_KNOWN_BIT, 0x99),
            (0x08800110, 0x08A00006, 4, 0xAABBCCDD),
        ])
        self.assertEqual(stderr.count("SR_WATCH: pc="), 4, "one report per overlapping store")
        # #2809: the old fields keep their order, so the old prefix still matches, and the
        # context is appended after them.
        lines = [line for line in stderr.splitlines() if line.startswith("SR_WATCH: pc=")]
        self.assertEqual(lines[0],
                         "SR_WATCH: pc=0x08800100 addr=0x08a00000 val=0x11223344 width=4 vblank=0"
                         " ra=0x08804abc sp=0x09ffe0c0 thread=0x00000415 old=0x00000000")
        self.assertEqual(lines[2],
                         "SR_WATCH: pc=0x0880010c addr=0x08a00002 val=0x00000099 width=1 vblank=0"
                         " ra=0x08804abc sp=0x09ffe0c0 thread=0x00000415 old=0x00000022")
        self.assertEqual(lines[3],
                         "SR_WATCH: pc=0x08800110 addr=0x08a00006 val=0xaabbccdd width=4 vblank=0"
                         " ra=none sp=none thread=0x00000000 old=0x00000000")

    def test_a_recorded_watch_does_not_move(self):
        """A bundle names one range for all its watch events (#2809)."""
        bundle, _, _ = self._run("repoint", "watch;16", watch="0x08a00000:8", output="moved=-2\n")
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["recorder"]["watch_range"], {"address": 0x08A00000, "length": 8})
        self.assertEqual([event["arg0"] for event in bundle["events"]], [0x08800100])
        self._run("repoint", "hle;16", watch="0x08a00000:8", output="moved=1\n")

    def test_watch_mode_fires_at_the_first_change_and_checkpoint_at_a_later_one(self):
        first, _, _ = self._run("watch", "watch;16", "watch", "0x08a00000:8", tag="watch-first")
        self._assert_trigger(first, kind=31, arg0=0x08A00000, sequence=1, recorded=1)
        second, _, _ = self._run("watch", "watch;16", "checkpoint:31:2:0", "0x08a00000:8",
                                 tag="watch-second")
        self._assert_trigger(second, kind=31, arg0=2, sequence=2, recorded=2)
        self.assertTrue(second["events"][-1]["arg2"] & flight_diff.WATCH_KNOWN_BIT)

    def test_checkpoint_keeps_its_after_window_within_the_ring_limit(self):
        bundle, _, _ = self._run("checkpoint", "sched;4", "checkpoint:3:2:2")
        self._assert_trigger(bundle, kind=3, arg0=2, sequence=3, recorded=5)
        self.assertEqual(bundle["recorder"]["dropped"], 1)
        self.assertEqual([event["sequence"] for event in bundle["events"]], [2, 3, 4, 5])
        self.assertEqual(bundle["recorder"]["triggers"]["checkpoint"],
                         {"kind": 3, "occurrence": 2, "after": 2})

    def test_a_run_ending_inside_the_window_keeps_the_trigger_terminal(self):
        bundle, _, _ = self._run("checkpoint", "sched;8", "checkpoint:3:4:3", tag="short-window")
        self._assert_trigger(bundle, kind=3, arg0=4, sequence=7, recorded=8)

    def test_a_fatal_inside_the_window_wins_the_terminal(self):
        bundle, _, _ = self._run("checkpoint-fatal", "sched,fatal;8", "checkpoint:3:1:3")
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["terminal"]["reason"], "fatal")
        self.assertEqual(bundle["terminal"]["kind"], 12)
        self.assertEqual(bundle["recorder"]["recorded"], 3)

    def test_a_fatal_on_the_last_event_the_window_owes_still_wins_the_terminal(self):
        # The window opens at the second pick and owes one event; the fatal is that event.
        # A terminal never spends the window, so it is the terminal, not a trigger freeze.
        bundle, _, _ = self._run("checkpoint-fatal", "sched,fatal;8", "checkpoint:3:2:1",
                                 tag="last-owed-fatal")
        flight_diff.validate_bundle(bundle)
        self.assertEqual(bundle["terminal"]["reason"], "fatal")
        self.assertEqual(bundle["terminal"]["kind"], 12)
        self.assertEqual(bundle["terminal"]["arg0"], 0x0C)
        self.assertEqual(bundle["recorder"]["recorded"], 3)

    def test_a_refusal_that_fires_a_mode_is_counted_in_the_bundle(self):
        refusal_pc = 0x08900100
        cases = (
            (f"pc:0x{refusal_pc:08x}", {"reason": "trigger", "sequence": 2, "kind": 2,
                                        "arg0": refusal_pc}, 2),
            ("checkpoint:2:1:0", {"reason": "trigger", "sequence": 2, "kind": 2, "arg0": 1}, 2),
            ("checkpoint:3:1:1", {"reason": "trigger", "sequence": 1, "kind": 3, "arg0": 1}, 2),
        )
        for index, (trigger, terminal, recorded) in enumerate(cases):
            with self.subTest(trigger=trigger):
                bundle, _, _ = self._run("refusal", "sched,unsupported;8", trigger,
                                         tag=f"refusal-mode{index}")
                flight_diff.validate_bundle(bundle)
                self.assertEqual(bundle["terminal"], terminal)
                self.assertEqual(bundle["recorder"]["recorded"], recorded)
                refusals = bundle["refusals"]
                self.assertEqual(refusals["count"], 1)
                self.assertEqual(refusals["first_nid"], 0x1579A159)
                self.assertEqual(refusals["first_pc"], refusal_pc)
                self.assertEqual(refusals["nids"], [{"nid": 0x1579A159, "count": 1}])

    def test_refused_specs_disable_the_recorder_and_say_why(self):
        cases = (
            ("pc", "hle;8", "pc:", None),
            ("pc", "hle;8", "pc:0x1g", None),
            ("pc", "hle;8", "pc:0x100000000", None),
            ("ge-draw", "ge;8", "ge-draw:0", None),
            ("ge-draw", "present;8", "ge-draw:2", None),
            ("watch", "hle;8", "watch", None),
            ("checkpoint", "sched,fatal;8", "checkpoint:13:1:0", None),
            ("checkpoint", "sched;4", "checkpoint:3:1:4", None),
            ("checkpoint", "sched;8", "checkpoint:99:1:0", None),
            ("checkpoint", "hle;8", "checkpoint:3:1:0", None),
            ("checkpoint", "sched;8", "checkpoint:3:0:0", None),
            ("pc", "hle;8", "bogus", None),
        )
        for index, (scenario, flight, trigger, watch) in enumerate(cases):
            with self.subTest(trigger=trigger, flight=flight):
                bundle, _, stderr = self._run(scenario, flight, trigger, watch, tag=f"refused{index}")
                self.assertIsNone(bundle, "a refused trigger spec must not record")
                self.assertIn("SR_FLIGHT_TRIGGER:", stderr)
                self.assertIn("recorder disabled", stderr)

    def test_watch_class_needs_a_small_armed_watch_range(self):
        for index, watch in enumerate((None, "0x08a00000:65")):
            with self.subTest(watch=watch):
                bundle, _, stderr = self._run("watch", "watch;8", None, watch, tag=f"range{index}")
                self.assertIsNone(bundle)
                self.assertIn("the watch class needs SR_WATCH=ADDR:LEN with LEN at most 64", stderr)

    def test_flight_diff_names_the_first_divergence_under_one_trigger_policy(self):
        trigger = f"pc:0x{TRIGGER_PC_B:08x}"
        _, baseline, _ = self._run("pc", "hle,sched;16", trigger, tag="diff-pc")
        _, injected, _ = self._run("pc", "hle,sched;16", trigger, name="injected", tag="diff-pc")
        _, other_policy, _ = self._run("pc", "hle,sched;16", f"pc:0x{TRIGGER_PC_A:08x}",
                                       tag="diff-other")
        tool = str(ROOT / "tools" / "flight_diff.py")
        result = subprocess.run([sys.executable, tool, str(baseline), str(injected)],
                                capture_output=True, text=True, timeout=RUN_TIMEOUT_S, check=False)
        self.assertEqual(result.returncode, flight_diff.EXIT_DIVERGENCE, result.stdout + result.stderr)
        self.assertIn(f"trigger mode: pc=0x{TRIGGER_PC_B:08x}", result.stdout)
        self.assertIn("DIVERGENCE: sequence 2", result.stdout)
        result = subprocess.run([sys.executable, tool, str(baseline), str(other_policy)],
                                capture_output=True, text=True, timeout=RUN_TIMEOUT_S, check=False)
        self.assertEqual(result.returncode, flight_diff.EXIT_INCOMPARABLE,
                         result.stdout + result.stderr)
        self.assertIn("trigger policies differ", result.stdout)


class RecorderTriggerHotPathTests(unittest.TestCase):
    """Checking a trigger mode stays arithmetic (#320 acceptance 5, #1433 item 3).

    tools/test_flight_diff.py RecorderTimingTests already refuses any sleep, yield or
    scheduler call in the recorder. This adds the trigger and watch paths: recording an event,
    checking a mode and noting a watched store do no I/O, no environment read and no heap
    work. The only I/O is the one bundle write at a freeze, a terminal or exit.
    """

    HOT_PATHS = ("static uint64_t record_locked(", "static uint64_t record_checked(",
                 "static void trigger_after_record(",
                 "static void check_trigger(", "static int event_pc(",
                 "static void watch_flight_note(", "void sr_flight_record(",
                 "uint64_t sr_flight_hle_import(", "int sr_flight_class_enabled(")
    IO = re.compile(r"\b(?:fopen|fprintf|fputs|fputc|fwrite|fflush|getenv|malloc|free)\s*\(")

    def _source(self) -> str:
        return re.sub(r"/\*.*?\*/|//[^\n]*", "", RECORDER.read_text(encoding="utf-8"), flags=re.S)

    @staticmethod
    def _body(source: str, signature: str) -> str:
        start = source.index(signature)
        # Skip forward declarations: the definition is the occurrence whose "{" precedes any ";".
        while source.index(";", start) < source.index("{", start):
            start = source.index(signature, start + 1)
        brace = source.index("{", start)
        depth = 0
        for index in range(brace, len(source)):
            depth += {"{": 1, "}": -1}.get(source[index], 0)
            if depth == 0:
                return source[brace:index + 1]
        raise AssertionError(f"unterminated body for {signature}")

    def test_a_bundle_rewrite_never_deletes_the_previous_bundle_first(self):
        # The bundle is rewritten several times in a run (provisional refusals, a freeze,
        # the terminal). Removing the old one before the rename left no bundle at all when
        # the process died between the two calls; the replace is one step on both hosts.
        body = self._body(self._source(), "static int write_bundle(int reason)")
        self.assertNotIn("remove(output)", body)
        self.assertIn("MoveFileExA(temporary, output, MOVEFILE_REPLACE_EXISTING", body)
        self.assertIn("rename(temporary, output) == 0", body)
        self.assertLess(body.index("#if defined(_WIN32)"), body.index("MoveFileExA("))

    def test_event_and_trigger_paths_do_no_io_or_allocation(self):
        source = self._source()
        for signature in self.HOT_PATHS:
            with self.subTest(path=signature):
                self.assertEqual(self.IO.findall(self._body(source, signature)), [],
                                 "recording or checking a trigger must not touch I/O or the heap")


class IncrementalIdentityTests(unittest.TestCase):
    """#4889: an incremental build with a newly supplied identity rebuilds the recorder.

    The identity stamp used to be a plain prerequisite of flight_recorder.o. With the
    Makefile's catch-all ``.SECONDARY:``, a missing prerequisite with no prerequisites of
    its own counts as made, so a build that first had no identity kept the
    ``.flight-identity-none-none`` stamp, and an object recording none, after a later build
    with ``SR_SOURCE_COMMIT`` and ``SOURCE_DATE_EPOCH``.
    """

    RECORDERS = ("flight_recorder.o", "portable-core/flight_recorder.o")

    def _make_recorder(
        self, build_root: Path, *overrides: str, targets: tuple[str, ...] = RECORDERS,
    ) -> subprocess.CompletedProcess[str]:
        make = _find_make()
        environment = dict(os.environ)
        environment.pop("SOURCE_DATE_EPOCH", None)
        environment.pop("SR_SOURCE_COMMIT", None)
        build_dir = (build_root / "identity").as_posix()
        return subprocess.run(
            [make, "--no-print-directory", f"BUILD_ROOT={build_root.as_posix()}",
             f"BUILD_DIR={build_dir}", *overrides, *(f"{build_dir}/{target}" for target in targets)],
            cwd=ROOT, capture_output=True, text=True, timeout=600, env=environment, check=False,
        )

    @requires_compiler
    def test_a_new_identity_rebuilds_the_recorder_incrementally(self):
        if not _find_make():
            self.skipTest("GNU Make is not on PATH")
        build_root = _scratch_build_root(self, "identity-incremental")
        build_dir = build_root / "identity"
        recorders = [build_dir / target for target in self.RECORDERS]
        identity = (f"SR_SOURCE_COMMIT={FAKE_COMMIT}", f"SOURCE_DATE_EPOCH={FAKE_EPOCH}")

        result = self._make_recorder(build_root, "SR_SOURCE_COMMIT=")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(sorted(path.name for path in build_dir.glob(".flight-identity-*")),
                         [".flight-identity-none-none"])
        for recorder in recorders:
            self.assertNotIn(FAKE_COMMIT.encode("ascii"), recorder.read_bytes())
            # Make must rebuild even when the new stamp is older than the existing object.
            stat = recorder.stat()
            os.utime(recorder, ns=(stat.st_atime_ns, stat.st_mtime_ns + 3600 * 10**9))

        result = self._make_recorder(build_root, *identity)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(sorted(path.name for path in build_dir.glob(".flight-identity-*")),
                         [f".flight-identity-{FAKE_COMMIT}-{FAKE_EPOCH}"])
        for target, recorder in zip(self.RECORDERS, recorders, strict=True):
            with self.subTest(target=target):
                self.assertTrue(FAKE_COMMIT.encode("ascii") in recorder.read_bytes(),
                                f"{target} still records the earlier identity")

        # The same identity again rebuilds nothing.
        before = [recorder.stat().st_mtime_ns for recorder in recorders]
        result = self._make_recorder(build_root, *identity)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual([recorder.stat().st_mtime_ns for recorder in recorders], before)

    @requires_compiler
    def test_a_failed_identity_stamp_fails_each_recorder_build(self):
        if not _find_make():
            self.skipTest("GNU Make is not on PATH")
        build_root = _scratch_build_root(self, "identity-stamp-failure")
        profile_tool = build_root.parent / "refuse_flight_stamp.py"
        profile_tool.write_text(
            "import runpy\n"
            "import sys\n"
            "if sys.argv[1:2] == ['stamp'] and '.flight-identity-*' in sys.argv:\n"
            "    sys.exit('test refusal to write the flight identity stamp')\n"
            "runpy.run_path('tools/build_profile.py', run_name='__main__')\n",
            encoding="utf-8",
        )
        result = self._make_recorder(build_root, "SR_SOURCE_COMMIT=")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

        for target in self.RECORDERS:
            with self.subTest(target=target):
                result = self._make_recorder(
                    build_root, f"SR_SOURCE_COMMIT={FAKE_COMMIT}", f"SOURCE_DATE_EPOCH={FAKE_EPOCH}",
                    f"BUILD_PROFILE_TOOL={profile_tool.as_posix()}", targets=(target,),
                )
                output = result.stdout + result.stderr
                self.assertIn("test refusal to write the flight identity stamp", output)
                self.assertNotEqual(result.returncode, 0, output)
                self.assertIn("Could not record the flight recorder build identity", output)


class MakeIdentityResolutionTests(unittest.TestCase):
    """How the Makefile resolves the commit that becomes ``build.build_id``.

    The default used to be a bare ``$(shell git rev-parse HEAD)``. Make spawns a
    missing program itself, so on a host without git on PATH -- the Windows
    runtime compile gate runs in an MSYS2 shell that has none -- the build log
    carried ``process_begin: CreateProcess(NULL, git rev-parse HEAD, ...) failed``
    and every binary of that job recorded an empty identity. These tests pin the
    replacement contract: a missing git yields an empty identity and NO error
    text, an identity the caller supplies wins outright, and no default reaches
    for git through make's own process spawn.
    """

    def _resolved(self, *overrides: str, env: dict[str, str] | None = None):
        """Resolve SR_SOURCE_COMMIT the way the Makefile does, in a dry run.

        ``clean-preview`` is a real target that skips every parse-time side
        effect (profile stamps, build directories, toolchain discovery), so the
        dump shows the resolved identity without the tree being touched. ``-p``
        makes GNU Make print its variable database.
        """
        make = shutil.which("mingw32-make") or shutil.which("make")
        self.assertTrue(make, "GNU Make is required for the build-identity check")
        assert make is not None
        environment = dict(os.environ)
        environment.update(env or {})
        # A scratch BUILD_ROOT: even a dry run parses the Makefile, and that writes the
        # SDL3 discovery fragment beneath BUILD_ROOT, which must not be the checkout's
        # build/. The scratch path is Make-safe (no whitespace) by construction.
        build_root = _scratch_build_root(self, "identity-probe")
        result = subprocess.run(
            [make, "--no-print-directory", "-p", "-n", "clean-preview",
             f"BUILD_ROOT={build_root.as_posix()}", *overrides],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=300,
            env=environment,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # GNU Make prints the variable database twice and marks a value with `:=`
        # (file origin) or `=` (command line/environment origin); both spellings
        # carry the resolved identity, and both must agree.
        values: set[str] = set()
        for line in result.stdout.splitlines():
            match = re.match(r"^SR_SOURCE_COMMIT\s*(:?=)\s*(.*)$", line)
            if match:
                values.add(match.group(2).strip())
        return values, result.stdout + result.stderr

    def test_no_identity_default_spawns_git_through_make(self):
        makefile = read_makefile(ROOT)
        self.assertIn("GIT ?= git", makefile)
        self.assertNotIn("$(shell git rev-parse HEAD)", makefile)
        # Every commit-stamped default reads the one guarded resolution.
        for name in ("SR_SOURCE_COMMIT", "PSP_ORACLE_SOURCE_COMMIT", "PSP_VFPU_ORACLE_COMMIT"):
            with self.subTest(variable=name):
                self.assertRegex(makefile, rf"(?m)^{name} \?= \$\(NK_GIT_REV_HEAD\)$")

    def test_missing_git_yields_no_identity_and_no_error_text(self):
        values, output = self._resolved("GIT=/nonexistent/nakagawa-no-such-git")
        self.assertEqual(values, {""}, output)
        for noise in ("process_begin", "CreateProcess", "No such file or directory"):
            self.assertNotIn(noise, output)

    def test_caller_supplied_identity_wins_over_git(self):
        for overrides, env in (
            ((f"SR_SOURCE_COMMIT={FAKE_COMMIT}",), None),
            ((), {"SR_SOURCE_COMMIT": FAKE_COMMIT}),
        ):
            with self.subTest(env=bool(env)):
                values, output = self._resolved(
                    *overrides, env=env or {}
                )
                self.assertEqual(values, {FAKE_COMMIT}, output)

    def test_epoch_with_a_leading_zero_is_refused_by_make(self):
        make = shutil.which("mingw32-make") or shutil.which("make")
        self.assertTrue(make, "GNU Make is required for the build-identity check")
        environment = dict(os.environ)
        environment["SOURCE_DATE_EPOCH"] = f"0{FAKE_EPOCH}"
        result = subprocess.run(
            [make, "--no-print-directory", "-n", "clean-preview",
             f"BUILD_ROOT={_scratch_build_root(self, 'identity-zero-epoch').as_posix()}"],
            cwd=ROOT, capture_output=True, text=True, timeout=300, env=environment, check=False,
        )
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("SOURCE_DATE_EPOCH must be a decimal Unix timestamp", result.stderr)

    def test_caller_supplied_identity_wins_over_a_missing_git(self):
        """The Windows job's environment: no git, identity forwarded by CI."""
        values, output = self._resolved(
            "GIT=/nonexistent/nakagawa-no-such-git",
            env={"SR_SOURCE_COMMIT": FAKE_COMMIT},
        )
        self.assertEqual(values, {FAKE_COMMIT}, output)
        self.assertNotIn("process_begin", output)

    def test_psmf_media_selftest_recipe_forwards_build_identity(self):
        """The direct media selftest compile emits identity-bound bundles."""
        make = shutil.which("mingw32-make") or shutil.which("make")
        self.assertTrue(make, "GNU Make is required for the build-identity check")
        environment = os.environ.copy()
        environment["SOURCE_DATE_EPOCH"] = FAKE_EPOCH
        result = subprocess.run(
            [
                make,
                "--no-print-directory",
                "--dry-run",
                f"BUILD_ROOT={_scratch_build_root(self, 'flight-media-identity').as_posix()}",
                f"SR_SOURCE_COMMIT={FAKE_COMMIT}",
                "psmf-media-selftest",
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
            timeout=300,
            env=environment,
            check=False,
        )
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        continuation_crlf = chr(92) + chr(13) + chr(10)
        continuation_lf = chr(92) + chr(10)
        flattened = result.stdout.replace(continuation_crlf, " ").replace(
            continuation_lf, " "
        )
        compile_line = next(
            line
            for line in flattened.splitlines()
            if "tests/native/psmf_media_selftest.c" in line
        )
        self.assertIn("-DSR_BUILD_ID=", compile_line)
        self.assertIn(FAKE_COMMIT, compile_line)
        self.assertIn(f"-DSR_SOURCE_DATE_EPOCH={FAKE_EPOCH}", compile_line)


class ReproducibleFlagsMakefileTests(unittest.TestCase):
    """Makefile emits COFF/PE determinism flags only for the targets and compilers that need them."""

    def test_makefile_wires_reproducible_flags_for_windows_and_clang_only(self):
        makefile = read_makefile(ROOT)
        clang_detect = (
            "RECOMP_CC_IS_CLANG := $(findstring clang version,$(shell $(CC) --version 2>&1))"
        )
        self.assertEqual(makefile.count(clang_detect), 1)
        win_start = makefile.index("ifeq ($(NK_TARGET_OS),windows)\nVULKAN_LIB_NAME")
        win_else = makefile.index("\nelse\n", win_start)
        win_end = makefile.index("\nendif\n", win_else)
        win_block = makefile[win_start:win_else]
        non_win_block = makefile[win_else:win_end]

        self.assertIn(
            "REPRODUCIBLE_COMPILE_FLAG := $(if $(RECOMP_CC_IS_CLANG),"
            "-mno-incremental-linker-compatible,)",
            win_block,
        )
        self.assertIn("REPRODUCIBLE_LINK_FLAG := -Wl,--no-insert-timestamp", win_block)
        self.assertRegex(non_win_block, r"(?m)^REPRODUCIBLE_COMPILE_FLAG :=$")
        self.assertRegex(non_win_block, r"(?m)^REPRODUCIBLE_LINK_FLAG :=$")

        for var in ("CFLAGS", "PORTABLE_CORE_CFLAGS", "GE_CFLAGS", "RECOMP_FLAGS"):
            with self.subTest(variable=var):
                self.assertIn(f"override {var} += $(REPRODUCIBLE_COMPILE_FLAG)", makefile)
        self.assertIn("LIBCHDR_CFLAGS += $(REPRODUCIBLE_COMPILE_FLAG)", makefile)
        self.assertIn("override LDFLAGS += $(REPRODUCIBLE_LINK_FLAG)", makefile)
        for target in ("strbuf-selftest:", "xr-selftest:"):
            with self.subTest(target=target):
                start = makefile.index(f"\n{target}\n")
                recipe = makefile[start:makefile.index("\n\n", start)]
                self.assertIn("$(REPRODUCIBLE_COMPILE_FLAG)", recipe)
                self.assertIn("$(REPRODUCIBLE_LINK_FLAG)", recipe)

    def test_compiler_info_emits_determinism_flags_only_for_matching_compiler_and_target(self):
        if not _find_make():
            self.skipTest("GNU Make is not on PATH")
        cases = (
            (
                "windows-clang",
                ("OS=Windows_NT", "RECOMP_CC_IS_CLANG=clang version"),
                "-mno-incremental-linker-compatible",
                "-Wl,--no-insert-timestamp",
            ),
            (
                "windows-gcc",
                ("OS=Windows_NT", "RECOMP_CC_IS_CLANG="),
                "",
                "-Wl,--no-insert-timestamp",
            ),
            (
                "posix-clang",
                ("OS=", "RECOMP_CC_IS_CLANG=clang version"),
                "",
                "",
            ),
            (
                "posix-gcc",
                ("OS=", "RECOMP_CC_IS_CLANG="),
                "",
                "",
            ),
            (
                "android-clang",
                ("OS=Windows_NT", "NK_TARGET=android", "RECOMP_CC_IS_CLANG=clang version"),
                "",
                "",
            ),
        )
        for label, overrides, expected_compile, expected_link in cases:
            with self.subTest(case=label):
                info = _compiler_info(*overrides)
                self.assertEqual(info.get("REPRODUCIBLE_COMPILE_FLAG", ""), expected_compile)
                self.assertEqual(info.get("REPRODUCIBLE_LINK_FLAG", ""), expected_link)
                for var in ("CFLAGS", "GE_CFLAGS", "RECOMP_FLAGS"):
                    words = shlex.split(info.get(var, ""))
                    if expected_compile:
                        self.assertIn(expected_compile, words, f"{label}: {var}")
                    else:
                        self.assertNotIn(
                            "-mno-incremental-linker-compatible", words, f"{label}: {var}"
                        )
                ld_words = shlex.split(info.get("LDFLAGS", ""))
                if expected_link:
                    self.assertIn(expected_link, ld_words, f"{label}: LDFLAGS")
                else:
                    self.assertNotIn("-Wl,--no-insert-timestamp", ld_words, f"{label}: LDFLAGS")


if __name__ == "__main__":
    unittest.main()
