# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""Build the on-device C toolchain from pinned LLVM and AOSP sources (#360).

The APK ships clang, lld and a sysroot for aarch64-linux-android29, all built by the project;
nothing comes from the Android NDK (android/toolchain/PROVENANCE.md). One LLVM release tarball,
checked against its pinned SHA-256, supplies the source:

1. host: clang, lld and the LLVM binary tools for the build machine. With --host-prebuilt,
   LLVM supplies those programs and the build machine compiles only the TableGen tools;
2. sysroot: tools/android_sysroot.py, with the host clang compiling the crt objects and stubs;
3. runtimes: compiler-rt builtins, libunwind, libc++abi and libc++, static, by the host clang;
4. device: clang and lld for Android, by the host clang, linked against those runtimes. The
   build refuses a binary that holds the NDK's libc++ (its inline namespace is `__ndk1`).
5. make: GNU make 4.4.1 from its pinned release tarball, configured for the device and
   compiled by the host clang with make's own build.sh;
6. python: the official CPython 3.15.3 Android release, checked by SHA-256 and shipped
   unchanged, and libnk_python.so (android/toolchain/nk_python_launcher.c) built against it.

`stage` then writes what the APK carries (Android runs only lib*.so files from an app's native
library folder):

- `jniLibs/arm64-v8a/`: `libnk_clang.so`, `libnk_lld.so`, `libnk_make.so`, `libnk_python.so`
  with CPython's libraries, and `libnk_ld.so` and `libnk_cc.so`, the same launcher bytes under
  two names (android/toolchain/nk_ld_launcher.c picks its role from the name it runs under);
