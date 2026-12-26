# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Unit tests for tools/format_portability_check.py."""

from __future__ import annotations

import contextlib
import io
import os
from pathlib import Path
import re
import subprocess
import tempfile
import types
import unittest
from unittest import mock

from tools.format_portability_check import (
    ToolchainUnavailable,
    check_format_portability,
    ensure_title_config_header,
    generate_shim_headers,
    get_core_sources,
    host_long_width,
    kernel_header_fallback,
    main,
    narrow_long_flags,
    resolve_compiler,
    target_macros,
    x86_float_math_flags,
)

REPO_ROOT = Path(__file__).resolve().parent.parent
TITLE_CONFIG_HEADER = Path("build") / "title-config" / "generic" / "sr_title_config.h"
FALLBACK_TITLE_CONFIG = (
    "#ifndef SR_TITLE_CONFIG_GENERATED_H\n#define SR_TITLE_CONFIG_GENERATED_H\n#endif\n"
)


def write_title_config_generator(repo: Path, body: str) -> Path:
    """Write a synthetic tools/title_runtime_config.py that runs ``body``."""
    (repo / "tools").mkdir(parents=True, exist_ok=True)
    script = repo / "tools" / "title_runtime_config.py"
    script.write_text(
        "import argparse\nfrom pathlib import Path\n"
        "parser = argparse.ArgumentParser()\nparser.add_argument('--output', type=Path)\n"
        "output = parser.parse_args().output\n" + body,
        encoding="utf-8",
    )
    return script


def synthetic_path_class(*, is_dir: bool = False) -> tuple[type, list[tuple[str, tuple[str, ...]]]]:
    """Return a Path stand-in class plus the (method, parts) calls it records.

    ``Path`` is patched with the class where a test must not read the host filesystem: the
    stand-in spells its parts back as a POSIX path, reports no file as existing, answers
    is_dir() from the given flag, and records what each answer was asked about.
    """
    calls: list[tuple[str, tuple[str, ...]]] = []

    class SyntheticPath:
        def __init__(self, *parts: object) -> None:
            self.parts = tuple(str(part) for part in parts)

        def __truediv__(self, other: object) -> "SyntheticPath":
            return SyntheticPath(*self.parts, other)

        def __str__(self) -> str:
            return "/".join(self.parts)

        def exists(self) -> bool:
            calls.append(("exists", self.parts))
            return False

        def is_dir(self) -> bool:
            calls.append(("is_dir", self.parts))
            return is_dir

    return SyntheticPath, calls


