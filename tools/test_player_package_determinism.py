# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Determinism and public-export exclusion of the player package route (#508).

``tools/test_player_package_route.py`` proves the consumer's route *happens*: one
source-owned disc, one BUILD PACKAGE, one PLAY, guest-visible evidence at the
end. This module proves the properties that make that route a product rather than
a demo, plus the manifest variant issue #508 asks for.

**Determinism.** The same source-owned fixture is built twice from byte-identical
inputs into two independent per-user output roots, through the same real route
(the player's own build action -> ``tools/nk_cli.py build-package`` -> real
analysis, real AOT codegen, a real ``gcc``/``mingw32-make`` link). The promoted
runtime package and its shared AOT stage are compared file by file. Schema v3
removes path-stamped compiler intermediates before promotion, so identical inputs
must produce identical package and stage bytes with no normalization rule firing.
The runtime package's completion manifest still hashes every retained file; the
AOT-stage manifest hashes the generated-code files that compatible rebuilds reuse.

No rule touches the title executable. The PE link is timestamp-free
(``-Wl,--no-insert-timestamp``) and the executable records no build path, so two
builds in two roots, and two builds bound to two manifests, link byte-identical
executables, and the test requires exactly that. The old path-echo and profile
normalizers remain narrow helpers, but schema v3 removes those build-only files
before package promotion, so this route expects no such difference.

**Public-export exclusion.** The route writes nothing the public export or
``git status`` could pick up, and the public scope refuses the output root even
when someone points it there by mistake.

**Manifest variant.** The build half is re-run with a title manifest whose guest
addresses come from the fixture recipe's generated ELF metadata instead of a
hand-written literal, and the same launch is proved. That is *not* the canonical
analyzer-to-title-manifest path: no tool in this tree generates a title manifest
from an ELF, so this module composes the two source-owned artifacts that do exist
and does not pretend to be that tool.
"""

from __future__ import annotations

import ctypes
from fnmatch import fnmatchcase
import hashlib
import json
import os
from ctypes import wintypes
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from typing import Any, Protocol, cast
from unittest import mock


ROOT = Path(__file__).resolve().parent.parent
TOOLS = ROOT / "tools"
if str(TOOLS) not in sys.path:
    sys.path.insert(0, str(TOOLS))

from nk_core import package_cache  # noqa: E402
import publication_policy  # noqa: E402
import scratch_dir  # noqa: E402
from test_build_truth import _class_scratch_build_root  # noqa: E402
from test_player_package_route import (  # noqa: E402
    DISC_ID,
    FRAMES,
    LAUNCH_TIMEOUT_MS,
    TITLE_ID,
    align_executable,
    create_test_iso_with_executables,
    synthetic_manifest,
)


class _WindowsFunction(Protocol):
    argtypes: object
    restype: object

    def __call__(self, path: str, buffer: object, size: int) -> int: ...


class _WindowsKernel32(Protocol):
    GetShortPathNameW: _WindowsFunction


class _WindowsLibraryLoader(Protocol):
    def __call__(self, name: str, *, use_last_error: bool = False) -> _WindowsKernel32: ...

# The artifact stem the source-owned display smoke guest is built under.
GAME = "display_smoke"
EXECUTABLE = f"{GAME}{'.exe' if os.name == 'nt' else ''}"
# The recipe that assembles the guest and, beside it, the only analyzer output in
# this tree that describes a source-owned ELF.
FIXTURE_GENERATOR = ROOT / "tests" / "fixtures" / "display_smoke" / "generate.py"
# The committed, publication-admitted source-owned title manifest for that guest.
SOURCE_OWNED_TITLE = ROOT / "assets" / "titles" / "display-smoke.json"

_STAMP_RE = re.compile(rb"\.(runtime-profile|codegen-profile|recomp-profile"
                       rb"|title-config)-[0-9a-f]{4,}")
_STAMP_NAME_RE = re.compile(r"\.(runtime-profile|codegen-profile|recomp-profile"
                            r"|title-config)-[0-9a-f]{4,}")
_PROFILE_HASH_RE = re.compile(rb'"profile_hash": "[0-9a-f]{16,}"')
# A mkdtemp() name is "<prefix><8 chars from [a-z0-9_]>" and always reaches an
# output as a whole path component, so requiring a component terminator keeps this
# from matching an unrelated identifier.
_SCRATCH_RE = re.compile(rb"\.build-[A-Za-z0-9._-]+-[A-Za-z0-9_]{8}(?=[/\\\x00])")
_MTIME_RE = re.compile(rb"(?<= )[0-9]{16,20}(?= )")

# Project-authored files retained in a runtime package.
PROJECT_AUTHORED = (
    f"{GAME}_recomp_stubs.txt",
    f"{GAME}_image.bin",
    "build-report.json",
    "RELINK.md",
    "SOURCE.txt",
    "THIRD_PARTY_NOTICES.txt",
)
# Prefix of the staged assets and third-party notices, which the project copies.
PROJECT_AUTHORED_PREFIXES = ("assets/", "THIRD_PARTY_NOTICES/")
# Suffixes of files whose content is derived only from the guest image.
GUEST_DERIVED_SUFFIXES = (".c", ".h", ".bin", ".toml")
# The package files that record the manifest's own identity. Two routes that bind
# the same guest to two different manifests must differ in exactly these.
# title-manifest.json is a byte copy of the build's input manifest, which tools/nk_cli.py
# checks against package.json's recorded manifest hash (#4100, #4188).
MANIFEST_IDENTIFIED = ("build-report.json", "package.json", "completion-manifest.json",
                       "title-manifest.json")
# What the runtime writes when a launch stops short of a clean exit. The player hands
# the child its boot-event file as the destination of the child's stdout and stderr
# (src/core/nk_launch.c), so the file carries both the named stop record
# (src/rt/hle.c, src/rt/recomp.c) and the stderr diagnostics: an unhandled import
# (src/rt/hle.c), an interpreter rejection (src/rt/recomp.c), a driver expectation
# (src/rt/driver.c).
CHILD_STOP_MARKERS = (
    "BOOT_EVENT phase=stop",
    "HLE: unimplemented nid",
    "INTERP_REJECT",
    "DRIVER_EXPECT_U32",
)


def child_stop_markers(events: str) -> list[str]:
    """The stop markers a launched child's boot-event file carries, in table order."""
    return [marker for marker in CHILD_STOP_MARKERS if marker in events]


# Compiler path echoes and profile-entry files are build-only and are omitted from
# the v3 runtime package.
PATH_ECHOES: tuple[str, ...] = ()
# A cache entry directory, the short key tools/nk_core/package_cache.py derives from the
# AOT and native digests (cache_entry_key, CACHE_ENTRY_KEY_CHARS hex characters), in its
# long spelling or in the Windows 8.3 spelling the planner's workspace path is echoed
# with (for example "3E2EB8~1" for "3e2eb867778f4419").
#
# The 8.3 suffix is ``~N`` with N counting collisions, so it reaches ``~10`` and beyond.
#
# Separators: only forward slashes are matched, on purpose. No writer of these files
# echoes a backslash: the link response file is written as
# ``$(file >$(LINK_OBJECTS_RSP),$(subst \,/,$(LINK_OBJECTS)))``. The invalidation list
# is written without a substitution, as ``$(RT_GE_O) $(RT_OBJS)``, but each of those is
# ``$(BUILD_DIR)/<name>.o`` and the planner hands Make ``BUILD_DIR`` as
# ``build_workspace.as_posix()``. A backslash echo would therefore not be rewritten
# here, and the two manifests' differing digests would fail the equality check in the
# test, so the assumption fails closed.
_CACHE_ENTRY_RE = re.compile(rb"/entries/(?:[0-9a-f]{%d}|[0-9A-F]{6}~[0-9]+)/"
                             % package_cache.CACHE_ENTRY_KEY_CHARS)