- `assets/toolchain/`: `sysroot.tar`, `clang-resource.tar` and `python-stdlib.tar`, and under
  `NOTICES/` the LICENSE.TXT of each LLVM project the binaries hold, the notices of the
  third-party code inside them (LLVM_THIRD_PARTY_FILES and _EXCERPTS), make's COPYING and
  Python's licences (PYTHON_NOTICES), and `project/`, the desktop packages' notice bundle (NOTICE.md,
  CREDITS.md and every component's licence text; stage_project_notices);
- `toolchain-manifest.json`, listing every file's SHA-256.

Each stage writes into its own folder under --work. The folder's `.done` stamp holds the stage's
identity (Config.identities()): the stage's own inputs, and the identity of every stage whose output
it reads. A stage runs only when that stamp is missing or differs, so an interrupted build
resumes, and a change rebuilds the stages built from it and no others. A stage folder that another
identity wrote is cleared and built again, so a pin bump that reuses --work never ships the old
binaries under the new pins.

The identities are taken once, before the first stage. An input that changes while the build runs is
therefore never recorded as built: finished stages keep the identity they were built from, and a
stage whose own inputs are no longer the recorded ones stops the build (check_inputs()). The next
run continues from the finished stages that the change does not reach.

    stage        its own inputs                                             reads
    -----------  ---------------------------------------------------------  -----------------------
    llvm-source  LLVM's version and SHA-256                                 -
    host         configure command, targets; C and C++ compiler, cmake,     llvm-source
                 ninja, optional host archive and attestation pins, tools
    sysroot      bionic's commit, every pin in sysroot-inputs.json, the     host
                 API level, android_sysroot.py, android_stubgen.py; git
    runtimes     configure command, library folder; cmake, ninja            llvm-source host sysroot
    device       configure command, targets; cmake, ninja                   llvm-source host sysroot
                                                                            runtimes
    make-source  make's version and SHA-256                                 -
    make         configure command; sh                                      make-source host sysroot
                                                                            runtimes
    python       CPython's version and SHA-256, nk_python_launcher.c, its   host sysroot runtimes
                 link command

After a semicolon: the programs the stage starts, each by name, path and SHA-256, so a compiler
updated under the same name counts. A command is recorded whole, with its flags and folders; a
--work that was moved is therefore built again. Where it is unclear whether a stage reads an input,
the input counts: a needless rebuild costs hours, a missed one leaves a wrong toolchain that
nobody notices. Not inputs: the paths of the tarballs, the bionic clone and --extra (the content is
checked against its pin), and --jobs. Three things can change the output and are not recorded either:
environment variables (LDFLAGS, say, reaches the host link on Linux), the programs that the named
ones start themselves (as, ld, the tools make's configure runs), and the steps written in this file
around those commands. After changing one of them, start with an empty --work.

`stage` always runs. It empties --out first and refuses a non-empty --out that this tool did not
write. `--jobs` caps the compile jobs; links run one at a time, as one LLVM link can take several GB.

A second mode, `--build-tree OUT --repo REPO --sdl3-include DIR --sdl3-ttf-include DIR`, takes
none of the toolchain arguments. It writes the two archives a device builds a package from,
deterministically (same fixed metadata as the sysroot tar): `build-tree.tar`, laid out as an
install (package_notices.runtime_source_commit): the git-tracked files of REPO the title
build needs (build_tree_selected) under `source/`, and beside it `.nakagawa-install.json`
recording REPO's commit; and `sdl3-include.tar`, the `SDL3/*.h` and `SDL3_ttf/*.h` headers
of the two include folders. `git ls-files` decides what is tracked, so untracked and ignored
files never enter the archives.
"""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import platform
import re
import shutil
import subprocess
import sys
import tarfile
from dataclasses import dataclass
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import android_sysroot  # noqa: E402

LLVM_VERSION = "23.1.8"
LLVM_TARBALL = f"llvm-project-{LLVM_VERSION}.src.tar.xz"
LLVM_URL = f"https://github.com/llvm/llvm-project/releases/download/llvmorg-{LLVM_VERSION}/{LLVM_TARBALL}"
LLVM_SHA256 = "3c29e3e3f31b01df916fabbbf3590bb1901e6e88f96daa1891f9722a33916433"
CLANG_MAJOR = LLVM_VERSION.split(".")[0]

# Official x64 archives, their SHA-256 and the SHA-256 of the matching .jsonl attestation.
# llvmorg-23.1.8 has Windows ARM64 only. Never substitute another target or release.
HOST_PREBUILTS = {
    "Linux": ("LLVM-23.1.8-Linux-X64.tar.xz",
              "086f7f95f2273575072ad9adaabb5336eaa81ea3a9636543c08ef956de4e3d9e",
              "ef3e55f5b900357a85d9bc39f62096d9079079573d32b7ae25dbfebbff7dae09"),
}
HOST_PROGRAMS = ("clang", "clang++", "ld.lld", "lld", "llvm-ar", "llvm-ranlib", "llvm-readobj",
                 "llvm-objcopy", "llvm-nm", "llvm-strip", "llvm-readelf")
HOST_TABLEGEN = ("llvm-min-tblgen", "llvm-tblgen", "clang-tblgen")

MAKE_VERSION = "4.4.1"
MAKE_TARBALL = f"make-{MAKE_VERSION}.tar.gz"
MAKE_URL = f"https://ftp.gnu.org/gnu/make/{MAKE_TARBALL}"
MAKE_SHA256 = "dd16fb1d67bfab79a72f5e8390735c49e3e8e70b4945a15ab1f81ddb78658fb3"
#: GNU make's own switches for a cross build with no optional parts. Bionic has no confstr(),
#: which make's posix_spawn path calls to find the default PATH, so make uses fork and exec.
MAKE_CONFIGURE = (
    "--host=aarch64-linux-android", "--disable-nls", "--without-guile", "--disable-load",
    "--disable-dependency-tracking", "--disable-posix-spawn",
)

PYTHON_VERSION = "3.15.3"
PYTHON_MINOR = ".".join(PYTHON_VERSION.split(".")[:2])
PYTHON_TARBALL = f"python-{PYTHON_VERSION}-aarch64-linux-android.tar.gz"
PYTHON_URL = f"https://www.python.org/ftp/python/{PYTHON_VERSION}/{PYTHON_TARBALL}"
PYTHON_SHA256 = "d15c5fd798d5e159754a75ac7a20af3915a6204f2afa49fbc82b49eb367dbdeb"
#: The licences of the libraries the CPython release bundles, which its LICENSE.txt does not
#: hold: (file under --extra, SHA-256, upstream URL at the pinned tag). Doc/license.rst lists
#: the software incorporated into CPython itself (expat, libffi, libmpdec, mimalloc, zlib and
#: the rest); SQLite 3.53.4 is in the public domain.
PYTHON_NOTICES = (
    ("pylic/cpython-license.rst", "0d4c04850f7320219853c3c9d20cf9d2c6916524030e147f220f2b96b5ae8aeb",
     "https://raw.githubusercontent.com/python/cpython/v3.15.3/Doc/license.rst"),
    ("pylic/openssl-LICENSE.txt", "7d5450cb2d142651b8afa315b5f238efc805dad827d91ba367d8516bc9d49e7a",
     "https://raw.githubusercontent.com/openssl/openssl/openssl-3.5.10/LICENSE.txt"),
    ("pylic/bzip2-LICENSE", "c6dbbf828498be844a89eaa3b84adbab3199e342eb5cb2ed2f0d4ba7ec0f38a3",
     "https://sourceware.org/git/?p=bzip2.git;a=blob_plain;f=LICENSE;hb=bzip2-1.0.8"),
    ("pylic/xz-COPYING", "29a1e305b2e34eefe5d4602d00cde1d528b71c5d9f2eec5106972cf6ddb6f73f",
     "https://raw.githubusercontent.com/tukaani-project/xz/v5.4.6/COPYING"),
    ("pylic/zstd-LICENSE", "7055266497633c9025b777c78eb7235af13922117480ed5c674677adc381c9d8",
     "https://raw.githubusercontent.com/facebook/zstd/v1.6.0/LICENSE"),
)
PYTHON_LAUNCHER = Path(__file__).resolve().parent.parent / "android" / "toolchain" / "nk_python_launcher.c"

API = 29
TRIPLE = f"aarch64-unknown-linux-android{API}"
SYSROOT_LIB = f"usr/lib/aarch64-linux-android/{API}"
EXE = ".exe" if os.name == "nt" else ""
LAUNCHER = Path(__file__).resolve().parent.parent / "android" / "toolchain" / "nk_ld_launcher.c"
#: The launcher is built once and staged under both names; it picks its role from the one it
#: runs under: libnk_ld.so starts lld as ld.lld, libnk_cc.so starts clang with the toolchain's options.
LAUNCHER_NAMES = ("libnk_ld.so", "libnk_cc.so")

#: Options every LLVM configure here shares: AArch64 only, no optional libraries, no tests.
LLVM_COMMON = (
    "-DCMAKE_BUILD_TYPE=Release", "-DLLVM_ENABLE_ASSERTIONS=OFF",
    "-DLLVM_ENABLE_PROJECTS=clang;lld", "-DLLVM_TARGETS_TO_BUILD=AArch64",
    f"-DLLVM_DEFAULT_TARGET_TRIPLE={TRIPLE}",
    "-DLLVM_INCLUDE_TESTS=OFF", "-DLLVM_INCLUDE_BENCHMARKS=OFF", "-DLLVM_INCLUDE_EXAMPLES=OFF",
    "-DLLVM_INCLUDE_DOCS=OFF", "-DLLVM_ENABLE_ZLIB=OFF", "-DLLVM_ENABLE_ZSTD=OFF",
    "-DLLVM_ENABLE_LIBXML2=OFF", "-DLLVM_ENABLE_PLUGINS=OFF", "-DCLANG_ENABLE_ARCMT=OFF",
    "-DCLANG_ENABLE_STATIC_ANALYZER=OFF", "-DCLANG_PLUGIN_SUPPORT=OFF",
    "-DLLVM_PARALLEL_LINK_JOBS=1",
)
#: The stages in build order, and for each the stages whose output it reads. make and Python's
#: launcher read the runtimes too: clang links its builtins, from Config.resource, into both.
STAGE_READS = {
    "llvm-source": (),
    "host": ("llvm-source",),
    "sysroot": ("host",),
    "runtimes": ("llvm-source", "host", "sysroot"),
    "device": ("llvm-source", "host", "sysroot", "runtimes"),
    "make-source": (),
    "make": ("make-source", "host", "sysroot", "runtimes"),
    "python": ("host", "sysroot", "runtimes"),
}
HOST_TOOLS = ("clang", "lld", "clang-resource-headers", "llvm-ar", "llvm-ranlib", "llvm-readobj",
              "llvm-objcopy", "llvm-nm", "llvm-strip", "llvm-readelf")
DEVICE_TARGETS = ("clang", "lld", "clang-resource-headers")
RUNTIMES = (
    "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY",
    "-DLLVM_ENABLE_RUNTIMES=compiler-rt;libunwind;libcxxabi;libcxx",
    f"-DLLVM_DEFAULT_TARGET_TRIPLE={TRIPLE}", "-DLLVM_ENABLE_PER_TARGET_RUNTIME_DIR=OFF",
    "-DLLVM_INCLUDE_TESTS=OFF", "-DLLVM_INCLUDE_DOCS=OFF",
    "-DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON", "-DCOMPILER_RT_INCLUDE_TESTS=OFF",
    "-DCOMPILER_RT_BUILD_BUILTINS=ON", "-DCOMPILER_RT_BUILD_CRT=OFF",
    "-DCOMPILER_RT_BUILD_SANITIZERS=OFF", "-DCOMPILER_RT_BUILD_XRAY=OFF",
    "-DCOMPILER_RT_BUILD_LIBFUZZER=OFF", "-DCOMPILER_RT_BUILD_PROFILE=OFF",
    "-DCOMPILER_RT_BUILD_MEMPROF=OFF", "-DCOMPILER_RT_BUILD_ORC=OFF",
    "-DCOMPILER_RT_BUILD_CTX_PROFILE=OFF", "-DCOMPILER_RT_BUILD_GWP_ASAN=OFF",
    "-DLIBUNWIND_ENABLE_SHARED=OFF", "-DLIBUNWIND_USE_COMPILER_RT=ON",
    "-DLIBUNWIND_INCLUDE_TESTS=OFF",
    "-DLIBCXXABI_ENABLE_SHARED=OFF", "-DLIBCXXABI_USE_COMPILER_RT=ON",
    "-DLIBCXXABI_USE_LLVM_UNWINDER=ON", "-DLIBCXXABI_INCLUDE_TESTS=OFF",
    "-DLIBCXX_ENABLE_SHARED=OFF", "-DLIBCXX_USE_COMPILER_RT=ON", "-DLIBCXX_INCLUDE_TESTS=OFF",
    "-DLIBCXX_INCLUDE_BENCHMARKS=OFF", "-DLIBCXX_STATICALLY_LINK_ABI_IN_STATIC_LIBRARY=ON",
    "-DLIBCXX_HAS_MUSL_LIBC=OFF", "-DLIBCXX_HAS_PTHREAD_API=ON",
    # Bionic's libc holds pthread, rt and the atomics; Android has no libpthread, librt,
    # libatomic or libgcc. The runtimes' checks cannot tell: a static-library try-compile
    # never links, so each check would pass and libc++.a would ask the linker for them.
    "-DLIBCXX_HAS_PTHREAD_LIB=OFF", "-DLIBCXX_HAS_RT_LIB=OFF", "-DLIBCXX_HAS_ATOMIC_LIB=OFF",
    "-DLIBCXXABI_HAS_PTHREAD_LIB=OFF", "-DLIBUNWIND_HAS_PTHREAD_LIB=OFF",
    "-DCOMPILER_RT_HAS_GCC_LIB=OFF",
)
#: The LLVM projects whose code the shipped binaries hold; each LICENSE.TXT ships with them.
LLVM_LICENSED = ("llvm", "clang", "lld", "compiler-rt", "libunwind", "libcxxabi", "libcxx")
#: Third-party code inside those binaries that keeps its own licence: whole licence files,
#: shipped under the same relative path.
LLVM_THIRD_PARTY_FILES = (
    "llvm/lib/Support/COPYRIGHT.regex",  # Henry Spencer's regex (regcomp/regexec/regerror/regfree)
    "llvm/lib/Support/BLAKE3/LICENSE",  # BLAKE3: CC0-1.0, or Apache-2.0
)
#: ... and notices that live only in a compiled source file's header: (path, first line,
#: last line, text the excerpt must hold). They are joined into THIRD-PARTY-NOTICES.txt.
LLVM_THIRD_PARTY_EXCERPTS = (
    ("libcxx/src/charconv.cpp", 33, 37, "Copyright (c) Microsoft Corporation."),
    ("libcxx/src/ryu/d2fixed.cpp", 9, 37, "Copyright 2018 Ulf Adams"),
    ("libcxx/src/ryu/d2s.cpp", 9, 37, "Copyright 2018 Ulf Adams"),
    ("libcxx/src/ryu/f2s.cpp", 9, 37, "Copyright 2018 Ulf Adams"),
    ("llvm/lib/Support/ConvertUTF.cpp", 9, 44, "Unicode, Inc."),
    ("llvm/lib/Support/MD5.cpp", 1, 38, "Alexander Peslyak"),
    ("llvm/lib/Support/regstrlcpy.c", 1, 17, "Todd C. Miller"),
    ("llvm/lib/Support/UnicodeNameToCodepointGenerated.cpp", 16, 63, "Unicode, Inc."),
    ("llvm/lib/Support/xxhash.cpp", 1, 33, "Yann Collet"),
)
#: The device binaries are linked stripped. lld 21.1.8 does not write .symtab the same way twice:
#: in each link, one local `$x` mapping symbol beside the Cortex-A53 erratum 843419 patches
#: gets a different st_shndx (SHN_UNDEF or .text), with one thread or many. Nothing else
#: differs, but the build ID hashes the whole output, so a later strip would ship different
#: bytes. Linked without .symtab, two links give the same bytes, and the build ID names
#: exactly what ships.
DEVICE_LINK = ("-fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind -stdlib=libc++ "
               "-static-libstdc++ -Wl,--build-id=sha1 -Wl,--strip-all")


class ToolchainError(RuntimeError):
    """An input is not the pinned one, or a stage failed; the message says which."""


def host_pin() -> tuple[str, str, str]:
    system, machine = platform.system(), platform.machine()
    pin = HOST_PREBUILTS.get(system)
    if machine.lower() not in ("amd64", "x86_64") or not pin or f"-{LLVM_VERSION}-" not in pin[0]:
        raise ToolchainError(f"--host-prebuilt: no {system} {machine} pin for LLVM {LLVM_VERSION}. "
                             "Leave out --host-prebuilt to build from source.")
    return pin


@dataclass(frozen=True)
class Config:
    llvm_tarball: Path
    bionic: Path
    extra: Path
    work: Path
    cmake: str
    ninja: str
    jobs: int
    host_cc: str
    host_cxx: str
    make_tarball: Path
    sh: str
    python_tarball: Path
    host_prebuilt: Path | None = None

    @property
    def src(self) -> Path:
        return self.work / "src" / f"llvm-project-{LLVM_VERSION}.src"

    @property
    def make_src(self) -> Path:
        return self.work / "src" / f"make-{MAKE_VERSION}"

    @property
    def build(self) -> Path:
        """Everything built; apart from the source, so the two prefix maps never nest."""
        return self.work / "build"

    @property
    def host_bin(self) -> Path:
        if self.host_prebuilt:
            return self.build / "host" / "release" / host_pin()[0].removesuffix(".tar.xz") / "bin"
        return self.build / "host" / "bin"

    @property
    def host_targets(self) -> tuple[str, ...]:
        return HOST_TABLEGEN if self.host_prebuilt else HOST_TOOLS

    @property
    def sysroot(self) -> Path:
        return self.build / "sysroot"

    @property
    def resource(self) -> Path:
        return self.build / "resource"

    def tool(self, name: str) -> str:
        return str(self.host_bin / f"{name}{EXE}")

    def own_inputs(self, stage: str) -> dict[str, object]:
        """What *stage* is built from besides the stages it reads: the module docstring's table."""
        if stage == "llvm-source":
            return {"llvm": [LLVM_VERSION, LLVM_SHA256]}
        if stage == "host":
            inputs: dict[str, object] = {
                "configure": host_configure(self), "targets": list(self.host_targets),
                "programs": _programs(self.host_cc, self.host_cxx, self.cmake, self.ninja)}
            if self.host_prebuilt:
                inputs["prebuilt"] = [host_pin(), HOST_PROGRAMS]
            return inputs
        if stage == "sysroot":
            scripts = (android_sysroot.__file__, android_sysroot.android_stubgen.__file__)
            return {"bionic": android_sysroot.BIONIC_COMMIT, "pins": android_sysroot.load_pins(),
                    "api": API, "scripts": {Path(path).name: sha256_file(Path(path)) for path in scripts},
                    "programs": _programs("git")}
        if stage == "runtimes":
            return {"configure": runtimes_configure(self), "library_folder": SYSROOT_LIB,
                    "programs": _programs(self.cmake, self.ninja)}
        if stage == "device":
            return {"configure": device_configure(self), "targets": list(DEVICE_TARGETS),
                    "programs": _programs(self.cmake, self.ninja)}
        if stage == "make-source":
            return {"make": [MAKE_VERSION, MAKE_SHA256]}
        if stage == "make":
            return {"configure": make_configure(self)[0], "programs": _programs(self.sh)}
        if stage == "python":
            # The libraries the link also names come from the pinned release.
            return {"python": [PYTHON_VERSION, PYTHON_SHA256], "launcher": sha256_file(PYTHON_LAUNCHER),
                    "link": python_launcher_command(self, [])}
        raise ValueError(f"no stage {stage!r}")

    def identities(self) -> dict[str, str]:
        """Each stage's identity: its own inputs, and the SHA-256 of the identity of each stage it reads."""
        found: dict[str, str] = {}
        for stage, reads in STAGE_READS.items():
            document = {"stage": stage, "inputs": self.own_inputs(stage),
                        "reads": {name: hashlib.sha256(found[name].encode()).hexdigest() for name in reads}}
            found[stage] = json.dumps(document, indent=2, sort_keys=True) + "\n"
        return found

    def prefix_map_args(self) -> list[str]:
        """Build paths out of the binaries: the source and work folders get fixed names."""
        return [f"-ffile-prefix-map={self.src}=/llvm-src", f"-ffile-prefix-map={self.build}=/llvm-build"]

    def prefix_maps(self) -> str:
        """prefix_map_args() as one string, for a CMake flags variable (not for an argv list)."""
        return " ".join(self.prefix_map_args())


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for block in iter(lambda: handle.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def _programs(*commands: str) -> list[list[str | None]]:
    """Each of *commands* as [name, path, SHA-256] of the file it starts; None for one not found."""
    found: list[list[str | None]] = []
    for command in commands:
        path = shutil.which(command)
        found.append([command, path, sha256_file(Path(path)) if path else None])
    return found


def verify_tarball(path: Path, expected: str = LLVM_SHA256, url: str = LLVM_URL) -> None:
    if not path.is_file():
        raise ToolchainError(f"{path}: missing; fetch {url}")
    actual = sha256_file(path)
    if actual != expected:
        raise ToolchainError(f"{path}: sha256 {actual}, pinned {expected}")


def _stamp(path: Path) -> str | None:
    return path.read_text(encoding="utf-8") if path.is_file() else None


def _done(folder: Path, identity: str) -> bool:
    """True when *folder* holds a finished stage built from *identity*."""
    return _stamp(folder / ".done") == identity


def _start(folder: Path, identity: str) -> None:
    """Make *folder* ready for a stage built from *identity*.

    A folder that another identity started, or that records none, is cleared: its files were
    built from other inputs. One this identity started is kept, so an interrupted stage resumes.
    The stamps go first: a folder whose clearing stopped half way must not count as finished.
    """
    (folder / ".done").unlink(missing_ok=True)
    if folder.exists() and _stamp(folder / ".inputs") != identity:
        (folder / ".inputs").unlink(missing_ok=True)
        shutil.rmtree(folder)
    folder.mkdir(parents=True, exist_ok=True)
    (folder / ".inputs").write_text(identity, encoding="utf-8", newline="\n")


def _mark(folder: Path, identity: str) -> None:
    (folder / ".done").write_text(identity, encoding="utf-8", newline="\n")


def check_inputs(cfg: Config, stage: str, identity: str) -> None:
    """Refuse to build *stage* once its own inputs are no longer the ones *identity* records."""
    recorded = json.loads(identity)["inputs"]
    current = json.loads(json.dumps(cfg.own_inputs(stage)))
    changed = sorted(name for name in recorded if recorded[name] != current[name])
    if changed:
        raise ToolchainError(f"{stage}: inputs changed while the build ran ({', '.join(changed)}); "
                             "start it again, finished stages are kept")


def _finish(cfg: Config, stage: str, folder: Path, identity: str) -> None:
    """Stamp *folder* as finished, unless an input changed under the stage: then none of it is kept."""
    try:
        check_inputs(cfg, stage, identity)
    except ToolchainError:
        (folder / ".inputs").unlink(missing_ok=True)   # so the next _start() clears it
        raise
    _mark(folder, identity)


def _run(command: list[str], log: Path, what: str, cwd: Path | None = None,
         env: dict[str, str] | None = None) -> None:
    log.parent.mkdir(parents=True, exist_ok=True)
    with log.open("wb") as handle:
        result = subprocess.run(command, stdout=handle, stderr=subprocess.STDOUT, check=False,
                                cwd=cwd, env=None if env is None else {**os.environ, **env})
    if result.returncode != 0:
        tail = log.read_bytes()[-3000:].decode(errors="replace")
        raise ToolchainError(f"{what} failed ({result.returncode}); see {log}:\n{tail}")


def extract_source(cfg: Config, identities: dict[str, str]) -> None:
    identity = identities["llvm-source"]
    if _done(cfg.src, identity):
        return
    verify_tarball(cfg.llvm_tarball)
    _start(cfg.src, identity)
    target = cfg.src.parent
    target.mkdir(parents=True, exist_ok=True)
    with tarfile.open(cfg.llvm_tarball) as tar:
        tar.extractall(target, filter="data")
    if not (cfg.src / "llvm" / "CMakeLists.txt").is_file():
        raise ToolchainError(f"{cfg.llvm_tarball}: no llvm/CMakeLists.txt under {cfg.src.name}")
    _mark(cfg.src, identity)


def host_configure(cfg: Config) -> list[str]:
    maps = cfg.prefix_maps()
    return [
        cfg.cmake, "-G", "Ninja", "-S", str(cfg.src / "llvm"), "-B", str(cfg.build / "host"),
        f"-DCMAKE_MAKE_PROGRAM={cfg.ninja}", f"-DCMAKE_C_COMPILER={cfg.host_cc}",
        f"-DCMAKE_CXX_COMPILER={cfg.host_cxx}", *LLVM_COMMON,
        f"-DCMAKE_C_FLAGS={maps}", f"-DCMAKE_CXX_FLAGS={maps}",
        # MSYS2's GCC runtime DLLs stay out of the host tools.
        *(["-DCMAKE_EXE_LINKER_FLAGS=-static-libgcc -static-libstdc++"] if os.name == "nt" else []),
    ]


def cross_common(cfg: Config) -> list[str]:
    """CMake options for building aarch64-linux-android code with the host clang."""
    return [
        "-DCMAKE_SYSTEM_NAME=Linux", "-DCMAKE_SYSTEM_PROCESSOR=aarch64",
        f"-DCMAKE_C_COMPILER={cfg.tool('clang')}", f"-DCMAKE_CXX_COMPILER={cfg.tool('clang++')}",
        f"-DCMAKE_ASM_COMPILER={cfg.tool('clang')}",
        f"-DCMAKE_C_COMPILER_TARGET={TRIPLE}", f"-DCMAKE_CXX_COMPILER_TARGET={TRIPLE}",
        f"-DCMAKE_ASM_COMPILER_TARGET={TRIPLE}", f"-DCMAKE_SYSROOT={cfg.sysroot}",
        f"-DCMAKE_AR={cfg.tool('llvm-ar')}", f"-DCMAKE_RANLIB={cfg.tool('llvm-ranlib')}",
        f"-DCMAKE_NM={cfg.tool('llvm-nm')}", f"-DCMAKE_STRIP={cfg.tool('llvm-strip')}",
        f"-DCMAKE_OBJCOPY={cfg.tool('llvm-objcopy')}", "-DCMAKE_LINKER_TYPE=LLD",
        f"-DCMAKE_MAKE_PROGRAM={cfg.ninja}",
    ]


def cross_flags(cfg: Config) -> str:
    return f"--target={TRIPLE} --sysroot={cfg.sysroot} -resource-dir={cfg.resource} {cfg.prefix_maps()}"


def runtimes_configure(cfg: Config) -> list[str]:
    flags = cross_flags(cfg)
    return [
        cfg.cmake, "-G", "Ninja", "-S", str(cfg.src / "runtimes"), "-B", str(cfg.build / "rt"),
        *cross_common(cfg), *RUNTIMES,
        f"-DCMAKE_C_FLAGS={flags}", f"-DCMAKE_CXX_FLAGS={flags}", f"-DCMAKE_ASM_FLAGS={flags}",
        f"-DCMAKE_INSTALL_PREFIX={cfg.build / 'rt-install'}",
    ]


def device_configure(cfg: Config) -> list[str]:
    flags = cross_flags(cfg)
    return [
        cfg.cmake, "-G", "Ninja", "-S", str(cfg.src / "llvm"), "-B", str(cfg.build / "android"),
        *cross_common(cfg), *LLVM_COMMON,
        f"-DCMAKE_C_FLAGS={flags}", f"-DCMAKE_CXX_FLAGS={flags} -stdlib=libc++",
        f"-DCMAKE_EXE_LINKER_FLAGS={DEVICE_LINK}", f"-DCMAKE_SHARED_LINKER_FLAGS={DEVICE_LINK}",
        f"-DLLVM_HOST_TRIPLE={TRIPLE}", f"-DLLVM_NATIVE_TOOL_DIR={cfg.build / 'host' / 'bin'}",
        "-DLLVM_ENABLE_LIBCXX=ON",
    ]


def check_no_ndk_runtime(data: bytes, binary: str) -> None:
    """Refuse a binary holding the NDK's libc++, whose inline namespace is std::__ndk1.

    The binaries have no symbol table, but libc++'s type names stay in .rodata: the
    project's are `NSt3__1...`, the NDK's `NSt6__ndk1...`.
    """
    ndk = data.count(b"__ndk1")
    if ndk:
        raise ToolchainError(f"{binary}: {ndk} names from the NDK's libc++ (std::__ndk1)")
    if b"NSt3__1" not in data:
        raise ToolchainError(f"{binary}: no std::__1 type names, so not linked with the project's libc++")


def verify_host_prebuilt(archive: Path) -> None:
    name, digest, attestation = host_pin()
    url = LLVM_URL.removesuffix(LLVM_TARBALL) + name
    bundle = Path(f"{archive}.jsonl")
    verify_tarball(archive, digest, url)
    verify_tarball(bundle, attestation, url + ".jsonl")
    signer = ("https://github.com/llvm/llvm-project/.github/workflows/"
              f"release-binaries.yml@refs/tags/llvmorg-{LLVM_VERSION}")
    try:
        result = subprocess.run(["gh", "attestation", "verify", str(archive), "--bundle", str(bundle),
                                 "--repo", "llvm/llvm-project", "--cert-identity", signer],
                                capture_output=True, text=True, check=False)
    except OSError as error:
        raise ToolchainError(f"{archive}: cannot check LLVM attestation with gh: {error}") from error
    if result.returncode:
        raise ToolchainError(f"{archive}: LLVM attestation failed: {result.stderr.strip()}")


def unpack_host_prebuilt(archive: Path, target: Path) -> None:
    """Keep the release separate from CMake's outputs. A retry starts with an empty tree."""
    root = host_pin()[0].removesuffix(".tar.xz")
    programs = {f"{root}/bin/{name}{EXE}" for name in (*HOST_PROGRAMS, f"clang-{CLANG_MAJOR}")}
    headers = f"{root}/lib/clang/{CLANG_MAJOR}/include/"

    def select(member: tarfile.TarInfo, dest: str) -> tarfile.TarInfo | None:
        name = member.name
        if (not (name == root or name.startswith(root + "/")) or ".." in name.split("/")
                or "\\" in name or ":" in name):
            raise ToolchainError(f"{archive}: unsafe path {name}")
        if name in programs or name.startswith(headers):
            return tarfile.data_filter(member, dest)
        return None

    if target.exists():
        shutil.rmtree(target)
    target.mkdir()
    try:
        with tarfile.open(archive) as tar:
            tar.extractall(target, filter=select)
    except tarfile.TarError as error:
        raise ToolchainError(f"{archive}: unsafe or damaged archive: {error}") from error
    for name in HOST_PROGRAMS:
        program = target / root / "bin" / f"{name}{EXE}"
        if not program.is_file() or not os.access(program, os.X_OK):
            raise ToolchainError(f"{archive}: missing executable {program.name}")
    if not (target / headers / "stddef.h").is_file():
        raise ToolchainError(f"{archive}: missing clang headers under {headers}")
    for name, banner in (("clang", "clang version"), ("ld.lld", "LLD")):
        program = target / root / "bin" / f"{name}{EXE}"
        result = subprocess.run([str(program), "--version"], capture_output=True, text=True, check=False)
        expected = [*banner.split(), LLVM_VERSION]
        if result.returncode or result.stdout.split()[:len(expected)] != expected:
            raise ToolchainError(f"{program}: expected {banner} {LLVM_VERSION}, got {result.stdout.strip()!r}")


def stage_host(cfg: Config, identities: dict[str, str]) -> None:
    folder = cfg.build / "host"
    identity = identities["host"]
    if cfg.host_prebuilt:
        verify_host_prebuilt(cfg.host_prebuilt)
    if _done(folder, identity):
        return
    check_inputs(cfg, "host", identity)
    _start(folder, identity)
    if cfg.host_prebuilt:
        unpack_host_prebuilt(cfg.host_prebuilt, folder / "release")
    _run(host_configure(cfg), cfg.work / "logs" / "host-configure.log", "host configure")
    _run([cfg.ninja, "-C", str(folder), f"-j{cfg.jobs}", *cfg.host_targets],
         cfg.work / "logs" / "host-build.log", "host build")
    _finish(cfg, "host", folder, identity)


def stage_sysroot(cfg: Config, identities: dict[str, str]) -> None:
    identity = identities["sysroot"]
    if _done(cfg.sysroot, identity):
        return
    check_inputs(cfg, "sysroot", identity)
    # The runtimes stage puts libc++ into the sysroot folder, which is cleared here, so it runs
    # again even when its own stamp matches (pins changed, the build was stopped, pins put back).
    (cfg.build / "rt" / ".done").unlink(missing_ok=True)
    _start(cfg.sysroot, identity)
    tar_path = cfg.build / "sysroot.tar"
    files = android_sysroot.read_bionic(cfg.bionic)
    extra = android_sysroot.read_extra(cfg.extra, android_sysroot.load_pins())
    headers = android_sysroot.header_entries(files, android_sysroot.extra_header_entries(extra))
    scratch = cfg.build / "sysroot-scratch"
    if scratch.exists():
        shutil.rmtree(scratch)
    scratch.mkdir(parents=True)
    objects = android_sysroot.build_objects(files, headers, Path(cfg.tool("clang")), API, scratch,
                                            android_sysroot.stub_inputs(files, extra))
    shutil.rmtree(scratch)
    entries = {**headers, **objects, **android_sysroot.notice_entries(files, extra)}
    android_sysroot.write_archive(entries, tar_path)
    # The build reads an unpacked copy. A case-insensitive file system keeps one of each
    # case-only pair of kernel headers; none of them is read here.
    skip = android_sysroot.case_collisions(list(entries))
    for path, entry in entries.items():
        if path in skip:
            continue
        target = cfg.sysroot / path
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(entry.data)
    _finish(cfg, "sysroot", cfg.sysroot, identity)


def stage_runtimes(cfg: Config, identities: dict[str, str]) -> None:
    folder = cfg.build / "rt"
    install = cfg.build / "rt-install"
    identity = identities["runtimes"]
    if _done(folder, identity):
        return
    check_inputs(cfg, "runtimes", identity)
    _start(folder, identity)
    _start(install, identity)
    if cfg.resource.exists():
        shutil.rmtree(cfg.resource)
    shutil.copytree(cfg.host_bin.parent / "lib" / "clang" / CLANG_MAJOR / "include",
                    cfg.resource / "include")
    _run(runtimes_configure(cfg), cfg.work / "logs" / "rt-configure.log", "runtimes configure")
    _run([cfg.ninja, "-C", str(folder), f"-j{cfg.jobs}", "install"],
         cfg.work / "logs" / "rt-build.log", "runtimes build")
    builtins = sorted(folder.rglob("libclang_rt.builtins*aarch64*.a"))
    if len(builtins) != 1:
        raise ToolchainError(f"expected one builtins library under {folder}, found {len(builtins)}")
    linux = cfg.resource / "lib" / "linux"
    (linux / "aarch64").mkdir(parents=True)
    shutil.copyfile(builtins[0], linux / "libclang_rt.builtins-aarch64-android.a")
    shutil.copyfile(install / "lib" / "libunwind.a", linux / "aarch64" / "libunwind.a")
    # libc++ goes where clang's Android driver looks for it: the sysroot. Only the device
    # build reads it; the shipped sysroot tar is C only. A copy that an interrupted run left
    # is replaced, so the stage resumes.
    libcxx_headers = cfg.sysroot / "usr" / "include" / "c++" / "v1"
    if libcxx_headers.exists():
        shutil.rmtree(libcxx_headers)
    shutil.copytree(install / "include" / "c++" / "v1", libcxx_headers)
    shutil.copyfile(install / "lib" / "libc++.a", cfg.sysroot / SYSROOT_LIB / "libc++.a")
    _finish(cfg, "runtimes", folder, identity)


def stage_device(cfg: Config, identities: dict[str, str]) -> None:
    folder = cfg.build / "android"
    identity = identities["device"]
    if _done(folder, identity):
        return
    check_inputs(cfg, "device", identity)
    _start(folder, identity)
    _run(device_configure(cfg), cfg.work / "logs" / "device-configure.log", "device configure")
    _run([cfg.ninja, "-C", str(folder), f"-j{cfg.jobs}", *DEVICE_TARGETS],
         cfg.work / "logs" / "device-build.log", "device build")
    for name in ("clang", "lld"):
        binary = (folder / "bin" / name).resolve()
        check_no_ndk_runtime(binary.read_bytes(), str(binary))
    _finish(cfg, "device", folder, identity)


def make_configure(cfg: Config) -> tuple[list[str], dict[str, str]]:
    """GNU make's configure, run in build/make, compiling with the host clang for the device."""
    folder = cfg.build / "make"
    source = Path(os.path.relpath(cfg.make_src, folder)).as_posix()
    cc = (f"{Path(cfg.tool('clang')).as_posix()} --target={TRIPLE} --sysroot={cfg.sysroot.as_posix()} "
          f"-resource-dir={cfg.resource.as_posix()}")
    command = [cfg.sh, f"{source}/configure", *MAKE_CONFIGURE, f"CC={cc}",
               # configure is run by a relative path, so the compiler sees relative sources.
               f"CFLAGS=-O2 -ffile-prefix-map={source}=/make-src",
               "LDFLAGS=-fuse-ld=lld -pie -Wl,--build-id=sha1 -Wl,--strip-all"]
    # MSYS2's sh would turn the POSIX paths configure writes for the device, such as
    # /usr/local/include, into Windows paths; elsewhere the variable means nothing.
    env = {"MSYS2_ARG_CONV_EXCL": "*"}
    shell = Path(cfg.sh)
    if shell.parent != Path("."):
        # configure's expr, sed and the rest must be the ones beside that shell: another
        # POSIX layer's tools on PATH (Git for Windows', say) misparse its options.
        env["PATH"] = f"{shell.parent}{os.pathsep}{os.environ.get('PATH', '')}"
    return command, env


def check_device_executable(data: bytes, binary: str, work: Path) -> None:
    """A position-independent AArch64 ELF that names no build-machine path."""
    if data[:5] != b"\x7fELF\x02" or int.from_bytes(data[16:18], "little") != 3 \
            or int.from_bytes(data[18:20], "little") != 183:
        raise ToolchainError(f"{binary}: not a position-independent AArch64 ELF")
    for path in {work.as_posix(), str(work)}:
        if path.encode() in data:
            raise ToolchainError(f"{binary}: holds the build path {path}")


def stage_make(cfg: Config, identities: dict[str, str]) -> None:
    """GNU make for the device: configure, then make's own build.sh, which needs no make."""
    folder = cfg.build / "make"
    identity = identities["make"]
    if _done(folder, identity):
        return
    check_inputs(cfg, "make", identity)
    source_identity = identities["make-source"]
    if not _done(cfg.make_src, source_identity):
        verify_tarball(cfg.make_tarball, MAKE_SHA256, MAKE_URL)
        _start(cfg.make_src, source_identity)
        with tarfile.open(cfg.make_tarball) as tar:
            tar.extractall(cfg.make_src.parent, filter="data")
        if not (cfg.make_src / "configure").is_file():
            raise ToolchainError(f"{cfg.make_tarball}: no configure under {cfg.make_src.name}")
        _mark(cfg.make_src, source_identity)
    _start(folder, identity)
    command, env = make_configure(cfg)
    _run(command, cfg.work / "logs" / "make-configure.log", "make configure", folder, env)
    _run([cfg.sh, "./build.sh"], cfg.work / "logs" / "make-build.log", "make build", folder, env)
    check_device_executable((folder / "make").read_bytes(), str(folder / "make"), cfg.work)
    _finish(cfg, "make", folder, identity)


def make_source_notice(reference: dict[str, object]) -> str:
    """NOTICES/make/SOURCE.txt: where make's complete corresponding source is (GPL-3.0 section 6).

    *reference* is package_notices.source_reference(): the repository and commit that hold the
    scripts controlling make's build, as the desktop packages' SOURCE.txt names them.
    """
    commit = reference.get("commit") or "unknown (built without git metadata)"
    lines = [
        "GNU MAKE: COMPLETE CORRESPONDING SOURCE",
        "",
        f"libnk_make.so in this app is GNU make {MAKE_VERSION}, licensed under the GNU General",
        "Public License version 3 or later (COPYING, beside this file). It is built, unmodified,",
        "from this release tarball:",
        "",
        f"  File:    {MAKE_TARBALL}",
        f"  From:    {MAKE_URL}",
        f"  SHA-256: {MAKE_SHA256}",
        "",
        "It is configured with make's own configure and these options:",
        "",
        *(f"  {option}" for option in MAKE_CONFIGURE),
        "",
        "and compiled with make's own build.sh. The scripts that control the build are part of",
        "Nakagawa Recomp: tools/android_toolchain.py (the configure options, the compiler and its",
        "CC, CFLAGS and LDFLAGS) and tools/android_sysroot.py (the sysroot make is compiled and",
        "linked against), at:",
        "",
        f"  Repository: {reference.get('repository')}",
        f"  Commit:     {commit}",
    ]
    if reference.get("local_changes"):
        lines.extend([
            "",
            "This build was made from a working tree with local changes to tracked files; its",
            "scripts are the commit above plus those changes.",
        ])
    return "\n".join(lines) + "\n"


def stage_make_notices(make_src: Path, notices: Path, reference: dict[str, object]) -> None:
    """make's licence and source statement under *notices*/make/."""
    folder = notices / "make"
    folder.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(make_src / "COPYING", folder / "COPYING")
    (folder / "SOURCE.txt").write_text(make_source_notice(reference), encoding="utf-8", newline="\n")


def stage_project_notices(notices: Path, repo_root: Path | None = None) -> None:
    """The desktop packages' notice bundle under *notices*/project/, so the APK carries the same notices.

    NOTICE.md, CREDITS.md, and every component's licence text with its index, SOURCE.txt and RELINK.md,
    generated by tools/package_notices.py from assets/third_party_components.json. Fail closed: a missing
    page or text raises package_notices.PackageRouteError and the stage stops. stage_output starts from
    an emptied folder, so nothing stale sits in *notices*.
    """
    import tempfile

    import package_notices  # imported only to stage

    root = repo_root or package_notices.ROOT
    with tempfile.TemporaryDirectory(prefix="nk-tc-notices-") as tmp:
        bundle = Path(tmp)
        package_notices.generate_package_notices(bundle, repo_root=root, toolchain_root=bundle / "no-toolchain")
        shutil.copytree(bundle, notices / "project", dirs_exist_ok=True)


@dataclass(frozen=True)
class PythonPackage:
    """What the APK takes from the CPython release, by path."""
    libraries: dict[str, bytes]  # for the native library folder: libpython and the *_python libraries
    headers: dict[str, bytes]  # include/python3.15/..., to compile the launcher
    stdlib: dict[str, android_sysroot.Entry]  # lib/python3.15/..., without __pycache__
    license: bytes


def read_python_package(tarball: Path, expected: str = PYTHON_SHA256) -> PythonPackage:
    """The CPython release's parts, read from the checked tarball without extracting it."""
    verify_tarball(tarball, expected, PYTHON_URL)
    libraries: dict[str, bytes] = {}
    headers: dict[str, bytes] = {}
    stdlib: dict[str, android_sysroot.Entry] = {}
    stdlib_root = f"lib/python{PYTHON_MINOR}/"
    with tarfile.open(tarball) as tar:
        for member in tar.getmembers():
            name = member.name.removeprefix("./")
            if not name.startswith("prefix/") or member.isdir():
                continue
            path = name.removeprefix("prefix/")
            folder, _, base = path.rpartition("/")
            is_library = folder == "lib" and (base == f"libpython{PYTHON_MINOR}.so"
                                              or (base.startswith("lib") and base.endswith("_python.so")))
            is_header = path.startswith(f"include/python{PYTHON_MINOR}/")
            is_stdlib = path.startswith(stdlib_root) and "__pycache__" not in path.split("/")
            if not (is_library or is_header or is_stdlib):
                continue
            if not member.isfile():
                raise ToolchainError(f"{tarball}: {name} is not a regular file")
            handle = tar.extractfile(member)
            if handle is None:
                raise ToolchainError(f"{tarball}: cannot read {name}")
            data = handle.read()
            if is_library:
                libraries[base] = data
            elif is_header:
                headers[path] = data
            else:
                stdlib[path] = android_sysroot.Entry(data, executable=path.endswith(".so"))
    license_path = f"{stdlib_root}LICENSE.txt"
    if f"libpython{PYTHON_MINOR}.so" not in libraries or license_path not in stdlib \
            or f"include/python{PYTHON_MINOR}/Python.h" not in headers:
        raise ToolchainError(f"{tarball}: not the CPython {PYTHON_VERSION} Android release layout")
    return PythonPackage(libraries, headers, stdlib, stdlib[license_path].data)


def read_pinned(path: Path, expected: str, url: str) -> bytes:
    if not path.is_file():
        raise ToolchainError(f"{path}: missing; fetch {url}")
    data = path.read_bytes()
    actual = hashlib.sha256(data).hexdigest()
    if actual != expected:
        raise ToolchainError(f"{path}: sha256 {actual}, pinned {expected}")
    return data


def python_launcher_command(cfg: Config, libraries: list[str]) -> list[str]:
    """The link of libnk_python.so against the release's libpython and the libraries it bundles.

    A program the app starts is linked by the system's default search path, not the app's
    native library folder, so the launcher looks beside itself ($ORIGIN). It also needs every
    lib*_python.so: the extension modules in lib-dynload name them but have no search path of
    their own, and the linker finds a library that is already loaded by its name.
    """
    folder = cfg.build / "python"
    return [cfg.tool("clang"), f"--target={TRIPLE}", f"--sysroot={cfg.sysroot}",
            f"-resource-dir={cfg.resource}", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
            f"-I{folder / 'include' / f'python{PYTHON_MINOR}'}", "-fPIE", "-pie", "-fuse-ld=lld",
            "-Wl,--build-id=sha1", "-s", "-Wl,-rpath,$ORIGIN", *cfg.prefix_map_args(),
            "-o", str(folder / "libnk_python.so"), str(PYTHON_LAUNCHER), f"-L{folder / 'lib'}",
            "-Wl,--no-as-needed", *(f"-l:{name}" for name in libraries), "-Wl,--as-needed"]


def stage_python(cfg: Config, identities: dict[str, str]) -> None:
    """The CPython release's libraries and standard library, and the launcher built against them."""
    folder = cfg.build / "python"
    identity = identities["python"]
    if _done(folder, identity):
        return
    check_inputs(cfg, "python", identity)
    package = read_python_package(cfg.python_tarball)
    _start(folder, identity)
    files = [*((f"lib/{name}", data) for name, data in package.libraries.items()),
             *package.headers.items(), ("LICENSE.txt", package.license)]
    for relative, data in files:
        (folder / relative).parent.mkdir(parents=True, exist_ok=True)
        (folder / relative).write_bytes(data)
    android_sysroot.write_archive(package.stdlib, folder / "python-stdlib.tar")
    _run(python_launcher_command(cfg, sorted(package.libraries)),
         cfg.work / "logs" / "python-launcher.log", "building the python launcher")
    check_device_executable((folder / "libnk_python.so").read_bytes(), "libnk_python.so", cfg.work)
    _finish(cfg, "python", folder, identity)


def _tree_entries(root: Path, prefix: str) -> dict[str, android_sysroot.Entry]:
    return {f"{prefix}/{path.relative_to(root).as_posix()}": android_sysroot.Entry(path.read_bytes())
            for path in sorted(root.rglob("*")) if path.is_file()}


def third_party_notices(src: Path) -> str:
    """The licence notices held only in compiled files' headers, each under its source path."""
    parts = [f"Third-party notices inside the LLVM {LLVM_VERSION} code in libnk_clang.so, libnk_lld.so\n"
             "and the runtimes, copied from the headers of the files that hold that code.\n"]
    for relative, first, last, marker in LLVM_THIRD_PARTY_EXCERPTS:
        lines = (src / relative).read_text(encoding="utf-8").splitlines()
        excerpt = "\n".join(lines[first - 1:last])
        if last > len(lines) or marker not in excerpt:
            raise ToolchainError(f"{relative} lines {first}-{last} no longer hold the notice {marker!r}")
        parts.append(f"\n==== {relative}, lines {first}-{last} ====\n\n{excerpt}\n")
    return "".join(parts)


MANIFEST = "toolchain-manifest.json"
#: Present in --out while stage_output writes it; removed just before the manifest is written.
PARTIAL = ".nk-toolchain-partial"


def clear_out(out: Path) -> None:
    """Empty *out* for stage_output, so nothing from an earlier run is listed or shipped.

    Only a folder this tool wrote (it holds the manifest, or the stamp of an interrupted
    stage_output) is cleared; any other non-empty folder is refused.
    """
    if out.exists():
        if any(out.iterdir()) and not ((out / MANIFEST).is_file() or (out / PARTIAL).is_file()):
            raise ToolchainError(f"{out}: not empty and holds no {MANIFEST}; refusing to clear it for --out")
        shutil.rmtree(out)
    out.mkdir(parents=True)
    (out / PARTIAL).write_text("stage_output did not finish\n", encoding="utf-8", newline="\n")


def stage_output(cfg: Config, out: Path) -> dict[str, str]:
    """The APK's files under *out*, which is emptied first (clear_out); returns {path: sha256}."""
    clear_out(out)
    libs = out / "jniLibs" / "arm64-v8a"
    assets = out / "assets" / "toolchain"
    libs.mkdir(parents=True)
    assets.mkdir(parents=True)
    device = cfg.build / "android"
    for name, target in (("clang", "libnk_clang.so"), ("lld", "libnk_lld.so")):
        shutil.copyfile((device / "bin" / name).resolve(), libs / target)  # linked stripped
    shutil.copyfile(cfg.build / "make" / "make", libs / "libnk_make.so")
    python = cfg.build / "python"
    for library in sorted((python / "lib").glob("*.so")):
        shutil.copyfile(library, libs / library.name)  # the CPython release's own binaries
    shutil.copyfile(python / "libnk_python.so", libs / "libnk_python.so")
    shutil.copyfile(python / "python-stdlib.tar", assets / "python-stdlib.tar")
    (assets / "NOTICES" / "python").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(python / "LICENSE.txt", assets / "NOTICES" / "python" / "LICENSE.txt")
    for relative, digest, url in PYTHON_NOTICES:
        name = relative.removeprefix("pylic/")
        (assets / "NOTICES" / "python" / name).write_bytes(read_pinned(cfg.extra / relative, digest, url))
    _run([cfg.tool("clang"), f"--target={TRIPLE}", f"--sysroot={cfg.sysroot}",
          f"-resource-dir={cfg.resource}", "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
          "-fPIE", "-pie", "-fuse-ld=lld", "-Wl,--build-id=sha1", "-s", *cfg.prefix_map_args(),
          "-o", str(libs / LAUNCHER_NAMES[0]), str(LAUNCHER)],
         cfg.work / "logs" / "launcher.log", "building the ld launcher")
    for name in LAUNCHER_NAMES[1:]:
        shutil.copyfile(libs / LAUNCHER_NAMES[0], libs / name)  # the same bytes under another role's name
    shutil.copyfile(cfg.build / "sysroot.tar", assets / "sysroot.tar")
    import package_notices  # the desktop packages' source reference; imported only to stage
    stage_make_notices(cfg.make_src, assets / "NOTICES", package_notices.source_reference())
    stage_project_notices(assets / "NOTICES")
    notices = assets / "NOTICES" / "llvm"
    for project in LLVM_LICENSED:
        (notices / project).mkdir(parents=True, exist_ok=True)
        shutil.copyfile(cfg.src / project / "LICENSE.TXT", notices / project / "LICENSE.TXT")
    for relative in LLVM_THIRD_PARTY_FILES:
        (notices / relative).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(cfg.src / relative, notices / relative)
    (notices / "THIRD-PARTY-NOTICES.txt").write_text(third_party_notices(cfg.src),
                                                    encoding="utf-8", newline="\n")
    resource = _tree_entries(device / "lib" / "clang" / CLANG_MAJOR / "include", "include")
    resource.update(_tree_entries(cfg.resource / "lib", "lib"))
    android_sysroot.write_archive(resource, assets / "clang-resource.tar")
    (out / PARTIAL).unlink()
    manifest = {path.relative_to(out).as_posix(): sha256_file(path)
                for path in sorted(out.rglob("*")) if path.is_file() and path.name != MANIFEST}
    document = {"llvm": LLVM_VERSION, "llvm_sha256": LLVM_SHA256,
                "make": MAKE_VERSION, "make_sha256": MAKE_SHA256,
                "python": PYTHON_VERSION, "python_sha256": PYTHON_SHA256,
                "bionic": android_sysroot.BIONIC_COMMIT, "api": API, "files": manifest}
    if cfg.host_prebuilt:
        document["host_prebuilt"] = host_pin()
    (out / MANIFEST).write_text(json.dumps(document, indent=2) + "\n", encoding="utf-8", newline="\n")
    return manifest


# --- the build tree a device compiles a package from --------------------------------------

BUILD_TREE_SOURCE = "build-tree.tar"
#: The folder of build-tree.tar that holds the tracked files, as an install names it.
BUILD_TREE_ROOT = "source"
BUILD_TREE_SDL = "sdl3-include.tar"
INSTALL_RECORD = ".nakagawa-install.json"
#: tools/stage_install.SCHEMA_VERSION: the record is written in that tool's format.
INSTALL_SCHEMA_VERSION = 2
_COMMIT = re.compile(r"[0-9a-f]{40}")
_LICENCE_NAME = re.compile(r"(licen[cs]e|copying|notice)", re.IGNORECASE)

#: Single files the title build reads (the tracked path, from the repository root).
BUILD_TREE_FILES = (
    "tools/nid_corpus.json", "tools/psp_oracle/manifest.json", "docs/HARDWARE_ORACLE.md",
    "docs/cleanroom/PGF_CONVERTER_SPEC.md", "Makefile", "assets/public_source_profile.json",
    "assets/third_party_components.json", "assets/failure_codes.json",
    "assets/title_manifest.schema.json", "assets/fonts/psp_measured_latin_metrics.json",
    "android/app/src/main/cpp/nk_android_title.c", "LICENSE", "NOTICE.md", "CREDITS.md",
)
#: Folders taken whole, with everything under them.
BUILD_TREE_FOLDERS = (
    "src/rt/", "src/core/", "src/ui/", "assets/vfpu/", "assets/titles/", "assets/fonts/ui/",
    "tests/fixtures/fonts/liberation/", "tests/fixtures/fonts/notosansjp/",
    "tests/fixtures/fonts/mplus1p/", "tests/fixtures/fonts/gowundodum/",
)
#: third_party code the title runtime compiles (mk/runtime_sources.mk, the generated C's
#: includes) and the licence texts. Left out: rcheevos, monocypher (the player's update
#: signature and RetroAchievements code), dr_libs, anime4k's GLSL (its passes are generated
#: into src/rt), kenney's assets (generated into src/ui) and spdx. Their licence texts stay
#: (build_tree_selected): the notice bundle the build writes lists them.
BUILD_TREE_THIRD_PARTY = ("libchdr", "clay", "fidelityfx_sdk", "portable-snippets", "stb", "xbrz",
                          "licenses")


def build_tree_selected(path: str, licence_texts: frozenset[str] = frozenset(),
                        evidence: frozenset[str] = frozenset()) -> str | None:
    """Why the tracked *path* goes into build-tree.tar's source/, as a rule label; None when it stays out.

    *licence_texts* are the files assets/third_party_components.json requires (package_notices
    fails the build when one is missing); *evidence* the files the HLE metadata cites
    (_hle_evidence_files). Both go in wherever they are.
    """
    parts = path.split("/")
    if path in BUILD_TREE_FILES:
        return path
    folder = next((prefix for prefix in BUILD_TREE_FOLDERS if path.startswith(prefix)), None)
    if folder is not None:
        return folder
    base = parts[-1]
    if parts[0] == "tools" and path.endswith(".py") and not base.startswith("test_") \
            and len(parts) in (2, 3) and (len(parts) == 2 or parts[1] == "nk_core"):
        return "tools/*.py" if len(parts) == 2 else "tools/nk_core/*.py"
    if parts[0] == "mk" and len(parts) == 2 and base.endswith(".mk"):
        return "mk/*.mk"
    if parts[0] == "third_party" and len(parts) > 2:
        if parts[1] in BUILD_TREE_THIRD_PARTY:
            return f"third_party/{parts[1]}"
        if _LICENCE_NAME.match(base):
            return "third_party licence text"
    if path in licence_texts:
        return "licence text"
    return "HLE evidence" if path in evidence else None


def _build_tree_labels() -> list[str]:
    """Every rule label build_tree_selected can return (a tree must match each one)."""
    return [*BUILD_TREE_FILES, *BUILD_TREE_FOLDERS, "tools/*.py", "tools/nk_core/*.py", "mk/*.mk",
            *(f"third_party/{name}" for name in BUILD_TREE_THIRD_PARTY)]


def _git_output(repo: Path, *args: str) -> bytes:
    command = ["git", "-c", "core.autocrlf=false", "-C", str(repo), *args]
    try:
        result = subprocess.run(command, capture_output=True, check=False)
    except OSError as error:
        raise ToolchainError(f"git {' '.join(args)}: cannot run git: {error}") from error
    if result.returncode != 0:
        raise ToolchainError(f"git {' '.join(args)} in {repo}: {result.stderr.decode(errors='replace').strip()}")
    return result.stdout


def _licence_texts(repo: Path) -> frozenset[str]:
    """The files assets/third_party_components.json names as licence texts."""
    path = repo / "assets" / "third_party_components.json"
    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ToolchainError(f"{path}: cannot read the component inventory: {error}") from error
    found: set[str] = set()

    def walk(node: object) -> None:
        if isinstance(node, dict):
            for entry in node.get("license_texts", []):
                if isinstance(entry, dict) and isinstance(entry.get("file"), str):
                    found.add(entry["file"])
            for value in node.values():
                walk(value)
        elif isinstance(node, list):
            for value in node:
                walk(value)

    walk(document)
    return frozenset(found)


#: The HLE metadata. Every title build checks that each file it cites as evidence exists
#: (tools/hle_manifest.py validate_meta, run by the codegen plan), so those files go in too.
HLE_EVIDENCE_TABLE = "tools/hle_registry_meta.py"


def _hle_evidence_files(repo: Path) -> frozenset[str]:
    """The paths HLE_EVIDENCE_TABLE's HANDLER_EVIDENCE cites (the part of each entry before ':').

    An entry that names no tracked file (a public document, an oracle id) selects nothing.
    """
    path = repo / HLE_EVIDENCE_TABLE
    spec = importlib.util.spec_from_file_location("_nk_build_tree_hle_registry_meta", path)
    if spec is None or spec.loader is None or not path.is_file():
        raise ToolchainError(f"{path}: no HLE metadata; the title build checks the evidence it cites")
    try:
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        evidence = module.HANDLER_EVIDENCE
        return frozenset(entry.partition(":")[0].strip() for entries in evidence.values()
                         for entry in entries if isinstance(entry, str))
    except (OSError, SyntaxError, ImportError, NameError, AttributeError, TypeError) as error:
        raise ToolchainError(f"{path}: cannot read HANDLER_EVIDENCE: {error!r}") from error


def build_tree_source(repo: Path) -> dict[str, android_sysroot.Entry]:
    """The tracked files of *repo* the title build needs under source/, and the install record at the root."""
    repo = repo.resolve()
    commit = _git_output(repo, "rev-parse", "HEAD").decode("ascii", errors="replace").strip()
    if not _COMMIT.fullmatch(commit):
        raise ToolchainError(f"{repo}: git rev-parse HEAD gave {commit!r}, not a commit")
    try:
        tracked = sorted(os.fsdecode(name) for name in _git_output(repo, "ls-files", "-z").split(b"\0") if name)
    except UnicodeError as error:  # pragma: no cover - fsdecode does not fail on POSIX or Windows
        raise ToolchainError(f"{repo}: a tracked path is not text: {error}") from error
    licences = _licence_texts(repo)
    evidence = _hle_evidence_files(repo)
    entries: dict[str, android_sysroot.Entry] = {}
    hit: set[str] = set()
    for path in tracked:
        label = build_tree_selected(path, licences, evidence)
        if label is None:
            continue
        hit.add(label)
        file = repo / path
        if file.is_symlink() or not file.is_file():
            raise ToolchainError(f"{file}: tracked, but not a regular file in the working tree")
        entries[f"{BUILD_TREE_ROOT}/{path}"] = android_sysroot.Entry(file.read_bytes())
    unmatched = [label for label in _build_tree_labels() if label not in hit]
    if unmatched:
        raise ToolchainError(f"{repo}: no tracked file for {', '.join(unmatched)}; is this the repository root?")
    missing = sorted(licences - {name.removeprefix(f"{BUILD_TREE_ROOT}/") for name in entries})
    if missing:
        raise ToolchainError(f"{repo}: the licence texts {', '.join(missing)} are not tracked files")
    record = {"schema_version": INSTALL_SCHEMA_VERSION, "source_commit": commit, "platform": "android",
              "player": "bin/libmain.so", "runtime_files": [], "integration": []}
    entries[INSTALL_RECORD] = android_sysroot.Entry(
        (json.dumps(record, indent=2, sort_keys=True) + "\n").encode("utf-8"))
    return entries


def sdl_headers(folder: Path, library: str, *markers: str) -> dict[str, android_sysroot.Entry]:
    """<*folder*>/<*library*>/*.h as `<library>/<name>.h`; each of *markers* must be one of them."""
    headers = folder / library
    if not headers.is_dir():
        raise ToolchainError(f"{folder}: no {library}/ folder; pass the include folder that holds it")
    entries: dict[str, android_sysroot.Entry] = {}
    for path in sorted(headers.glob("*.h")):
        if path.is_symlink() or not path.is_file():
            raise ToolchainError(f"{path}: not a regular file")
        entries[f"{library}/{path.name}"] = android_sysroot.Entry(path.read_bytes())
    for marker in markers:
        if f"{library}/{marker}" not in entries:
            raise ToolchainError(f"{headers}: no {marker}; not the {library} headers")
    return entries


def write_build_tree(out: Path, repo: Path, sdl3_include: Path, sdl3_ttf_include: Path) -> dict[str, tuple[int, str]]:
    """Write build-tree.tar and sdl3-include.tar into *out*; returns {name: (file count, SHA-256)}."""
    source = build_tree_source(repo)
    sdl = {**sdl_headers(sdl3_include, "SDL3", "SDL_version.h"),
           # Without SDL_textengine.h the title builds with no pause menu or dialog text
           # (mk/build_common.mk, SDL3_TTF_AVAILABLE).
           **sdl_headers(sdl3_ttf_include, "SDL3_ttf", "SDL_ttf.h", "SDL_textengine.h")}
    out.mkdir(parents=True, exist_ok=True)
    return {name: (len(entries), android_sysroot.write_archive(entries, out / name))
            for name, entries in ((BUILD_TREE_SOURCE, source), (BUILD_TREE_SDL, sdl))}


def build_tree_main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(prog="android_toolchain.py",
                                     description="Write the archives a device builds a package from.")
    parser.add_argument("--build-tree", required=True, type=Path, metavar="OUT",
                        help=f"where {BUILD_TREE_SOURCE} and {BUILD_TREE_SDL} go")
    parser.add_argument("--repo", required=True, type=Path, help="the git checkout to take the source from")
    parser.add_argument("--sdl3-include", required=True, type=Path,
                        help="an include folder holding SDL3/SDL_version.h")
    parser.add_argument("--sdl3-ttf-include", required=True, type=Path,
                        help="an include folder holding SDL3_ttf/SDL_ttf.h")
    args = parser.parse_args(argv)
    try:
        written = write_build_tree(args.build_tree.resolve(), args.repo, args.sdl3_include, args.sdl3_ttf_include)
    except (OSError, ToolchainError, android_sysroot.SysrootError) as error:
        print(f"android_toolchain: {error}", file=sys.stderr)
        return 1
    for name, (count, digest) in written.items():
        print(f"android_toolchain: {digest}  {name}  {count} files")
    return 0


def main(argv: list[str] | None = None) -> int:
    arguments = sys.argv[1:] if argv is None else argv
    if any(argument == "--build-tree" or argument.startswith("--build-tree=") for argument in arguments):
        return build_tree_main(arguments)
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--llvm-tarball", required=True, type=Path,
                        help=f"{LLVM_TARBALL} from {LLVM_URL}")
    parser.add_argument("--bionic", required=True, type=Path,
                        help=f"a clone of {android_sysroot.BIONIC_URL} holding {android_sysroot.BIONIC_TAG}")
    parser.add_argument("--extra", required=True, type=Path,
                        help="the files android/toolchain/sysroot-inputs.json pins")
    parser.add_argument("--work", required=True, type=Path, help="build folder (several GB)")
    parser.add_argument("--out", required=True, type=Path, help="where the APK's files go; emptied first, and a non-empty folder "
                        "without a toolchain-manifest.json is refused")
    parser.add_argument("--cmake", default="cmake")
    parser.add_argument("--ninja", default="ninja")
    parser.add_argument("--host-cc", default="gcc")
    parser.add_argument("--host-cxx", default="g++")
    parser.add_argument("--host-prebuilt", type=Path,
                        help="use LLVM's pinned host archive with its .jsonl attestation beside it (requires gh)")
    parser.add_argument("--make-tarball", required=True, type=Path,
                        help=f"{MAKE_TARBALL} from {MAKE_URL}")
    parser.add_argument("--python-tarball", required=True, type=Path,
                        help=f"{PYTHON_TARBALL} from {PYTHON_URL}")
    parser.add_argument("--sh", default="sh", help="the POSIX shell that runs make's configure")
    parser.add_argument("--jobs", type=int, default=4, help="compile jobs (each can take 1 GB)")
    args = parser.parse_args(arguments)
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")
    cfg = Config(args.llvm_tarball.resolve(), args.bionic.resolve(), args.extra.resolve(),
                 args.work.resolve(), args.cmake, args.ninja, args.jobs, args.host_cc, args.host_cxx,
                 args.make_tarball.resolve(), args.sh, args.python_tarball.resolve(),
                 args.host_prebuilt.resolve() if args.host_prebuilt else None)
    try:
        identities = cfg.identities()
        extract_source(cfg, identities)
        stage_host(cfg, identities)
        stage_sysroot(cfg, identities)
        stage_runtimes(cfg, identities)
        stage_device(cfg, identities)
        stage_make(cfg, identities)
        stage_python(cfg, identities)
        manifest = stage_output(cfg, args.out.resolve())
    except (OSError, subprocess.CalledProcessError, ToolchainError, android_sysroot.SysrootError,
            android_sysroot.android_stubgen.SymbolFileError) as error:
        print(f"android_toolchain: {error}", file=sys.stderr)
        return 1
    for path, digest in manifest.items():
        print(f"android_toolchain: {digest}  {path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