class TestFormatPortabilityCheck(unittest.TestCase):
    def setUp(self) -> None:
        self.temp_dir = tempfile.TemporaryDirectory()
        self.test_root = Path(self.temp_dir.name)
        self.shim_dir = self.test_root / "shim"

    def tearDown(self) -> None:
        self.temp_dir.cleanup()

    def test_synthetic_bad_uint32_specifier_fails(self) -> None:
        """A synthetic file printing uint32_t with %u must fail the 32-bit newlib check."""
        bad_c = self.test_root / "bad_uint32.c"
        bad_c.write_text(
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "void test_bad(uint32_t val) {\n"
            '    printf("val=%u\\n", val);\n'
            "}\n",
            encoding="utf-8",
        )
        failed, errors = check_format_portability(
            files=[str(bad_c)],
            shim_dir=self.shim_dir,
            narrow_long=False,
        )
        self.assertEqual(failed, 1)
        self.assertEqual(len(errors), 1)
        self.assertIn("error: format", errors[0])

    def test_synthetic_bad_int32_specifier_fails(self) -> None:
        """A synthetic file printing int32_t with %d must fail the 32-bit newlib check."""
        bad_c = self.test_root / "bad_int32.c"
        bad_c.write_text(
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "void test_bad(int32_t val) {\n"
            '    printf("val=%d\\n", val);\n'
            "}\n",
            encoding="utf-8",
        )
        failed, errors = check_format_portability(
            files=[str(bad_c)],
            shim_dir=self.shim_dir,
            narrow_long=False,
        )
        self.assertEqual(failed, 1)
        self.assertEqual(len(errors), 1)
        self.assertIn("error: format", errors[0])

    def test_synthetic_fixed_specifiers_pass(self) -> None:
        """A synthetic file printing uint32_t/int32_t with PRI macros must pass."""
        good_c = self.test_root / "good.c"
        good_c.write_text(
            "#include <errno.h>\n"
            "#include <stdint.h>\n"
            "#include <inttypes.h>\n"
            "#include <stdio.h>\n"
            "void test_good(uint32_t u, int32_t s, size_t n, intmax_t m) {\n"
            '    printf("u=%" PRIu32 " s=%" PRId32 " x=0x%08" PRIx32 "\\n", u, s, u);\n'
            '    printf("cast=%u\\n", (unsigned)u);\n'
            "    /* the shim must carry the C11 limits the core uses */\n"
            '    printf("n=%zu max=%zu ptr=%" PRIdMAX " m=%" PRIdMAX " e=%d\\n", n, (size_t)SIZE_MAX,\n'
            "           (intmax_t)INTPTR_MAX, m, errno);\n"
            "}\n",
            encoding="utf-8",
        )
        failed, errors = check_format_portability(
            files=[str(good_c)],
            shim_dir=self.shim_dir,
            narrow_long=False,
        )
        self.assertEqual(failed, 0, "\n".join(errors))
        self.assertEqual(len(errors), 0)

    def test_cli_invocations(self) -> None:
        """The CLI main() must exit 0 on clean files and 1 on bad files."""
        good_c = self.test_root / "cli_good.c"
        good_c.write_text(
            "#include <stdint.h>\n"
            "#include <inttypes.h>\n"
            "#include <stdio.h>\n"
            "void f(uint32_t x) { printf(\"%\" PRIx32 \"\\n\", x); }\n",
            encoding="utf-8",
        )
        bad_c = self.test_root / "cli_bad.c"
        bad_c.write_text(
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "void f(uint32_t x) { printf(\"%x\\n\", x); }\n",
            encoding="utf-8",
        )

        rc_good = main(["--shim-dir", str(self.shim_dir), "--allow-wide-long", str(good_c)])
        self.assertEqual(rc_good, 0)

        rc_bad = main(["--shim-dir", str(self.shim_dir), "--allow-wide-long", str(bad_c)])
        self.assertEqual(rc_bad, 1)

    def test_missing_compiler_is_the_toolchain_exit_code(self) -> None:
        """A compiler that is not installed is exit 2, the fail-closed contract, never a traceback."""
        good_c = self.test_root / "any.c"
        good_c.write_text("int f(void) { return 0; }\n", encoding="utf-8")
        rc = main(["--compiler", "no-such-c-compiler-7f3a", "--allow-wide-long", str(good_c)])
        self.assertEqual(rc, 2)

    def test_long_width_decides_the_32_bit_flag(self) -> None:
        """An LP64 host compiles the check with -m32; ILP32 and LLP64 hosts need nothing."""
        self.assertEqual(narrow_long_flags(8), ["-m32"])
        self.assertEqual(narrow_long_flags(4), [])
        self.assertIn(host_long_width(resolve_compiler("gcc")), (4, 8))

    def _check_command(self, default_macros: list[str], m32_macros: list[str]) -> list[str]:
        """Run the check on one file with a scripted compiler; return that file's compile command.

        The scripted compiler answers the predefined-macro probe with m32_macros when -m32 is on
        the command line and default_macros otherwise, and accepts every compile.
        """
        calls: list[list[str]] = []

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            calls.append(list(args))
            stdout = ""
            if "-dM" in args:
                macros = m32_macros if "-m32" in args else default_macros
                stdout = "".join(f"#define {macro}\n" for macro in macros)
            return subprocess.CompletedProcess(args, 0, stdout, "")

        source = self.test_root / "any.c"
        source.write_text("int f(void) { return 0; }\n", encoding="utf-8")
        with mock.patch("tools.format_portability_check.run_compiler", scripted):
            failed, errors = check_format_portability(files=[str(source)], shim_dir=self.shim_dir)
        self.assertEqual(failed, 0, "\n".join(errors))
        commands = [call for call in calls if "-Werror=format" in call]
        self.assertEqual(len(commands), 1, calls)
        return commands[0]

    def test_32_bit_x86_check_build_uses_sse_float_math(self) -> None:
        """The -m32 build of an LP64 x86 host is one the core supports: SSE2 float arithmetic.

        src/rt/fp_convert.h refuses x87 float math, GCC's 32-bit x86 default. Failing before: the
        check compiled the core with -m32 alone, so every file that reaches fp_convert.h stopped at
        the header's #error and the hosted check failed for a reason that is not a format error.
        """
        lp64 = ["__SIZEOF_LONG__ 8", "__x86_64__ 1", "__SSE2__ 1", "__SSE_MATH__ 1"]
        for m32_macros in (["__SIZEOF_LONG__ 4", "__i386__ 1"],
                           ["__SIZEOF_LONG__ 4", "__i386__ 1", "__SSE2__ 1"]):
            command = self._check_command(lp64, m32_macros)
            self.assertIn("-m32", command)
            self.assertIn("-msse2", command)
            self.assertIn("-mfpmath=sse", command)
        # A native 32-bit x86 compiler needs no -m32 and the same float-math flags.
        command = self._check_command(["__SIZEOF_LONG__ 4", "__i386__ 1"], [])
        self.assertNotIn("-m32", command)
        self.assertIn("-msse2", command)
        self.assertIn("-mfpmath=sse", command)

    def test_other_targets_get_no_float_math_flags(self) -> None:
        """Only x87 float math on 32-bit x86 is corrected; no other target is given x86 flags.

        x86-64 (LLP64 Windows included) and a 32-bit x86 compiler already set for SSE math need nothing, and
        a host with no supported FP backend (32-bit ARM) must still reach the header's refusal.
        """
        for macros in (["__SIZEOF_LONG__ 4", "__x86_64__ 1", "__SSE2__ 1", "__SSE_MATH__ 1"],
                       ["__SIZEOF_LONG__ 4", "__i386__ 1", "__SSE2__ 1", "__SSE_MATH__ 1"],
                       ["__SIZEOF_LONG__ 4", "__arm__ 1"]):
            command = self._check_command(macros, [])
            self.assertFalse(
                [flag for flag in command if flag in ("-m32", "-msse2") or flag.startswith("-mfpmath")],
                command,
            )

    def test_float_math_flags_satisfy_the_core_fp_guard(self) -> None:
        """With a compiler that can target 32-bit x86, the chosen flags build fp_convert.h.

        The same translation unit without them still stops at the header's #error: the check does
        not switch the guard off, it compiles a configuration the guard admits.
        """
        compiler = resolve_compiler("gcc")
        try:
            macros = target_macros(compiler, ["-m32"])
        except ToolchainUnavailable as exc:
            self.skipTest(f"no compiler that targets 32-bit x86: {exc}")
        base = [compiler, "-m32", "-fsyntax-only", "-std=c11", "-I", str(REPO_ROOT / "src" / "rt")]
        libc_probe = self.test_root / "libc_probe.c"
        libc_probe.write_text("#include <stdint.h>\n#include <string.h>\n", encoding="utf-8")
        if "__i386__" not in macros or subprocess.run(
                [*base, str(libc_probe)], capture_output=True, text=True).returncode != 0:
            self.skipTest("the compiler cannot build 32-bit x86 with its C library headers")
        source = self.test_root / "fp_guard.c"
        source.write_text(
            '#include <stdint.h>\n#include <string.h>\n#include "fp_convert.h"\n'
            "float f(float a, float b, uint32_t c) { return sr_fpu_add_s(a, b, c); }\n",
            encoding="utf-8",
        )
        flags = x86_float_math_flags(macros)
        built = subprocess.run([*base, *flags, str(source)], capture_output=True, text=True)
        self.assertEqual(built.returncode, 0, built.stderr)
        if flags:
            refused = subprocess.run([*base, str(source)], capture_output=True, text=True)
            self.assertNotEqual(refused.returncode, 0, "x87 float math built the MXCSR window")
            self.assertIn("__SSE_MATH__", refused.stderr)

    def test_compiler_resolution_honors_msys_path(self) -> None:
        ucrt_bin = self.test_root / "custom-ucrt64" / "bin"
        ucrt_bin.mkdir(parents=True)
        gcc = ucrt_bin / "gcc.exe"
        gcc.write_bytes(b"synthetic executable path marker")
        with mock.patch.dict(os.environ, {"MSYS_PATH": str(ucrt_bin)}), \
                mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="win32")), \
                mock.patch("tools.format_portability_check.shutil", types.SimpleNamespace(which=lambda *_: None)):
            self.assertEqual(resolve_compiler("gcc"), str(gcc))

    def test_pointer_sized_specifiers_match_the_shim_intptr_t(self) -> None:
        """PRI*PTR follows intptr_t's type (long long on Win64, int under -m32), not a fixed "l"."""
        good_c = self.test_root / "good_ptr.c"
        good_c.write_text(
            "#include <stdint.h>\n"
            "#include <inttypes.h>\n"
            "#include <stdio.h>\n"
            "void test_ptr(intptr_t s, uintptr_t u) {\n"
            '    printf("s=%" PRIdPTR " u=%" PRIuPTR " x=%" PRIxPTR " X=%" PRIXPTR "\\n", s, u, u, u);\n'
            '    sscanf("1", "%" SCNxPTR, &u);\n'
            "}\n",
            encoding="utf-8",
        )
        failed, errors = check_format_portability(
            files=[str(good_c)],
            shim_dir=self.shim_dir,
            narrow_long=False,
        )
        self.assertEqual(failed, 0, "\n".join(errors))

    def test_the_generic_title_config_header_is_regenerated_when_stale(self) -> None:
        """A header left by an older generator is replaced; an unchanged one keeps its bytes."""
        repo = self.test_root / "repo"
        (repo / "tools").mkdir(parents=True)
        header = repo / "build" / "title-config" / "generic" / "sr_title_config.h"
        header.parent.mkdir(parents=True)
        header.write_text("/* stale output of an older generator */\n", encoding="utf-8")
        fresh = "#ifndef SR_TITLE_CONFIG_GENERATED_H\n#define SR_TITLE_CONFIG_GENERATED_H\n#endif\n"
        (repo / "tools" / "title_runtime_config.py").write_text(
            "import argparse\nfrom pathlib import Path\n"
            "parser = argparse.ArgumentParser()\nparser.add_argument('--output', type=Path)\n"
            f"parser.parse_args().output.write_text({fresh!r}, encoding='utf-8')\n",
            encoding="utf-8",
        )
        self.assertEqual(ensure_title_config_header(repo), header.parent)
        self.assertEqual(header.read_text(encoding="utf-8"), fresh)
        stamp = header.stat().st_mtime_ns
        ensure_title_config_header(repo)
        self.assertEqual(header.stat().st_mtime_ns, stamp)
        self.assertEqual(sorted(path.name for path in header.parent.iterdir()), ["sr_title_config.h"])


    def test_generated_title_config_header_is_written_when_absent(self) -> None:
        """A generator present with no header yet writes it; the missing file is not an error."""
        repo = self.test_root / "repo"
        fresh = "#ifndef SR_TITLE_CONFIG_GENERATED_H\n/* fresh */\n#endif\n"
        write_title_config_generator(repo, f"output.write_text({fresh!r}, encoding='utf-8')\n")
        header = repo / TITLE_CONFIG_HEADER
        self.assertEqual(ensure_title_config_header(repo), header.parent)
        self.assertEqual(header.read_text(encoding="utf-8"), fresh)

    def test_fallback_title_config_header_without_a_generator(self) -> None:
        """Without its generator a missing header is written once and an existing one is kept."""
        repo = self.test_root / "repo"
        header = repo / TITLE_CONFIG_HEADER
        self.assertEqual(ensure_title_config_header(repo), header.parent)
        self.assertEqual(header.read_text(encoding="utf-8"), FALLBACK_TITLE_CONFIG)
        header.write_text("/* a real generated header */\n", encoding="utf-8")
        ensure_title_config_header(repo)
        self.assertEqual(header.read_text(encoding="utf-8"), "/* a real generated header */\n")

    def test_a_failing_generator_is_not_swallowed(self) -> None:
        """A generator that fails leaves the old header in place and raises, instead of passing stale."""
        repo = self.test_root / "repo"
        header = repo / TITLE_CONFIG_HEADER
        header.parent.mkdir(parents=True)
        header.write_text("/* stale header */\n", encoding="utf-8")
        write_title_config_generator(repo, "raise SystemExit(3)\n")
        with self.assertRaises(subprocess.CalledProcessError):
            ensure_title_config_header(repo)
        self.assertEqual(header.read_text(encoding="utf-8"), "/* stale header */\n")

    def test_windows_fallback_only_replaces_gcc(self) -> None:
        """The UCRT64 fallback is for gcc only; another compiler name is reported unchanged."""
        ucrt_bin = self.test_root / "custom-ucrt64" / "bin"
        ucrt_bin.mkdir(parents=True)
        (ucrt_bin / "gcc.exe").write_bytes(b"synthetic executable path marker")
        with mock.patch.dict(os.environ, {"MSYS_PATH": str(ucrt_bin)}), \
                mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="win32")), \
                mock.patch("tools.format_portability_check.shutil", types.SimpleNamespace(which=lambda *_: None)):
            self.assertEqual(resolve_compiler("clang"), "clang")

    def test_windows_fallback_without_msys_path_returns_the_name(self) -> None:
        """With no MSYS_PATH and nothing on PATH the compiler name comes back, not a path error.

        The default UCRT64 location is a host filesystem probe: a machine with MSYS2 installed
        has gcc.exe there, so the probe is faked to answer absent, and the location it was
        asked about is asserted instead of read from the host.
        """
        path_class, calls = synthetic_path_class()
        with mock.patch.dict(os.environ, {}, clear=True), \
                mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="win32")), \
                mock.patch("tools.format_portability_check.shutil", types.SimpleNamespace(which=lambda *_: None)), \
                mock.patch("tools.format_portability_check.Path", path_class):
            self.assertEqual(resolve_compiler("gcc"), "gcc")
        self.assertEqual(calls, [("exists", (r"C:\msys64\ucrt64\bin", "gcc.exe"))])

    def test_a_compiler_that_fails_the_macro_probe_is_a_toolchain_failure(self) -> None:
        """A predefined-macro probe that exits non-zero is refused even if it printed the macro."""
        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(args, 1, "#define __SIZEOF_LONG__ 8\n", "cc: fatal error\n")

        with mock.patch("tools.format_portability_check.run_compiler", scripted):
            with self.assertRaises(ToolchainUnavailable):
                host_long_width("gcc")

    def test_no_multiarch_probe_without_narrow_flags(self) -> None:
        """Without -m32 nothing is asked of the compiler: the fallback needs no multiarch directory.

        The platform is faked non-Windows so the empty-flags guard, not the Windows early
        return, is what keeps the compiler untouched.
        """
        calls: list[list[str]] = []

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            calls.append(list(args))
            return subprocess.CompletedProcess(args, 0, "", "")

        with mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="linux")), \
                mock.patch("tools.format_portability_check.run_compiler", scripted):
            self.assertEqual(kernel_header_fallback("gcc", []), [])
        self.assertEqual(calls, [])

    def test_an_empty_multiarch_triplet_adds_no_directory(self) -> None:
        """A compiler that reports no multiarch triplet gets no -idirafter, even if asm/ exists.

        The platform is faked non-Windows so the empty-triplet guard is reached on every host.
        """
        path_class, _ = synthetic_path_class(is_dir=True)

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(args, 0, "", "")

        with mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="linux")), \
                mock.patch("tools.format_portability_check.run_compiler", scripted), \
                mock.patch("tools.format_portability_check.Path", path_class):
            self.assertEqual(kernel_header_fallback("gcc", ["-m32"]), [])

    def test_multiarch_fallback_requires_the_asm_directory(self) -> None:
        """Only a multiarch directory that really carries asm/ is added as an -idirafter.

        The filesystem probe is faked, so both answers depend on asm/ alone rather than on what
        the host running the tests happens to have installed at /usr/include.
        """
        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            return subprocess.CompletedProcess(args, 0, "x86_64-linux-gnu\n", "")

        path_class, calls = synthetic_path_class()
        with mock.patch("tools.format_portability_check.sys", types.SimpleNamespace(platform="linux")), \
                mock.patch("tools.format_portability_check.run_compiler", scripted):
            with mock.patch("tools.format_portability_check.Path", path_class):
                self.assertEqual(kernel_header_fallback("gcc", ["-m32"]), [])
            self.assertEqual(calls, [("is_dir", ("/usr/include", "x86_64-linux-gnu", "asm"))])
            path_class, calls = synthetic_path_class(is_dir=True)
            with mock.patch("tools.format_portability_check.Path", path_class):
                self.assertEqual(
                    kernel_header_fallback("gcc", ["-m32"]),
                    ["-idirafter", "/usr/include/x86_64-linux-gnu"],
                )
            self.assertEqual(calls, [("is_dir", ("/usr/include", "x86_64-linux-gnu", "asm"))])

    def test_a_host_without_32_bit_library_headers_fails_closed(self) -> None:
        """The -m32 probe that cannot compile its includes stops the check as a toolchain failure."""
        source = self.test_root / "any.c"
        source.write_text("int f(void) { return 0; }\n", encoding="utf-8")

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            if "-dM" in args:
                return subprocess.CompletedProcess(args, 0, "#define __SIZEOF_LONG__ 8\n", "")
            if "-fsyntax-only" in args:
                # A 64-bit host has these headers; a -m32 compile needs the 32-bit ones.
                if "-m32" in args:
                    return subprocess.CompletedProcess(args, 1, "", "fatal error: bits/libc-header-start.h")
                return subprocess.CompletedProcess(args, 0, "", "")
            return subprocess.CompletedProcess(args, 0, "", "")

        with mock.patch("tools.format_portability_check.run_compiler", scripted):
            with self.assertRaises(ToolchainUnavailable):
                check_format_portability(files=[str(source)], shim_dir=self.shim_dir)

    def test_a_missing_file_is_reported_as_a_failure_by_name(self) -> None:
        """A source that is not there fails the check and the report names it.

        The compiler is scripted to accept everything, so the failure can only come from the
        existence check before the file is compiled, and the report is the explicit ERROR line.
        """
        missing = self.test_root / "absent_source.c"
        calls: list[list[str]] = []

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            calls.append(list(args))
            if "-dM" in args:
                return subprocess.CompletedProcess(args, 0, "#define __SIZEOF_LONG__ 4\n", "")
            return subprocess.CompletedProcess(args, 0, "", "")

        with mock.patch("tools.format_portability_check.run_compiler", scripted):
            failed, errors = check_format_portability(
                files=[str(missing)],
                shim_dir=self.shim_dir,
                narrow_long=False,
            )
        self.assertEqual(failed, 1)
        self.assertEqual(errors, [f"ERROR: File not found: {missing}"])
        self.assertEqual([call for call in calls if str(missing) in call], [], calls)

    def test_core_sources_are_the_documented_defaults_and_a_fresh_copy(self) -> None:
        """The default set is the 32 portable core files, handed out as a copy the caller may edit."""
        sources = get_core_sources(REPO_ROOT)
        self.assertEqual(len(sources), 32)
        for expected in ("src/rt/recomp.c", "src/rt/cpu_lle.c", "src/rt/sr_coro.c", "src/rt/pgd.c"):
            self.assertIn(expected, sources)
        before = list(get_core_sources(REPO_ROOT))
        sources.append("src/rt/edited_by_the_caller.c")
        self.assertEqual(get_core_sources(REPO_ROOT), before)

    def test_the_pgd_crypto_sources_are_all_checked(self) -> None:
        """Every runtime links PGD_CRYPTO_SRCS, so a source added there is checked for 32-bit newlib too."""
        makefile = (REPO_ROOT / "Makefile").read_text(encoding="utf-8")
        listed = re.search(r"^PGD_CRYPTO_SRCS := ((?:.*\\\n)*.*)$", makefile, re.M)
        assert listed is not None
        crypto = listed.group(1).replace("\\\n", " ").split()
        self.assertIn("src/core/nk_psp_aes.c", crypto)
        self.assertEqual([path for path in crypto if path not in get_core_sources(REPO_ROOT)], [])

    def test_the_compile_command_carries_the_core_include_paths(self) -> None:
        """Each core file is compiled with the same include directories the real core build uses."""
        command = self._check_command(["__SIZEOF_LONG__ 4"], [])
        for directory in (
            REPO_ROOT / "src" / "rt",
            REPO_ROOT / "src" / "core",
            REPO_ROOT / "src" / "core" / "generated",
            REPO_ROOT / "src" / "player",
            REPO_ROOT / "build" / "title-config" / "generic",
        ):
            self.assertIn("-I" + str(directory), command)

    def test_the_cli_checks_the_default_core_file_set(self) -> None:
        """With no file arguments the CLI compiles all 32 default core files and says so."""
        compiled: list[list[str]] = []

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            if "-dM" in args:
                return subprocess.CompletedProcess(args, 0, "#define __SIZEOF_LONG__ 4\n", "")
            compiled.append(list(args))
            return subprocess.CompletedProcess(args, 0, "", "")

        output = io.StringIO()
        with mock.patch("tools.format_portability_check.run_compiler", scripted), \
                contextlib.redirect_stdout(output):
            rc = main(["--shim-dir", str(self.shim_dir)])
        self.assertEqual(rc, 0)
        self.assertEqual(len(compiled), 32)
        self.assertIn("32/32 files clean", output.getvalue())

    def test_the_check_defines_the_flight_recorder_macro(self) -> None:
        """A core source that needs the flight recorder linked builds under the check."""
        source = self.test_root / "flight.c"
        source.write_text(
            '#ifndef SR_FLIGHT_RECORDER_LINKED\n#error "the check must link the flight recorder"\n#endif\n'
            "int f(void) { return 0; }\n",
            encoding="utf-8",
        )
        failed, errors = check_format_portability(
            files=[str(source)],
            shim_dir=self.shim_dir,
            narrow_long=False,
        )
        self.assertEqual(failed, 0, "\n".join(errors))

    def test_a_compiler_failure_report_names_the_file(self) -> None:
        """A file that fails to compile is reported by name even when the compiler says nothing."""
        source = self.test_root / "silent_failure.c"
        source.write_text("int f(void) { return 0; }\n", encoding="utf-8")

        def scripted(args: list[str], **_kwargs: object) -> subprocess.CompletedProcess:
            if "-dM" in args:
                return subprocess.CompletedProcess(args, 0, "#define __SIZEOF_LONG__ 4\n", "")
            return subprocess.CompletedProcess(args, 1, "", "")

        with mock.patch("tools.format_portability_check.run_compiler", scripted):
            failed, errors = check_format_portability(
                files=[str(source)],
                shim_dir=self.shim_dir,
                narrow_long=False,
            )
        self.assertEqual(failed, 1)
        self.assertEqual(len(errors), 1)
        self.assertIn(str(source), errors[0])

    def test_failure_details_go_to_stderr_and_name_the_file(self) -> None:
        """The failure report is diagnostic stderr text that names the file, not stdout output."""
        bad_c = self.test_root / "cli_bad_report.c"
        bad_c.write_text(
            "#include <stdint.h>\n"
            "#include <stdio.h>\n"
            "void f(uint32_t x) { printf(\"%u\\n\", x); }\n",
            encoding="utf-8",
        )
        output, diagnostics = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(diagnostics):
            rc = main(["--shim-dir", str(self.shim_dir), "--allow-wide-long", str(bad_c)])
        self.assertEqual(rc, 1)
        self.assertIn(str(bad_c), diagnostics.getvalue())
        self.assertNotIn(str(bad_c), output.getvalue())

    def test_shim_headers_are_written_into_the_include_subdirectory(self) -> None:
        """The generated shims live in <shim>/include so -isystem points at the shim itself."""
        include_dir = generate_shim_headers(self.shim_dir)
        self.assertEqual(include_dir, self.shim_dir / "include")
        self.assertTrue((include_dir / "stdint.h").is_file())
        self.assertTrue((include_dir / "inttypes.h").is_file())
        self.assertFalse((self.shim_dir / "stdint.h").exists())
        self.assertFalse((self.shim_dir / "inttypes.h").exists())


if __name__ == "__main__":
    unittest.main()