# The package files whose content names the title or the artifact stem. These are
# left out of the byte comparison, because a route may legitimately name a
# different title; the generated-manifest test then states which of them must still
# agree, since the stem is a property of the guest.
TITLE_IDENTIFIED = MANIFEST_IDENTIFIED + ("THIRD_PARTY_NOTICES.txt", "SOURCE.txt")
# Every Makefile $(file >...) output is build-only and omitted from the runtime
# package. Player, selftest and cosim response files are generated for their own
# programs and stay classified as unpackaged for the inventory check.
MAKE_WRITTEN_IDENTICAL: tuple[str, ...] = ()
MAKE_WRITTEN_UNPACKAGED = (
    "link-objects.rsp", ".runtime-profile-entries", ".runtime-invalidate.lst",
    ".codegen-profile-entries", "psmf_media_selftest.rsp",
    "psmf_media_focused_selftest.rsp", "cosim_link_objs.rsp",
    ".player-ui-flags-entries", ".player-ui-invalidate.lst",
    "player-link.rsp", "player-ui-test-link.rsp", "player-ui-pseudo-link.rsp", "player-h264.rsp",
    "twin-refusal-title.rsp", "display-refusal-title.rsp",
    "port-sources.record", "port-sources.stamp",
)

# These records control selftest linking. The configured title chooses its record
# basename at build time. None belongs in the runtime package.
SELFTEST_LINK_RECORDS = (
    "hle_thread_selftest.exe.link-record", "hle_thread_selftest.exe.recorded",
    "hle_dialog_render_selftest.exe.link-record", "hle_dialog_render_selftest.exe.recorded",
    "hle_title_production_selftest_*.exe.link-record", "hle_title_production_selftest_*.exe.recorded",
)


def path_echo_content(rules: "PackageNormalizer", name: str, data: bytes) -> bytes:
    """A path echo under the documented rules, with its cache entry read as one.

    Only the cache-entry digests are added to the rules, and only for these files:
    they are the one part of the path that the manifest, not the root, determines.
    """
    normalized, _ = rules.apply(name, data)
    return _CACHE_ENTRY_RE.sub(b"/entries/<ENTRY>/", normalized)


def names_the_title(relative: str) -> bool:
    """True for a package file whose content legitimately names the title."""
    return (relative in TITLE_IDENTIFIED
            or relative.startswith("THIRD_PARTY_NOTICES/"))


def is_project_authored(relative: str) -> bool:
    """True for a package file this project, not the toolchain, produces."""
    return relative in PROJECT_AUTHORED or relative.startswith(PROJECT_AUTHORED_PREFIXES)


def read_tree(root: Path) -> dict[str, bytes]:
    return {
        path.relative_to(root).as_posix(): path.read_bytes()
        for path in sorted(root.rglob("*"))
        if path.is_file()
    }


def digest_map(root: Path) -> dict[str, str]:
    return {
        relative: hashlib.sha256(data).hexdigest()
        for relative, data in read_tree(root).items()
    }


def describe(left: bytes, right: bytes) -> str:
    """A short, byte-accurate report of a difference no rule explained."""
    shared = min(len(left), len(right))
    offsets = [i for i in range(shared) if left[i] != right[i]][:4]
    if len(left) != len(right):
        return f"lengths {len(left)} != {len(right)}; first differing offsets {offsets}"
    return "\n".join(
        f"  @{offset} {left[offset]:#04x}!={right[offset]:#04x} "
        f"A={left[max(0, offset - 48):offset + 48]!r} "
        f"B={right[max(0, offset - 48):offset + 48]!r}"
        for offset in offsets
    ) or "no differing byte, so the raw files were already equal"


def _short_path(path: str) -> str:
    """The Windows 8.3 short spelling of an absolute path, or the path itself.

    Make and ``gcc`` echo whichever spelling the shell handed them, so a rule that
    normalized only the long form would leave a real difference unexplained.
    """
    if os.name != "nt":
        return path
    try:
        # WinDLL is present in the Windows runtime but omitted by Linux typeshed.
        loader_name = "WinDLL"
        loader = cast(_WindowsLibraryLoader, getattr(ctypes, loader_name))
        get_short = loader("kernel32", use_last_error=True).GetShortPathNameW
    except (AttributeError, OSError):
        return path
    get_short.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, wintypes.DWORD]
    get_short.restype = wintypes.DWORD
    buffer = ctypes.create_unicode_buffer(4096)
    return buffer.value if get_short(path, buffer, 4096) else path


def _root_spellings(root: Path) -> list[bytes]:
    """Every byte spelling of one output root the toolchain could echo."""
    spellings = set()
    for base in {str(root.resolve()), str(root)}:
        for variant in (base, _short_path(base)):
            spellings.add(variant.replace("\\", "/").encode("utf-8"))
            spellings.add(variant.encode("utf-8"))
    # Longest first, so a longer spelling is consumed before a prefix of it.
    return sorted(spellings, key=len, reverse=True)


class PackageNormalizer:
    """Map one promoted package onto the bytes a build must actually produce.

    Every rule reports whether it fired, so a test can assert both that a
    difference was explained and which rule explained it. The rules are narrow
    byte patterns rather than a scrub, so one cannot quietly widen into
    "everything matches".
    """

    def __init__(self, root: Path, explained_digests: frozenset[str] = frozenset()):
        self.spellings = _root_spellings(root)
        self.digests = [digest.encode("ascii") for digest in sorted(explained_digests)]

    def name(self, relative: str) -> str:
        """A stamp file's name carries the CFLAGS-derived hash, so normalize it."""
        return _STAMP_NAME_RE.sub(r".\1-<HASH>", relative)

    def apply(self, relative: str, data: bytes) -> tuple[bytes, tuple[str, ...]]:
        fired = set()
        for spelling in self.spellings:
            if spelling in data:
                fired.add("workspace-path")
                data = data.replace(spelling, b"<ROOT>")
        for pattern, label, replacement in (
            (_SCRATCH_RE, "scratch-name", rb".build-<SCRATCH>"),
            (_STAMP_RE, "build-profile-hash", rb".\1-<HASH>"),
            (_PROFILE_HASH_RE, "build-profile-hash", b'"profile_hash": "<HASH>"'),
        ):
            rewritten = pattern.sub(replacement, data)
            if rewritten != data:
                fired.add(label)
                data = rewritten
        if relative == ".game-inputs":
            rewritten = _MTIME_RE.sub(b"<MTIME_NS>", data)
            if rewritten != data:
                fired.add("input-stamp-mtime")
            data = rewritten
        for digest in self.digests:
            if digest in data:
                fired.add("transitive-digest")
                data = data.replace(digest, b"<DIGEST>")
        return data, tuple(sorted(fired))


class PackagePair:
    """Two promoted packages, compared under the documented rules.

    ``identity`` is the file set both packages share under normalized names.
    ``authored`` is the subset the project writes rather than the toolchain, which
    must be byte-identical with no rule applied. ``unattributed`` is every
    difference no rule explains; it must be empty. ``rules`` is the set of rules
    that fired, so a rule that has stopped describing anything is visible.
    """

    def __init__(self, left_root: Path, right_root: Path,
                 spelling_roots: tuple[Path, Path]):
        self.left_root, self.right_root = left_root, right_root
        self.left, self.right = read_tree(left_root), read_tree(right_root)
        # A digest the package records for a differing file is a consequence of an
        # already-attributed difference, never an independent one.
        digests: set[Any] = set()
        for tree, other in ((self.left, self.right), (self.right, self.left)):
            digests.update(hashlib.sha256(data).hexdigest()
                           for name, data in tree.items() if other.get(name) != data)
        # The rule normalizes the consumer's per-user data root, not the promoted
        # package directory: the toolchain echoes the root, because that is where
        # the package cache and the Make-safe scratch workspace live.
        self.left_rules = PackageNormalizer(spelling_roots[0], frozenset(digests))
        self.right_rules = PackageNormalizer(spelling_roots[1], frozenset(digests))
        self.left_names = {self.left_rules.name(name) for name in self.left}
        self.right_names = {self.right_rules.name(name) for name in self.right}
        self.identity = self.left_names & self.right_names
        # Byte lookup by normalized name, so a caller never has to know a stamp
        # file's raw name to compare the file.
        self.left_by_name = {self.left_rules.name(name): data
                             for name, data in self.left.items()}
        self.right_by_name = {self.right_rules.name(name): data
                              for name, data in self.right.items()}
        self.authored = {name for name in self.identity
                         if is_project_authored(name)
                         or name.endswith(GUEST_DERIVED_SUFFIXES)}
        self.identical: set[str] = set()
        self.differing: set[str] = set()
        self.unattributed: list[str] = []
        self.rules: set[str] = set()
        for raw_left in sorted(self.left):
            if raw_left not in self.right:
                continue
            data_left, data_right = self.left[raw_left], self.right[raw_left]
            name = self.left_rules.name(raw_left)
            if name != self.right_rules.name(raw_left):
                self.unattributed.append(
                    f"{raw_left}: the two builds name it differently after normalizing "
                    f"the build-profile hash, so the pair is not comparable")
                continue
            if data_left == data_right:
                self.identical.add(name)
                continue
            self.differing.add(name)
            left_bytes, left_fired = self.left_rules.apply(name, data_left)
            right_bytes, right_fired = self.right_rules.apply(name, data_right)
            self.rules.update(left_fired)
            self.rules.update(right_fired)
            if left_bytes != right_bytes:
                self.unattributed.append(f"{name}\n{describe(left_bytes, right_bytes)}")


class TestPlayerPackageDeterminism(unittest.TestCase):
    """Three builds, shared by every assertion in the class."""
    before: str
    binary_dir: Path
    harness: Path
    player: Path
    validator: Path
    roots: dict[str, Any]
    temporary: scratch_dir.TemporaryDirectory
    workspace: Path

    # -- repository and toolchain ---------------------------------------------

    @staticmethod
    def repo_status() -> str:
        """Repository status including untracked files: nothing may be added."""
        completed = subprocess.run(
            ["git", "-C", str(ROOT), "status", "--porcelain"],
            capture_output=True, text=True,
        )
        if completed.returncode != 0:
            raise AssertionError(f"git status failed: {completed.stderr.strip()}")
        return completed.stdout

    @classmethod
    def probe_toolchain(cls) -> None:
        """Skip with the Makefile's own remedy when the route cannot run here."""
        missing = [name for name in ("mingw32-make", "gcc", "pwsh", "git")
                   if not shutil.which(name)]
        if missing:
            raise unittest.SkipTest(
                "WINDOWS_ONLY: the player package route requires " + ", ".join(missing) + " on PATH")
        make_name = "mingw32-make" if os.name == "nt" else "make"
        probe = subprocess.run([make_name, "--no-print-directory", "sdl3-check",
                                f"BUILD_ROOT={cls.binary_dir.as_posix()}"],
                               cwd=ROOT, capture_output=True, text=True)
        output = probe.stdout + probe.stderr
        if probe.returncode != 0 and "sdl3 dependency is missing" in output.lower():
            reason = next(line for line in output.splitlines()
                          if "sdl3 dependency is missing" in line.lower())
            raise unittest.SkipTest(reason.strip())
        suffix = ".exe" if os.name == "nt" else ""
        required = [cls.binary_dir / name for name in
                    (f"test_package_builder{suffix}", f"test_player_state{suffix}",
                     f"nakagawa_player{suffix}")]
        cls.harness, cls.validator, cls.player = required
        if all(binary.is_file() for binary in required):
            return
        built = subprocess.run(
            [make_name, "--no-print-directory", "player", "player-state-test-bin",
             "package-builder-test-bin", f"BUILD_ROOT={cls.binary_dir.as_posix()}"],
            cwd=ROOT, capture_output=True, text=True,
        )
        if all(binary.is_file() for binary in required):
            return
        lines = (built.stdout + built.stderr).splitlines()
        build_reason = next((line for line in lines
                             if "sdl3 dependency is missing" in line.lower()), None)
        if build_reason is not None:
            raise unittest.SkipTest(build_reason.strip())
        # Every tool the route needs is present, so a failed build is the project's
        # own failure (a compile or link error), never a reason to skip the class.
        raise AssertionError(
            f"building the route's binaries failed (exit {built.returncode}): "
            + "\n".join(lines[-40:]))

    @classmethod
    def setUpClass(cls) -> None:
        cls.temporary = scratch_dir.TemporaryDirectory(prefix="nk-player-determinism-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.workspace = Path(cls.temporary.name)
        cls.before = cls.repo_status()
        # The probe's binaries are built into a scratch BUILD_ROOT for the class, which the
        # package planner's Make runs inherit; the checkout's build/ is never written.
        cls.binary_dir = _class_scratch_build_root(cls, "player-determinism")
        cls.probe_toolchain()
        # Roots A and B receive byte-identical inputs; root C receives the same
        # guest bound to the analyzer-generated manifest variant.
        cls.roots = {
            name: cls.build_root(name, kind)
            for name, kind in (("a", "handwritten"), ("b", "handwritten"),
                               ("c", "generated"))
        }

    @classmethod
    def tearDownClass(cls) -> None:
        if getattr(cls, "before", None) is None:
            return
        current = cls.repo_status()
        if current != cls.before:
            raise AssertionError("the package route changed the repository's own status, "
                                 f"including untracked files:\n{current}")

    @property
    def packages(self) -> dict[str, Path]:
        return {name: root / "packages" / DISC_ID for name, root in self.roots.items()}

    def package_pair(self, left: str, right: str) -> PackagePair:
        return PackagePair(self.packages[left], self.packages[right],
                           (self.roots[left], self.roots[right]))

    def builds_in_scratch(self, name: str) -> bool:
        """Whether the planner built this root's package in a scratch workspace.

        The package is built in its cache entry's ``package`` directory, and
        ``build_package`` in tools/title_codegen_plan.py moves the build into a
        ``.build-<name>-<random>`` workspace when that directory has a space or, on
        Windows, leaves less than 85 characters of the 260-character path limit.
        """
        package = json.loads((self.packages[name] / "package.json").read_text(encoding="utf-8"))
        cache = package_cache.cache_root(self.roots[name], DISC_ID)
        output = (package_cache.cache_entry_root(cache, package["cache"]["key"])
                  / "package").resolve().as_posix()
        return (any(char.isspace() for char in output)
                or (os.name == "nt" and len(output) + 85 >= 260))

    # -- the build half -------------------------------------------------------

    @classmethod
    def build_root(cls, name: str, manifest_kind: str) -> Path:
        """One independent per-user output root, built through the real route."""
        root = cls.workspace / name
        user_root = root / "user"
        for directory in (user_root, root / "localappdata", root / "sandbox"):
            directory.mkdir(parents=True)

        fixture = root / "fixture"
        generated = subprocess.run(
            [sys.executable, str(FIXTURE_GENERATOR), "generate",
             "--out-dir", str(fixture), "--frames", str(FRAMES)],
            cwd=ROOT, capture_output=True, text=True,
        )
        if generated.returncode != 0:
            raise AssertionError(generated.stdout + generated.stderr)
        # The generated bytes use load-relative zero addresses; only the program
        # headers change on the way into the disc image.
        executable = align_executable((fixture / "guest.prx").read_bytes())
        iso_path = root / "synthetic.iso"
        create_test_iso_with_executables(iso_path, executable, disc_id=DISC_ID)

        manifest = (synthetic_manifest() if manifest_kind == "handwritten"
                    else cls.generated_manifest(fixture, executable))
        cls.stage_library(user_root, manifest, iso_path, executable)

        built = subprocess.run(
            [str(cls.harness), "--build-package", str(ROOT), str(user_root), DISC_ID,
             str(user_root / "logs")],
            cwd=ROOT, capture_output=True, text=True, timeout=1800,
        )
        if built.returncode != 0 or "PACKAGE_BUILD_ROUTE status=PASS" not in built.stdout:
            raise AssertionError(
                f"BUILD PACKAGE failed in root {name}:\n"
                + built.stdout[-4000:] + built.stderr[-4000:])
        return user_root

    @staticmethod
    def stage_library(user_root: Path, manifest: dict, iso_path: Path,
                      executable: bytes) -> None:
        digest = hashlib.sha256(executable).hexdigest()
        profile_dir = user_root / "experimental" / DISC_ID
        profile_dir.mkdir(parents=True, exist_ok=True)
        (profile_dir / "profile.json").write_text(json.dumps({
            "schema_version": 1,
            "manifest": manifest,
            "input_identity": {
                "disc_id": DISC_ID,
                "selected_executable": "PSP_GAME/SYSDIR/EBOOT.BIN",
                "executable_sha256": digest,
                "elf_sha256": digest,
            },
        }, sort_keys=True) + "\n", encoding="utf-8")
        (user_root / "library.json").write_text(json.dumps({
            "schema_version": 1,
            "games": [{
                "disc_id": DISC_ID,
                "title_id": manifest["id"],
                "iso_path": str(iso_path),
                "selected_executable": "EBOOT.BIN",
                "is_experimental": True,
            }],
        }), encoding="utf-8")
        # The launcher refuses a title whose declared data folder is absent. The route
        # test stages the same empty folder beside the library, so the launch half
        # reads the same runtime root on both routes.
        data_root = manifest.get("filesystem", {}).get("data_root")
        if data_root:
            (user_root / data_root).mkdir(parents=True, exist_ok=True)

    @staticmethod
    def generated_manifest(fixture: Path, executable: bytes) -> dict:
        """A title manifest whose guest addresses come from the generated ELF.

        The executable block is read out of the fixture recipe's own generated
        metadata and then cross-checked against the committed, publication-admitted
        source-owned title manifest, so a drift between the assembled guest and the
        manifest this repository publishes fails here instead of reaching a build.
        Everything an ELF cannot state -- filesystem layout, HLE and codegen
        profiles -- is the committed source-owned manifest's own statement.
        """
        generated = json.loads((fixture / "manifest.json").read_text(encoding="ascii"))
        published = json.loads(SOURCE_OWNED_TITLE.read_text(encoding="utf-8"))
        guest = (fixture / "guest.prx").read_bytes()
        if generated["prx_sha256"] != hashlib.sha256(guest).hexdigest():
            raise AssertionError("the generated fixture manifest does not describe the "
                                 "guest ELF it shipped beside")
        if generated["title_id"] != published["id"]:
            raise AssertionError("the fixture recipe and the committed title manifest "
                                 f"disagree on the title identity: "
                                 f"{generated['title_id']} != {published['id']}")
        derived = dict(published["executable"],
                       base=int(generated["base"], 16),
                       entry=int(generated["entry"], 16))
        if derived != published["executable"]:
            raise AssertionError(
                "the guest the fixture recipe assembles does not match the addresses the "
                f"committed source-owned title manifest publishes: {derived} != "
                f"{published['executable']}")
        if int(generated["bss_size"]) <= 0:
            raise AssertionError("the generated recipe reports no BSS for the guest")
        if executable[:4] != b"\x7fELF":
            raise AssertionError("the guest routed into the disc is not an ELF")
        manifest = dict(published)
        manifest["id"] = TITLE_ID
        # The title executable's VERSIONINFO names the manifest's display name
        # (tools/make_app_icon.py, #2001), which is the title's identity, not the guest's.
        # Both routes therefore name the title the same way, as they do the artifact stem
        # below, so the executables stay comparable byte for byte.
        manifest["display_name"] = synthetic_manifest()["display_name"]
        manifest["kind"] = "retail"
        manifest["disc"] = {"id": DISC_ID, "region": "NA",
                            "revision_policy": "exact-disc-id"}
        manifest["executable"] = derived
        # The artifact stem is a property of the guest, not of the disc it is
        # imported under, so both routes build it under the same stem and the two
        # packages stay comparable byte for byte. Only the executable block above
        # comes from the generated ELF.
        manifest["game_name"] = synthetic_manifest()["game_name"]
        return manifest

    def validate(self, name: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [str(self.validator), "--validate-package", str(self.roots[name]), DISC_ID,
             TITLE_ID, "1", "EBOOT.BIN"],
            cwd=ROOT, capture_output=True, text=True,
        )

    # -- the launch half ------------------------------------------------------

    def launch(self, name: str) -> tuple[subprocess.CompletedProcess, Path]:
        """PLAY NOW, headless, through the player's own launch session."""
        local_appdata = self.roots[name].parent / "localappdata"
        library_dir = local_appdata / "Nakagawa" / "data"
        library_dir.mkdir(parents=True, exist_ok=True)
        (library_dir / "library.json").write_bytes(
            (self.roots[name] / "library.json").read_bytes())
        sandbox = self.roots[name].parent / "sandbox"
        perf_csv = sandbox / f"{name}-perf.csv"
        environment = os.environ.copy()
        environment["LOCALAPPDATA"] = str(local_appdata)
        environment["SR_PERF"] = "1"
        environment["SR_PERF_CSV"] = str(perf_csv)
        ucrt_bin = Path("C:/msys64/ucrt64/bin")
        if os.name == "nt" and ucrt_bin.is_dir():
            environment["PATH"] = str(ucrt_bin) + os.pathsep + environment.get("PATH", "")
        launched = subprocess.run(
            [str(self.player), "--empty", "--launch-index=0", "--headless-launch",
             f"--runtime-root={self.roots[name]}"],
            cwd=ROOT, env=environment, capture_output=True, text=True,
            timeout=LAUNCH_TIMEOUT_MS / 1000,  # subprocess.run takes seconds
        )
        return launched, perf_csv

    def assert_launched(self, name: str) -> None:
        launched, perf_csv = self.launch(name)
        self.assertEqual(launched.returncode, 0,
                         launched.stdout[-4000:] + launched.stderr[-4000:])
        self.assertIn("[PLAYER] Launch index 0: PLAY NOW available", launched.stdout)
        self.assertIn("[PLAYER] Headless launch child exited with code 0", launched.stdout)
        # The player owns the child's boot evidence: it writes one file under the per-user
        # cache, and an inherited SR_BOOT_EVENT_FILE does not redirect it. Once the child
        # ends, the run's output is kept as the title's last log and the cache file goes
        # (#4201; the route test reads the same file the same way).
        player_data = self.roots[name].parent / "localappdata" / "Nakagawa"
        self.assertEqual(sorted((player_data / "cache").glob("player-boot-*.events")), [],
                         "the player left the run's cache file behind")
        last_log = player_data / "logs" / f"game-{DISC_ID}-last.txt"
        self.assertTrue(last_log.is_file(), "the player did not keep the child's boot evidence")
        events = last_log.read_text(encoding="utf-8", errors="replace")
        for milestone in ("BOOT_EVENT phase=image_loaded",
                          "BOOT_EVENT phase=runtime_registered",
                          "BOOT_EVENT phase=guest_start mode=scheduler"):
            self.assertIn(milestone, events)
        self.assertEqual(child_stop_markers(events), [], events[-4000:])
        rows = perf_csv.read_text(encoding="utf-8", errors="replace").splitlines()
        self.assertGreaterEqual(len(rows), 2, "the perf CSV has header and summary only")
        self.assertEqual(rows[0].split(",")[0], "vblank_total")
        self.assertGreaterEqual(int(rows[-1].split(",")[0]), FRAMES)

    # -- 1. determinism -------------------------------------------------------

    def test_identical_inputs_produce_an_identical_package(self):
        """Two builds of unchanged inputs, compared file by file."""
        pair = self.package_pair("a", "b")
        self.assertEqual(pair.left_names, pair.right_names,
                         "the two builds produced different package file sets")
        self.assertTrue(pair.authored, "the package contains no project-authored source")

        # (1) Project-authored and guest-derived artifacts: byte-identical, with no
        #     rule applied at all. This is the load-bearing determinism claim.
        for name in sorted(pair.authored):
            self.assertIn(name, pair.left,
                          f"the package no longer contains {name}")
            self.assertEqual(pair.left_by_name[name], pair.right_by_name[name],
                             f"{name} is not byte-identical between two builds of the "
                             "same inputs")

        # (2) The content-addressed cache key is the designed determinism, and it
        #     carries no path and no clock.
        left_package = json.loads((self.packages["a"] / "package.json")
                                  .read_text(encoding="utf-8"))
        right_package = json.loads((self.packages["b"] / "package.json")
                                   .read_text(encoding="utf-8"))
        for side in ("aot", "native"):
            self.assertEqual(left_package["cache"]["key"][side]["digest"],
                             right_package["cache"]["key"][side]["digest"],
                             f"the {side} cache key is not reproducible from the same inputs")

        left_cache = package_cache.cache_root(self.roots["a"], DISC_ID)
        right_cache = package_cache.cache_root(self.roots["b"], DISC_ID)
        left_stage = package_cache.aot_stage_root(left_cache, left_package["cache"]["key"])
        right_stage = package_cache.aot_stage_root(right_cache, right_package["cache"]["key"])
        self.assertEqual(read_tree(left_stage), read_tree(right_stage),
                         "the shared AOT stages differ for identical inputs")

        # (3) The linked title executable: byte-identical, with no rule applied. The
        #     link is timestamp-free and the executable records no build path.
        self.assertIn(EXECUTABLE, pair.identical,
                      f"{EXECUTABLE} is not byte-identical between two builds of the same "
                      "inputs in two output roots")

        # (4) Schema v3 removes build-path and profile artifacts before promotion,
        # so no normalization rule should fire on the runtime package.
        self.assertEqual(
            pair.unattributed, [],
            "these runtime package differences are explained by no documented rule:\n"
            + "\n".join(pair.unattributed))
        self.assertEqual(pair.rules, set(),
                         "a runtime package unexpectedly needs an output normalization rule")

    def test_unchanged_inputs_reuse_the_package_the_route_already_built(self):
        """A second BUILD PACKAGE on unchanged inputs reproduces the same package.

        The content-addressed cache is the promise a consumer feels: press BUILD
        PACKAGE again and get the same package identity back rather than a new one.
        """
        before = digest_map(self.packages["a"])
        # The same route as the first build: the player puts the UCRT64 bin first on its build's
        # PATH, and the cache key names the compiler driver found there. A direct nk_cli run under
        # this process's PATH can find another driver first (a compiler cache's gcc.exe), which
        # rightly keys another package, so it could not tell a reuse from a rebuild (#4189).
        rebuilt = subprocess.run(
            [str(self.harness), "--build-package", str(ROOT), str(self.roots["a"]), DISC_ID,
             str(self.roots["a"] / "logs")],
            cwd=ROOT, capture_output=True, text=True, timeout=1800,
        )
        self.assertEqual(rebuilt.returncode, 0,
                         rebuilt.stdout[-4000:] + rebuilt.stderr[-4000:])
        self.assertIn("PACKAGE_BUILD_ROUTE status=PASS", rebuilt.stdout)
        self.assertTrue(
            "PACKAGE_REUSED:" in rebuilt.stdout or "Package reused:" in rebuilt.stdout,
            "an unchanged input set did not reuse its verified package",
        )
        validated = self.validate("a")
        self.assertEqual(validated.returncode, 0, validated.stdout + validated.stderr)
        self.assertIn("PACKAGE_STATUS=OK", validated.stdout)
        self.assertEqual(before, digest_map(self.packages["a"]),
                         "a second build of unchanged inputs rewrote the package")

    # -- 2. public-export exclusion ------------------------------------------

    def test_build_output_never_enters_the_public_export(self):
        """Nothing this route wrote is reachable by git or by the public scope."""
        # (1) The outputs live in the consumer's per-user data root, outside the
        #     repository, so no export or status rule can ever see them.
        repository = ROOT.resolve()
        for name, root in self.roots.items():
            self.assertFalse(root.resolve().is_relative_to(repository),
                             f"root {name} wrote inside the repository at {root}")
        self.assertEqual(self.repo_status(), self.before,
                         "the route changed the repository's own status, including "
                         "untracked files")

        # (2) The public export and git status would both have to be pointed at the
        #     output root to see it. Pointed, the public scope must fail closed: it
        #     must audit every file the package holds and refuse the tree.
        package = self.packages["a"]
        files = sorted(read_tree(package))
        audit = subprocess.run(
            [sys.executable, str(TOOLS / "publish_audit.py"), "--public-scope",
             "--candidate-root", str(package)],
            cwd=ROOT, capture_output=True, text=True, timeout=600,
        )
        self.assertNotEqual(audit.returncode, 0,
                            "the public scope accepted a package output root as a "
                            "public candidate tree")
        findings = audit.stdout + audit.stderr
        self.assertIn("POLICY_UNCLASSIFIED", findings)
        summary = re.search(r"publication audit: \w+ \(\d+ findings across (\d+) "
                            r"candidate files", findings)
        self.assertIsNotNone(summary, f"the audit reported no per-file summary:\n{findings}")
        self.assertEqual(int(summary.group(1)), len(files),
                         "the public scope did not audit every file the package holds")
        # Most files are rejected by name. The staged assets and third-party notices
        # are the exception: their package-relative paths are the repository paths
        # the policy enumerates, so the auditor classifies them from the path alone.
        # That is why the refusal has to be a whole-tree verdict, and the test
        # states the exception instead of pretending the refusal is per file.
        policy = publication_policy.load_policy(
            ROOT / "assets" / "public_source_profile.json")
        collides = [name for name in files
                    if policy.resolve(name).disposition == publication_policy.INCLUDED]
        self.assertTrue(collides, "no package file collided with an included repository "
                                  "path, so this exclusion proof is weaker than claimed")
        for name in files:
            if name in collides:
                continue
            self.assertIn(name, findings,
                          f"the public scope said nothing about {name}, so its refusal "
                          "is not a per-file decision")

        # (3) The same verdict straight from the policy, for an output root that
        #     really did sit inside the repository.
        policy = publication_policy.load_policy(
            ROOT / "assets" / "public_source_profile.json")
        for inside in (f"packages/{DISC_ID}/package.json",
                       f"user/packages/{DISC_ID}/package.json",
                       f"build/{DISC_ID}/package.json",
                       f"logs/build_{DISC_ID}.log",
                       f"cache/packages/{DISC_ID}/selected.elf"):
            resolution = policy.resolve(inside)
            self.assertEqual(
                resolution.disposition, publication_policy.UNCLASSIFIED,
                f"{inside} resolved to {resolution.disposition}, so an output root "
                "inside the repository would be publishable")
            self.assertEqual(resolution.rule, "default_disposition")

    # -- 3. the analyzer-generated manifest variant ----------------------------

    def test_analyzer_generated_manifest_builds_and_launches_the_same_guest(self):
        """The same route, with guest addresses from the generated ELF, not a literal."""
        validated = self.validate("c")
        self.assertEqual(validated.returncode, 0, validated.stdout + validated.stderr)
        self.assertIn("PACKAGE_STATUS=OK", validated.stdout)

        generated = read_tree(self.packages["c"])
        package = json.loads(generated["package.json"])
        self.assertEqual(package["title"]["id"], TITLE_ID)
        self.assertEqual(package["executable"]["guest_entry"], "0x08810000")
        reference = json.loads(read_tree(self.packages["a"])["package.json"])
        # The two routes record different manifest identities, which is what makes
        # the byte comparison below a statement about codegen rather than about two
        # identical builds.
        self.assertNotEqual(reference["inputs"]["manifest"]["sha256"],
                            package["inputs"]["manifest"]["sha256"])
        self.assertEqual(reference["inputs"]["executable"]["sha256"],
                         package["inputs"]["executable"]["sha256"])

        # Codegen output is a function of the guest, not of where the manifest's
        # addresses came from, so every project-authored and guest-derived artifact
        # must be byte-identical to the hand-written-manifest build, with no rule.
        pair = self.package_pair("a", "c")
        strict = sorted(name for name in pair.authored if not names_the_title(name))
        self.assertTrue(strict, "the package contains no project-authored source")
        for name in strict:
            self.assertIn(name, pair.identity, f"the package no longer contains {name}")
            self.assertEqual(pair.left_by_name[name], pair.right_by_name[name],
                             f"{name} differs between the hand-written and the "
                             "analyzer-generated manifest build")

        # The linked executable is the compiled result, and it records neither a build
        # path nor a link time (the flight recorder no longer stamps the compile clock,
        # #532; the PE link is timestamp-free). So the two routes must link the same
        # executable byte for byte, with no rule applied. Link maps are build-only
        # outputs and are absent from both runtime packages.
        self.assertNotIn(f"{GAME}.map", pair.left_names | pair.right_names)
        self.assertIn(EXECUTABLE, pair.identical,
                      f"{EXECUTABLE} differs between the hand-written and the "
                      "analyzer-generated manifest build, so the route that bound the "
                      "guest's addresses changed what the compiler produced")

        # The only runtime-package artifacts allowed to differ are the ones that
        # record the manifest's own identity. Build-only compiler outputs are not
        # in the runtime package.
        self.assertEqual(
            sorted(name for name in pair.differing
                   if not name.endswith((".d", ".o", ".map"))
                   and name not in (".game-inputs", "runtime_profile.json")
                   and name not in PATH_ECHOES),
            sorted(MANIFEST_IDENTIFIED),
            "these artifacts differ between the two manifest routes, and the difference "
            "is neither the manifest's own recorded identity nor a compiled artifact")
        # AOT outputs remain available in the stage cache for rebuilds. The two
        # manifest routes name different stage keys, but their guest-derived code
        # bytes must still agree.
        left_key = json.loads((self.packages["a"] / "package.json").read_text(
            encoding="utf-8"))["cache"]["key"]
        right_key = json.loads((self.packages["c"] / "package.json").read_text(
            encoding="utf-8"))["cache"]["key"]
        left_stage = package_cache.aot_stage_root(
            package_cache.cache_root(self.roots["a"], DISC_ID), left_key
        )
        right_stage = package_cache.aot_stage_root(
            package_cache.cache_root(self.roots["c"], DISC_ID), right_key
        )
        for name in (
            f"{GAME}_recomp.c", f"{GAME}_recomp_funcs.h",
            f"{GAME}_recomp_stubs.txt", f"{GAME}_image.bin",
            f"{GAME}_imports.toml", f"{GAME}_recomp_opt.mk",
        ):
            self.assertEqual((left_stage / name).read_bytes(),
                             (right_stage / name).read_bytes(),
                             f"AOT stage artifact {name} differs between manifest routes")
        for name in PATH_ECHOES:
            self.assertIn(name, pair.identity, f"the package no longer contains {name}")
            self.assertEqual(
                path_echo_content(pair.left_rules, name, pair.left_by_name[name]),
                path_echo_content(pair.right_rules, name, pair.right_by_name[name]),
                f"{name} differs between the two manifest routes by more than the "
                "workspace root and its cache entry")
        # Make-written files are classified as unpackaged build outputs.
        for name in MAKE_WRITTEN_IDENTICAL:
            self.assertIn(name, pair.identical,
                          f"{name} is missing from a package or differs between the two "
                          "manifest routes")
        for pattern in (*MAKE_WRITTEN_UNPACKAGED, *SELFTEST_LINK_RECORDS):
            leaked = sorted(name for name in pair.left_names | pair.right_names
                            if fnmatchcase(name, pattern))
            self.assertEqual(leaked, [], f"{pattern} matches packaged files that need a comparison rule")

        # No compiler intermediates are promoted, so only a compiled executable
        # could contribute to this set. The two routes link the same guest.
        identical = self.package_pair("a", "b")

        def compiled(names) -> set[str]:
            return {name for name in names
                    if name.endswith((".d", ".o", ".map")) or name == EXECUTABLE}

        self.assertEqual(compiled(pair.differing), compiled(identical.differing),
                         "the two manifest routes differ in a compiled artifact that two "
                         "builds of identical inputs did not, so the guest itself is not "
                         "what the two routes agree on")

        # The staged notices and artifact names carry the guest's own stem and
        # title, so the two routes must agree on all retained files.
        for name in ("THIRD_PARTY_NOTICES.txt", "THIRD_PARTY_NOTICES/index.json"):
            self.assertIn(name, pair.identical,
                          f"{name} names the title, and a title is not what this "
                          "comparison varies")
        self.assertNotIn("codegen_profile.json", pair.left_names | pair.right_names)
        self.assertNotIn("recomp_profile.json", pair.left_names | pair.right_names)

        # And the launch is the same guest-visible run on both routes.
        self.assert_launched("a")
        self.assert_launched("c")


# -- the Makefile's own file writes -------------------------------------------

# Indented lines count too, recipe lines included, and so do ``+=`` and ``!=``: a spurious
# extra definition can only make a target ambiguous, which the reader refuses, never
# resolve it to a wrong file. Leaving one out could: ``X := a`` with ``X += b`` would read
# as the single value ``a``.
_MAKE_ASSIGNMENT_RE = re.compile(
    r"^\s*(?:override\s+)?(?:export\s+)?([A-Za-z0-9_]+)\s*(::?=|\?=|\+=|!=|=)\s*(.*?)\s*$")
_MAKE_TARGET_ASSIGNMENT_RE = re.compile(r"^[^\s:#][^:#]*:\s+(.+)$")
_MAKE_THREAD_BIN_FORWARD_RE = re.compile(
    r"\$\(MAKE\)[^\n]*\bhle-thread-selftest-build\b[^\n]*"
    r"HLE_THREAD_SELFTEST_BIN=\$\(HLE_THREAD_SELFTEST_BIN\)")
_MAKE_VARIABLE_RE = re.compile(r"\$\(([A-Za-z0-9_]+)\)")
_MAKE_CALL_ARGUMENT_RE = re.compile(r"\$\(([0-9]+)\)")
_BUILD_FILE_RE = re.compile(r"\$\((?:BUILD_DIR|BUILD_ROOT)\)/([^\s$()/\\]+)")
# A tab-led line is a recipe, where `-include` is the compiler's force-include flag
# (the H.264 subset's rule), not a make directive.
_MAKE_INCLUDE_RE = re.compile(r"^ *-?include[ \t]+(.+)$", re.MULTILINE)
# How many rounds of variable substitution a target may take. Every write today settles
# within two; a target still changing after this many is a cycle or a chain the reader
# refuses rather than follows.
_MAKE_EXPANSION_ROUNDS = 16


def makefile_sources(root: Path) -> str:
    """The Makefile and every in-tree makefile it includes by a literal path.

    An include through a variable names a file the build itself generates in the build
    tree (the SDL3 discovery fragment, the profile stamps, the dependency files), which
    holds no ``$(file >...)`` recipe of the project's own.
    """
    makefile = (root / "Makefile").read_text(encoding="utf-8")
    sources = [makefile]
    for include in _MAKE_INCLUDE_RE.finditer(makefile):
        for word in include.group(1).split():
            if "$" not in word:
                sources.append((root / word).read_text(encoding="utf-8"))
    return "\n".join(sources)


def _make_reference(text: str, start: int) -> str:
    """The whole ``$(...)`` reference starting at ``start``, matched as Make matches it."""
    depth = 0
    for index in range(start + 1, len(text)):
        depth += {"(": 1, ")": -1}.get(text[index], 0)
        if depth == 0:
            return text[start:index + 1]
    raise ValueError(f"unbalanced Make reference at offset {start}")


def _make_arguments(reference: str) -> list[str]:
    """``$(name a,b,...)`` split at its top-level commas: ``["name a", "b", ...]``."""
    arguments: list[str] = []
    current: list[str] = []
    depth = 0
    for char in reference[2:-1]:
        if char == "," and depth == 0:
            arguments.append("".join(current))
            current = []
            continue
        depth += {"(": 1, ")": -1}.get(char, 0)
        current.append(char)
    arguments.append("".join(current))
    return arguments


def make_file_writes(makefile: str) -> dict[str, str]:
    """Each file a Makefile writes with ``$(file >...)`` or ``>>`` into a build directory.

    Maps the file's name to the line that writes it; the search for ``$(file >`` is a
    prefix of the append form, so both are found. The target is resolved through
    variables with a single definition and through the arguments of each ``$(call)``
    of the variable the write is defined in. A target that does not resolve to
    file directly in ``$(BUILD_DIR)`` or ``$(BUILD_ROOT)`` raises, so a write this
    reader cannot place fails the inventory instead of escaping it.
    """
    lines = [line for line in makefile.splitlines() if not line.lstrip().startswith("#")]
    text = "\n".join(lines)
    definitions: dict[str, set[str]] = {}
    thread_bin_overrides: set[str] = set()
    # The dialog recipe passes its target-specific thread binary to recursive
    # Make. Inventory the child's writes under that basename too.
    forwards_thread_bin = _MAKE_THREAD_BIN_FORWARD_RE.search(text.replace("\\\n", " "))
    for line in lines:
        assignment = _MAKE_ASSIGNMENT_RE.match(line)
        if assignment is None:
            if forwards_thread_bin:
                rule = _MAKE_TARGET_ASSIGNMENT_RE.match(line)
                scoped = _MAKE_ASSIGNMENT_RE.fullmatch(rule.group(1)) if rule else None
                if scoped and scoped.group(1) == "HLE_THREAD_SELFTEST_BIN":
                    if scoped.group(2) in ("+=", "!="):
                        raise ValueError(f"cannot place writes from the thread binary override {line!r}")
                    thread_bin_overrides.add(scoped.group(3))
            continue
        name, operator, value = assignment.groups()
        # An append or a shell assignment is never the same definition as a plain
        # value, even with equal text.
        if operator in ("+=", "!="):
            value = f"{operator} {value}"
        definitions.setdefault(name, set()).add(value)

    if len(thread_bin_overrides) > 1:
        raise ValueError("the recursive thread binary has ambiguous target-specific definitions")

    def resolve(target: str, thread_bin: str | None = None) -> str:
        def expand(name: str) -> str:
            values = definitions.get(name, set())
            if len(values) != 1:
                raise ValueError(f"$({name}) has {len(values)} definitions, so a write to it "
                                 "cannot be placed")
            if name == "HLE_TITLE_CONFIG":
                # Make callers select this component. Preserve the whole family for comparison.
                return "*"
            if name == "HLE_THREAD_SELFTEST_BIN" and thread_bin is not None:
                return thread_bin
            return next(iter(values))

        for _ in range(_MAKE_EXPANSION_ROUNDS):
            expanded = _MAKE_VARIABLE_RE.sub(
                lambda m: m.group(0) if m.group(1) in ("BUILD_DIR", "BUILD_ROOT") else expand(m.group(1)),
                target)
            if expanded == target:
                return target.strip()
            target = expanded
        raise ValueError(f"{target!r} is still expanding after {_MAKE_EXPANSION_ROUNDS} "
                         "rounds: a cycle, or a chain this reader refuses to follow")

    writes: dict[str, str] = {}
    for found in re.finditer(r"\$\(file >", text):
        start = text.rfind("\n", 0, found.start()) + 1
        end = text.find("\n", found.start())
        line = text[start:end if end >= 0 else len(text)].strip()
        target = _make_arguments(_make_reference(text, found.start()))[0]
        target = target[len("file "):].lstrip(">").strip()
        argument = _MAKE_CALL_ARGUMENT_RE.fullmatch(target)
        if argument is None:
            targets = [target]
        else:
            owner = _MAKE_ASSIGNMENT_RE.match(line)
            if owner is None:
                raise ValueError(f"{line!r} writes a $(call) argument outside an assignment")
            calls = re.finditer(r"\$\(call " + re.escape(owner.group(1)) + ",", text)
            targets = [_make_arguments(_make_reference(text, call.start()))
                       [int(argument.group(1))] for call in calls]
        # The scoped destinations go through the same placement checks.
        targets += [resolve(each, variant) for each in targets for variant in thread_bin_overrides]

        for each in targets:
            resolved = resolve(each)
            named = _BUILD_FILE_RE.fullmatch(resolved)
            if named is None or named.group(1) in (".", ".."):
                raise ValueError(f"{line!r} writes {resolved!r}, which is not a file "
                                 "directly in $(BUILD_DIR) or $(BUILD_ROOT)")
            writes[named.group(1)] = line
    return writes


class TestLaunchHarnessContract(unittest.TestCase):
    """The class's own harness: its backstop, its probe and its stop markers.

    These run with a mocked subprocess, so they hold on a host with no toolchain."""

    def test_launch_backstop_is_the_route_timeout_in_seconds(self):
        with tempfile.TemporaryDirectory(prefix="nk-determinism-launch-") as temporary:
            root = Path(temporary) / "root"
            root.mkdir()
            (root / "library.json").write_text("{}", encoding="utf-8")
            case = TestPlayerPackageDeterminism("test_identical_inputs_produce_an_identical_package")
            case.roots = {"a": root}
            case.player = Path(temporary) / "nakagawa_player"
            completed = subprocess.CompletedProcess([], 0, stdout="", stderr="")
            with mock.patch.object(subprocess, "run", return_value=completed) as run:
                case.launch("a")
        self.assertEqual(run.call_args.kwargs["timeout"], LAUNCH_TIMEOUT_MS / 1000)
        self.assertEqual(run.call_args.kwargs["timeout"], 180)

    def _probe(self, build_output: str) -> None:
        class Probe(TestPlayerPackageDeterminism):
            pass

        with tempfile.TemporaryDirectory(prefix="nk-determinism-probe-") as temporary:
            Probe.binary_dir = Path(temporary)
            results = iter((
                subprocess.CompletedProcess([], 0, stdout="", stderr=""),  # sdl3-check
                subprocess.CompletedProcess([], 2, stdout="", stderr=build_output),
            ))
            with mock.patch.object(shutil, "which", return_value="tool"), \
                    mock.patch.object(subprocess, "run", side_effect=lambda *a, **k: next(results)):
                Probe.probe_toolchain()

    def test_a_project_build_failure_fails_the_class_instead_of_skipping_it(self):
        failure = ("src/player/main.c:120:5: error: 'nk_missing' undeclared\n"
                   "mingw32-make: *** [build/player/main.o] Error 1\n")
        try:
            with self.assertRaisesRegex(
                    AssertionError,
                    r"(?s)building the route's binaries failed \(exit 2\).*nk_missing"):
                self._probe(failure)
        except unittest.SkipTest as skipped:
            self.fail(f"a project build failure was reported as a skip: {skipped}")

    def test_a_missing_sdl3_dependency_still_skips(self):
        with self.assertRaisesRegex(unittest.SkipTest, "SDL3 dependency is missing"):
            self._probe("SDL3 dependency is missing: install SDL3\n")

    def test_stop_markers_match_what_the_runtime_writes(self):
        # The exact forms src/rt/hle.c, src/rt/recomp.c and src/rt/driver.c print.
        for line, marker in (
            ("BOOT_EVENT phase=stop reason=semantic-boundary "
             "boundary=unsupported-import-0xdead2f02 issue=0", "BOOT_EVENT phase=stop"),
            ("HLE: unimplemented nid 0xdead2f02 (unknown) (thread uid 0x133)",
             "HLE: unimplemented nid"),
            ("  INTERP_REJECT: target=0x08900040 result=unsupported fault_pc=0x08900044",
             "INTERP_REJECT"),
            ("DRIVER_EXPECT_U32 addr=0x08903000 got=0x00000000 expected=0x00000001 "
             "status=FAIL", "DRIVER_EXPECT_U32"),
        ):
            with self.subTest(marker=marker):
                events = ("BOOT_EVENT phase=init public_safe=1\n"
                          "BOOT_EVENT phase=image_loaded entry=0x08900000\n" + line + "\n")
                self.assertEqual(child_stop_markers(events), [marker])
        self.assertEqual(child_stop_markers(
            "BOOT_EVENT phase=image_loaded entry=0x08900000\n"
            "BOOT_EVENT phase=runtime_registered\n"
            "BOOT_EVENT phase=guest_start mode=scheduler\n"), [])


class TestMakeWrittenFilesAreClassified(unittest.TestCase):
    """Every file Make writes into the build directory with ``$(file >...)`` is classified.

    The runtime package omits these build-only control files. This inventory reads the
    Makefile and the in-tree makefiles it includes so every Make write remains explicitly
    classified as unpackaged; it runs on every host.
    """

    def test_every_make_written_build_file_has_a_comparison(self):
        try:
            written = make_file_writes(makefile_sources(ROOT))
        except ValueError as error:
            self.fail(f"the Makefile's $(file >...) writes cannot be inventoried: {error}")
        unpackaged = {*MAKE_WRITTEN_UNPACKAGED, *SELFTEST_LINK_RECORDS}
        classified = {*PATH_ECHOES, *MAKE_WRITTEN_IDENTICAL, *unpackaged}
        self.assertEqual(
            {name: line for name, line in written.items() if name not in classified}, {},
            "the Makefile writes these files into BUILD_DIR or BUILD_ROOT, and the package determinism "
            "contract does not classify them: add each to PATH_ECHOES, "
            "MAKE_WRITTEN_IDENTICAL, MAKE_WRITTEN_UNPACKAGED or SELFTEST_LINK_RECORDS with its reason")
        self.assertEqual(
            sorted({*MAKE_WRITTEN_IDENTICAL, *unpackaged} - set(written)), [],
            "these are classified as $(file >...) writes, but the Makefile no longer "
            "writes them that way")

    def test_named_command_record_write_covers_each_title_config(self):
        synthetic = ("HLE_TITLE_CONFIG ?= generic\n"
                     "EXE := $(BUILD_DIR)/hle_title_production_selftest_$(HLE_TITLE_CONFIG).exe\n"
                     "record = $(file >$(1),$(2))\n"
                     "$(EXE).recorded: $(EXE)\n"
                     "\t$(call record,$(EXE).recorded,command)\n")
        self.assertEqual(set(make_file_writes(synthetic)),
                         {"hle_title_production_selftest_*.exe.recorded"})
        with self.assertRaisesRegex(ValueError, "not a file directly"):
            make_file_writes(synthetic.replace("$(EXE).recorded,command", "$@,command"))

    def test_dialog_target_records_are_classified(self):
        dialog_records = {"hle_dialog_render_selftest.exe.link-record",
                          "hle_dialog_render_selftest.exe.recorded"}
        makefile = makefile_sources(ROOT)
        self.assertLessEqual(dialog_records, make_file_writes(makefile).keys())
        self.assertLessEqual(dialog_records, set(SELFTEST_LINK_RECORDS))
        without_forward = makefile.replace('"HLE_THREAD_SELFTEST_BIN=$(HLE_THREAD_SELFTEST_BIN)"', "")
        self.assertTrue(dialog_records.isdisjoint(make_file_writes(without_forward)))

    def test_dialog_override_must_have_an_unambiguous_direct_destination(self):
        makefile = makefile_sources(ROOT)
        nested = makefile.replace("$(BUILD_DIR)/hle_dialog_render_selftest.exe",
                                  "$(BUILD_DIR)/sub/hle_dialog_render_selftest.exe")
        with self.assertRaisesRegex(ValueError, "not a file directly"):
            make_file_writes(nested)
        alternative = "\nalternate: HLE_THREAD_SELFTEST_BIN = $(BUILD_DIR)/alternate.exe\n"
        with self.assertRaisesRegex(ValueError, "ambiguous target-specific definitions"):
            make_file_writes(makefile + alternative)

    def test_the_reader_resolves_writes_and_refuses_what_it_cannot_place(self):
        synthetic = ("LIST := $(BUILD_DIR)/objects.lst\n"
                     "SHARED := $(BUILD_ROOT)/shared.lst\n"
                     "record = $(file >$(2),$($(1)))\n"
                     "HASH := $(call record,ENTRIES,$(BUILD_DIR)/.entries)\n"
                     "out:\n\t$(file >$(LIST),$(subst \\,/,$(OBJS)))\n"
                     "\t$(file >$(SHARED),$(OBJS))\n"
                     "\t$(file >>$(BUILD_DIR)/appended.lst,$(OBJS))\n")
        self.assertEqual(sorted(make_file_writes(synthetic)),
                         [".entries", "appended.lst", "objects.lst", "shared.lst"])
        for unplaced in ("out:\n\t$(file >$@,x)\n",
                         "out:\n\t$(file >$(BUILD_ROOT)/sub/x.lst,x)\n",
                         "out:\n\t$(file >$(BUILD_ROOT)/sub\\x.lst,x)\n",
                         "out:\n\t$(file >$(BUILD_ROOT)/..,x)\n",
                         "out:\n\t$(file >$(BUILD_DIR)/sub/x.lst,x)\n",
                         # An appended or shell-assigned target is not one plain value,
                         # even when the appended text repeats the first definition.
                         "L := $(BUILD_DIR)/x.lst\nL += $(BUILD_DIR)/x.lst\n"
                         "out:\n\t$(file >$(L),x)\n",
                         "L := $(BUILD_DIR)/x.lst\nL += $(BUILD_DIR)/y.lst\n"
                         "out:\n\t$(file >$(L),x)\n",
                         "L != echo $(BUILD_DIR)/x.lst\nout:\n\t$(file >$(L),x)\n"):
            with self.subTest(unplaced=unplaced), self.assertRaises(ValueError):
                make_file_writes(unplaced)

    def test_the_inventory_reads_the_makefiles_the_build_includes(self):
        with tempfile.TemporaryDirectory(prefix="nk-make-inventory-") as temporary:
            root = Path(temporary)
            (root / "mk").mkdir()
            (root / "mk" / "part.mk").write_text(
                "out:\n\t$(file >$(BUILD_DIR)/part.lst,$(OBJS))\n", encoding="utf-8")
            (root / "mk" / "indented.mk").write_text(
                "more:\n\t$(file >$(BUILD_DIR)/indented.lst,$(OBJS))\n", encoding="utf-8")
            (root / "Makefile").write_text(
                "include $(GENERATED_FRAGMENT)\ninclude mk/part.mk\n-include $(DEP_FILES)\n"
                "ifeq ($(MORE),1)\n  include mk/indented.mk\nendif\n",
                encoding="utf-8")
            self.assertEqual(sorted(make_file_writes(makefile_sources(root))),
                             ["indented.lst", "part.lst"])


if __name__ == "__main__":
    unittest.main()
