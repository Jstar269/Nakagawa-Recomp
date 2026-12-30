#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Run only the local gates that apply to the files you changed.

``make contrib-check`` is the local fast path for a pull request.  The full
``make check`` and ``make readiness`` remain the authoritative gates; this
target exists because a contributor who must run the whole native and tooling
matrix to find out whether a one-line documentation fix is well formed gives up
instead of opening the pull request.

It does not classify the change with a second, private copy of the rules: the
surfaces come from ``tools/ci_paths.py``, the same classifier the hosted
workflow uses, and are printed.  Each local gate then checks only the files it
can check here (ruff the changed Python, the strict compile the changed C
sources), so a surface hosted CI builds that no local gate covers, such as a
header-only native change, is reported ``NOT_RUN`` with that reason.  Each
gate reports one of ``PASS``, ``FAIL``, ``SKIP`` (the tool is not installed, or
no test of a selected module is known to have run) or
``NOT_RUN`` (the change does not touch that surface).  A gate that cannot run is
never reported as a pass.

The strict C compile builds each changed source with the include paths and
defines the Makefile compiles it with (``STRICT_C_UNITS``), plus ``-Werror``.
A source whose SDK header is not installed is ``SKIP``; one that includes a
header only a build step writes, when that step has not run, is ``NOT_RUN``.

The Python gate names failing unittest cases alongside its short output excerpt.
Each test module runs in a process of its own, under a time limit scaled to its
measured work that counts from that module's start.  Its output goes to files,
every process it started is stopped when it ends, and it passes only with
unittest's ``OK``.  A module past its limit is stopped and named, with the last
test it started, and no further module starts; an interrupt or ``SIGTERM`` stops
the running modules the same way.
The modules run in up to ``CONTRIB_TEST_JOBS`` parallel lanes (``DEFAULT_UNIT_JOBS``
when unset) planned from the measured weights (``plan_unit_batches``).  A module on the reviewed
``NARROWABLE_MODULES`` list, selected only for naming a changed ``src/`` or
``tests/native/`` file, leaves out the classes its review lets it drop that do not
name it (``python_test_selection``; ``CONTRIB_WHOLE_MODULES=1`` runs it whole),
and the gates that do not depend on the test modules run alongside them unless a
selected module edits tracked files.  Those gates also run in parallel with one
another, at most ``DEFAULT_HEAVY_JOBS`` heavy jobs at once with the test lanes
counted (``CONTRIB_GATE_JOBS`` sets the gates' own count), and are reported in a
fixed order.
The publication audit's provenance self-consistency leg compares the working
tree against the checked-in ledger, which only a maintainer holding the private
trusted ledger can regenerate.  Those findings are therefore reported as
``MAINTAINER-SIDE`` and do not fail a local run; every other publication
finding does.  Both lists are always printed, so nothing is hidden behind the
split.
"""

from __future__ import annotations

import argparse
import ast
import contextlib
import dataclasses
import fnmatch
import hashlib
import io
from collections.abc import Mapping
from concurrent.futures import Future, ThreadPoolExecutor, wait
from dataclasses import dataclass, field
from functools import lru_cache
import json
import math
import os
from pathlib import Path, PurePosixPath
import posixpath
from typing import IO, Callable
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
import warnings

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(Path(__file__).resolve().parent))

try:
    from . import ci_paths, ci_test_shards  # noqa: E402
    from .vulkan_sdk import VulkanSdkError, discover_vulkan_sdk  # noqa: E402
except ImportError:  # pragma: no cover - direct script execution
    import ci_paths  # type: ignore[no-redef]  # noqa: E402
    import ci_test_shards  # type: ignore[no-redef]  # noqa: E402
    from vulkan_sdk import VulkanSdkError, discover_vulkan_sdk  # type: ignore[no-redef]  # noqa: E402

#: Findings the publication audit raises only because the generated controls
#: have not been regenerated yet.  The ledger is maintained outside the
#: repository, so a contributor cannot clear these and must not be asked to.
MAINTAINER_SIDE_CODES = (
    "PROVENANCE_CONTENT_MISMATCH",
    "PROVENANCE_UNVERIFIED",
    "POLICY_EXPORT_STALE",
)

#: The shape of one publish_audit finding line: ``CODE: path: detail``.
AUDIT_FINDING = re.compile(r"^[A-Z][A-Z0-9_]+: ")

STRICT_C_FLAGS = (
    "-fsyntax-only", "-std=c11", "-Wall", "-Wextra", "-Werror",
    # Every include directory below is one the Makefile puts on the compile line
    # of the sources that need it: CFLAGS (`src/rt`, `src/core`), PLAYER_INCLUDES
    # (`src/player`, `src/player/ui`, `src/ui`, `third_party/clay`,
    # `src/core/generated`), RT_NK_UI_FLAGS (`src/rt/overlay`), the Ed25519
    # selftest (`third_party/monocypher`), HLE_INCLUDES (the ATRAC3+ subset) and
    # the achievements build (`third_party/rcheevos/include`, which rcheevos's own
    # sources and every caller include by bare name).
    # A `tests/native/*.c` unit lives outside `src/`, so a bare include of a
    # player or UI header resolves only with that directory on the path.
    "-Isrc/rt", "-Isrc/core",
    "-Isrc/player", "-Isrc/player/ui", "-Isrc/ui", "-Isrc/rt/overlay",
    "-Isrc/core/generated", "-Ithird_party/clay", "-Ithird_party/monocypher",
    "-Isrc/rt/atrac3p", "-Isrc/rt/atrac3p/libavcodec", "-Isrc/rt/atrac3p/libavutil",
    "-Ithird_party/rcheevos/include",
)


@dataclass(frozen=True)
class GeneratedHeader:
    """A header a source includes that only a build step writes.

    *directory* is where the Makefile writes it, spelled with ``{build_root}``
    and ``{build_dir}`` (the Makefile's ``BUILD_ROOT`` and ``BUILD_DIR``
    defaults, overridable from the environment the way make reads them).
    *include* is the ``-I`` spelling on the recipe that compiles the source, and
    *producer* is what a contributor runs to create the header.
    """

    name: str
    directory: str
    include: str
    producer: str


@dataclass(frozen=True)
class StrictUnit:
    """The extra flags the build compiles one source with.

    *recipes* name the Makefile rules (their target text) whose compile line
    these flags come from; *builder* names a ``(path, function)`` Python
    helper when a tool builds the source directly instead of a Makefile rule.
    ``tools/test_contrib_check.py`` reads those recipes or that builder and
    fails if a define, include or warning listed here drifts from the build.
    """

    recipes: tuple[str, ...] = ()
    builder: tuple[str, str] | None = None
    defines: tuple[str, ...] = ()
    includes: tuple[str, ...] = ()
    #: Include folders the build puts before the common ones, in its order.
    #: The compiler searches ``-I`` folders left to right, so a folder whose
    #: header shadows one under ``src/rt`` (the H.264 subset's ``config.h``)
    #: must come first, as it does on the build's own line.
    leading_includes: tuple[str, ...] = ()
    #: ``-Wno-*`` suppressions the build owns, with their reason, for this
    #: source's warning-audited build.  Only the ones this source needs.
    warnings: tuple[str, ...] = ()
    generated: tuple[GeneratedHeader, ...] = ()


#: Sources the Makefile compiles with more than the common flags.  A selftest
#: defines the hooks it is built against (`SR_HLE_THREAD_SELFTEST`, ...), and a
#: header it includes is declared only under that define, so compiling it bare
#: reports implicit declarations that the real build never sees.
STRICT_C_UNITS: dict[str, StrictUnit] = {
    "tests/native/hle_thread_selftest.c": StrictUnit(
        recipes=("$(HLE_THREAD_SELFTEST_BIN)", "$(PSP_ORACLE_SMOKE_EXE)"),
        # SR_SDL3VK comes from $(CFLAGS): the harness includes sched.c, whose SDL3 host
        # services exist only in an SDL3 build (#3734), and it is one by design.
        defines=("SR_HLE_THREAD_SELFTEST", "SR_CORO_LIFECYCLE_TEST", "SR_SCHED_LIVENESS_TEST",
                 "SR_SDL3VK"),
        # The Makefile's audited suppression list for this source: the
        # intr_conformance.h IcProbe rows omit the trailing `skip` field on purpose.
        warnings=("-Wno-missing-field-initializers",),
    ),
    "tests/native/nkstate_selftest.c": StrictUnit(
        recipes=("nkstate-selftest",),
        defines=("NK_NKSTATE_TEST_SEAMS",),
    ),
    "tests/native/sched_selftest.c": StrictUnit(
        recipes=("sched-selftest-one",),
        # As for hle_thread_selftest.c: it includes sched.c and tests its SDL3 path.
        defines=("SR_SCHED_LIVENESS_TEST", "SR_SDL3VK"),
    ),
    # mpeg.c, which it includes, has the parts that it tests only under this define.
    "tests/native/psmf_media_selftest.c": StrictUnit(
        recipes=("psmf-media-selftest",),
        defines=("SR_MPEG_MEDIA_SELFTEST",),
    ),
    "tests/native/gpu_coherence_selftest.c": StrictUnit(
        recipes=("$(GPU_COHERENCE_BIN)",),
        defines=("SR_GPU_COHERENCE_SELFTEST",),
    ),
    # The UI regression harness is empty without its define; only the UI-test
    # player links it.
    "src/player/player_ui_test.c": StrictUnit(
        recipes=("$(PLAYER_UI_TEST_EXE)",),
        defines=("NK_PLAYER_UI_REGRESSION_TEST",),
    ),
    # Both reach the platform file's stop seam, a child that can't be ended (#5756), which
    # nk_platform.h declares under the defines that their builds set.
    "tests/native/test_launch_resolution.c": StrictUnit(
        recipes=("native-core-tests",),
        defines=("NK_LAUNCH_TEST_SEAMS", "NK_PLATFORM_STOP_TEST_SEAM"),
    ),
    "tests/native/test_player_state.c": StrictUnit(
        recipes=("player-state-test-bin",),
        defines=("NK_TITLE_MANIFEST_TEST_SEAMS", "NK_SAVES_TEST_SEAMS", "NK_PLAYER_STATE_TEST_SEAMS"),
    ),
    # The package builder's test reaches a test-only hook and the platform's stop seam, which the
    # headers declare under the defines its build sets.
    "tests/native/test_package_builder.c": StrictUnit(
        recipes=("package-builder-test-bin",),
        defines=("NK_PLAYER_UI_REGRESSION_TEST", "NK_PLATFORM_STOP_TEST_SEAM"),
    ),
    # The listing count that nk_zip.h declares under this define (#4266).
    "tests/native/test_nk_zip.c": StrictUnit(
        recipes=("native-core-tests",),
        defines=("NK_SAVES_TEST_SEAMS",),
    ),
    # The RA bridge uses pinned player-only rcheevos headers. Those include roots come from
    # the player recipe, not the generic native-core include set.
    "src/core/nk_achievements.c": StrictUnit(
        recipes=("$(PLAYER_EXE)",),
        includes=("third_party/rcheevos/include", "third_party/rcheevos/src"),
    ),
    # The bridge's selftest reads rcheevos' version from rc_version.h, which is in its src.
    "tests/native/test_nk_achievements.c": StrictUnit(
        recipes=("achievements-selftest",),
        includes=("third_party/rcheevos/include", "third_party/rcheevos/src"),
    ),
    "tests/native/atrac3p_bridge_selftest.c": StrictUnit(
        recipes=("atrac3p-bridge-selftest",),
        includes=("tests/native",),
    ),
    "src/rt/vfpu_oracle_host.c": StrictUnit(
        recipes=("$(PSP_VFPU_ORACLE_EXE)",),
        includes=("tests/fixtures/vfpu_oracle",),
    ),
    # FSR 3's host and pass read AMD's resource identifiers from the imported SDK headers.
    "src/rt/fsr3_host.c": StrictUnit(
        recipes=("fsr3-host-selftest",),
        includes=("third_party/fidelityfx_sdk/upscalers/fsr3/include/gpu",),
    ),
    "src/rt/gpu_sdl3vk/fsr3_pass.c": StrictUnit(
        recipes=("fsr3-pass-selftest",),
        includes=("third_party/fidelityfx_sdk/upscalers/fsr3/include/gpu",),
    ),
    # So do frame generation's, from its own headers.
    "src/rt/fsr3_fg_host.c": StrictUnit(
        recipes=("fsr3-fg-host-selftest",),
        includes=("third_party/fidelityfx_sdk/framegeneration/fsr3/include/gpu",),
    ),
    "src/rt/gpu_sdl3vk/fsr3_fg_pass.c": StrictUnit(
        recipes=("fsr3-fg-pass-selftest",),
        includes=("third_party/fidelityfx_sdk/framegeneration/fsr3/include/gpu",),
    ),
    "src/rt/title_config.c": StrictUnit(
        recipes=("$(BUILD_DIR)/title_config.o",),
        generated=(GeneratedHeader(
            "sr_title_config.h", "{build_dir}", "-I$(TITLE_CONFIG_DIR)",
            "make {build_dir}/sr_title_config.h",
        ),),
    ),
    "tests/native/vfpu_interp_selftest.c": StrictUnit(
        recipes=("vfpu-interp-selftest",),
        defines=("SR_FLIGHT_RECORDER_STANDALONE",),
        generated=(GeneratedHeader(
            "vfpu_overlap_diff_cases.h", "{build_dir}", "-I$(BUILD_DIR)",
            "make vfpu-interp-selftest",
        ),),
    ),
    "src/rt/vfpu_fuzz.c": StrictUnit(
        recipes=("$(BUILD_DIR)/vfpu_fuzz.o",),
        defines=("SR_SDL3VK",),
        generated=(GeneratedHeader(
            "vfpu_fuzz_cases.h", "{build_dir}", "-I$(BUILD_DIR)", "make vfpu_fuzz",
        ),),
    ),
    "tests/fixtures/cosim/cosim_selftest.c": StrictUnit(
        recipes=("cosim-selftest-run",),
        defines=("SR_INSTRUCTION_TRACE",),
        # cosim-selftest generates the fixture into $(BUILD_ROOT)/cosim and runs
        # cosim-selftest-run with BUILD_DIR=$(COSIM_DIR) and GAME_NAME=cosim.
        generated=(
            GeneratedHeader(
                "cosim_recomp_funcs.h", "{build_root}/cosim", "-I$(BUILD_DIR)",
                "make cosim-selftest",
            ),
            GeneratedHeader(
                "cosim_cells.h", "{build_root}/cosim/fixture", "-I$(COSIM_FIXTURE)",
                "make cosim-selftest",
            ),
            GeneratedHeader(
                "cosim_fpu_corpus.h", "{build_root}/cosim/fixture", "-I$(COSIM_FIXTURE)",
                "make cosim-selftest",
            ),
        ),
    ),
    # The CHD reader and its test include libchdr's headers, which only the
    # recipes that link libchdr put on the path ($(LIBCHDR_INC)).
    "src/core/nk_disc_chd.c": StrictUnit(
        recipes=("native-core-tests",),
        includes=("third_party/libchdr/include",),
    ),
    "tests/native/test_disc_expand.c": StrictUnit(
        recipes=("native-core-tests",),
        includes=("third_party/libchdr/include",),
    ),
    # The signature tests sign with TEST-ONLY SLH-DSA keys: nk_sig.h declares the
    # TEST-ONLY signer only under NK_SIG_TEST_SIGNER, which only these builds define.
    "tests/native/test_update_check.c": StrictUnit(
        recipes=("native-core-tests",),
        defines=("NK_SIG_TEST_SIGNER",),
    ),
    "tests/native/test_nk_sig.c": StrictUnit(
        recipes=("ed25519-verify-selftest",),
        defines=("NK_SIG_TEST_SIGNER",),
    ),
    # The texture-pack selftest counts sort comparisons and inflater builds;
    # nk_zip.h declares those counters only under these defines. It also
    # swaps a pack's ZIP through texrepl.c's NK_TEXREPL_TEST_HOOKS seam.
    "tests/native/texrepl_selftest.c": StrictUnit(
        recipes=("texrepl-selftest",),
        defines=("NK_SORT_COUNT_COMPARES", "NK_INFLATE_COUNT_BUILDS", "NK_TEXREPL_TEST_HOOKS"),
    ),
    # The standalone GE VRAM decoder is compiled by tools/nk_cli.py
    # (_build_vram_decoder) with -DSR_GE_VRAM_DECODER_CLI and the common
    # include paths (-Isrc/rt, -Isrc/core, -Isrc/core/generated, -Isrc/player).
    "src/rt/ge_vram_cli.c": StrictUnit(
        builder=("tools/nk_cli.py", "_build_vram_decoder"),
        defines=("SR_GE_VRAM_DECODER_CLI",),
    ),
    # The project's own wrapper over the FFmpeg H.264 subset keeps the project
    # warning set, but its rule puts the subset folder first (-I$(H264_SUB_DIR)
    # before $(CFLAGS)) so the subset's config.h wins over any other, and adds
    # FFmpeg's build defines (H264_SUB_BUILD_FLAGS).
    "src/rt/h264_ffmpeg_sub/nk_h264_api.c": StrictUnit(
        recipes=("$(BUILD_DIR)/h264sub_nk_h264_api.o",),
        leading_includes=("src/rt/h264_ffmpeg_sub",),
        defines=("HAVE_AV_CONFIG_H", "_ISOC99_SOURCE", "_FILE_OFFSET_BITS=64", "_LARGEFILE_SOURCE",
                 "_POSIX_C_SOURCE=200112", "_XOPEN_SOURCE=600"),
    ),
}


@dataclass(frozen=True)
class VendoredBuild:
    """How the build compiles the upstream files of one vendored source set.

    The build holds imported upstream code to upstream's warning policy, not
    the project's: `-w` for the H.264 subset, no warning flags for libchdr, and
    the runtime's `-Wall -Wextra` without `-Werror` for the ATRAC3/ATRAC3+
    subset.  The common strict line (`-std=c11 ... -Werror`) failed every
    change to such a file on upstream warnings the build never treats as
    errors.  *recipes* name the Makefile pattern rules that compile the set;
    *flags* are the standard, warning, define and include flags those rules
    pass in the default build (no opt-in debug or trace switch), minus
    optimisation and dependency flags, with the include folders in the rule's
    order.  ``tools/test_contrib_check.py``
    fails if they drift from the rules.
    """

    recipes: tuple[str, ...]
    flags: tuple[str, ...]


#: Vendored source sets, keyed by the folder that holds their `PROVENANCE.md`.
#: Only a `.c` file that manifest lists as imported (byte-identical, or a LOCAL
#: DELTA) takes these flags; a project-authored file in the same folder, such
#: as `atrac3p_api.c` or `nk_h264_api.c`, keeps the strict line.
VENDORED_BUILDS: dict[str, VendoredBuild] = {
    "src/rt/atrac3p/": VendoredBuild(
        recipes=("$(BUILD_DIR)/atrac3p_%.o",),
        flags=("-Wall", "-Wextra", "-DSR_SDL3VK", "-D_CRT_SECURE_NO_WARNINGS",
               "-DSR_FLIGHT_RECORDER_LINKED", "-DPERF_AOT_INSTRUCTIONS=0", "-DSR_PUBLIC_SAFE",
               "-Isrc/rt/atrac3p", "-Isrc/rt/atrac3p/libavcodec",
               "-Isrc/rt/atrac3p/libavutil", "-Isrc/rt", "-Isrc/core"),
    ),
    "src/rt/h264_ffmpeg_sub/": VendoredBuild(
        recipes=("$(BUILD_DIR)/h264sub_%.o",),
        flags=("-Isrc/rt/h264_ffmpeg_sub", "-Isrc/rt", "-Isrc/core", "-Wall", "-Wextra", "-w", "-std=c11",
               "-DSR_SDL3VK", "-D_CRT_SECURE_NO_WARNINGS",
               "-DSR_FLIGHT_RECORDER_LINKED", "-DPERF_AOT_INSTRUCTIONS=0", "-DSR_PUBLIC_SAFE",
               "-DHAVE_AV_CONFIG_H",
               "-D_ISOC99_SOURCE", "-D_FILE_OFFSET_BITS=64", "-D_LARGEFILE_SOURCE",
               "-D_POSIX_C_SOURCE=200112", "-D_XOPEN_SOURCE=600",
               "-include", "src/rt/h264_ffmpeg_sub/nk_h264_symbols.h"),
    ),
    "third_party/libchdr/": VendoredBuild(
        recipes=("$(LIBCHDR_OBJ_DIR)/%.o",),
        flags=("-std=c99", "-Ithird_party/libchdr/include",
               "-Ithird_party/libchdr/deps/lzma-26.02/include",
               "-Ithird_party/libchdr/deps/miniz-3.1.2",
               "-Ithird_party/libchdr/deps/zstd-1.5.7",
               "-DMINIZ_NO_ARCHIVE_APIS", "-DMINIZ_NO_DEFLATE_APIS",
               "-DMINIZ_NO_STDIO", "-DMINIZ_NO_TIME"),
    ),
}

#: A `PROVENANCE.md` file-manifest row: the file, then its kind.
_MANIFEST_ROW = re.compile(r"^\|\s*`([^`]+)`\s*\|\s*([^|]*?)\s*\|", re.M)
#: The kinds that mark upstream bytes: an import, kept as is or with a LOCAL DELTA.
_IMPORTED_KIND = re.compile(r"^(?:imported\b|LOCAL DELTA\b)")


@lru_cache(maxsize=None)
def _manifest_imports(folder: str) -> frozenset[str]:
    """The files, relative to *folder*, that its `PROVENANCE.md` lists as imported."""
    manifest = ROOT / folder / "PROVENANCE.md"
    if not manifest.is_file():
        return frozenset()
    text = manifest.read_text(encoding="utf-8", errors="replace")
    return frozenset(name for name, kind in _MANIFEST_ROW.findall(text) if _IMPORTED_KIND.match(kind))


def vendored_build(source: str) -> VendoredBuild | None:
    """The vendored build of *source*, if its manifest lists it as imported upstream code."""
    for folder, build in VENDORED_BUILDS.items():
        if source.startswith(folder) and source[len(folder):] in _manifest_imports(folder):
            return build
    return None

#: A missing header from an SDK the build discovers rather than vendors.  The
#: compile cannot run without it, so the file is SKIP (never PASS, never FAIL).
_MISSING_HEADER = re.compile(r"fatal error: ([^:\s]+): No such file or directory")
_REAL_ERROR = re.compile(r"(?<!fatal )\berror:")
_SDK_HEADER_PREFIXES = {
    "vulkan/": "the Vulkan SDK",
    "vk_video/": "the Vulkan SDK",
    "SDL3/": "the SDL3 development headers",
    "SDL3_ttf/": "the SDL3_ttf development headers",
}
#: PSPSDK headers (`pspkernel.h`, `psputility_osk.h`, ...) sit at the include
#: root with no directory.  A letter or digit must follow `psp`, so the
#: project's own `psp_*` headers are never mistaken for the SDK.
_PSPSDK_HEADER = re.compile(r"psp[a-z0-9]+(?:_[a-z0-9]+)*\.h")
#: libctru's `3ds.h` and the headers under its `3ds/` folder.  Only the New 3DS
#: units (`src/platform/n3ds/`) include them, and only devkitARM builds those
#: (`make -f mk/lite_3ds.mk lite-3ds`), so the host compile never finds them.
_LIBCTRU_HEADER = re.compile(r"3ds(?:/[a-z0-9_]+)*\.h")

#: A shared tool is exercised by more than the module named after it.  These
#: extra modules are the ones whose failures the hosted Python gate attributes
#: to a change in the shared tool, so the local run must too.
SHARED_TOOL_TESTS = {
    "tools/public_export.py": ("tools.test_public_export", "tools.test_publish_audit"),
    "tools/build_public_export.py": ("tools.test_public_export",),
    "tools/publish_audit.py": ("tools.test_publish_audit",),
    "tools/policy_sync.py": ("tools.test_publication_policy_gate", "tools.test_publish_audit"),
    "tools/provenance_ledger.py": ("tools.test_provenance_ledger",),
    "tools/provenance_attest_verify.py": (
        "tools.test_provenance_attest_verify", "tools.test_provenance_attestation_gate",
    ),
    "tools/provenance_refresh.py": ("tools.test_provenance_ledger",),
    "tools/publication_policy.py": ("tools.test_publication_policy_gate",),
    "tools/ci_paths.py": ("tools.test_ci_paths", "tools.test_ci_required"),
    "tools/contrib_check.py": ("tools.test_contrib_check",),
    "tools/provenance_record_gap.py": ("tools.test_provenance_record_gap",),
    # Covered by a test module that is not named after them.
    "tools/nk_core/disc_expand_tool.py": ("tools.test_disc_expand",),
    "tests/fixtures/cosim/mutate.py": ("tools.test_cosim_mutation_gate_outcome",),
}

#: Documents and media a test module checks that hosted CI routes as documentation only
#: (``ci_paths._is_docs``), so no module named after them is selected.  A change under one
#: of these paths selects the module on a local run, and the hosted quick checks run it too
#: (``quick_checks`` in ``.github/workflows/ci.yml``).  Entries are exact paths or
#: ``fnmatch`` patterns.  docs/PLATFORMS.md and the release notes are sources of the README's
#: badges (``tools/gen_badges.py``).
DOC_TESTS = {
    "README.md": ("tools.test_readme_images",),
    "docs/images/*": ("tools.test_readme_images",),
    "docs/PLATFORMS.md": ("tools.test_readme_images",),
    "docs/RELEASE_NOTES_v*.md": ("tools.test_readme_images",),
}

#: The Android app's files and the test modules that read or compile them (#5498).  They stand outside
#: the source trees below, so without this a change to only the app's Java selected no test.  Hosted CI
#: runs the Python job for each of these paths, and its quick run takes this selection too.
ANDROID_TESTS = {
    "android/": ("tools.test_android_build",),
    "android/app/src/main/java/": ("tools.test_android_toolchain",),
}

#: Source trees whose files may be read, compiled, or mutated directly by a
#: ``tools/test_*.py`` module.
SOURCE_TEST_ROOTS = ("src/", "tests/native/")

#: Inline ``#include "<file>"`` inside generated C test harnesses.  When the
#: included file is a ``.c`` or ``.inc`` unit that resolves uniquely under
#: ``SOURCE_TEST_ROOTS``, the module compiles that unit and must run when it
#: changes.
_INLINE_C_INCLUDE = re.compile(r'#\s*include\s*"([^"]+)"')

#: ``tools/test_*.py`` modules that mention literal paths under ``src/`` or
#: ``tests/native/`` but are intentionally NOT selected whole by ``contrib-check``
#: when those source files change.  Every exclusion carries its explicit reason
#: and is verified by ``tools/test_contrib_check.py`` so no miss hides here.
#: A class of such a module that names the changed file still runs, unless
#: ``SAMPLE_PATH_CLASSES`` says that it does not depend on it.
SOURCE_TEST_EXCLUSIONS: dict[str, str] = {
    "tools.test_production_smoke": (
        "builds whole packages from many sources it does not name (about 65 s measured in hosted CI, "
        "tools/ci_test_weights.json); a change it reads only through a helper is left to hosted CI "
        "and named (HOSTED_FOR_TIME)"
    ),
    "tools.test_ci_paths": (
        "passes source paths only as synthetic inputs to ci_paths.classify(); "
        "never reads, compiles, or mutates those files"
    ),
    "tools.test_dco_policy": (
        "passes source paths only as synthetic commit paths in DCO policy "
        "fixtures; never reads, compiles, or mutates those files"
    ),
    "tools.test_admit_paths": (
        "uses source paths only as synthetic pre-commit regex and fixture "
        "inputs; never reads, compiles, or mutates those files"
    ),
    "tools.test_lint_docs": (
        "mostly writes synthetic Markdown fixtures; contrib-check runs "
        "tools/lint_docs.py directly on docs"
    ),
    "tools.test_public_export": (
        "uses src/rt/recomp.c only in synthetic export fixtures (~78 s); "
        "contrib-check runs policy_sync.py and publish_audit.py directly"
    ),
    "tools.test_publication_policy_gate": (
        "uses src/rt/ge.c only as a policy classification string (~42 s); "
        "contrib-check runs policy_sync.py directly"
    ),
    "tools.test_publish_audit": (
        "tests publish_audit.py with synthetic fixtures and policy checks; "
        "contrib-check runs publish_audit.py directly in publication_gate()"
    ),
    "tools.test_provenance_ledger": (
        "tests provenance_ledger.py metadata and synthetic entries; "
        "contrib-check runs publication_gate() directly"
    ),
    "tools.test_provenance_record_gap": (
        "queries independence metadata by sample path string; never reads, "
        "compiles, or mutates those C sources"
    ),
    "tools.test_contrib_check": (
        "passes sample C paths to mocked contrib-check gates and unchanged-main "
        "compiles; contrib-check already runs c_gate and purity_gate directly"
    ),
    "tools.test_hst_manager_manifest": (
        "writes synthetic text to a temporary src/rt/recomp.c (~40 s); never "
        "reads, compiles, or mutates the repository's src/rt/recomp.c"
    ),
}

#: The classes of ``SOURCE_TEST_EXCLUSIONS`` modules that name a source file and do not run when it
#: changes, by module.  Each was run on its own while the files it opened were recorded: it opens none
#: of those it names (they are sample paths for a router, an audit or a policy), or it only compiles or
#: scans them as this run's own gates do (``c_gate``, ``purity_gate``: the last four of
#: ``tools.test_contrib_check``).  A class that is not listed here runs, so a new test that reads a
#: source file is chosen without an entry.
SAMPLE_PATH_CLASSES: dict[str, tuple[str, ...]] = {
    "tools.test_admit_paths": ("HookCheckTest",),
    "tools.test_ci_paths": (
        "CiPathAdversarialTests", "CiPathClassificationTests", "CodeqlScopeTests", "DraftLightRoutingTests",
        "MakefileRecipeOnlyRoutingTests", "MergeGroupRoutingTests", "PrecommitPathCoverageTests",
        "QuickTierRoutingTests", "SelfHostedRunnerRoutingTests", "TierRoutingTests"),
    "tools.test_contrib_check": (
        "TestClassLevelRouting", "TestDocumentClassRouting", "TestImportedHelperSelection",
        "TestSourceFileTestSelection", "TestStrictCompileUnavailableInputs",
        "TestGateStatusVocabulary", "TestStrictCompileFlagsMirrorTheMakefile", "TestStrictCompileOnUnchangedMain",
        "TestVendoredFilesUseTheirBuildFlags"),
    "tools.test_dco_policy": ("TestGovernanceSurfaces",),
    "tools.test_hst_manager_manifest": ("HstManagerManifestTests",),
    "tools.test_lint_docs": ("TestNativeUiMatrixEvidence",),
    "tools.test_provenance_ledger": ("GeneratorClassMappingRegressions",),
    "tools.test_provenance_record_gap": ("TestInventoryShape", "TestOutput"),
    "tools.test_public_export": ("TestPublicExport",),
    "tools.test_publication_policy_gate": ("TestPolicyIntegrity", "TestPositiveControls"),
}

#: The ``SOURCE_TEST_EXCLUSIONS`` modules left out for their time, not because their paths are samples:
#: a change that one reads leaves the rest of it to hosted CI, and the run says so
#: (``modules_left_to_hosted``).
HOSTED_FOR_TIME = ("tools.test_production_smoke",)

#: Changed paths that select a ``tools/test_*.py`` module which reads a ``src/`` or ``tests/native/``
#: tree without naming the changed file (#3609): it globs the folder itself (``tools.test_env_registry``
#: walks ``src/rt``) or through a tools helper (``tools.test_hle_sources`` through
#: ``hle_sources.unlisted_hle_files()``).  A key ending in ``/`` matches every path below it; any other
#: key is a glob over one folder, whose ``*`` stays inside that folder.  Only cheap readers belong here.
#: A ``tools.test_x.TestClass`` entry runs one class of a module otherwise left to hosted CI
#: (``TREE_READER_HOSTED_ONLY``): the AGENTS.md Section 5 egress scan of every ``src/`` file.
TREE_READER_TESTS: dict[str, tuple[str, ...]] = {
    "src/": ("tools.test_failure_codes", "tools.test_fsr3_port", "tools.test_workspace_paths",
             "tools.test_prereq_fetcher.TestNetworkEgressAllowlist", "tools.test_platform_seam",
             "tools.test_third_party_notices", "tools.test_debug"),
    "src/core/": ("tools.test_dispatch_fatal_policy", "tools.test_title_manifest"),
    "src/rt/": ("tools.test_env_registry", "tools.test_dispatch_c", "tools.test_dispatch_fatal_policy",
                "tools.test_title_manifest"),
    "src/rt/*.c": ("tools.test_perf_attribution", "tools.test_native_driver_hardening.TestRuntimeSetjmp",
                   "tools.test_nkstate"),
    "src/rt/*.h": ("tools.test_perf_attribution", "tools.test_native_driver_hardening.TestRuntimeSetjmp"),
    "src/rt/hle*.c": ("tools.test_hle_sources",),
    "tests/native/": ("tools.test_debug", "tools.test_failure_codes"),
    "tests/native/*_selftest.c": ("tools.test_env_registry",),
}

#: The globs of a test module whose folder the drift check cannot tell (``unfollowed_globs``), by the text before
#: ``.glob``, with the ``(directory, pattern, recursive)`` scans each runs: ``()`` when it lists no source tree.
#: ``tree_reader_drift`` names a glob that is missing here and an entry whose glob is gone, and holds the scans
#: to the keys above.  A module in ``TREE_READER_HOSTED_ONLY`` needs an entry only for a source tree it lists.
#: A key is the module's name without ``tools.test_``: hosted CI takes a test module that a tool names for one
#: that a gate runs (``ci_paths._is_unexecuted_test``), and this table runs none.
TREE_READER_DECLARED_SCANS: dict[str, dict[str, tuple[tuple[str, str, bool], ...]]] = {
    # A source tree, through a loop over pairs, a pattern of another module, or a parameter.
    "bundle_build_inputs": {"self.prefix / folder": ()},  # the build tools' own headers
    "build_system_parity": {"ROOT / folder": (("src", "*", True), ("src", "*.[ch]", True))},
    "ci_paths": {"ROOT": (("tests/native", "*.py", True),)},  # ci_paths._NATIVE_DOCS_READER_GLOBS
    "platform_seam": {"root / scope": (("src", "*", True),)},  # tree_sources(): the scopes a caller passes
    "third_party_notices": {"directory": (("src", "*", True),)},  # the folders above a runtime source
    # No source tree: folders the test makes, builds or unpacks, or the host's own SDK and PATH.
    "admit_paths": {"fixture.authority / admit_paths.ADMISSIONS": ()},
    "analysis_ir": {"out_dir": ()},
    "analyzer_span_scope": {"out_dir": ()},
    "android_build": dict.fromkeys(("headers", "payload", "prebuilt", "self.deps"), ()),
    "asset_index_c": {"root": ()},
    "codegen_import_stub_sections": {"out.parent": ()},
    "codegen_llvm": {"out": ()},
    "decompme_export": {"directory": ()},
    "dmac_semantics": {"build_root": ()},
    "generic_title_planning_proof": {"directory": ()},  # tools, docs and workflow folders
    "git_history": {"objects": ()},
    "hst_doctor": {"gpu_dir": ()},
    "installer": {"folder": ()},
    "library_build": {"mock.patch.object(Path, 'glob', return_value=iter(()))": ()},  # a folder that can't be listed
    "library_sweep": {"manifest_dir": ()},
    "nk_cli_progress": {"Path(folder)": ()},
    "player_package_determinism": {"root": ()},
    "player_package_route": dict.fromkeys((
        "stage", "stage / 'source'", "unpacked", "source_root",  # a staged release, and the tree's own fonts
        "package", "package_dir", "self.prebuilt", "self.program", "self.user_root"), ()),
    "prep_fail_closed": dict.fromkeys(("path", "root"), ()),
    "production_smoke": {"directory": ()},
    "provenance_attest_verify": {"self.root": ()},
    "public_export": {"root": ()},
    "public_title_isolation": dict.fromkeys(("scratch / 'assets' / 'titles'", "titles"), ()),
    "publication_policy_gate": {"candidate": ()},
    "publish_audit": dict.fromkeys(("materialized", "repo", "ws_root"), ()),
    "release_notes_download_checks": {"package": ()},
    "relocated_clone": {"checkout / 'build'": ()},
    "sched_invariants": {"build_root": ()},
    "showcase": dict.fromkeys(("build", "package_dir"), ()),
    "stage_install": dict.fromkeys((
        "self.stage", "folder", "repository",  # a staged release, and the repository's own pages
        "dest", "self.repo / 'assets' / 'fonts' / 'ui'", "stage", "top"), ()),
    "title_qualification": {"tq.TITLE_DIR": ()},
    "validate_assets": {"tree": ()},
}

#: Tree readers that a ``src/`` or ``tests/native/`` change does not select locally: each heavy module
#: reads the tree in a few of its tests, so locally it costs more than it catches before the push;
#: hosted CI runs the whole Python suite for a native change
#: (``ci_paths``: ``python_scope=all``).  Each reason gives the module's hosted weight
#: (``tools/ci_test_weights.json``).  A module that names the changed file is still selected
#: (``_source_tests_for_paths``).  ``tools/test_contrib_check.py`` fails when a module that reads a tree
#: is in neither this list nor ``TREE_READER_TESTS``, and when an entry here no longer reads one.
TREE_READER_HOSTED_ONLY: dict[str, str] = {
    "tools.test_build_system_parity": "rglobs src/**/*.[ch] for a few of its tests; 7.7 s hosted",
    "tools.test_build_truth": "globs src/rt/**/*.c and tests/native/*.c for a few of its tests; 88 s hosted",
    "tools.test_ci_paths": "globs tests/**/*.py for one of its tests; 29 s hosted",
    "tools.test_compat_manifest": "globs src/rt/*.c for a few of its tests; 47 s hosted",
    "tools.test_contrib_check": (
        "globs src/player/*.h and tests/native/*.c for its strict-compile cases, which contrib-check "
        "runs itself (c_gate); 42 s hosted"),
    "tools.test_cpu_lle": "rglobs src/**/*.c for a few of its tests; 12 s hosted",
    "tools.test_domain_mode": "rglobs src and tests for one of its tests; 6.4 s hosted",
    "tools.test_enhancement_package": "globs src/rt/*.c for a few of its tests; 8.5 s hosted",
    "tools.test_native_driver_hardening": (
        "globs src/rt/*.[ch] in its TestRuntimeSetjmp class (in TREE_READER_TESTS); the rest compiles and runs "
        "the native driver (~29 s locally); 3.5 s hosted"),
    "tools.test_native_host_backends": "rglobs src/rt for a few of its tests; 39 s hosted",
    "tools.test_nk_core": "globs src/player/*.c and src/player/ui/*.c for a few of its tests; 6.7 s hosted",
    "tools.test_package_cache": "rglobs src/core, src/rt and src/ui for one of its tests; 2.6 s hosted",
    "tools.test_prereq_fetcher": (
        "rglobs src, src/player and src/rt for a few of its tests (its TestNetworkEgressAllowlist class is "
        "in TREE_READER_TESTS); 39 s hosted"),
    "tools.test_psp_oracle": "rglobs src and tests/native for one of its tests; 61 s hosted",
    "tools.test_public_ci_wiring": "lists the tracked names in src/rt for one of its tests; 15 s hosted",
    "tools.test_title_runtime_config": (
        "globs src/rt/*.c and tests/native/*.c for a few of its tests; 13 s hosted"),
}

PASS, FAIL, SKIP, NOT_RUN, MAINTAINER_SIDE = "PASS", "FAIL", "SKIP", "NOT_RUN", "MAINTAINER-SIDE"

#: The interpreter that runs the sub-gates. It defaults to the one running
#: this script and is passed explicitly by the make target, so a repository
#: whose default ``python`` is not the interpreter holding the project's tools
#: can say so once instead of failing gate by gate.
GATE_PYTHON = os.environ.get("CONTRIB_PYTHON") or sys.executable


def find_tool(name: str) -> str | None:
    """Locate *name* on PATH, tolerating the mingw32-make PATH shape.

    ``mingw32-make`` hands a Windows interpreter the MSYS-style PATH it was
    given (``/c/Program Files/nodejs``), which ``shutil.which`` cannot use: a
    Windows ``CreateProcess`` does not understand a leading slash-drive path.
    Without this, the Windows target silently reports SKIP for every tool while
    the same command works from the contributor's shell -- a gate that reports
    its own environment wrongly is worse than no gate.
    """
    found = shutil.which(name)
    if found:
        return found
    if os.name != "nt":
        return None
    for entry in os.environ.get("PATH", "").split(os.pathsep):
        match = re.fullmatch(r"/([A-Za-z])/(.+?)/?", entry.strip())
        if not match:
            continue
        windows = f"{match.group(1).upper()}:\\{match.group(2).replace('/', os.sep)}"
        for suffix in (".exe", ".cmd", ".bat", ""):
            candidate = Path(windows) / f"{name}{suffix}"
            if candidate.is_file():
                return str(candidate)
    return None


class Gate:
    """One gate's result. ``detail`` is what is shown; ``output`` is a failed command's whole output, which
    a caller that classifies the failure reads (``detail`` keeps only its last lines)."""

    __slots__ = ("name", "status", "detail", "output", "unchecked")

    def __init__(self, name: str, status: str, detail: str = "", output: str = "",
                 *, unchecked: bool = False) -> None:
        self.name = name
        self.status = status
        self.detail = detail
        self.output = output
        #: A NOT_RUN that leaves a changed surface unchecked locally, rather than one the
        #: change does not touch; the summary names it next to the skipped gates.
        self.unchecked = unchecked


def _capture(command: list[str], *, timeout: int | None = None, check: bool = False) -> subprocess.CompletedProcess:
    """Run *command* in the checkout and take its output as text.

    The output is read as UTF-8 whatever the host's own encoding is, and a byte that is not UTF-8
    becomes U+FFFD: another tool's odd output must not end the whole check (#5963)."""
    return subprocess.run(command, cwd=ROOT, capture_output=True, encoding="utf-8", errors="replace",
                          timeout=timeout, check=check)


def _git(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return _capture(["git", *args], check=check)


def _changed_paths_query(*args: str) -> str:
    """The stdout of one Git query the change list is built from; a failed query is the named stop.

    An empty stdout from a failed ``git status`` would otherwise read as nothing uncommitted, and
    contrib-check would route, and report, a change list it never read (#3658)."""
    result = _git(*args, check=False)
    if result.returncode != 0:
        why = (result.stderr or "").strip() or "no diagnostic"
        raise SystemExit(f"contrib-check: cannot list the changed paths: git {args[0]} exited "
                         f"{result.returncode}: {why}")
    stdout: str = result.stdout
    return stdout


def source_set_changes(base: str) -> list[str]:
    """The ``src/`` and ``tests/native/`` files a change adds or removes against the merge base
    with *base*, committed or not; a rename counts as both."""
    merge_base = _git("merge-base", base, "HEAD", check=False).stdout.strip()
    found: set[str] = set()
    if merge_base:
        committed = _git("diff", "--name-only", "-z", "--no-renames", "--diff-filter=AD",
                         merge_base, "HEAD").stdout.split("\0")
        found.update(committed)
    status = _git("status", "--porcelain=v1", "-z", "--untracked-files=all", "--no-renames",
                  check=False).stdout
    for entry in status.split("\0"):
        if len(entry) >= 4 and ("A" in entry[:2] or "D" in entry[:2] or entry[:2] == "??"):
            found.add(entry[3:])
    return sorted(path for path in found if _normalise_repo_path(path).startswith(SOURCE_TEST_ROOTS))


def changed_paths(base: str) -> list[str]:
    """Committed changes against *base* plus anything still uncommitted."""
    # An unknown base (origin/main never fetched) or one with no common ancestor makes
    # `git merge-base` exit non-zero; that is the named stop below, not a traceback.
    found = _git("merge-base", base, "HEAD", check=False)
    merge_base = found.stdout.strip()
    if found.returncode != 0 or not merge_base:
        why = found.stderr.strip() or (
            "it has no common ancestor with HEAD" if found.returncode == 1
            else f"git merge-base exited {found.returncode}")
        raise SystemExit(f"contrib-check: cannot resolve a merge base with {base}: {why}")
    # NUL-separated output: paths are never quoted or split on spaces. In
    # `status --porcelain=v1 -z` each entry is one field "XY path"; a rename or
    # copy is followed by one more field holding its source path.
    committed = _changed_paths_query("diff", "--name-only", "-z", "--find-renames", merge_base, "HEAD").split("\0")
    status = _changed_paths_query("status", "--porcelain=v1", "-z", "--untracked-files=all")
    working: list[str] = []
    entries = status.split("\0")
    index = 0
    while index < len(entries):
        entry = entries[index]
        index += 1
        if len(entry) < 4:
            continue
        code, name = entry[:2], entry[3:]
        if code[0] in "RC":  # a rename or copy: the next entry is the source path
            index += 1
        # A deletion, staged or not, still routes (documentation freshness, the deleted file's
        # readers), as a committed one does; run() hands the gates that open each file only the
        # files that exist (#3658).
        working.append(name)
    return sorted({path for path in committed + working if path})


def _normalise_repo_path(raw: str) -> str:
    normalised = raw.replace("\\", "/").strip("/")
    while normalised.startswith("./"):
        normalised = normalised[2:]
    return normalised


def _extract_source_prefix(joined: str) -> str | None:
    for root_dir in ("src", "tests/native"):
        if joined == root_dir:
            return root_dir
        marker = root_dir + "/"
        if joined.startswith(marker):
            return joined
        idx = joined.find("/" + marker)
        if idx != -1:
            return joined[idx + 1:]
    return None


@lru_cache(maxsize=4)
def _existing_source_files(root: Path) -> tuple[frozenset[str], dict[str, tuple[str, ...]]]:
    """Return every file under ``src/`` and ``tests/native/`` plus a basename map."""
    existing: set[str] = set()
    by_basename: dict[str, list[str]] = {}
    for base in ("src", "tests/native"):
        base_dir = root / base
        if not base_dir.is_dir():
            continue
        for dirpath, _dirnames, filenames in os.walk(base_dir):
            rel_dir = Path(dirpath).relative_to(root).as_posix()
            for filename in filenames:
                rel_path = f"{rel_dir}/{filename}"
                existing.add(rel_path)
                by_basename.setdefault(filename, []).append(rel_path)
    return (
        frozenset(existing),
        {name: tuple(sorted(paths)) for name, paths in by_basename.items()},
    )


@lru_cache(maxsize=4)
def _test_module_texts(root: Path) -> tuple[tuple[str, Path, str], ...]:
    """Read ``tools/test_*.py`` sources once per root for literal path matching.  A byte that is not
    UTF-8 is replaced: the module still routes, and its own run names what is wrong with it."""
    tools_dir = root / "tools"
    if not tools_dir.is_dir():
        return ()
    entries: list[tuple[str, Path, str]] = []
    for path in sorted(tools_dir.glob("test_*.py")):
        if not path.is_file():
            continue
        entries.append((f"tools.{path.stem}", path, path.read_text(encoding="utf-8", errors="replace")))
    return tuple(entries)


def _docstring_node_ids(tree: ast.AST) -> set[int]:
    docs: set[int] = set()
    for node in ast.walk(tree):
        if isinstance(node, (ast.Module, ast.ClassDef, ast.FunctionDef, ast.AsyncFunctionDef)):
            if node.body and isinstance(node.body[0], ast.Expr):
                value = node.body[0].value
                if isinstance(value, ast.Constant) and isinstance(value.value, str):
                    docs.add(id(value))
    return docs


def _resolve_path_div(node: ast.BinOp, env: dict[str, str]) -> str | None:
    """The ``src/`` or ``tests/native/`` path ``base / "part" / ...`` names.

    Any base the module did not bind is taken as the root: a missed exact file name costs more than a
    module selected by mistake."""
    parts: list[str] = []
    cur: ast.AST = node
    while isinstance(cur, ast.BinOp) and isinstance(cur.op, ast.Div):
        if isinstance(cur.right, ast.Constant) and isinstance(cur.right.value, str):
            parts.append(cur.right.value)
        else:
            return None
        cur = cur.left
    if isinstance(cur, ast.Constant) and isinstance(cur.value, str):
        parts.append(cur.value)
    elif isinstance(cur, ast.Name) and cur.id in env:
        parts.append(env[cur.id])
    elif isinstance(cur, ast.Attribute) and cur.attr in env:
        parts.append(env[cur.attr])
    parts.reverse()
    return _extract_source_prefix("/".join(_normalise_repo_path(p) for p in parts if p))


def _resolve_path_call(node: ast.Call, env: dict[str, str]) -> str | None:
    """The ``src/`` or ``tests/native/`` path a ``joinpath``, ``os.path.join`` or ``Path(...)`` call names."""
    fn = node.func
    base: str | None = None
    if isinstance(fn, ast.Attribute) and fn.attr == "joinpath":
        owner = fn.value
        if isinstance(owner, ast.Name) and owner.id in env:
            base = env[owner.id]
        elif isinstance(owner, ast.BinOp) and isinstance(owner.op, ast.Div):
            base = _resolve_path_div(owner, env)
    elif isinstance(fn, ast.Attribute) and fn.attr == "join":
        pass
    elif isinstance(fn, ast.Name) and fn.id in {"Path", "PurePosixPath", "PurePath"}:
        pass
    else:
        return None
    parts: list[str] = [base] if base else []
    for index, arg in enumerate(node.args):
        if isinstance(arg, ast.Constant) and isinstance(arg.value, str):
            parts.append(arg.value)
        elif isinstance(arg, ast.Name) and arg.id in env:
            parts.append(env[arg.id])
        elif index == 0 and base is None:
            # Leading anchor such as ROOT or str(ROOT) in os.path.join(ROOT, "src", ...)
            continue
        else:
            return None
    if not parts:
        return None
    joined = "/".join(_normalise_repo_path(p) for p in parts if p)
    return _extract_source_prefix(joined)


def _source_path_env(tree: ast.AST) -> dict[str, str]:
    """Names a test module assigns a path under ``src/`` or ``tests/native/`` (``RT = ROOT / "src" / "rt"``)."""
    env: dict[str, str] = {}
    assigns = [n for n in ast.walk(tree) if isinstance(n, ast.Assign) and len(n.targets) == 1]
    for _ in range(2):
        for assign in assigns:
            target = assign.targets[0]
            if not isinstance(target, (ast.Name, ast.Attribute)):
                continue
            resolved: str | None = None
            if isinstance(assign.value, ast.BinOp) and isinstance(assign.value.op, ast.Div):
                resolved = _resolve_path_div(assign.value, env)
            elif isinstance(assign.value, ast.Call):
                resolved = _resolve_path_call(assign.value, env)
            elif isinstance(assign.value, ast.Constant) and isinstance(assign.value.value, str):
                candidate = _normalise_repo_path(assign.value.value)
                if candidate in {"src", "tests/native"} or candidate.startswith(SOURCE_TEST_ROOTS):
                    resolved = candidate
            if resolved:
                env[target.id if isinstance(target, ast.Name) else target.attr] = resolved
    return env


def _deleted_sources(root: Path, targets: set[str]) -> frozenset[str]:
    """The changed source paths in *targets* that are no longer on disk: deleted, or moved away."""
    return frozenset(targets - _existing_source_files(root)[0])


@lru_cache(maxsize=512)
def _module_source_paths(root: Path, module_path: Path, text: str,
                         deleted: frozenset[str] = frozenset()) -> frozenset[str]:
    """Extract the ``src/`` and ``tests/native/`` paths *module_path* references that exist or are in
    *deleted*."""
    return frozenset().union(*_module_source_scopes(root, module_path, text, deleted).values())


#: The scope of a reference made outside every top-level class: module constants, helpers,
#: ``setUpModule``. Such a reference can reach any test in the module.
MODULE_SCOPE = ""


@lru_cache(maxsize=512)
def _module_source_scopes(root: Path, module_path: Path, text: str,
                          deleted: frozenset[str] = frozenset(), *, as_helper: bool = False,
                          ) -> dict[str, frozenset[str]]:
    """Existing ``src/`` and ``tests/native/`` paths referenced by *module_path*, by scope.

    *deleted* holds the paths the change removed: a module still naming one is its reader, though the
    disk no longer lists the file (#5963).

    The key is the name of the top-level class whose body (its decorators and bases included)
    holds the reference, or ``MODULE_SCOPE`` for one anywhere else.  Name resolution is the
    same for every scope: a path bound to a name anywhere in the module resolves everywhere,
    so the union of the scopes is exactly what the whole-module scan finds."""
    on_disk, by_basename = _existing_source_files(root)
    existing = on_disk | deleted
    tree = ast.parse(text, filename=str(module_path))
    if as_helper:
        # Importing a fixture does not run the other tests in its file. Keep class-level reads,
        # shared methods and any test class an importer names or could import with a wildcard.
        imports = _imported_helpers(root)
        users = [body for module, _, body in _test_module_texts(root) if str(module_path) in imports[module]]
        users.extend(_helper_text(path) for path in _all_helpers(root)
                     if path != str(module_path) and module_path.stem in _helper_text(path))
        # A module import also exposes classes through discovery, without spelling their names.
        wildcard = any(name == "*" or name.rsplit(".", 1)[-1] == module_path.stem
                       for body in users for _, names in _imported_names(body) for name in names)
        for cls in tree.body:
            if not isinstance(cls, ast.ClassDef) or not cls.name.startswith("Test"):
                continue
            if wildcard or text.count(cls.name) > 1 or any(cls.name in body for body in users):
                continue
            for method in cls.body:
                if isinstance(method, (ast.FunctionDef, ast.AsyncFunctionDef)) and method.name.startswith("test_"):
                    method.body = []
    docs = _docstring_node_ids(tree)
    env = _source_path_env(tree)

    scopes: dict[str, set[str]] = {MODULE_SCOPE: set()}
    for statement in tree.body:
        scope = statement.name if isinstance(statement, ast.ClassDef) else MODULE_SCOPE
        found = scopes.setdefault(scope, set())
        for node in ast.walk(statement):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                if id(node) in docs:
                    continue
                literal = _normalise_repo_path(node.value)
                if literal in existing:
                    found.add(literal)
                if "#include" in node.value:
                    for match in _INLINE_C_INCLUDE.finditer(node.value):
                        inc = match.group(1).replace("\\", "/")
                        if inc.endswith((".c", ".inc")):
                            matches = by_basename.get(inc) or tuple(
                                path for path in deleted if PurePosixPath(path).name == inc)
                            if len(matches) == 1:
                                found.add(matches[0])
            elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
                div_resolved = _resolve_path_div(node, env)
                if div_resolved and div_resolved in existing:
                    found.add(div_resolved)
            elif isinstance(node, ast.Call):
                call_resolved = _resolve_path_call(node, env)
                if call_resolved and call_resolved in existing:
                    found.add(call_resolved)
    return {scope: frozenset(paths) for scope, paths in scopes.items()}


#: The base-class names that make a top-level class a unittest test case.
_TESTCASE_BASES = re.compile(r"(?:^|\.)(?:Isolated(?:Asyncio)?)?TestCase$")


@dataclass(frozen=True)
class NarrowableModule:
    """The review of one test module whose classes may be left out (#3928, #3930).

    ``drop`` maps each class that may be left out, when it names no changed file, to the
    run-time reads ``_run_time_reads`` finds in it and why none of them can see a changed
    ``src/`` or ``tests/native/`` file.  ``keep`` maps each class that always runs for such a
    change to why.  A class in neither, or one whose reads no longer match its review, always runs.

    ``document_drop`` is the same review for a change to prose documents only
    (``is_prose_document``): each class that may be left out of one, when its code names no
    changed document, with its run-time reads and why they cannot see the reviewed pages.
    Every class it does not list runs for a document change, and a module with none runs whole.
    If the review covers just one page, set ``sole_document``. The review then applies only
    when that page is the entire change, including files the module never names."""

    keep: dict[str, str]
    drop: dict[str, tuple[tuple[str, ...], str]]
    document_drop: Mapping[str, tuple[tuple[str, ...], str]] | None = None
    sole_document: str | None = None


#: The ``src/`` files a parse of the Makefile reads: ``CPU_STATE_ABI_HEADER``, whose bytes the
#: build profiles hash.  A dropped class that starts a process still runs when one changes
#: (``TestNarrowableModuleReviews`` checks the list against the Makefile's ``$(shell ...)``).
MAKE_PARSE_SOURCES = frozenset({"src/rt/recomp.h"})

_MAKE_PROBES = (
    "starts make only in a scratch build root, for goals that compile nothing: a parse of the "
    "Makefile reads mk/, the set of src/ paths its wildcards list and MAKE_PARSE_SOURCES, never "
    "another source's content; a change that adds or removes a source runs every module whole")

#: The prose pages at the top of the checkout; with ``docs/*.md`` (one level, so
#: ``docs/cleanroom/`` and every deeper folder are not) they are the prose documents.
PROSE_ROOT_DOCUMENTS = frozenset({"AGENTS.md", "CONTRIBUTING.md", "README.md"})


def is_prose_document(path: str) -> bool:
    """True for a prose document (``PROSE_ROOT_DOCUMENTS`` or ``docs/*.md``). The class reviews
    account for indirect reads by tools such as the HLE manifest builder.
    ``TestNarrowableModuleReviews`` checks that no Makefile input names one and that no package
    notice and no third-party file ``assets/third_party_components.json`` lists is one.  A
    ``document_drop`` class can be left out only of a change to these."""
    path = _normalise_repo_path(path)
    return path in PROSE_ROOT_DOCUMENTS or (
        path.startswith("docs/") and path.count("/") == 1 and path.endswith(".md"))


#: Why the make probes of ``tools.test_build_truth``'s dropped classes read no prose document.
_MAKE_PROBES_READ_NO_PROSE = (
    "its make probes read the Makefile, mk/, its own scratch root and the tools they start "
    "(prxload, build_profile), none of which opens a prose document; no Makefile prerequisite, "
    "recipe or parse-time read names one")

#: The classes of ``tools.test_build_truth`` its review lets narrowing leave out.
_BUILD_TRUTH_DROP: dict[str, tuple[tuple[str, ...], str]] = {
    "GuestInputTransportTests": (
        ("enumerate", "imported:makefile_text", "imported:title_codegen_plan", "process"),
        "builds <game>_image.bin from a synthetic ELF with tools/prxload.py and the guest-input "
        "stamp with tools/build_profile.py, which read no source; lists only its own scratch "
        "build folder; reads the Makefile; " + _MAKE_PROBES),
    "BuildArtifactLifecycleTests": (
        ("enumerate", "imported:makefile_text", "imported:title_codegen_plan", "process"),
        "runs the clean goals and -n probes against scratch roots; lists only its own scratch "
        "build root; reads the Makefile; " + _MAKE_PROBES),
    "CodegenProfileTransportTests": (
        ("process",),
        "--eval and -n -p probes of the codegen profile; " + _MAKE_PROBES),
    "BuildIdentityTests": (
        ("enumerate", "imported:title_codegen_plan", "process"),
        "--eval and -p -q probes and the identity stamp goal, which touches a file; lists only "
        "its scratch build root; " + _MAKE_PROBES),
    "OptimizationProfileContractTests": (
        ("imported:build_profile", "parse", "process"),
        "compiler-info probes, profile JSON its own scratch build wrote, build_profile on "
        "entries and stamps only; " + _MAKE_PROBES),
    "GpuSelftestHiddenWindowTests": (
        ("imported:makefile_text", "process"),
        "gpu-selftest-status with its prerequisites emptied and a synthetic child script; reads "
        "the Makefile; " + _MAKE_PROBES),
    "LinkerSpellingTests": (
        ("enumerate", "process"),
        "globs mk/*.mk only; --eval probes; " + _MAKE_PROBES),
    "H264WrapperWarningTests": (
        ("imported:title_codegen_plan", "process"),
        "a -n probe of the H.264 wrapper's compile commands; " + _MAKE_PROBES),
}

# A real package or bring-up run builds an HLE manifest, which reads the hardware
# evidence page. These reviews cover only the setup guide, never that page.
_SMOKE_PACKAGE_READS = (
    ("enumerate", "imported:analyze", "imported:enhancement_package", "imported:test_build_truth",
     "imported:test_import_name_safety", "imported:test_iso_parity", "imported:title_codegen_plan",
     "parse", "process"),
    "builds synthetic packages from the runtime, notices and HLE metadata; the setup guide "
    "is mentioned in a docstring only, and Git status contributes only a dirty flag")
_SMOKE_BRINGUP_READS = (
    ("enumerate", "imported:hle_sources", "imported:import_fixtures", "imported:nk_cli",
     "imported:test_import_name_safety", "imported:test_iso_parity", "imported:title_codegen_plan", "parse"),
    "runs the analyzer and planner on synthetic discs and lists scratch outputs; the planner "
    "reads HLE evidence, not setup instructions")
_MANIFEST_READS = (
    ("imported:hle_manifest", "imported:hle_registry_meta"),
    "builds the live manifest from runtime sources, handler metadata and hardware evidence")
_MANIFEST_PROOF_READS = (
    ("imported:hle_manifest", "imported:hle_registry_meta", "imported:nid_name_proof", "parse"),
    "checks the live registrations, NID corpus and hardware evidence against the runtime; "
    "the reference to the agent rules is a comment")


#: The only test modules whose classes are narrowed; every other module runs whole when
#: selected.  Listing a module is a review of every class in it (``NarrowableModule``);
#: ``TestNarrowableModuleReviews`` fails when a listed module gains a class or a dropped
#: class gains a run-time read the review did not cover.
NARROWABLE_MODULES: dict[str, NarrowableModule] = {
    # Only the two comment-only edits reviewed in #4174. Keep every class for source changes.
    "tools.test_production_smoke": NarrowableModule(
        keep=dict.fromkeys((
            "TestProductionSmoke", "TestExecutableName", "TestStagedRunFailClosed",
            "TestProductionSmokePackage", "TestCodegenStageReuse", "TestSharedObjectCache", "TestFlightSmokeProjection",
            "TestPresenterContract", "TestSanitizedBringup", "TestBringupCaptureRounds",
            "TestBringupReportOpcodeNames", "TestProductStatusCopy", "DisplaySmokeFirstFrameSidecarTests",
            "DisplaySmokeRecordingTests", "DisplaySmokeVramdumpCaptureTests",
        ), "source changes run the complete production smoke module"),
        drop={},
        sole_document="docs/SETUP.md",
        document_drop={
            "TestProductionSmoke": (
                ("enumerate", "imported:analyze", "imported:imports", "imported:makefile_text",
                 "imported:prxload", "imported:test_import_name_safety", "parse", "process"),
                "generates synthetic binaries, lists scratch chunks and checks Make and workflow files"),
            "TestExecutableName": ((), "generates the synthetic fixture into scratch folders and mocks the spawn"),
            "TestStagedRunFailClosed": (("process",), "stages synthetic executables and adjacent libraries"),
            "TestProductionSmokePackage": _SMOKE_PACKAGE_READS,
            "TestCodegenStageReuse": _SMOKE_PACKAGE_READS,
            "TestSharedObjectCache": (
                ("imported:title_codegen_plan", "process"), "preprocesses scratch C and header files"),
            "TestFlightSmokeProjection": ((), "checks synthetic events, pixels and display generator code"),
            "TestPresenterContract": (
                ("enumerate", "imported:enhancement_package", "imported:makefile_text",
                 "imported:test_flight_diff", "parse"),
                "reads renderer sources, Make fragments, temporary logs and timing fixtures"),
            "TestSanitizedBringup": _SMOKE_BRINGUP_READS,
            "TestBringupCaptureRounds": _SMOKE_BRINGUP_READS,
            "TestBringupReportOpcodeNames": (
                ("imported:analyze", "imported:nk_cli", "parse"), "uses synthetic opcode and report data"),
            "DisplaySmokeFirstFrameSidecarTests": (("parse",), "reads synthetic image sidecars"),
            "DisplaySmokeRecordingTests": (
                ("imported:test_flight_diff", "parse"), "uses temporary frames, timing fixtures and a fake encoder"),
            "DisplaySmokeVramdumpCaptureTests": (("parse",), "checks a mock capture and the runtime header"),
        },
    ),
    "tools.test_hle_manifest": NarrowableModule(
        keep=dict.fromkeys((
            "LiveMemo", "LiveMemoTests", "ExtractionTests", "RegisteredNidTests", "SubsystemOwnershipTests",
            "PowerRegistrationOwnershipTests", "RegistrationOwnerFileTests", "RegistrationSubsystemTests",
            "LiveManifestTests", "FindingRuleTests", "MechanicalStubTests", "ControlledRefusalDiagnosticTests",
            "MpegDirtyNotificationContractTests", "RegistrationScopeTests", "ConformanceJoinTests",
            "EvidenceTierTests", "LiveEvidenceChainTests", "ProfileZeroImportGateTests", "PpssppGapTests",
            "ModuleBucketTests", "TriageTests", "LiveTriageTests", "CensusTests", "_AnchorScanGuard", "EvidenceAnchorScanTests",
        ), "source changes run the complete HLE manifest module"),
        drop={},
        sole_document="AGENTS.md",
        # Keep all classes that resolve arbitrary evidence citations from the oracle manifest.
        document_drop={
            "LiveMemoTests": (
                ("imported:hle_manifest", "imported:hle_registry_meta", "imported:hle_sources", "parse"),
                "keys the memo on runtime C, hardware evidence, oracle JSON and module globals"),
            "ExtractionTests": (("imported:hle_manifest",), "extracts registrations from supplied text"),
            "RegisteredNidTests": (("imported:hle_manifest",), "extracts NIDs from the fixed C source list"),
            "SubsystemOwnershipTests": _MANIFEST_READS,
            "PowerRegistrationOwnershipTests": (("imported:hle_manifest",), "checks power handlers in C"),
            "RegistrationOwnerFileTests": (
                ("imported:hle_manifest", "process"), "checks C ownership and temporary Git fixtures"),
            "RegistrationSubsystemTests": _MANIFEST_READS,
            "LiveManifestTests": _MANIFEST_PROOF_READS,
            "FindingRuleTests": _MANIFEST_READS,
            "MechanicalStubTests": _MANIFEST_PROOF_READS,
            "ControlledRefusalDiagnosticTests": (("imported:hle_manifest",), "checks joined runtime C"),
            "MpegDirtyNotificationContractTests": ((), "reads the decoder sources and runtime header"),
            "RegistrationScopeTests": (("imported:hle_manifest",), "resolves synthetic registration strings"),
            "ConformanceJoinTests": (("imported:hle_manifest",), "joins synthetic text and HLE selftest C"),
            "ModuleBucketTests": (("imported:hle_manifest",), "groups literal module names"),
            "TriageTests": (("imported:hle_manifest",), "scores synthetic entries without resolving citations"),
            "CensusTests": (
                ("imported:hle_manifest", "imported:hle_registry_meta", "parse"),
                "compares generated census data with the HLE inventory page and temporary outputs"),
            "EvidenceAnchorScanTests": (("imported:hle_manifest",), "scans only scratch Python and Make files"),
        },
    ),
    # Reviewed against the per-class times of one local run of the whole module (1114 s): the
    # eight dropped classes took 769 s of it.
    "tools.test_build_truth": NarrowableModule(
        keep={
            "SharedBuildFileTests": "reads mk/housekeeping.mk and tools/ttf2pgf.py as text (seconds)",
            "NestedFramesLinkDependencyTests": "globs every src/ and tests/native/ C file for callers",
            "MachinePortabilityTests": "reads every tracked file git ls-files lists",
            "CheckoutDeletionGuardTests": "reads the test-only C sources and suite files it lists",
            "HlePsmfPlayerBackendLinkDependencyTests": "hle_sources.text() reads the runtime HLE sources",
            "Atrac3pBuildPortabilityTests": "compiles the ATRAC3plus sources",
            "PortableCoreProfileTests": "compiles sr_coro.c and the headers it includes",
            "PortableCoreSdl3AuditTests": "runs the preprocessor over the portable-core sources (-M -MG)",
            "LibchdrHeaderDependencyTests": "compiles libchdr objects",
            "BuildTruthTests": "builds through the profile tool and make (not reviewed for dropping)",
            "CpuStateAbiTests": "compiles a generated header against the runtime (not reviewed)",
            "RecipeShellGuardTests": "runs selftest goals that stop before compiling only while the "
                                     "manifest stays missing (not reviewed)",
            "ShellPortabilityAndRecipeTruthTests": "runs real recipes (not reviewed)",
            "ToolsModuleImportPathTests": "imports every tools/*.py, whose import-time reads are not "
                                          "reviewed",
            "GuestInputSourcePrecedenceTests": "lists and builds (not reviewed; seconds)",
            "DoctorRefusesTrackedCodeCaptureTests": "starts git and the doctor (not reviewed; seconds)",
            "ProfileEntriesEnvTransportTests": "starts the profile tool (not reviewed; seconds)",
            "Sdl3MakeFragmentTests": "starts make and Python (not reviewed; under a second)",
            "CompilerIdentityTests": "calls the profile tool (not reviewed; under a second)",
            "CpuStateAbiProfileTests": "reads the Makefile (not reviewed; under a second)",
            "Sdl3vkLinkDependencyTests": "reads the Makefile (not reviewed; under a second)",
            "FlightRecorderLinkDependencyTests": "reads the Makefile (not reviewed; under a second)",
            "PortableCoreSourceSetTests": "reads the Makefile (not reviewed; under a second)",
            "StrbufSafetyTests": "reads the files it names (not reviewed; under a second)",
            "PspDisplaySizeHeaderTests": "reads the files it names (not reviewed; under a second)",
        },
        drop=_BUILD_TRUTH_DROP,
        document_drop={
            name: (reads, _MAKE_PROBES_READ_NO_PROSE) for name, (reads, _why) in _BUILD_TRUTH_DROP.items()
        },
    ),
    # Reviewed for document changes only (#3928): the whole module took 1368-1654 s locally,
    # almost all of it TestPlayerPackageRoute's player and package builds, and a change to
    # README.md, AGENTS.md (named in a comment) or a docs/ release page ran it whole.  Every
    # class runs for a source change.
    "tools.test_player_package_route": NarrowableModule(
        keep={
            "TestPlayerPackageRoute": "builds the player, the package harness and a title package from "
                                      "src/ with make",
            "TestPackageRuntimeDependencies": "runs the package tools (not reviewed; seconds)",
            "TestHomebrewPrebuilt": "stages homebrew fixtures (not reviewed; seconds)",
            "TestRouteToolchainProbe": "probes the build toolchain (not reviewed; seconds)",
            "TestReleaseLayoutRules": "parses release manifests (not reviewed; seconds)",
            "TestBundleRuntimeDlls": "lists runtime DLL folders (not reviewed; seconds)",
            "TestReleaseDocumentation": "reads src/player/ui/ sources and release pages by name",
            "TestSourceMediaIdentity": "calls nk_cli (not reviewed; seconds)",
            "TestPackageDiskSpace": "calls nk_cli (not reviewed; seconds)",
            "TestBuildFailureDiagnosis": "fakes a failed build (not reviewed; seconds)",
            "TestReadOnlyProgram": "copies the whole tracked tree and builds a title from the copy",
            "TestShownWindowEvidence": "reads synthetic present events and frame files (not reviewed; seconds)",
            "TestRuntimeDllStaging": "stages runtime DLLs (not reviewed; seconds)",
            "TestRuntimeManifest": "parses runtime manifests (not reviewed; seconds)",
            "TestPackageBuilderPythonProbe": "compiles the package builder's Python probe (not reviewed; "
                                             "seconds)",
            "TestObjectCacheSeed": "keys a real gcc preprocess and checks the object-cache seed and the "
                                   "player build's job share (not reviewed; seconds)",
            "Refusal": "not a test case: the result holder of the module's assert_refuses helper",
        },
        drop={},
        document_drop={
            "TestPlayerPackageRoute": (
                ("enumerate", "imported:import_fixtures", "imported:nk_cli", "imported:nk_powershell",
                 "imported:prxload", "imported:scratch_dir", "imported:test_build_truth",
                 "imported:test_disc_expand", "imported:test_iso_parity", "imported:test_psp_decrypt",
                 "parse", "process"),
                "builds the player, the package harness and the state validator with make, and builds and "
                "runs title packages from synthetic discs through nk_cli; the build reads src/, mk/ and the "
                "Makefile, the package step reads NOTICE.md, CREDITS.md, the third-party files "
                "assets/third_party_components.json lists and staged PROVENANCE.md files, none a prose "
                "document; its problem report stubs the doctor (the one tool that reads README.md and "
                "CONTRIBUTING.md); the modules the reads detector does not follow (nk_core's package_cache, "
                "prereq_fetcher, report_bundle and iso_inspect, the showcase fixture, the display-smoke "
                "generator) open no prose document"),
        },
    ),
}

#: Calls that list a directory or a tree.
_ENUMERATING_CALLS = frozenset({"glob", "iglob", "rglob", "iterdir", "walk", "listdir", "scandir"})
#: ``subprocess`` and ``os`` calls that start a process.
_PROCESS_CALLS = frozenset({
    "run", "Popen", "call", "check_call", "check_output", "getoutput", "getstatusoutput",
    "system", "popen", "startfile", "execv", "execve", "execvp", "execvpe", "execl", "execle",
    "execlp", "execlpe", "spawnv", "spawnve", "spawnvp", "spawnvpe", "spawnl", "spawnle",
    "spawnlp", "spawnlpe", "posix_spawn", "posix_spawnp", "create_subprocess_exec",
    "create_subprocess_shell",
})
#: Modules whose calls parse a file (a manifest or an inventory can list sources).
_PARSING_MODULES = frozenset({"json", "tomllib", "tomli", "csv", "configparser", "plistlib", "yaml"})


@lru_cache(maxsize=64)
def _module_run_time_reads(module_path: Path, text: str) -> dict[str, frozenset[str]]:
    """For each top-level class of a test module, the kinds of run-time read it can reach.

    ``enumerate``: a directory or tree listing (``glob``, ``rglob``, ``iterdir``, ``os.walk``,
    ``listdir``, ``scandir``) or a ``git ls-files``.  ``process``: a started process
    (``subprocess``, ``os.system`` and kin).  ``parse``: a parsed data file (``json``,
    ``tomllib``, ``csv`` and kin).  ``imported:<name>``: a call into the project module
    ``tools/<name>.py``, whose own reads are not followed.  A class reaches its own body
    (decorators and bases included) and, to a fixed point, every module-level function, class
    and assignment it names.

    It cannot see what a started process or an imported module reads, a call made through a
    name bound at run time (``getattr``, a callable passed in from elsewhere), or a module
    imported inside a function; ``NarrowableModule`` reviews record why those reads are safe."""
    tree = ast.parse(text, filename=str(module_path))
    local_modules = {path.stem for path in module_path.parent.glob("*.py")}
    imported: dict[str, str] = {}
    process_names: set[str] = set()
    enumerating_names: set[str] = set()
    parsing_names: set[str] = set()
    for node in tree.body:
        if isinstance(node, ast.Import):
            for alias in node.names:
                top = alias.name.split(".")[-1] if alias.name.startswith("tools.") else alias.name
                if top in local_modules:
                    imported[alias.asname or alias.name.split(".")[0]] = top
        elif isinstance(node, ast.ImportFrom) and node.module:
            source = node.module.split(".")[-1]
            for alias in node.names:
                bound = alias.asname or alias.name
                if node.level or source in local_modules or node.module.startswith("tools"):
                    imported[bound] = source if source in local_modules else alias.name
                if source in {"subprocess", "asyncio"} and alias.name in _PROCESS_CALLS:
                    process_names.add(bound)
                if source in {"glob", "os"} and alias.name in _ENUMERATING_CALLS:
                    enumerating_names.add(bound)
                if source in _PARSING_MODULES:
                    parsing_names.add(bound)
    definitions: dict[str, list[ast.AST]] = {}
    for node in tree.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
            definitions.setdefault(node.name, []).append(node)
        elif isinstance(node, (ast.Assign, ast.AnnAssign, ast.AugAssign)):
            targets = node.targets if isinstance(node, ast.Assign) else [node.target]
            for target in targets:
                for name in ast.walk(target):
                    if isinstance(name, ast.Name):
                        definitions.setdefault(name.id, []).append(node)

    def kinds_of(node: ast.AST) -> set[str]:
        found: set[str] = set()
        for child in ast.walk(node):
            if isinstance(child, ast.Constant) and isinstance(child.value, str) and "ls-files" in child.value:
                found.add("enumerate")
            if isinstance(child, ast.Name) and child.id in imported:
                found.add(f"imported:{imported[child.id]}")
            if not isinstance(child, ast.Call):
                continue
            func = child.func
            if isinstance(func, ast.Name):
                if func.id in process_names:
                    found.add("process")
                if func.id in enumerating_names:
                    found.add("enumerate")
                if func.id in parsing_names:
                    found.add("parse")
            elif isinstance(func, ast.Attribute):
                owner = func.value.id if isinstance(func.value, ast.Name) else None
                if func.attr in _ENUMERATING_CALLS:
                    found.add("enumerate")
                if owner in {"subprocess", "os", "asyncio"} and func.attr in _PROCESS_CALLS:
                    found.add("process")
                if owner in _PARSING_MODULES:
                    found.add("parse")
        return found

    result: dict[str, frozenset[str]] = {}
    for node in tree.body:
        if not isinstance(node, ast.ClassDef):
            continue
        reached: list[ast.AST] = [node]
        seen_names: set[str] = {node.name}
        kinds: set[str] = set()
        while reached:
            current = reached.pop()
            kinds |= kinds_of(current)
            for child in ast.walk(current):
                if isinstance(child, ast.Name) and child.id not in seen_names and child.id in definitions:
                    seen_names.add(child.id)
                    reached.extend(definitions[child.id])
        result[node.name] = frozenset(kinds)
    return result


def _droppable_classes(module_name: str, module_path: Path, text: str, targets: set[str]) -> frozenset[str]:
    """The classes of *module_name* its ``NARROWABLE_MODULES`` review lets narrowing leave
    out of a change to *targets*: each one listed under ``drop`` whose run-time reads are
    still exactly the reviewed ones, less those that start a process when a target is one of
    the ``MAKE_PARSE_SOURCES``.  Empty for a module that is not listed."""
    review = NARROWABLE_MODULES.get(module_name)
    if review is None:
        return frozenset()
    reads = _module_run_time_reads(module_path, text)
    parse_source_changed = bool(targets & MAKE_PARSE_SOURCES)
    return frozenset(
        name for name, (reviewed, _why) in review.drop.items()
        if name in reads and reads[name] == frozenset(reviewed)
        and not (parse_source_changed and "process" in reviewed)
    )


def _narrowed_classes(module_name: str, module_path: Path, text: str, scopes: dict[str, frozenset[str]],
                      targets: set[str], *, droppable: frozenset[str] | None = None,
                      require_reader: bool = True) -> tuple[str, ...] | None:
    """The test classes of one module that must run for a change to *targets*, or ``None``
    when only the whole module is safe.

    Only a module listed in ``NARROWABLE_MODULES`` is narrowed, and only its classes the
    review lets it drop (``_droppable_classes``) can be left out: every other class runs.  A
    droppable class still runs when its own body references a target, when it subclasses a
    class that runs, or when its body names one (a helper it calls); that closure is followed
    to a fixed point.  The whole module runs when a target is referenced at module scope, when
    anything at module scope names a class that runs (a module-level helper, ``load_tests``, a
    ``del``), or when such a class is not provably a ``unittest.TestCase`` from this module's
    own bases (a mixin, or a base imported from elsewhere), since naming it alone could leave
    tests out.

    *droppable*, when given, replaces the source review's ``_droppable_classes`` (a document
    change passes ``_document_droppable_classes``).  Without *require_reader* the module is
    narrowed even when no class names a target (a module selected for a name in a comment): every
    class the review does not let it drop still runs, and when none is left it runs whole."""
    if droppable is None:
        droppable = _droppable_classes(module_name, module_path, text, targets)
    if not droppable or "def load_tests(" in text:
        return None
    if scopes.get(MODULE_SCOPE, frozenset()) & targets:
        return None
    selected = {scope for scope, found in scopes.items() if scope != MODULE_SCOPE and found & targets}
    if not selected and require_reader:
        return None
    tree = ast.parse(text, filename=str(module_path))
    classes = {node.name: node for node in tree.body if isinstance(node, ast.ClassDef)}

    def is_testcase(name: str, seen: frozenset[str] = frozenset()) -> bool:
        if name in seen:
            return False
        for base in classes[name].bases:
            spelled = ast.unparse(base)
            if _TESTCASE_BASES.search(spelled):
                return True
            if spelled in classes and is_testcase(spelled, seen | {name}):
                return True
        return False

    selected |= {name for name in classes if name not in droppable and is_testcase(name)}
    names = {
        name: {n.id for n in ast.walk(node) if isinstance(n, ast.Name)} - {name}
        for name, node in classes.items()
    }
    changed = True
    while changed:
        changed = False
        for name, named in names.items():
            if name not in selected and named & selected:
                selected.add(name)
                changed = True
    for node in tree.body:
        if isinstance(node, ast.ClassDef):
            continue
        if any(isinstance(n, ast.Name) and n.id in selected for n in ast.walk(node)):
            return None
    if not selected or not all(is_testcase(name) for name in selected):
        return None
    if selected >= {name for name in classes if is_testcase(name)}:
        return None
    return tuple(sorted(selected))


def _document_droppable_classes(module_name: str, module_path: Path, text: str) -> frozenset[str]:
    """The classes of *module_name* its review's ``document_drop`` lets a change to prose
    documents leave out: each one whose run-time reads are still exactly the reviewed ones.
    Empty for a module that is not listed or has no ``document_drop``."""
    review = NARROWABLE_MODULES.get(module_name)
    if review is None or not review.document_drop:
        return frozenset()
    reads = _module_run_time_reads(module_path, text)
    return frozenset(
        name for name, (reviewed, _why) in review.document_drop.items()
        if name in reads and reads[name] == frozenset(reviewed)
    )


@lru_cache(maxsize=512)
def _module_document_scopes(module_path: Path, text: str, names: frozenset[str]) -> dict[str, frozenset[str]]:
    """The document file *names* each scope of a test module names in its code, keyed as
    ``_module_source_scopes`` keys them (a top-level class, or ``MODULE_SCOPE``).  A name counts
    when a string or bytes literal outside a docstring names it whole (``ci_paths._names_file``);
    a comment or docstring cannot open a file, so it does not."""
    tree = ast.parse(text, filename=str(module_path))
    docs = _docstring_node_ids(tree)
    scopes: dict[str, set[str]] = {MODULE_SCOPE: set()}
    for statement in tree.body:
        scope = statement.name if isinstance(statement, ast.ClassDef) else MODULE_SCOPE
        found = scopes.setdefault(scope, set())
        for node in ast.walk(statement):
            if not isinstance(node, ast.Constant) or id(node) in docs:
                continue
            value = node.value
            if isinstance(value, bytes):
                value = value.decode("utf-8", errors="replace")
            if isinstance(value, str):
                found.update(name for name in names if ci_paths._names_file(value.replace("\\", "/"), name))
    return {scope: frozenset(found) for scope, found in scopes.items()}


#: One ``glob`` or ``rglob`` of a checkout folder: ``(directory, pattern, recursive)``.
_Scan = tuple[str, str, bool]
_Declared = Mapping[str, Mapping[str, tuple[_Scan, ...]]]

#: The folders an expression can name, with the reason there may be others ("" when these are all).  A folder of
#: the checkout starts with "/" ("/" is its root, "/src/rt"), text that a path is built from does not ("rt"), and
#: ``_ELSEWHERE`` is any folder outside the checkout, such as a temporary one.
_Folders = tuple[frozenset[str], str]
_ELSEWHERE = "<elsewhere>"
_NONE: frozenset[str] = frozenset()

#: Names another module gives the checkout's root (``hle_sources.ROOT``, ``from x import ROOT``).
_ROOT_NAMES = frozenset({"ROOT", "REPO_ROOT"})

#: Calls, by the name they are imported under, that make a folder of their own, join path parts, or hand back the
#: folder they are given.
_NEW_FOLDER_CALLS = frozenset({"tempfile.mkdtemp", "tempfile.TemporaryDirectory", "scratch_dir.TemporaryDirectory"})
_JOIN_CALLS = frozenset({"pathlib.Path", "os.path.join"})
_SAME_FOLDER_CALLS = frozenset({"str", "os.path.abspath"})
#: Methods that hand back the folder they are called on, and ones that enter the context manager they are given.
_SAME_FOLDER_METHODS = frozenset({"resolve", "absolute"})
_ENTER_METHODS = frozenset({"enterContext", "enterClassContext", "enter_context"})
_GLOB_MODULE = "the glob module takes the folder in its pattern"


@dataclass(eq=False)
class _Scope:
    """A module, class, function, comprehension or ``for`` body.  *unit* is the top-level function or class it
    lies in, ``""`` for code that importing the module runs."""

    kind: str
    outer: _Scope | None
    unit: str = ""
    names: dict[str, list[_Binding]] = field(default_factory=dict)


@dataclass(frozen=True, eq=False)
class _Binding:
    """One way a name is bound: to the expression *value*, read in *scope*, or with *each* to every element of
    it (a loop target); to the import *origin*; or, for any other form, only the reason *why* it is not followed."""

    scope: _Scope
    value: ast.expr | None = None
    each: bool = False
    origin: str = ""
    why: str = ""


def _joined(folder: str, part: str) -> str:
    """``folder / part``: a part that is a folder of its own starts again from there."""
    if part == _ELSEWHERE or part.startswith("/"):
        return part
    return _ELSEWHERE if folder == _ELSEWHERE else posixpath.normpath(posixpath.join(folder, part))


def _parent_of(folder: str) -> str:
    return _ELSEWHERE if folder == _ELSEWHERE else posixpath.normpath(posixpath.dirname(folder))


def _shown(node: ast.AST) -> str:
    text = " ".join(ast.unparse(node).split())
    return text if len(text) <= 70 else text[:67] + "..."


def _tracked_folders(command: ast.List | ast.Tuple) -> set[str]:
    """The folders a written ``git ls-files`` command lists: each ``src/`` or ``tests/native/`` folder it
    names, or that lies in one it names (``["git", "ls-files", "--", "src", "tests"]``).  A command that names
    no path lists the whole checkout, mostly to count or to filter it, and is not followed."""
    words = [item.value for item in command.elts if isinstance(item, ast.Constant) and isinstance(item.value, str)]
    if "ls-files" not in words:
        return set()
    found: set[str] = set()
    for word in map(_normalise_repo_path, words[words.index("ls-files") + 1:]):
        roots = [top for top in map(_normalise_repo_path, SOURCE_TEST_ROOTS) if (top + "/").startswith(word + "/")]
        found.update(roots if word and roots else [word] if word.startswith(SOURCE_TEST_ROOTS) else [])
    return found


class _FolderReader:
    """Works out, from the text of one ``tools/`` module alone, which folder each of its globs lists.

    It is closed on purpose (#3934, #4228): a name stands for every value the module binds it to, only the
    forms written out here are followed, and everything else carries the reason why it is not.  A form
    nobody thought of is therefore named, never passed over."""

    def __init__(self, tree: ast.Module) -> None:
        self.module = _Scope("module", None)
        #: What ``self.<name>`` can be: every binding of an attribute or a class-level name in the module.
        self._attributes: dict[str, list[_Binding]] = {}
        self._known: dict[tuple[int, str], _Folders] = {}
        self._asked: set[tuple[int, str]] = set()
        self._followed: set[ast.expr] = set()
        self.globs: list[tuple[ast.Attribute, _Scope]] = []
        self.calls: dict[ast.expr, ast.Call] = {}
        self.called: list[tuple[ast.Name, _Scope]] = []
        #: ``(line, owner, glob, why, pattern)`` of what lists a folder without a ``.glob`` to follow.
        self.unreadable: list[tuple[int, str, str, str, str]] = []
        #: The source folders that a written ``git ls-files`` command names.
        self.tracked: set[str] = set()
        self._reads: list[tuple[ast.Attribute, _Scope]] = []
        self._imports: set[str] = set()
        self._read(tree)

    def _bind(self, target: ast.expr | str, scope: _Scope, binding: _Binding) -> None:
        """Record *binding* for a name or an attribute; what is inside any other target stays unfollowed."""
        if isinstance(target, ast.Attribute):
            self._attributes.setdefault(target.attr, []).append(binding)
        elif isinstance(target, (ast.Name, str)):
            name = target if isinstance(target, str) else target.id
            while scope.kind == "loop" and scope.outer is not None:
                if name in scope.names:  # the loop's own name, bound again in its body
                    scope.names[name].append(binding)
                scope = scope.outer
            scope.names.setdefault(name, []).append(binding)
            if scope.kind == "class":
                self._attributes.setdefault(name, []).append(binding)
        if isinstance(target, (ast.Name, ast.Attribute)):
            self._followed.add(target)

    def _read(self, tree: ast.Module) -> None:
        """One pass over the module: what binds each name, every glob, and the calls and attributes."""
        pending: list[tuple[ast.AST, _Scope]] = [(tree, self.module)]
        while pending:
            node, scope = pending.pop()
            inner = scope
            match node:
                case ast.Name():
                    if isinstance(node.ctx, ast.Store) and node not in self._followed:
                        self._bind(node, scope, _Binding(scope, why="bound in a way that is not followed"))
                    continue
                case ast.Attribute():
                    if isinstance(node.ctx, ast.Store):
                        if node not in self._followed:
                            self._bind(node, scope, _Binding(scope, why="bound in a way that is not followed"))
                    elif node.attr in {"glob", "rglob"}:
                        self.globs.append((node, scope))
                    else:
                        self._reads.append((node, scope))
                case ast.Call(func=called):
                    self.calls[called] = node
                    if isinstance(called, ast.Name):
                        self.called.append((called, scope))
                    if any(isinstance(arg, ast.Constant) and arg.value in {"glob", "rglob"} for arg in node.args):
                        self.unreadable.append(
                            (node.lineno, ast.unparse(node), _shown(node), "it takes the method by its name", "*"))
                case ast.List() | ast.Tuple():
                    self.tracked |= _tracked_folders(node)
                case ast.Assign():
                    for target in node.targets:
                        self._bind(target, scope, _Binding(scope, node.value))
                case ast.AnnAssign():
                    if node.value is None:
                        self._followed.add(node.target)  # a declaration binds nothing
                    else:
                        self._bind(node.target, scope, _Binding(scope, node.value))
                        if scope.kind == "class":
                            self._bind(node.target, scope, _Binding(scope, why="a field its constructor can set"))
                case ast.NamedExpr():
                    own = scope
                    while own.kind == "comprehension" and own.outer is not None:
                        own = own.outer
                    self._bind(node.target, own, _Binding(scope, node.value))
                case ast.For() | ast.AsyncFor():
                    element = _Binding(scope, node.iter, each=True)
                    self._bind(node.target, scope, element)
                    if isinstance(node.target, ast.Name):
                        # In its body the name is an element of this sequence, whatever another loop makes it.
                        inner = _Scope("loop", scope, scope.unit, {node.target.id: [element]})
                        pending.append((node.iter, scope))
                        pending.extend((part, inner) for part in [*node.body, *node.orelse])
                        continue
                case ast.With() | ast.AsyncWith():
                    # Of the forms ``folders`` follows, only a temporary folder is a context manager.
                    for item in node.items:
                        if item.optional_vars is not None:
                            self._bind(item.optional_vars, scope, _Binding(scope, item.context_expr))
                case ast.ListComp() | ast.SetComp() | ast.DictComp() | ast.GeneratorExp():
                    inner = _Scope("comprehension", scope, scope.unit)
                    first = node.generators[0]  # its sequence is read outside the comprehension
                    for generator in node.generators:
                        self._bind(generator.target, inner,
                                   _Binding(scope if generator is first else inner, generator.iter, each=True))
                    pending.append((first.iter, scope))
                    inside = {*ast.iter_child_nodes(node), *ast.iter_child_nodes(first)} - {first, first.iter}
                    pending.extend((part, inner) for part in inside)
                    continue
                case ast.FunctionDef() | ast.AsyncFunctionDef() | ast.Lambda():
                    inner = self._read_function(node, scope)
                    outside_body = [*getattr(node, "decorator_list", []), *node.args.defaults, *node.args.kw_defaults]
                    pending.extend((part, scope) for part in outside_body if part is not None)
                    body = [node.body] if isinstance(node, ast.Lambda) else node.body
                    pending.extend((part, inner) for part in body)
                    continue
                case ast.ClassDef():
                    self._bind(node.name, scope, _Binding(scope, why="a class"))
                    inner = _Scope("class", scope, scope.unit or f"class {node.name}")
                    pending.extend((part, scope) for part in [*node.decorator_list, *node.bases, *node.keywords])
                    pending.extend((part, inner) for part in node.body)
                    continue
                case ast.Import() | ast.ImportFrom():
                    self._read_import(node, scope)
                case ast.ExceptHandler(name=str(name)) | ast.MatchAs(name=str(name)) | ast.MatchStar(name=str(name)) | (
                        ast.MatchMapping(rest=str(name))):
                    self._bind(name, scope, _Binding(scope, why="bound in a way that is not followed"))
                case ast.Global() | ast.Nonlocal():
                    here: _Scope | None = scope
                    while here is not None:
                        for name in node.names:
                            here.names.setdefault(name, []).append(_Binding(here, why="set from another function"))
                        here = here.outer
            pending.extend((child, inner) for child in ast.iter_child_nodes(node))

    def _read_function(self, node: ast.FunctionDef | ast.AsyncFunctionDef | ast.Lambda, scope: _Scope) -> _Scope:
        """Bind a function's name and its parameters: a parameter is its default and whatever a caller passes."""
        unit = scope.unit
        if not isinstance(node, ast.Lambda):
            self._bind(node.name, scope, _Binding(scope, why="a function"))
            unit = unit or node.name
        outer = scope
        while outer.kind == "loop" and outer.outer is not None:
            outer = outer.outer  # a function reads a loop's name when it is called, not when it is made
        inner = _Scope("function", outer, unit)
        args = node.args
        positional = [*args.posonlyargs, *args.args]
        for arg in [*positional, *args.kwonlyargs, args.vararg, args.kwarg]:
            if arg is not None:
                self._bind(arg.arg, inner, _Binding(scope, why="a parameter"))
        defaults = [*zip(positional[len(positional) - len(args.defaults):], args.defaults, strict=True),
                    *zip(args.kwonlyargs, args.kw_defaults, strict=True)]
        for arg, default in defaults:
            if default is not None:
                self._bind(arg.arg, inner, _Binding(scope, default))
        return inner

    def _read_import(self, node: ast.Import | ast.ImportFrom, scope: _Scope) -> None:
        if isinstance(node, ast.ImportFrom) and node.module == "glob":
            self.unreadable.append((node.lineno, "glob", _shown(node), _GLOB_MODULE, "*"))
        for alias in node.names:
            if isinstance(node, ast.Import):
                origin = alias.name if alias.asname else alias.name.partition(".")[0]
                name, full = alias.asname or origin, alias.name
            else:
                name, origin = alias.asname or alias.name, f"{node.module or ''}.{alias.name}"
                full = origin
            self._imports.add(full.removeprefix("tools."))
            self._bind(name, scope, _Binding(scope, origin=origin.removeprefix("tools.")))

    def _bound(self, name: str, scope: _Scope) -> tuple[_Scope, list[_Binding]]:
        """The scope that binds *name* as seen from *scope*, with its bindings: none for a builtin.  A class's
        names are seen from its own body only, and ``import *`` can bind any name."""
        here: _Scope | None = scope
        in_body = True
        while here is not None:
            if name in here.names and (in_body or here.kind != "class"):
                return here, here.names[name] + self.module.names.get("*", [])
            in_body = in_body and here.kind == "loop"
            here = here.outer
        return self.module, self.module.names.get("*", [])

    def origin(self, node: ast.expr, scope: _Scope) -> str:
        """The dotted name an expression is imported or built in under (``pathlib.Path``, ``str``), without a
        leading ``tools.``, or "" for anything this module binds itself."""
        if isinstance(node, ast.Attribute):
            base = self.origin(node.value, scope)
            return f"{base}.{node.attr}".removeprefix("tools.") if base else ""
        if not isinstance(node, ast.Name):
            return ""
        origins = {binding.origin for binding in self._bound(node.id, scope)[1]} or {node.id}
        return origins.pop() if len(origins) == 1 else ""

    def uses(self) -> set[str]:
        """The dotted names this module imports, and those it reads from what it imports."""
        return self._imports | {origin for node, scope in self._reads if (origin := self.origin(node, scope))}

    def _any_of(self, key: tuple[int, str], label: str, bindings: list[_Binding]) -> _Folders:
        """What all *bindings* of one name give it.  A name bound from itself (``tmp = Path(tmp)``) adds a mark of
        its own there, which ``_join`` and ``_up`` refuse and which is dropped here."""
        mark = f"\0{key}"
        if key in self._known:
            return self._known[key]
        if key in self._asked:
            return frozenset({mark}), ""
        self._asked.add(key)
        folders: set[str] = set()
        why = "" if bindings else f"{label} is not bound in this module"
        for binding in bindings:
            more, reason = self._bound_to(binding)
            folders |= more
            why = why or (f"{label} is {binding.why}" if binding.why else reason)
        self._asked.discard(key)
        folders.discard(mark)
        found = (frozenset(folders), why)
        if not any(folder.startswith("\0") for folder in folders):
            self._known[key] = found
        return found

    def _bound_to(self, binding: _Binding) -> _Folders:
        if binding.origin:
            if binding.origin.rpartition(".")[2] in _ROOT_NAMES:
                return frozenset({"/"}), ""
            return _NONE, _GLOB_MODULE if binding.origin == "glob" else f"{binding.origin} comes from another module"
        if binding.value is None:
            return _NONE, binding.why
        if not binding.each:
            return self.folders(binding.value, binding.scope)
        elements = self._elements(binding.value, binding.scope)
        if elements is None:
            return _NONE, f"a loop over {_shown(binding.value)}, which is not a tuple written out"
        found = [self.folders(element, scope) for element, scope in elements]
        return _NONE.union(*(folders for folders, _why in found)), next((why for _folders, why in found if why), "")

    def _elements(self, node: ast.expr, scope: _Scope) -> list[tuple[ast.expr, _Scope]] | None:
        """The elements of a sequence written where it is looped over, or of a name bound only to written tuples.
        A named list, set or dict can be filled in place through any alias of it (#4228), so it has none."""
        if isinstance(node, (ast.Tuple, ast.List, ast.Set)):
            return None if any(isinstance(item, ast.Starred) for item in node.elts) else [
                (item, scope) for item in node.elts]
        if not isinstance(node, ast.Name):
            return None
        elements: list[tuple[ast.expr, _Scope]] = []
        for binding in (bindings := self._bound(node.id, scope)[1]):
            written = self._elements(binding.value, binding.scope) if isinstance(binding.value, ast.Tuple) else None
            if written is None or binding.each:
                return None
            elements += written
        return elements if bindings else None

    def _join(self, parts: list[ast.expr], scope: _Scope) -> _Folders:
        folders, why = frozenset({"."}), ""
        for part in parts:
            more, reason = self.folders(part, scope)
            if len(parts) > 1 and any(folder.startswith("\0") for folder in folders | more):
                return _NONE, f"{_shown(part)} is built from itself"
            folders = frozenset(_joined(folder, item) for folder in folders for item in more)
            why = why or reason
        return folders, why

    def _up(self, node: ast.expr, scope: _Scope, steps: int = 1) -> _Folders:
        folders, why = self.folders(node, scope)
        if any(folder.startswith("\0") for folder in folders):
            return _NONE, f"{_shown(node)} is built from itself"
        for _ in range(steps):
            folders = frozenset(map(_parent_of, folders))
        return folders, why

    def folders(self, node: ast.expr, scope: _Scope) -> _Folders:
        """The folders *node* can name when it is read in *scope*."""
        match node:
            case ast.Constant(value=str(text)):
                text = text.replace("\\", "/")
                absolute = text.startswith("/") or re.match(r"[A-Za-z]:", text)
                return frozenset({_ELSEWHERE if absolute else posixpath.normpath(text)}), ""
            case ast.Name(id="__file__"):
                return frozenset({"/tools/__file__"}), ""
            case ast.Name(id=name):
                where, bindings = self._bound(name, scope)
                return self._any_of((id(where), name), name, bindings)
            case ast.BinOp(op=ast.Div()):
                return self._join([node.left, node.right], scope)
            case ast.Subscript(value=ast.Attribute(value=path, attr="parents"), slice=ast.Constant(value=int(index))):
                return self._up(path, scope, index + 1)
            case ast.Attribute(value=owner, attr=name):
                if origin := self.origin(node, scope):
                    return (frozenset({"/"}), "") if name in _ROOT_NAMES else (
                        _NONE, f"{origin} comes from another module")
                if isinstance(owner, ast.Name) and owner.id in {"self", "cls"}:
                    return self._any_of((0, name), f"{owner.id}.{name}", self._attributes.get(name, []))
                if name == "parent":
                    return self._up(owner, scope)
                if name == "name" and (made := self.folders(owner, scope))[0] <= {_ELSEWHERE}:
                    return made  # a TemporaryDirectory's own folder
            case ast.Call(func=called, args=args, keywords=keywords):
                origin = self.origin(called, scope)
                if origin in _NEW_FOLDER_CALLS:
                    return frozenset({_ELSEWHERE}), ""
                if keywords or any(isinstance(arg, ast.Starred) for arg in args):
                    pass
                elif origin in _JOIN_CALLS:
                    return self._join(args, scope)
                elif len(args) == 1 and origin in _SAME_FOLDER_CALLS:
                    return self.folders(args[0], scope)
                elif len(args) == 1 and origin == "os.path.dirname":
                    return self._up(args[0], scope)
                elif isinstance(called, ast.Attribute) and not origin:
                    if called.attr == "joinpath":
                        return self._join([called.value, *args], scope)
                    if called.attr in _SAME_FOLDER_METHODS and not args:
                        return self.folders(called.value, scope)
                    if called.attr in _ENTER_METHODS and len(args) == 1:
                        return self.folders(args[0], scope)
        return _NONE, f"{_shown(node)} is not followed"


#: The folders under ``SOURCE_TEST_ROOTS`` as checkout folders: ``/src`` and ``/tests/native``.
_SOURCE_FOLDERS = tuple("/" + _normalise_repo_path(top) for top in SOURCE_TEST_ROOTS)


def _lies_in(folder: str, top: str) -> bool:
    return top == "/" or folder == top or folder.startswith(top + "/")


def _declared_for(module: str, declared: _Declared) -> Mapping[str, tuple[_Scan, ...]]:
    """What *declared* (``TREE_READER_DECLARED_SCANS``) says of the globs of ``tools.test_x``."""
    return declared.get(module.removeprefix("tools.test_"), {})


def _source_scans(folder: str, pattern: str, recursive: bool) -> frozenset[_Scan]:
    """What a glob of the checkout folder *folder* lists of the source trees: the folder itself when it lies in
    one, and from a folder above them (the root, ``tests``) each tree that the pattern can reach."""
    first, _, rest = pattern.partition("/")
    if rest and not recursive and not any(sign in first for sign in "*?["):
        return _source_scans(_joined(folder, first), rest, False)  # ROOT.glob("src/rt/*.c")
    if any(_lies_in(folder, top) for top in _SOURCE_FOLDERS):
        return frozenset({(folder[1:], pattern, recursive)})
    if not (recursive or rest or first == "**"):
        return frozenset()  # only the folder's own entries
    return frozenset((top[1:], pattern.rpartition("/")[2], True) for top in _SOURCE_FOLDERS if _lies_in(top, folder))


@dataclass(frozen=True)
class _ModuleFacts:
    """What ``_FolderReader`` finds in one ``tools/`` module; it depends on the module's text alone.

    *listed*: ``(unit, folder, pattern, recursive)`` of each glob that can reach a source tree, with ``*`` for a
    pattern the module computes.  *unfollowed*: ``(line, owner, glob, why, pattern)`` of each glob that may list
    a folder the reader cannot tell, with ``*`` for each computed part of the pattern.  *uses*: the names it imports or
    reads from other modules (``hle_sources.unlisted_hle_files``).  *calls*: ``(unit, function)`` for each call
    of one of its own functions."""

    listed: tuple[tuple[str, str, str, bool], ...]
    unfollowed: tuple[tuple[int, str, str, str, str], ...]
    uses: tuple[str, ...]
    calls: tuple[tuple[str, str], ...]


def _module_facts(text: str, name: str) -> _ModuleFacts:
    """Read one module; *name* only names it in a syntax error."""
    reader = _FolderReader(ast.parse(text, filename=name))
    listed: set[tuple[str, str, str, bool]] = set()
    unfollowed: set[tuple[int, str, str, str, str]] = set(reader.unreadable)
    for node, scope in reader.globs:
        call = reader.calls.get(node)
        first = call.args[0] if call is not None and call.args else None
        written = first.value.replace("\\", "/") if (
            isinstance(first, ast.Constant) and isinstance(first.value, str)) else None
        recursive = node.attr == "rglob"
        folders, why = reader.folders(node.value, scope)
        for folder in folders - {_ELSEWHERE}:
            folder = _joined("/", folder)  # a relative path starts at the checkout
            above = any(_lies_in(top, folder) for top in _SOURCE_FOLDERS)
            if written is None and not recursive and above and folder not in _SOURCE_FOLDERS:
                why = why or "its pattern is computed"
            elif _source_scans(folder, written or "*", recursive):
                listed.add((scope.unit, folder, written or "*", recursive))
        if why:
            parts = first.values if isinstance(first, ast.JoinedStr) else [first]
            shape = "".join(str(part.value) if isinstance(part, ast.Constant) else "*" for part in parts)
            unfollowed.add((node.lineno, ast.unparse(node.value), _shown(node if call is None else call), why, shape))
    listed |= {("git ls-files", "/" + folder, "*", True) for folder in reader.tracked}  # not part of a helper's scans
    functions = {name for name, bindings in reader.module.names.items() if any(b.why == "a function" for b in bindings)}
    return _ModuleFacts(
        tuple(sorted(listed)), tuple(sorted(unfollowed)),
        tuple(sorted(use for use in reader.uses() if use.partition(".")[0] not in sys.stdlib_module_names)),
        tuple(sorted({(scope.unit, called.id) for called, scope in reader.called if called.id in functions})))


#: Where ``_FactsStore`` keeps what the drift check read, in the checkout's ignored build folder.
SCAN_FACTS_FILE = "build/contrib-check/tree-scan-facts.json"


class _FactsStore:
    """``_module_facts`` by the SHA-256 of a module's text, kept in *path* between runs, so that the drift check
    reads only the modules that changed.  A file that another version of this module or of Python wrote, or that
    does not read back, is ignored and written anew."""

    def __init__(self, path: Path | None) -> None:
        self._path = path
        self._key = hashlib.sha256(Path(__file__).read_bytes() + sys.version.encode()).hexdigest()
        self._kept: dict[str, list[list[object]]] = {}
        self._facts: dict[str, _ModuleFacts] = {}
        self._read_any = False
        if path is not None:
            with contextlib.suppress(OSError, ValueError, KeyError, TypeError):
                stored = json.loads(path.read_text(encoding="utf-8"))
                if stored["key"] == self._key:
                    self._kept = dict(stored["modules"])

    def facts(self, text: str, name: str) -> _ModuleFacts:
        digest = hashlib.sha256(text.encode("utf-8", "surrogatepass")).hexdigest()
        if digest not in self._facts:
            try:
                kept = self._kept[digest]
                rows = [tuple(tuple(row) if isinstance(row, list) else row for row in part) for part in kept]
                self._facts[digest] = _ModuleFacts(*rows)  # type: ignore[arg-type]
            except (KeyError, TypeError):
                self._facts[digest] = _module_facts(text, name)
                self._read_any = True
        return self._facts[digest]

    def save(self) -> None:
        """Keep the facts of this run's modules, unless the file holds exactly those.  Only the next run's time
        depends on it, so a folder that cannot be written is no failure."""
        if self._path is None or not (self._read_any or self._facts.keys() != self._kept.keys()):
            return
        modules = {digest: dataclasses.astuple(facts) for digest, facts in self._facts.items()}
        with contextlib.suppress(OSError):
            self._path.parent.mkdir(parents=True, exist_ok=True)
            handle, written = tempfile.mkstemp(dir=self._path.parent, prefix=self._path.name)
            try:
                with open(handle, "w", encoding="utf-8") as out:
                    json.dump({"key": self._key, "modules": modules}, out)
                os.replace(written, self._path)
            finally:
                Path(written).unlink(missing_ok=True)


def _lists_folders(text: str) -> bool:
    """Whether ``_FolderReader`` can find a glob or a ``git ls-files`` command in a module's *text*."""
    return "glob" in text or "ls-files" in text


@lru_cache(maxsize=4)
def _tools_module_facts(root: Path) -> dict[str, _ModuleFacts]:
    """The facts of the ``tools/*.py`` modules, by file stem, that list a folder or name a helper that does."""
    texts = {path.stem: path.read_text(encoding="utf-8", errors="replace")
             for path in sorted((root / "tools").glob("*.py")) if path.is_file()}
    store = _FactsStore(root / SCAN_FACTS_FILE if root == ROOT else None)
    facts = {stem: store.facts(text, stem) for stem, text in texts.items() if _lists_folders(text)}
    helpers = [stem for stem, found in facts.items() if found.listed and not stem.startswith("test_")]
    for stem, text in texts.items():
        if stem.startswith("test_") and stem not in facts and any(helper in text for helper in helpers):
            facts[stem] = store.facts(text, stem)
    store.save()
    return facts


def _helper_scans(facts: _ModuleFacts) -> dict[str, frozenset[_Scan]]:
    """The source-tree folders a tools helper lists: under ``""`` when it is imported, and by each of its top-level
    functions, itself or through another of them (``hle_sources.unlisted_hle_files`` globs ``src/rt/hle*.c``)."""
    scans: dict[str, set[_Scan]] = {}
    for unit, folder, pattern, recursive in facts.listed:
        if any(_lies_in(folder, top) for top in _SOURCE_FOLDERS):
            scans.setdefault(unit, set()).add((folder[1:], pattern, recursive))
    changed = True
    while changed:
        changed = False
        for unit, called in facts.calls:
            new = scans.get(called, set()) - scans.get(unit, set())
            if unit and new:
                scans.setdefault(unit, set()).update(new)
                changed = True
    return {unit: frozenset(found) for unit, found in scans.items()}


def tree_reading_modules(
    root: Path | None = None, declared: _Declared | None = None,
) -> dict[str, frozenset[_Scan]]:
    """Every ``tools/test_*.py`` module that lists a ``src/`` or ``tests/native/`` folder of the checkout with
    ``glob`` or ``rglob``, itself or through a tools helper, with the scans it runs (#3609).

    ``_FolderReader`` follows the folders a module writes out; what *declared* (``TREE_READER_DECLARED_SCANS`` for
    this checkout, none for another *root*) says of its other globs is added, and ``unfollowed_globs`` names
    those that it says nothing of.  A folder that a written ``git ls-files`` command names counts as listed.
    A folder the checkout does not have is left out.

    Not seen, and not named: ``iterdir``, ``walk``, ``os.walk`` and ``os.listdir``; a name or attribute that is
    set by its text (``setattr``, ``mock.patch``, ``globals()``) or from another module; a test module that this one
    imports; and in a tools helper a folder that its caller hands it, a method of a class, another helper it calls,
    and a glob of the whole checkout.  This only checks ``TREE_READER_TESTS`` and ``TREE_READER_HOSTED_ONLY``
    (``tree_reader_drift``); it selects nothing."""
    active_root = ROOT if root is None else root
    if declared is None:
        declared = TREE_READER_DECLARED_SCANS if root is None else {}
    facts = _tools_module_facts(active_root)
    helpers = {stem: _helper_scans(found) for stem, found in facts.items() if not stem.startswith("test_")}
    readers: dict[str, frozenset[_Scan]] = {}
    for stem, found in facts.items():
        if not stem.startswith("test_"):
            continue
        scans = {scan for _unit, folder, pattern, recursive in found.listed
                 for scan in _source_scans(folder, pattern, recursive)}
        for use in found.uses:
            helper, _, name = use.partition(".")
            if helper in helpers:
                scans |= helpers[helper].get("", frozenset()) | helpers[helper].get(name, frozenset())
        scans = {scan for scan in scans if (active_root / scan[0]).is_dir()}
        scans.update(*_declared_for(f"tools.{stem}", declared).values())
        if scans:
            readers[f"tools.{stem}"] = frozenset(scans)
    return readers


def unfollowed_globs(root: Path | None = None) -> dict[str, list[tuple[str, str]]]:
    """For each ``tools/test_*.py`` module the globs whose folder ``_FolderReader`` cannot tell, as the text before
    ``.glob`` and a description with the reason.  The description is empty for one that cannot list a source tree
    whatever its folder is: its written pattern matches no name below ``src/`` and ``tests/native/``."""
    active_root = ROOT if root is None else root
    names = {name.lower() for path in _existing_source_files(active_root)[0] for name in path.split("/")}
    unfollowed: dict[str, list[tuple[str, str]]] = {}
    for stem, found in _tools_module_facts(active_root).items():
        if not stem.startswith("test_"):
            continue
        for line, owner, glob, why, pattern in found.unfollowed:
            last = pattern.lower().replace("\\", "/").rstrip("/").rpartition("/")[2]
            matches = any(fnmatch.fnmatchcase(name, last) for name in names)
            unfollowed.setdefault(f"tools.{stem}", []).append(
                (owner, f"tools/{stem}.py:{line}: {glob} ({why})" if matches else ""))
    return unfollowed


def _scan_matches(directory: str, pattern: str, recursive: bool, path: str) -> bool:
    """True when ``Path(directory).glob(pattern)`` (``rglob`` when *recursive*) would list *path*."""
    if not path.startswith(directory + "/"):
        return False
    relative = path[len(directory) + 1:]
    if recursive:
        return fnmatch.fnmatchcase(relative, pattern) or fnmatch.fnmatchcase(PurePosixPath(relative).name, pattern)
    if "/" in pattern:
        return fnmatch.fnmatchcase(relative, pattern)
    return "/" not in relative and fnmatch.fnmatchcase(relative, pattern)


def _scan_examples(scan: _Scan) -> list[str]:
    """Paths the scan lists: one in its folder and, for ``rglob``, one in a subfolder."""
    directory, pattern, recursive = scan
    name = re.sub(r"\[[!^][^\]]*\]", "z", pattern)
    name = re.sub(r"\[([^\]])[^\]]*\]", r"\1", name).replace("*", "zz_drift").replace("?", "z")
    return [f"{directory}/{name}"] + ([f"{directory}/zz_sub/{name}"] if recursive else [])


def _tree_reader_key_matches(key: str, path: str) -> bool:
    """A ``TREE_READER_TESTS`` key: ``dir/`` matches every path below it, any other key is a glob over
    one folder."""
    if key.endswith("/"):
        return path.startswith(key)
    folder, _, pattern = key.rpartition("/")
    parent, _, name = path.rpartition("/")
    return parent == folder and fnmatch.fnmatchcase(name, pattern)


def tree_reader_drift(
    root: Path | None = None,
    table: Mapping[str, tuple[str, ...]] | None = None,
    hosted_only: Mapping[str, str] | None = None,
    declared: _Declared | None = None,
) -> list[str]:
    """Where ``TREE_READER_TESTS`` and ``TREE_READER_HOSTED_ONLY`` disagree with ``tree_reading_modules``:
    a tree reader in neither, a reader in the table whose keys miss a folder it lists, an entry that
    no longer reads a tree, and a module in both; and where ``TREE_READER_DECLARED_SCANS`` disagrees with
    ``unfollowed_globs``: a glob it does not name, and an entry for none.  A module in ``TREE_READER_HOSTED_ONLY``
    needs no such entry; one that has it must tell every folder it lists there (``hosted_tree_readers``).  A
    ``tools.test_x.TestClass`` entry names one class of a module in ``TREE_READER_HOSTED_ONLY``; the class must
    exist.  The keys are checked against sample paths, one in each folder a scan lists and, for ``rglob``, one
    in a subfolder, not against every file a pattern matches; a class entry's keys are not checked against its
    module's scans (the module is hosted-only), so ``tools/test_contrib_check.py`` pins what they select."""
    active_root = ROOT if root is None else root
    table = TREE_READER_TESTS if table is None else table
    hosted_only = TREE_READER_HOSTED_ONLY if hosted_only is None else hosted_only
    if declared is None:
        declared = TREE_READER_DECLARED_SCANS if root is None else {}
    readers = tree_reading_modules(active_root, declared)
    entries = {entry for modules in table.values() for entry in modules}
    cheap = {entry for entry in entries if entry.count(".") == 1}
    problems = [f"{module} is in both TREE_READER_TESTS and TREE_READER_HOSTED_ONLY"
                for module in sorted(cheap & hosted_only.keys())]
    for entry in sorted(entries - cheap):
        module, _, class_name = entry.rpartition(".")
        if module not in hosted_only:
            problems.append(f"{entry} runs one class of {module}, which is not in TREE_READER_HOSTED_ONLY")
        module_path = active_root / "tools" / f"{module.removeprefix('tools.')}.py"
        defined = module_path.is_file() and any(
            isinstance(node, ast.ClassDef) and node.name == class_name
            for node in ast.parse(module_path.read_text(encoding="utf-8")).body)
        if not defined:
            problems.append(f"{entry}: tools/{module_path.name} defines no class {class_name}")
    for module, scans in sorted(readers.items()):
        if module in hosted_only:
            told = {scan for listed_there in _declared_for(module, declared).values() for scan in listed_there}
            problems.extend(f"{module} lists {scan} beside what TREE_READER_DECLARED_SCANS tells of it; add it there"
                            for scan in sorted(scans - told) if told)
            continue
        if module not in cheap:
            listed = ", ".join(f"{d} ({'rglob' if r else 'glob'} {p!r})" for d, p, r in sorted(scans))
            problems.append(
                f"{module} reads {listed} but is in neither TREE_READER_TESTS (cheap: selected locally) "
                "nor TREE_READER_HOSTED_ONLY (with its reason and hosted weight)")
            continue
        for scan in sorted(scans):
            for example in _scan_examples(scan):
                if not _scan_matches(*scan, example):
                    problems.append(f"{module}: no example path for {scan}; name it in TREE_READER_TESTS by hand")
                elif not any(module in modules and _tree_reader_key_matches(key, example)
                             for key, modules in table.items()):
                    problems.append(f"{module} lists {example} ({scan}); no TREE_READER_TESTS key selects it there")
    problems.extend(
        f"{module} is listed as a tree reader but no longer globs a src/ or tests/native/ folder"
        for module in sorted(cheap | hosted_only.keys()) if module not in readers)
    unfollowed = unfollowed_globs(active_root)
    for module, globs in sorted(unfollowed.items()):
        known = _declared_for(module, declared)
        problems.extend(
            f"{glob}: write the folder where it is listed, or say what {owner!r} lists in "
            f"TREE_READER_DECLARED_SCANS[{module.removeprefix('tools.test_')!r}]"
            for owner, glob in globs if glob and module not in hosted_only and owner not in known)
    for name, owners in sorted(declared.items()):
        named = {owner for owner, _glob in unfollowed.get(f"tools.test_{name}", [])}
        problems.extend(f"TREE_READER_DECLARED_SCANS says what {owner!r} lists in tools/test_{name}.py, which has no "
                        "such glob of an unclear folder" for owner in owners if owner not in named)
    return problems


def _tree_reader_tests_for_paths(paths: list[str]) -> set[str]:
    """The ``TREE_READER_TESTS`` modules (or single classes) a changed path selects (#3609)."""
    modules: set[str] = set()
    for raw_path in paths:
        path = _normalise_repo_path(raw_path)
        for key, key_modules in TREE_READER_TESTS.items():
            if _tree_reader_key_matches(key, path):
                modules.update(key_modules)
    return modules


def _source_tests_for_paths(paths: list[str], root: Path | None = None) -> set[str]:
    """Select ``tools/test_*.py`` modules that reference changed ``src/`` or ``tests/native/`` files."""
    return set(_source_test_classes(paths, root))


#: An import statement at the start of a line, for text that is not valid Python on its own:
#: ``import a.b as c, d`` or ``from .a import b, c`` (a parenthesised name list may span lines).
#: Python's names have letters that ``\w`` leaves out, so any character past ASCII counts as one.
_IMPORT_LIST = re.compile(
    r"import\b(?:[ \t\f]|\\\n)*((?:\((?:[^()#]|#[^\n]*\n)*\)|\([^)]*\))?(?:\\\n|[^\n#;])*)")
_IMPORT_SOURCE = re.compile(r"from(?:(?:[ \t\f]|\\\n)+|(?=\.))(\.*[\w.\x80-\U0010ffff]*)(?:[ \t\f]|\\\n)*\Z")
_IMPORTED_NAME = re.compile(r"\s*([\w.\x80-\U0010ffff]+|\*)")
_LINE_IMPORT = re.compile(
    r"^[ \t]*(?:from[ \t]+(\.*[\w.]*)[ \t]+import[ \t]+(\([^)]*\)|[^\n#;]+)|import[ \t]+([^\n#;]+))", re.M)
#: The start of a line that opens a comment: a ``#`` outside its quotes.
_COMMENTED = re.compile(r"(?:[^'\"#\\]|\\.|'(?:[^'\\]|\\.)*'|\"(?:[^\"\\]|\\.)*\")*#")


def _imported_names(text: str) -> list[tuple[str, list[str]]]:
    """``(module, names)`` for each import in *text*: ``("", ["a.b", "d"])`` for ``import a.b as c, d``
    and ``(".a", ["b", "c"])`` for ``from .a import b, c``.  Every ``import`` outside a comment
    counts, one in a string too, because a test can hand code to another Python: this quick search
    finds too much rather than too little (a word of a comment inside a list, too), and
    ``_real_imports`` tells the statements apart.  So a line
    that may start inside a string is no comment, and a ``from`` on an earlier line, which can be a
    comment itself, gives the import with and without it."""
    found: list[tuple[str, list[str]]] = []
    at = text.find("import")
    while at >= 0:
        start = line = text.rfind("\n", 0, at) + 1
        while text.endswith("\\\n", 0, start):  # a statement can go on over several lines
            start = text.rfind("\n", 0, start - 1) + 1
        in_comment = start == line and _COMMENTED.match(text, line, at) is not None and not any(
            text.count(quotes, line, at) for quotes in ('"""', "'''"))
        listing = None if in_comment else _IMPORT_LIST.match(text, at)
        if listing is not None:
            names = [name[1] for item in re.split(r"[,;#\n]", re.sub(r"[()\\]|[^\S\n]", " ", listing[1]))
                     if (name := _IMPORTED_NAME.match(item)) is not None]
            source = _IMPORT_SOURCE.search(text, start, at)
            if names or source is not None:  # ``import {name}``: a name that the test fills in
                found.append((source[1] if source is not None else "", names))
                if source is not None and source.start() < line:
                    found.append(("", names))
        at = text.find("import", at + 6)
    return found


def _line_imports(text: str) -> list[tuple[str, list[str]]]:
    """The imports of ``_imported_names`` that start a line, the plain way to use a tool."""
    return [(match[1] or "", [item.split()[0] for item in re.sub(r"[()\\]", " ", match[2] or match[3]).split(",")
                              if item.split()]) for match in _LINE_IMPORT.finditer(text)]


@lru_cache(maxsize=4096)
def _real_imports(text: str) -> tuple[tuple[str, tuple[str, ...]], ...] | None:
    """What ``_imported_names`` gives for the import statements alone, found by Python's parser, or
    None for text that it refuses."""
    try:
        with warnings.catch_warnings():
            warnings.simplefilter("ignore")  # an odd escape in a string
            tree = ast.parse(text)
    except (SyntaxError, ValueError):
        return None
    return tuple(
        ("", tuple(alias.name for alias in node.names)) if isinstance(node, ast.Import)
        else ("." * node.level + (node.module or ""), tuple(alias.name for alias in node.names))
        for node in ast.walk(tree) if isinstance(node, (ast.Import, ast.ImportFrom)))


def _import_targets(tools_dir: Path, module_path: Path, text: str,
                    deleted: frozenset[str] = frozenset(), statements: bool = False,
                    lines: bool = False) -> set[str]:
    """The ``tools/`` Python files *module_path* imports, as strings: ``import x``, ``import pkg.mod``,
    ``from x import y``, ``from pkg import mod`` (a submodule), ``from tools import x`` and the
    relative imports of a package module.  A name that is neither a file under *tools_dir* nor in
    *deleted* (the files a change removed) is left out.  With *statements* an import in a string does
    not count, with *lines* only one that starts a line does."""

    def candidates(parts: list[str], base: Path) -> list[Path]:
        if parts and parts[0] == "tools" and base == tools_dir:
            parts = parts[1:]
        if not parts or not all(part.isidentifier() for part in parts):
            return []
        stem = base.joinpath(*parts)
        return [stem.with_name(stem.name + ".py"), stem / "__init__.py"]

    found: set[Path] = set()
    real = _real_imports(text) if statements else None
    for source, listed in _line_imports(text) if lines else _imported_names(text) if real is None else real:
        if not source:
            for name in listed:
                found.update(candidates(name.split("."), tools_dir))
            continue
        level = len(source) - len(source.lstrip("."))
        base = tools_dir
        if level:
            base = module_path.parent
            for _ in range(level - 1):
                base = base.parent
        parts = [part for part in source[level:].split(".") if part]
        found.update(candidates(parts, base))
        for name in listed:
            found.update(candidates([*parts, name], base))
    own = str(module_path)
    return {str(path) for path in found if str(path) != own and (path.is_file() or str(path) in deleted)}


@lru_cache(maxsize=4096)
def _helper_text(path: str) -> str:
    try:
        return Path(path).read_text(encoding="utf-8")
    except (OSError, UnicodeDecodeError):
        return ""


@lru_cache(maxsize=4)
def _imported_helpers(root: Path, deleted: frozenset[str] = frozenset(), *,
                      lines: bool = False) -> dict[str, frozenset[str]]:
    """For each ``tools/test_*.py`` module, the ``tools/`` Python files it imports, directly or
    through another such file (#4071): ``test_native_gate_stub_link`` links the driver through
    ``codegen_gate``, and ``test_insn_trace`` reaches it through ``psp_oracle.insn_trace``, so the
    sources ``codegen_gate`` compiles are read by both though neither names them.  *lines*: as in
    ``_import_targets``."""

    tools_dir = root / "tools"
    edges: dict[str, set[str]] = {}

    def imports_of(path: str) -> set[str]:
        if path not in edges:
            edges[path] = _import_targets(tools_dir, Path(path), _helper_text(path), deleted, lines=lines)
        return edges[path]

    closures: dict[str, frozenset[str]] = {}
    for module_name, module_path, _text in _test_module_texts(root):
        own = str(module_path)
        seen: set[str] = set()
        pending = list(imports_of(own))
        while pending:
            helper = pending.pop()
            if helper in seen or helper == own:
                continue
            seen.add(helper)
            pending.extend(imports_of(helper))
        closures[module_name] = frozenset(seen)
    return closures


def _helper_source_tests(targets: set[str], root: Path) -> set[str]:
    """The test modules whose imported ``tools/`` helpers (``_imported_helpers``) reference a
    changed ``src/`` or ``tests/native/`` file in *targets*, read as ``_module_source_paths``
    reads a test module.  A helper can serve any class, so such a module runs whole."""

    helpers_by_module = _imported_helpers(root)
    names = {PurePosixPath(target).name for target in targets}
    deleted = _deleted_sources(root, targets)
    # Each helper is read once per call, not once per module that imports it, and parsed only
    # when it names a changed file's name.
    matching = {
        helper for helper in _all_helpers(root)
        if any(name in _helper_text(helper) for name in names) and _helper_source_paths(root, helper, deleted) & targets
    }
    return {
        module_name for module_name, helpers in helpers_by_module.items()
        if module_name not in SOURCE_TEST_EXCLUSIONS and helpers & matching
    }


@lru_cache(maxsize=4)
def _all_helpers(root: Path) -> tuple[str, ...]:
    """Every ``tools/`` file some test module imports (``_imported_helpers``), in a stable order."""

    return tuple(sorted(set().union(*_imported_helpers(root).values())))


@lru_cache(maxsize=4096)
def _helper_source_paths(root: Path, helper: str, deleted: frozenset[str] = frozenset()) -> frozenset[str]:
    """The ``src/`` and ``tests/native/`` files *helper* references, read as
    ``_module_source_paths`` reads a test module."""

    try:
        path = Path(helper)
        if path.name.startswith("test_"):
            scopes = _module_source_scopes(root, path, _helper_text(helper), deleted, as_helper=True)
            return frozenset().union(*scopes.values())
        return _module_source_paths(root, path, _helper_text(helper), deleted)
    except (SyntaxError, ValueError):
        return frozenset()


def _source_targets(paths: list[str]) -> set[str]:
    return {path for path in map(_normalise_repo_path, paths) if path.startswith(SOURCE_TEST_ROOTS)}


def _excluded_module_classes(paths: list[str], root: Path | None = None) -> set[str]:
    """The classes of ``SOURCE_TEST_EXCLUSIONS`` modules that name a changed ``src/`` or ``tests/native/``
    file, as ``tools.test_x.TestClass`` entries, less the ``SAMPLE_PATH_CLASSES``.

    The exclusion is about the module: one class of ``tools.test_production_smoke`` checks
    ``ge_gpu.c`` in a tenth of a second, and leaving it out with the rest hid its failure through
    several reviews.  A name at module scope selects nothing: which class uses it is not known, so
    the run names the module (``modules_left_to_hosted``)."""
    active_root = ROOT if root is None else root
    targets = _source_targets(paths)
    entries: set[str] = set()
    if not targets:
        return entries
    for module_name, module_path, text in _test_module_texts(active_root):
        if module_name not in SOURCE_TEST_EXCLUSIONS:
            continue
        try:
            scopes = _module_source_scopes(active_root, module_path, text)
        except (SyntaxError, ValueError):
            entries.add(module_name)  # it does not parse: its own run fails and names it
            continue
        samples = SAMPLE_PATH_CLASSES.get(module_name, ())
        entries.update(f"{module_name}.{scope}" for scope, found in scopes.items()
                       if scope != MODULE_SCOPE and scope not in samples and found & targets)
    return entries


def _excluded_modules_naming(paths: list[str], root: Path) -> set[str]:
    """The ``SOURCE_TEST_EXCLUSIONS`` modules that name a changed file outside a class."""
    targets = _source_targets(paths)
    found: set[str] = set()
    for module_name, module_path, text in _test_module_texts(root) if targets else ():
        if module_name in SOURCE_TEST_EXCLUSIONS:
            with contextlib.suppress(SyntaxError, ValueError):  # _excluded_module_classes runs such a module
                if _module_source_scopes(root, module_path, text).get(MODULE_SCOPE, frozenset()) & targets:
                    found.add(module_name)
    return found


#: The most measured seconds (``tools/ci_test_weights.json``) of a module that a change selects only
#: through what a source it names includes (``_include_reader_tests``).  At 2 s that is no module for
#: the median file under ``src/``, 2 modules and 2 s for one in ten, 18 and 16 s at most.
INCLUDE_READER_SECONDS = 2

_QUOTED_INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*"([^"\n]+)"', re.M)


@lru_cache(maxsize=4)
def _includers(root: Path) -> dict[str, frozenset[str]]:
    """For each file under ``src/`` and ``tests/native/``, the ones there that include it with quotes: beside
    it, or by a path that ends one file's path only (the build's include folders are not read)."""
    existing, by_basename = _existing_source_files(root)
    found: dict[str, set[str]] = {}
    for path in existing:
        if not path.endswith(_TOOLS_C_SUFFIXES):
            continue
        for name in _QUOTED_INCLUDE.findall(_helper_text(str(root / path))):
            beside = os.path.normpath(os.path.join(os.path.dirname(path), name)).replace("\\", "/")
            matches = [beside] if beside in existing else [
                other for other in by_basename.get(PurePosixPath(name).name, ()) if other.endswith("/" + name)]
            if len(matches) == 1:
                found.setdefault(matches[0], set()).add(path)
    return {path: frozenset(includers) for path, includers in found.items()}


def _include_reader_tests(paths: list[str], root: Path | None = None) -> set[str]:
    """The quick test modules that compile a changed ``src/`` or ``tests/native/`` file without naming it: each
    names a source that includes it, directly or through other headers, starts a process, and is
    measured at ``INCLUDE_READER_SECONDS`` or less.  A module that is not measured, or that only a
    ``tools/`` helper connects to the source, is left to hosted CI."""
    active_root = ROOT if root is None else root
    targets = _source_targets(paths)
    if not targets:
        return set()
    includers = _includers(active_root)
    reached: set[str] = set()
    pending = list(targets)
    while pending:
        for path in includers.get(pending.pop(), frozenset()) - reached:
            reached.add(path)
            pending.append(path)
    names = {PurePosixPath(path).name for path in reached}
    if not names:
        return set()
    try:
        data = ci_test_shards.load_weight_data()
    except ci_test_shards.ShardDataError:
        return set()  # unit_gate reports the unreadable weights and runs nothing
    modules: set[str] = set()
    for module_name, module_path, text in _test_module_texts(active_root):
        if (module_name in SOURCE_TEST_EXCLUSIONS or module_name.removeprefix("tools.") not in data.weights
                or _module_weight(module_name, data) > INCLUDE_READER_SECONDS
                or "subprocess" not in text or not any(name in text for name in names)):
            continue
        try:
            if _module_source_paths(active_root, module_path, text) & reached:
                modules.add(module_name)
        except (SyntaxError, ValueError):
            modules.add(module_name)  # it does not parse: its own run fails and names it
    return modules


def _hosted_for_time(paths: list[str], root: Path | None = None) -> set[str]:
    """The ``HOSTED_FOR_TIME`` modules that name a changed source file, themselves or through a
    ``tools/`` helper they import."""
    active_root = ROOT if root is None else root
    targets = _source_targets(paths)
    helpers = _imported_helpers(active_root) if targets else {}
    return {
        module_name for module_name, module_path, text in _test_module_texts(active_root)
        if targets and module_name in HOSTED_FOR_TIME and (
            _module_source_paths(active_root, module_path, text) & targets
            or any(_helper_source_paths(active_root, helper) & targets for helper in helpers.get(module_name, ())))
    }


#: The C sources and headers under ``tools/`` (``tools/gate_stub.c``) that tools compile.
_TOOLS_C_SUFFIXES = (".c", ".h", ".inc")


def _tools_source_tests_for_paths(paths: list[str], root: Path | None = None) -> set[str]:
    """Select the test modules that compile a changed C file under ``tools/`` (#4071).

    ``tools/gate_stub.c`` is linked into the gate's driver by ``codegen_gate``
    (``os.path.join(ROOT, "tools", "gate_stub.c")``), so a change to it must run the modules that
    link that driver.  A module is selected when a quoted string in it, or in a ``tools/`` file it
    imports (``_imported_helpers``), is the changed file's name or ends with ``/`` and that name.
    The source exclusions hold here too."""

    active_root = ROOT if root is None else root
    names = {
        PurePosixPath(path).name for path in (_normalise_repo_path(raw) for raw in paths)
        if path.startswith("tools/") and path.endswith(_TOOLS_C_SUFFIXES)
    }
    if not names:
        return set()
    quoted = re.compile(r"[\"'](?:[^\"'\n]*[/\\])?(?:" + "|".join(sorted(map(re.escape, names))) + r")[\"']")
    helpers = _imported_helpers(active_root)
    selected: set[str] = set()
    for module_name, _module_path, text in _test_module_texts(active_root):
        if module_name in SOURCE_TEST_EXCLUSIONS:
            continue
        if quoted.search(text) or any(quoted.search(_helper_text(path))
                                      for path in sorted(helpers.get(module_name, ()))):
            selected.add(module_name)
    return selected


#: The module that checks this file's registries of test modules (``NARROWABLE_MODULES``,
#: ``TREE_READER_TESTS``, ``TREE_READER_HOSTED_ONLY``, ``SOURCE_TEST_EXCLUSIONS`` and the
#: rest) against the test modules they name.
REGISTRY_TEST = "tools.test_contrib_check"
#: Its class that runs ``tree_reader_drift`` over the checkout, in seconds.
TREE_READER_TEST = f"{REGISTRY_TEST}.TestTreeReadersAreDeclared"


def _registry_tests_for_paths(paths: list[str], root: Path | None = None) -> set[str]:
    """Select ``REGISTRY_TEST`` when a changed ``tools/test_*.py`` module is one this file names
    (#4443): a class added to a module ``NARROWABLE_MODULES`` reviews fails the check that every
    class of a listed module is reviewed, which only ``REGISTRY_TEST`` runs.  A changed ``tools/*.py``
    module that lists folders, or that ``TREE_READER_DECLARED_SCANS`` has an entry for, selects ``TREE_READER_TEST``
    alone: whether each of its globs is followed or declared (#3934)."""

    active_root = ROOT if root is None else root
    try:
        registry = (active_root / "tools" / "contrib_check.py").read_text(encoding="utf-8")
    except OSError:
        return set()
    modules: set[str] = set()
    for raw in paths:
        path = _normalise_repo_path(raw)
        name = PurePosixPath(path).name
        if path != f"tools/{name}" or not name.endswith(".py"):
            continue
        if name.startswith("test_") and re.search(r"[\"']tools\." + re.escape(name[:-3]) + r"[\"'.]", registry):
            return {REGISTRY_TEST}
        changed = active_root / path
        if f'"{name[:-3].removeprefix("test_")}": ' in registry or (
                changed.is_file() and _lists_folders(changed.read_text(encoding="utf-8", errors="replace"))):
            modules.add(TREE_READER_TEST)
    return modules


def _source_test_classes(paths: list[str], root: Path | None = None) -> dict[str, tuple[str, ...] | None]:
    """The modules ``_source_tests_for_paths`` selects, each with the classes that must run
    (``_narrowed_classes``), or ``None`` for the whole module."""
    active_root = ROOT if root is None else root
    targets = {
        _normalise_repo_path(path)
        for path in paths
        if _normalise_repo_path(path).startswith(SOURCE_TEST_ROOTS)
    }
    if not targets:
        return {}
    basenames = {PurePosixPath(path).name for path in targets}
    deleted = _deleted_sources(active_root, targets)
    modules: dict[str, tuple[str, ...] | None] = {}
    # A module whose imported helpers read a changed source runs whole (#4071).
    through_helpers = _helper_source_tests(targets, active_root)
    for module_name, module_path, text in _test_module_texts(active_root):
        if module_name in SOURCE_TEST_EXCLUSIONS:
            continue
        if module_name in through_helpers:
            modules[module_name] = None
            continue
        if not any(name in text for name in basenames):
            continue
        try:
            scopes = _module_source_scopes(active_root, module_path, text, deleted)
            if frozenset().union(*scopes.values()) & targets:
                modules[module_name] = _narrowed_classes(module_name, module_path, text, scopes, targets)
        except (SyntaxError, ValueError):
            modules[module_name] = None  # it does not parse: its own run fails and names it
    return modules


#: The most measured seconds (``tools/ci_test_weights.json``) of test modules a change runs for the
#: changed tools that have no test module of their own (#5963).  Of the modules that use such a tool,
#: those named after it come first, then the quickest; the summary names the ones left out.
#: ``tools/codegen.py`` has 67 such modules, measured at about 27 minutes together.
TOOL_READER_SECONDS = 60

#: Modules that spell a tool's path only as sample input: a mention of a tool does not make them its
#: reader, an import still does.  The two taken back out of the source exclusions run the tools they name.
_TOOL_NAME_ONLY = frozenset(SOURCE_TEST_EXCLUSIONS) - {
    "tools.test_hst_manager_manifest", "tools.test_production_smoke",
}


@dataclass(frozen=True)
class ToolReaders:
    """The test modules that import or run one changed tool which has no test module of its own."""

    run: tuple[str, ...]
    left: tuple[str, ...]


def _has_own_test(path: str, root: Path) -> bool:
    return path in SHARED_TOOL_TESTS or (root / "tools" / f"test_{PurePosixPath(path).name}").is_file()


def _runs_tool(path: str) -> re.Pattern[str]:
    """Matches a module's text that runs or opens the tool at *path*: its file name at the end of a
    quoted path, with its folder when it is not directly under ``tools/``, its dotted name in quotes
    (``"tools.nk_cli"``), or its import name after ``-m`` or in ``import_module``."""
    parts = PurePosixPath(path).with_suffix("").parts[1:]
    slash = r"(?:[/\\]+|[\"']\s*[/,]\s*[\"'])"
    file = slash.join(map(re.escape, parts)) + r"\.py"
    dotted = r"\.".join(map(re.escape, parts))
    return re.compile(
        rf"[\"'](?:[^\"'\n]*[/\\])?{file}[\"']|[\"']tools\.{dotted}[\"']"
        rf"|(?:import_module\(\s*|[\"']-m[\"'],\s*)[\"']{dotted}[\"']")


def _tool_users(path: str, root: Path, *, lines: bool = False) -> set[str]:
    """The test modules that import the tool at *path* or run it (``_runs_tool``); when there is none,
    those that import it through another tool.  A module with the import only in a string, or after
    something else on its line, is one more in both cases: the string can be code for another Python or
    just an example, and the line can be one that never runs, so neither takes the place of the others.
    With *lines* only an import that starts a line counts: the readers that come first when there is
    not time for all.  *path* may be a file the change deleted."""
    target = str(root / path)
    deleted = frozenset() if (root / path).is_file() else frozenset({target})
    tool = PurePosixPath(path)
    word = tool.parent.name if tool.name == "__init__.py" else tool.stem
    runs = _runs_tool(path)
    users: set[str] = set()
    quoted: set[str] = set()
    for module_name, module_path, text in _test_module_texts(root):
        if word not in text:
            continue
        named = target in _import_targets(root / "tools", module_path, text, deleted, lines=lines)
        if (module_name not in _TOOL_NAME_ONLY and runs.search(text)) or named and (lines or (
                target in _import_targets(root / "tools", module_path, text, deleted, statements=True)
                and target in _import_targets(root / "tools", module_path, text, deleted, lines=True))):
            users.add(module_name)
        elif named:
            quoted.add(module_name)
    return quoted | (users or {
        module for module, helpers in _imported_helpers(root, deleted, lines=lines).items() if target in helpers})


def _tool_readers(paths: list[str], root: Path | None = None) -> dict[str, ToolReaders]:
    """For each changed ``tools/`` Python file that has no test module of its own, the test modules
    that use it: those to run within ``TOOL_READER_SECONDS``, which the whole change shares, and
    those left out (#5963)."""
    active_root = ROOT if root is None else root
    tools = sorted({
        path for path in map(_normalise_repo_path, paths)
        if path.startswith("tools/") and path.endswith(".py")
        and not PurePosixPath(path).name.startswith("test_") and not _has_own_test(path, active_root)
    })
    if not tools:
        return {}
    users = {path: _tool_users(path, active_root) for path in tools}
    try:
        data = ci_test_shards.load_weight_data()
    except ci_test_shards.ShardDataError:
        # unit_gate reports the unreadable weights and runs nothing.
        return {path: ToolReaders(tuple(sorted(found)), ()) for path, found in users.items()}
    named = tuple(f"tools.test_{PurePosixPath(path).stem}_" for path in tools)
    run: set[str] = set()
    budget = float(TOOL_READER_SECONDS)
    found_by_any = set().union(*users.values())
    if sum(_module_weight(module, data) for module in found_by_any) <= budget:
        return {path: ToolReaders(tuple(sorted(found)), ()) for path, found in users.items()}
    first = set().union(*(_tool_users(path, active_root, lines=True) for path in tools))
    for module in sorted(found_by_any, key=lambda module: (
            module not in first, not module.startswith(named), _module_weight(module, data), module)):
        weight = _module_weight(module, data)
        if weight <= budget:
            budget -= weight
            run.add(module)
    return {
        path: ToolReaders(tuple(sorted(found & run)), tuple(sorted(found - run))) for path, found in users.items()
    }


#: The summary line for the changed files whose tests did not all run.
UNTESTED_GATE = "python-tests-left-out"


def _another_gate_reports(path: str) -> bool:
    """True for a changed file a gate other than the Python step opens or names: a document
    (``markdown_gate``, ``docs_gate``), a C source or header that is still there (``c_gate``) and the
    three provenance controls (``publication_gate``).  That gate audits every file for publication
    only, so for any other file its pass says nothing about what the file does."""
    if ci_paths._is_markdown(path) or path in ci_paths.GENERATED_PUBLIC_METADATA:
        return True
    return PurePosixPath(path).suffix.lower() in (".c", ".h", ".hpp") and (ROOT / path).is_file()


def untested_changes(paths: list[str], modules: list[str]) -> list[str]:
    """What this run, with the test modules *modules*, does not check of a change, each entry starting
    with the changed file's name (#5963): a file no test module was chosen for and no other gate
    reports (a Python tool, which ruff only lints, a build file, a script, a workflow), and a tool
    whose test modules were too many to run here."""
    notes: list[str] = []
    readers = _tool_readers(paths, ROOT)
    for path in sorted(set(map(_normalise_repo_path, paths))):
        name = PurePosixPath(path).name
        if path in readers:
            left = [module for module in readers[path].left if module not in modules]
            if left:
                notes.append(f"{path}: {len(left)} test module(s) that use it were not run "
                             f"({', '.join(left)})")
            elif not readers[path].run and not readers[path].left:
                notes.append(f"{path}: no test module imports or runs it")
        elif not _another_gate_reports(path):
            if path == f"tools/{name}" and name.startswith("test_") and name.endswith(".py") \
                    and not (ROOT / path).is_file():
                continue  # a deleted test module leaves nothing to test
            if not python_test_modules([path]):
                notes.append(f"{path}: no test module was chosen for it")
    return notes


#: ``tools/test_*.py`` modules not selected when a ``tools/`` data file they name changes.
#: The source exclusions above do not apply: a module that only feeds synthetic ``src/``
#: paths to a check (``tools.test_lint_docs``) can still be the reader of a data file
#: (``tools/README.md``).
TOOLS_DATA_TEST_EXCLUSIONS: dict[str, str] = {
    "tools.test_production_smoke": SOURCE_TEST_EXCLUSIONS["tools.test_production_smoke"],
}


def _is_tools_data(path: str) -> bool:
    """A file under ``tools/`` that hosted CI routes to the Python job but is not Python:
    ``tools/**/*.json``, ``*.toml`` and ``tools/README.md`` (``ci_paths._is_python_tool``)."""
    return path.startswith("tools/") and not path.endswith(".py") and ci_paths._is_python_tool(path)


def _file_parent_depth(node: ast.AST) -> int:
    """How many ``.parent`` steps above ``__file__`` *node* is (``Path(__file__).resolve().parent``
    is 1), or 0 when it is not such an expression."""
    depth = 0
    cur = node
    while isinstance(cur, ast.Attribute) and cur.attr == "parent":
        depth += 1
        cur = cur.value
    if depth and any(isinstance(n, ast.Name) and n.id == "__file__" for n in ast.walk(cur)):
        return depth
    return 0


def _repo_path_div(node: ast.BinOp, env: dict[str, str]) -> str | None:
    """The repository path a ``base / "part" / ...`` expression in a ``tools/test_*.py`` module
    names. A base that is ``Path(__file__)...parent`` is ``tools/`` (one step) or the
    repository root (two); a name bound earlier to such a path is that path; any other base
    (``ROOT``, a temporary directory) is taken as the root, which can only over-select."""
    parts: list[str] = []
    cur: ast.AST = node
    while isinstance(cur, ast.BinOp) and isinstance(cur.op, ast.Div):
        if not (isinstance(cur.right, ast.Constant) and isinstance(cur.right.value, str)):
            return None
        parts.append(cur.right.value)
        cur = cur.left
    if isinstance(cur, ast.Constant) and isinstance(cur.value, str):
        parts.append(cur.value)
    elif isinstance(cur, ast.Name) and cur.id in env:
        parts.append(env[cur.id])
    elif _file_parent_depth(cur) == 1:
        parts.append("tools")
    parts.reverse()
    return "/".join(_normalise_repo_path(p) for p in parts if p)


#: A ``tools/...`` path written inside a string.
_TOOLS_PATH_LITERAL = re.compile(r"(?<![\w./-])tools/[\w./-]*\w")


@lru_cache(maxsize=512)
def _module_tools_paths(module_path: Path, text: str) -> frozenset[str]:
    """Repository paths under ``tools/`` a test module names: in a string (a docstring
    excluded) or as a ``/`` path expression."""
    tree = ast.parse(text, filename=str(module_path))
    docs = _docstring_node_ids(tree)
    assigns = [
        (n.targets[0].id, n.value) for n in ast.walk(tree)
        if isinstance(n, ast.Assign) and len(n.targets) == 1 and isinstance(n.targets[0], ast.Name)
    ]
    env: dict[str, str] = {}
    for _ in range(2):
        for name, value in assigns:
            if isinstance(value, ast.BinOp) and isinstance(value.op, ast.Div):
                resolved = _repo_path_div(value, env)
                if resolved is not None:
                    env[name] = resolved
            elif _file_parent_depth(value) == 1:
                env[name] = "tools"
    found: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Constant) and isinstance(node.value, str) and id(node) not in docs:
            found.update(m.group(0) for m in _TOOLS_PATH_LITERAL.finditer(node.value.replace("\\", "/")))
        elif isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            resolved = _repo_path_div(node, env)
            if resolved and resolved.startswith("tools/"):
                found.add(resolved)
    return frozenset(found)


def _tools_data_tests_for_paths(paths: list[str], root: Path | None = None) -> set[str]:
    """Select ``tools/test_*.py`` modules that name a changed ``tools/`` data file (see
    ``_is_tools_data``): the reader scan ``_source_tests_for_paths`` does for ``src/``."""
    active_root = ROOT if root is None else root
    targets = {p for p in (_normalise_repo_path(path) for path in paths) if _is_tools_data(p)}
    if not targets:
        return set()
    basenames = {PurePosixPath(path).name for path in targets}
    modules: set[str] = set()
    for module_name, module_path, text in _test_module_texts(active_root):
        if module_name in TOOLS_DATA_TEST_EXCLUSIONS:
            continue
        if not any(name in text for name in basenames):
            continue
        try:
            reads = bool(_module_tools_paths(module_path, text) & targets)
        except (SyntaxError, ValueError):
            reads = True  # it does not parse: its own run fails and names it
        if reads:
            modules.add(module_name)
    return modules


def _doc_reader_tests_for_paths(paths: list[str], root: Path | None = None) -> set[str]:
    """Select ``tools/test_*.py`` modules that name a changed document's file name (#3361).

    Hosted CI runs the Python suite for a document (``ci_paths._is_docs``) whose file name a
    tools module names (``ci_paths._is_test_read_doc``).  This selects the test modules among
    those readers with the same whole-name match (``ci_paths._names_file``) over the same
    readers (``ci_paths._DOCS_READER_EXCLUDED`` left out), so like hosted routing it errs
    toward selecting.  A ``tools/`` data file and a file under ``SOURCE_TEST_ROOTS`` are left
    to the path-exact reader scans of ``_tools_data_tests_for_paths`` and
    ``_source_tests_for_paths``, whose exclusions hold for them."""
    return set(_document_test_classes(paths, root))


def _document_test_classes(paths: list[str], root: Path | None = None) -> dict[str, tuple[str, ...] | None]:
    """The modules ``_doc_reader_tests_for_paths`` selects, each with the classes that must run
    for the change, or ``None`` for the whole module (#3928).

    A module is narrowed only when every changed document it names is a prose document
    (``is_prose_document``) and its review lists classes under ``document_drop``
    (``_narrowed_classes`` over the names its code spells, ``_module_document_scopes``).  The
    selection of modules itself is unchanged: the file name anywhere in the module's text.
    A ``sole_document`` review also requires that no other file changed.

    A page never widens what a source change may leave out: when the change also touches a file
    under ``SOURCE_TEST_ROOTS``, a ``document_drop`` class is left out only if the source review
    also lets that change drop it (``_droppable_classes``).  A class that builds the player
    compiles sources no test names, so without that review it runs."""
    active_root = ROOT if root is None else root
    sources = {
        path for path in (_normalise_repo_path(raw) for raw in paths) if path.startswith(SOURCE_TEST_ROOTS)
    }
    documents = [
        path for path in (_normalise_repo_path(raw) for raw in paths)
        if ci_paths._is_docs(path) and not _is_tools_data(path)
        and not path.startswith(SOURCE_TEST_ROOTS)
    ]
    names = {PurePosixPath(path).name for path in documents}
    if not names:
        return {}
    modules: dict[str, tuple[str, ...] | None] = {}
    for module_name, module_path, text in _test_module_texts(active_root):
        if f"tools/{module_path.name}" in ci_paths._DOCS_READER_EXCLUDED:
            continue
        named = frozenset(name for name in names if ci_paths._names_file(text, name))
        if not named:
            continue
        if not all(is_prose_document(path) for path in documents if PurePosixPath(path).name in named):
            modules[module_name] = None
            continue
        # An imported helper can open a second file never named here. Compare the entire
        # change, not just the pages found in this module (#4174).
        review = NARROWABLE_MODULES.get(module_name)
        if review and review.sole_document is not None and any(
                _normalise_repo_path(path) != review.sole_document for path in paths):
            modules[module_name] = None
            continue
        try:
            droppable = _document_droppable_classes(module_name, module_path, text)
            if sources:
                droppable &= _droppable_classes(module_name, module_path, text, sources)
            modules[module_name] = _narrowed_classes(
                module_name, module_path, text, _module_document_scopes(module_path, text, named), set(named),
                droppable=droppable, require_reader=False) if droppable else None
        except (SyntaxError, ValueError):
            modules[module_name] = None  # it does not parse: its own run fails and names it
    return modules


#: Set to ``1`` to run every selected module whole, as before class-level routing (#3928).
WHOLE_MODULES_ENV = "CONTRIB_WHOLE_MODULES"


def narrowing_blockers(paths: list[str]) -> list[str]:
    """The changed paths that stop all class-level narrowing: every one that is neither under
    ``SOURCE_TEST_ROOTS`` nor a prose document (``is_prose_document``).  A class a review drops
    can still read such a file (the Makefile and ``mk/`` its make probes parse, a tool or test
    helper it imports, a fixture, an asset, the test module itself or this router), so with one
    in the change every selected module runs whole."""
    return sorted({
        path for path in (_normalise_repo_path(raw) for raw in paths)
        if not path.startswith(SOURCE_TEST_ROOTS) and not is_prose_document(path)
    })


def python_test_selection(paths: list[str], *, source_set_changed: bool = False,
                          ) -> dict[str, tuple[str, ...] | None]:
    """The modules ``python_test_modules`` selects, each mapped to the test classes that must run,
    or ``None`` to run it whole (#3928).

    Only a module listed in ``NARROWABLE_MODULES`` and selected by nothing but its ``src/`` or
    ``tests/native/`` references, the prose documents it names (``_document_test_classes``), or
    both, is narrowed, and only its reviewed classes that reference no changed file are left out
    (``_narrowed_classes``); with both, the classes either needs run.  A module selected by any
    other rule (a changed tool, its own test file, a data file or a document that is not prose,
    or a tree it scans, ``TREE_READER_TESTS``, even for one of its classes) runs whole, as does
    every module when ``CONTRIB_WHOLE_MODULES=1`` or when *source_set_changed* says a change
    adds or removes a ``src/`` or ``tests/native/`` file (``source_set_changes``), since a
    class that lists those trees would see the new set."""
    whole = set(_python_test_modules_without_sources(paths, documents=False))
    # An entry can be one class (``tools.test_x.TestClass``, a tree reader); its module counts too.
    whole_modules = {entry if entry.count(".") == 1 else entry.rpartition(".")[0] for entry in whole}
    by_source = _source_test_classes(paths, ROOT)
    by_document = _document_test_classes(paths, ROOT)
    narrow = (os.environ.get(WHOLE_MODULES_ENV, "").strip() != "1" and not source_set_changed
              and not narrowing_blockers(paths))
    selection: dict[str, tuple[str, ...] | None] = {module: None for module in whole}
    for module in by_source.keys() | by_document.keys():
        parts = [found[module] for found in (by_source, by_document) if module in found]
        if not narrow or module in whole_modules or any(classes is None for classes in parts):
            selection[module] = None
        else:
            # Each rule's classes run: those a changed source needs and those a changed document needs.
            selection[module] = tuple(sorted({name for classes in parts for name in classes or ()}))
    # A class whose whole module is selected already runs with it (``python_test_modules``).
    return {
        entry: classes for entry, classes in sorted(selection.items())
        if entry.count(".") == 1 or entry.rpartition(".")[0] not in selection
    }


def python_test_modules(paths: list[str]) -> list[str]:
    """Map changed ``tools/``, ``src/``, and ``tests/native/`` paths onto covering test modules.

    A changed ``tools/`` data file (JSON, TOML or ``tools/README.md``) selects the test modules
    that name it, as hosted CI runs the Python job for it.  A changed document selects the
    test modules that name its file name, as hosted CI runs the Python suite for it (#3361);
    ``DOC_TESTS`` adds the module that checks ``docs/images/`` (#3351), and for the pages the
    README's badges are drawn from; ``ANDROID_TESTS`` adds the modules that read the Android app
    (#5498).  A changed ``src/`` or ``tests/native/`` file selects the
    modules that name it and the cheap tree readers that ``TREE_READER_TESTS`` declares for its
    path; the other tree readers are left to hosted CI (``TREE_READER_HOSTED_ONLY``, #3609)."""
    modules = set(_python_test_modules_without_sources(paths))
    modules.update(_source_tests_for_paths(paths, ROOT))
    # A class whose whole module is selected already runs with it.
    return sorted(entry for entry in modules if entry.count(".") == 1 or entry.rpartition(".")[0] not in modules)


# The class that compares the screens' and the in-game menu's numbers reads these sources.  It stands among the
# window tests, so a change here selects the class alone (review of #6145).
_UI_NUMBER_TESTS = "tests.native.test_player_ui.PlayerUiIdSourceTests"
_UI_NUMBER_SOURCES = ("src/player/ui/*.c", "src/player/ui/scr_*.h", "src/rt/overlay/*.c", "src/rt/overlay/*.h",
                      "src/player/player_ui_test.h", "src/player/ui/player_ui_nk.h", "src/ui/nk_ui.h")


def _python_test_modules_without_sources(paths: list[str], *, documents: bool = True) -> list[str]:
    """Every rule of ``python_test_modules`` but the ``src/`` and ``tests/native/`` reader scan,
    and without the document readers when *documents* is false (``python_test_selection`` narrows
    those itself).  The tree readers (``TREE_READER_TESTS``) are among them, so a module selected
    because it scans a tree always runs whole (``python_test_selection``)."""
    modules: set[str] = set()
    for raw_path in paths:
        path = _normalise_repo_path(raw_path)
        name = PurePosixPath(path).name
        # A shared or differently named module outside tools/ still selects its tests.
        modules.update(SHARED_TOOL_TESTS.get(path, ()))
        if any(_tree_reader_key_matches(key, path) for key in _UI_NUMBER_SOURCES):
            modules.add(_UI_NUMBER_TESTS)
        for doc, doc_modules in DOC_TESTS.items():
            if fnmatch.fnmatchcase(path, doc):
                modules.update(doc_modules)
        for folder, android_modules in ANDROID_TESTS.items():
            if path.startswith(folder):
                modules.update(android_modules)
        if not path.startswith("tools/") or not name.endswith(".py"):
            continue
        if name.startswith("test_"):
            # A deleted test module has nothing to import.
            if (ROOT / path).is_file():
                modules.add("tools." + name[:-3])
            continue
        if (ROOT / f"tools/test_{name}").is_file():
            modules.add(f"tools.test_{name[:-3]}")
    modules.update(_tree_reader_tests_for_paths(paths))
    modules.update(_excluded_module_classes(paths, ROOT))
    modules.update(_include_reader_tests(paths, ROOT))
    modules.update(_tools_data_tests_for_paths(paths, ROOT))
    modules.update(_tools_source_tests_for_paths(paths, ROOT))
    modules.update(_registry_tests_for_paths(paths, ROOT))
    for readers in _tool_readers(paths, ROOT).values():
        modules.update(readers.run)
    if documents:
        modules.update(_doc_reader_tests_for_paths(paths, ROOT))
    return sorted(modules)


def hosted_tree_readers(paths: list[str], modules: list[str]) -> list[str]:
    """The ``TREE_READER_HOSTED_ONLY`` modules a ``src/`` or ``tests/native/`` change leaves to hosted CI:
    every one that *modules* (the local selection) does not run whole, unless ``TREE_READER_DECLARED_SCANS`` tells
    what it lists and none of *paths* is among it.  Hosted CI's quick checks add them
    (``ci_test_shards.contrib_check_selection``), so what ``modules_left_to_hosted`` names stays out: the whole
    of ``tools.test_production_smoke`` would push other modules past their time budget."""
    sources = _source_targets(paths)

    def reads(module: str) -> bool:
        scans = [scan for listed in _declared_for(module, TREE_READER_DECLARED_SCANS).values() for scan in listed]
        return not scans or any(_scan_matches(*scan, path) for scan in scans for path in sources)

    return sorted(module for module in set(TREE_READER_HOSTED_ONLY) - set(modules) if sources and reads(module))


def modules_left_to_hosted(paths: list[str], modules: list[str], root: Path | None = None) -> list[str]:
    """The ``SOURCE_TEST_EXCLUSIONS`` modules that read a changed file and that *modules* does not run whole:
    the ``HOSTED_FOR_TIME`` ones, and one that names the file outside a class, which selects nothing."""
    active_root = ROOT if root is None else root
    return sorted((_hosted_for_time(paths, active_root) | _excluded_modules_naming(paths, active_root))
                  - set(modules))


def _run(label: str, command: list[str], *, timeout: int, expected_banner: str = "") -> Gate:
    try:
        result = _capture(command, timeout=timeout)
    except FileNotFoundError:
        return Gate(label, SKIP, f"{command[0]} is not installed")
    except subprocess.TimeoutExpired:
        return Gate(label, FAIL, f"timed out after {timeout}s: {' '.join(command)}")
    if result.returncode == 0:
        if expected_banner and not result.stdout.startswith(expected_banner + " "):
            first = result.stdout.partition("\n")[0] or "no version reported"
            return Gate(label, FAIL, f"expected {expected_banner}, got {first}")
        return Gate(label, PASS)
    text = (result.stdout + result.stderr).strip()
    output = text.splitlines()
    detail = " | ".join(output[-6:]) or f"exit {result.returncode}"
    return Gate(label, FAIL, detail, text)


def _python_tool(tool: str, arguments: list[str], *, timeout: int) -> Gate:
    """Run *tool* as a module of the gate interpreter, or report it missing."""
    executable = find_tool(tool)
    if executable:
        return _run(tool, [executable, *arguments], timeout=timeout)
    gate = _run(tool, [GATE_PYTHON, "-m", tool, *arguments], timeout=timeout)
    if gate.status == FAIL and "No module named" in gate.detail:
        return Gate(
            tool, SKIP,
            f"{tool} is not installed for {GATE_PYTHON}; install it or set CONTRIB_PYTHON "
            f"to the interpreter that has it",
        )
    return gate


def ruff_gate(paths: list[str]) -> Gate:
    if not paths:
        return Gate("ruff", NOT_RUN, "no changed Python")
    return _python_tool("ruff", ["check", *paths], timeout=300)


# Match unittest's own failure headings on stderr. Extract the dotted identifier
# without retaining descriptions, exceptions, or optional subtest parameters.
_UNITTEST_FAILURE = re.compile(r"^={70}\n(FAIL|ERROR): \w+ \((\w+(?:\.\w+)+)\)", re.MULTILINE)


def _unittest_failure_notes(stderr: str) -> list[str]:
    plain = re.sub(r"\x1b\[[0-9;]*m", "", stderr)
    failures: dict[str, set[str]] = {}
    for status, name in _UNITTEST_FAILURE.findall(plain):
        failures.setdefault(name, set()).add(status)
    return [f"{'/'.join(sorted(statuses))}: {name}" for name, statuses in failures.items()]


#: The time limit of one test module's process never falls below this.  It counts from that module's
#: own start, never from the start of the step, so the modules before it do not spend it.
UNIT_MIN_TIMEOUT = 1800
#: A module whose local work is far larger than its hosted weight gets its own floor, which replaces
#: ``UNIT_MIN_TIMEOUT`` for it (never lowers a limit).  The weights are hosted measurements, and the
#: hosted Linux shards skip most of ``tools.test_player_package_route`` (no toolchain), so its weight
#: is 2.2 s; on a Windows workstation the module builds the native player and launches real titles.
#: Measured there, through the build lock under load: 2449 s (#3610, 82 tests) before the class
#: seeded its builds (#4093), and 1475 s inside ``contrib-check`` and 1935 s on its own after it (#4093,
#: 109 tests).  3600 s is about 1.9 times the slowest of those and still names a hang (#3610).
UNIT_MODULE_MIN_TIMEOUT: dict[str, int] = {"tools.test_player_package_route": 3600}
#: Local seconds allowed per measured hosted second (``tools/ci_test_weights.json``).  Those weights
#: were taken under coverage on hosted runners.  A Windows workstation ran 31 selected modules in one
#: process in 2.7 times their weight; in four parallel processes, on a machine other sessions were
#: also loading, one process took 5.0 times its own, so the limit allows six.
UNIT_TIMEOUT_PER_MEASURED_SECOND = 6
#: Measured seconds of work that justify one more parallel lane of test processes.
UNIT_SECONDS_PER_PROCESS = 300
#: Environment variable that sets the parallel lanes.
UNIT_JOBS_ENV = "CONTRIB_TEST_JOBS"
#: The parallel lanes when ``CONTRIB_TEST_JOBS`` is unset (the maintainer's choice in #3928).  The
#: lanes share one checkout, so the modules that edit tracked files still run alone afterwards.
DEFAULT_UNIT_JOBS = 2
#: Seconds a stopped test process gets to exit before the gate reports it as still running.
UNIT_STOP_SECONDS = 30


@dataclass(frozen=True)
class UnitBatch:
    """One lane of the Python step: its modules, run one process each, one after another.

    ``limits`` holds each module's own time limit, in the order of ``modules``; each counts from that
    module's start.
    """

    modules: tuple[str, ...]
    limits: tuple[int, ...]


@dataclass(frozen=True)
class ModuleRun:
    """The outcome of one test module's process."""

    module: str
    gate: Gate


def _unit_timeout(planned_seconds: float, module: str = "") -> int:
    floor = max(UNIT_MIN_TIMEOUT, UNIT_MODULE_MIN_TIMEOUT.get(module, 0))
    return max(floor, math.ceil(UNIT_TIMEOUT_PER_MEASURED_SECOND * planned_seconds))


def _unit_jobs() -> int:
    raw = os.environ.get(UNIT_JOBS_ENV, "").strip()
    if raw:
        try:
            jobs = int(raw)
        except ValueError:
            jobs = 0
        if jobs < 1:
            raise ValueError(f"{UNIT_JOBS_ENV} must be a positive integer, got {raw!r}")
        return jobs
    return DEFAULT_UNIT_JOBS


def _module_weight(module: str, data: ci_test_shards.WeightData) -> float:
    """A module's measured seconds.  A module the data lists under ``split`` has no module-level
    weight, only ``MODULE.CLASS`` weights, and a local run runs it whole in one process, so it
    weighs the sum of its class weights (#3374)."""
    name = module.rsplit(".", 1)[-1]
    if name in data.split:
        classes = [seconds for unit, seconds in data.weights.items()
                   if unit != name and ci_test_shards.unit_module(unit) == name]
        return sum(classes) if classes else data.default_seconds
    return data.weights.get(name, data.default_seconds)


def plan_unit_batches(modules: list[str], data: ci_test_shards.WeightData, jobs: int) -> tuple[
    tuple[UnitBatch, ...], tuple[UnitBatch, ...],
]:
    """Split *modules* into parallel lanes and the lane that must run alone.

    The parallel lanes are packed by the hosted shard planner over the measured weights, one
    per ``UNIT_SECONDS_PER_PROCESS`` of work and at most *jobs*.  A module in a ``separate`` group
    mutates tracked repository state, which hosted runners keep apart on separate checkouts; here
    the checkout is shared, so those modules run in a lane of their own after the others.
    Every module runs in a process of its own, with a time limit scaled to its own measured work.
    """
    def batch(group: list[str]) -> UnitBatch:
        return UnitBatch(tuple(group), tuple(_unit_timeout(_module_weight(module, data), module) for module in group))

    exclusive_names = frozenset().union(*data.separate) if data.separate else frozenset()
    exclusive = [module for module in modules if module.rsplit(".", 1)[-1] in exclusive_names]
    shared = [module for module in modules if module not in exclusive]
    parallel: list[UnitBatch] = []
    if shared:
        total = sum(_module_weight(module, data) for module in shared)
        count = max(1, min(jobs, len(shared), math.ceil(total / UNIT_SECONDS_PER_PROCESS)))
        if count == 1:
            parallel.append(batch(shared))
        else:
            by_name = {module.rsplit(".", 1)[-1]: module for module in shared}
            # Whole modules, each at its own weight (a split module's is the sum of its classes).
            whole = {name: _module_weight(module, data) for name, module in by_name.items()}
            unseparated = ci_test_shards.WeightData(data.default_seconds, whole, ())
            plan = ci_test_shards.plan_shards(list(by_name), unseparated, count)
            parallel.extend(batch([by_name[name] for name in shard]) for shard in plan.shards if shard)
    alone = (batch(exclusive),) if exclusive else ()
    return tuple(parallel), alone


if sys.platform == "win32":
    import ctypes
    from ctypes import wintypes

    class _IoCounters(ctypes.Structure):
        _fields_ = [(name, ctypes.c_ulonglong) for name in (
            "ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
            "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class _BasicLimits(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_longlong), ("PerJobUserTimeLimit", ctypes.c_longlong),
            ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
        ]

    class _ExtendedLimits(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", _BasicLimits), ("IoInfo", _IoCounters),
            ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    _KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _KERNEL32.CreateJobObjectW.restype = wintypes.HANDLE
    _KERNEL32.CreateJobObjectW.argtypes = (ctypes.c_void_p, wintypes.LPCWSTR)
    _KERNEL32.SetInformationJobObject.argtypes = (wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD)
    _KERNEL32.AssignProcessToJobObject.argtypes = (wintypes.HANDLE, wintypes.HANDLE)
    _KERNEL32.TerminateJobObject.argtypes = (wintypes.HANDLE, wintypes.UINT)
    _KERNEL32.CloseHandle.argtypes = (wintypes.HANDLE,)
    _NTDLL = ctypes.WinDLL("ntdll")
    _NTDLL.NtResumeProcess.argtypes = (wintypes.HANDLE,)
    _NTDLL.NtResumeProcess.restype = ctypes.c_long
    _CREATE_SUSPENDED = 0x00000004
    _JOB_OBJECT_EXTENDED_LIMIT_INFORMATION = 9
    _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE = 0x00002000

    def _windows_error(call: str) -> str:
        return f"{call} failed: {ctypes.FormatError(ctypes.get_last_error()).strip()}"


class _TestProcess:
    """A test module's process and every process it starts, held so the gate can stop them all.

    On Windows the process starts suspended inside a job object of its own, created to kill its
    processes when the gate closes it (or exits), and only then runs, so nothing it starts is
    outside the job.  On POSIX it leads a session of its own; a process that leaves that process
    group (``setsid``) is out of reach.  Output goes to the two files the caller passes, never to
    pipes, so a process left behind cannot keep the gate waiting for the end of its output.
    """

    def __init__(self, command: list[str], stdout: IO[bytes], stderr: IO[bytes]) -> None:
        self._job: int | None = None
        if sys.platform == "win32":
            self.process = subprocess.Popen(command, cwd=ROOT, stdout=stdout, stderr=stderr,
                                            stdin=subprocess.DEVNULL, creationflags=_CREATE_SUSPENDED)
            handle = int(self.process._handle)  # type: ignore[attr-defined]
            try:
                job = _KERNEL32.CreateJobObjectW(None, None)
                if not job:
                    raise OSError(_windows_error("CreateJobObjectW"))
                self._job = job
                limits = _ExtendedLimits()
                limits.BasicLimitInformation.LimitFlags = _JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
                if not _KERNEL32.SetInformationJobObject(job, _JOB_OBJECT_EXTENDED_LIMIT_INFORMATION,
                                                         ctypes.byref(limits), ctypes.sizeof(limits)):
                    raise OSError(_windows_error("SetInformationJobObject"))
                if not _KERNEL32.AssignProcessToJobObject(job, handle):
                    raise OSError(_windows_error("AssignProcessToJobObject"))
                if _NTDLL.NtResumeProcess(handle) < 0:
                    raise OSError("NtResumeProcess failed")
            except BaseException:
                self.process.kill()
                self.process.wait()
                self.close()
                raise
        else:
            self.process = subprocess.Popen(command, cwd=ROOT, stdout=stdout, stderr=stderr,
                                            stdin=subprocess.DEVNULL, start_new_session=True)

    def stop(self) -> str | None:
        """Stop the process and everything it started; return why that failed, or None."""
        if sys.platform == "win32":
            if self._job is None or not _KERNEL32.TerminateJobObject(self._job, 1):
                return _windows_error("TerminateJobObject")
            return None
        try:
            os.killpg(self.process.pid, signal.SIGKILL)
        except ProcessLookupError:
            return None  # the whole group has already exited
        except OSError as error:
            return f"killpg failed: {error}"
        return None

    def close(self) -> None:
        if sys.platform == "win32" and self._job is not None:
            _KERNEL32.CloseHandle(self._job)
            self._job = None


#: Set when the step is interrupted (Ctrl+C, SIGTERM, SIGBREAK): no module starts after it.
_UNIT_INTERRUPTED = threading.Event()
#: Set when a module reaches its time limit: no further module starts, and the rest are named.
_UNIT_HALTED = threading.Event()
_UNIT_LIVE: set[_TestProcess] = set()
_UNIT_LIVE_LOCK = threading.Lock()


class _UnitInterrupted(Exception):
    """The step was interrupted while a module ran or before it started."""


class _UnitTimeout(subprocess.TimeoutExpired):
    """A module reached its limit; ``stop_failure`` says why its processes could not be stopped."""

    def __init__(self, command: list[str], timeout: int, stdout: str, stderr: str,
                 stop_failure: str | None) -> None:
        super().__init__(command, timeout, output=stdout, stderr=stderr)
        self.stop_failure = stop_failure


def _stop_live_test_processes() -> None:
    with _UNIT_LIVE_LOCK:
        live = list(_UNIT_LIVE)
    for test in live:
        test.stop()


def _read_output(handle: IO[bytes]) -> str:
    handle.seek(0)
    return handle.read().decode("utf-8", errors="replace").replace("\r\n", "\n")


#: The exit status of a Windows process that a console Ctrl+C or Ctrl+Break ended.
_STATUS_CONTROL_C_EXIT = 0xC000013A


def _ended_by_console_interrupt(returncode: int) -> bool:
    """True when a console interrupt ended the process.

    Windows sends a console's Ctrl+C and Ctrl+Break to every process attached to it, so the test
    process can end, and its lane start the next module, before the gate's own main thread takes
    the interrupt.  On POSIX the test process is in a session of its own and the terminal's
    signals reach only the gate.
    """
    return sys.platform == "win32" and returncode & 0xFFFFFFFF == _STATUS_CONTROL_C_EXIT


def _bounded_process(command: list[str], *, timeout: int) -> subprocess.CompletedProcess:
    """Run *command* from the checkout root; past *timeout* stop it and all it started, and raise.

    Whatever the outcome, the processes the command started are stopped before this returns, so
    none outlives its module.  A ``_UnitTimeout`` carries the output written so far.
    """
    if _UNIT_INTERRUPTED.is_set():
        raise _UnitInterrupted
    with tempfile.TemporaryFile() as stdout_file, tempfile.TemporaryFile() as stderr_file:
        test = _TestProcess(command, stdout_file, stderr_file)
        with _UNIT_LIVE_LOCK:
            _UNIT_LIVE.add(test)
        try:
            # An interrupt that came while the process was being created stopped only the
            # processes registered then, so this one is stopped here, by the finally below.
            if _UNIT_INTERRUPTED.is_set():
                raise _UnitInterrupted
            try:
                returncode = test.process.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                stop_failure = test.stop()
                try:
                    test.process.wait(timeout=UNIT_STOP_SECONDS)
                except subprocess.TimeoutExpired:
                    stop_failure = stop_failure or f"it was still running {UNIT_STOP_SECONDS}s after the stop"
                raise _UnitTimeout(command, timeout, _read_output(stdout_file), _read_output(stderr_file),
                                   stop_failure) from None
            if _ended_by_console_interrupt(returncode):
                _UNIT_INTERRUPTED.set()
                _stop_live_test_processes()
            stdout, stderr = _read_output(stdout_file), _read_output(stderr_file)
        finally:
            test.stop()
            with _UNIT_LIVE_LOCK:
                _UNIT_LIVE.discard(test)
            test.close()
    if _UNIT_INTERRUPTED.is_set():
        raise _UnitInterrupted
    return subprocess.CompletedProcess(command, returncode, stdout, stderr)


# The ``-v`` line of a test unittest has started: ``test_name (module.Class.test_name)``.
_UNITTEST_STARTED = re.compile(r"^(\w+) \((\w+(?:\.\w+)+)\)", re.MULTILINE)
# unittest's summary, and the verdict line after it when every test passed.
_UNITTEST_RAN = re.compile(r"^Ran (\d+) tests? in ", re.MULTILINE)
_UNITTEST_OK = re.compile(r"^OK(?: \(.*\))?$", re.MULTILINE)
# A ``-v`` result line that reports a skip, with its reason (unittest prints the reason's repr, which
# need not be a string).  An unindented one is a test or a class or module fixture, or, under a
# docstring, a subtest whose indented name is the line above; an indented one is a subtest.  Output
# that a test writes to stderr can split such a line, so not every skip is found.
_UNITTEST_SKIPPED = re.compile(r"^([ \t]*)(.*?) \.\.\. skipped (.*)$", re.MULTILINE)
# A fixture's own header, ``setUpClass (module.Class)`` or ``setUpModule (module)``, and the line
# unittest prints for a test that has a docstring: the name alone, the docstring and result below.
# A class defined in a function has ``<locals>`` in its dotted name.
_UNITTEST_DOTTED = r"[\w<>]+(?:\.[\w<>]+)*"
_UNITTEST_FIXTURE = re.compile(
    rf"(?:setUpModule|tearDownModule|setUpClass|tearDownClass) \({_UNITTEST_DOTTED}\)")
_UNITTEST_NAME_ALONE = re.compile(rf"\w+ \({_UNITTEST_DOTTED}\.\w+\)")
_UNITTEST_SKIP_COUNT = re.compile(r"skipped=(\d+)")


def _skip_reason(shown: str) -> str:
    quoted = len(shown) >= 2 and shown[0] == shown[-1] and shown[0] in "'\""
    return shown[1:-1] if quoted else shown


def _skips_a_whole_test(plain: str, skip: re.Match[str]) -> bool:
    """Whether a skip line is a test's own, not a subtest's and not a class or module fixture's."""
    indent, line, _reason = skip.groups()
    if indent:
        return False
    end = max(skip.start() - 1, 0)
    above = plain[plain.rfind("\n", 0, end) + 1:end]
    # The first line of a test's docstring, under the test's name alone, whatever its words: a
    # docstring may begin ``setUpClass (...)`` too (#3658 review).
    if _UNITTEST_NAME_ALONE.fullmatch(above) and not _UNITTEST_FIXTURE.fullmatch(above):
        return True
    if _UNITTEST_FIXTURE.fullmatch(line):
        return False
    if _UNITTEST_STARTED.match(line):
        return True
    # A docstring's first line whose name above was split away, or a subtest's under its indented name.
    return above[:1] not in (" ", "\t")


def _wholly_skipped(plain: str, ran: re.Match[str], verdict: re.Match[str]) -> str | None:
    """Why a passing run is SKIP rather than PASS, or ``None`` when a test certainly ran (#3658).

    ``OK (skipped=N)`` alone does not say whether any test ran: a test whose subtests skip counts
    one skip per subtest, and a skipped fixture counts one without being a test.  The run skipped
    whole when the unindented test lines that report a skip are as many as the tests unittest ran.
    When the skip lines read here do not add up to unittest's own count (a test's stderr split one,
    say), the skips that could not be read might each be a whole test: unless the tests that ran
    still outnumber every skip that could be a test, the gate cannot tell, and that is not a pass.
    An expected failure is a test that ran, so a run that reports one is never wholly skipped (and
    after one, unittest prints a fixture's skip with no name, which is not read here)."""
    count = _UNITTEST_SKIP_COUNT.search(verdict.group(0))
    if count is None or "expected failures=" in verdict.group(0):
        return None
    reported = int(count.group(1))
    tests_run = int(ran.group(1))
    found = list(_UNITTEST_SKIPPED.finditer(plain, 0, ran.start()))
    skips = [skip.groups() for skip in found]
    whole = sum(1 for skip in found if _skips_a_whole_test(plain, skip))
    unread = max(reported - len(skips), 0)
    if min(reported, whole + unread) < tests_run:
        return None
    if len(skips) == reported:
        reasons = list(dict.fromkeys(_skip_reason(reason) for _indent, _line, reason in skips))
        return "every test skipped: " + ("; ".join(reasons) or "no reason given")
    return (f"cannot tell whether any test ran: unittest reported {reported} skip(s) in {tests_run} "
            f"test(s), and {len(skips)} skip line(s) could be read")


def _plain(text: str) -> str:
    return re.sub(r"\x1b\[[0-9;]*m", "", text)


def _last_started_test(stderr: str) -> str | None:
    names = _UNITTEST_STARTED.findall(_plain(stderr))
    return names[-1][1] if names else None


def _exit_status(returncode: int) -> str:
    if os.name == "nt" and not 0 <= returncode <= 255:
        return f"{returncode} (0x{returncode & 0xFFFFFFFF:08X})"
    return str(returncode)


def _run_test_module(module: str, planned: float, limit: int,
                     classes: tuple[str, ...] | None = None) -> ModuleRun:
    """One test module in a process of its own, under a limit that starts with it.

    With *classes* only those test classes of the module run (``python_test_selection``)."""
    command = [GATE_PYTHON, "-m", "unittest", "-v",
               *([f"{module}.{name}" for name in classes] if classes else [module])]
    shown = (f"{module} NARROWED to {len(classes)} class(es), not the whole module ({', '.join(classes)})"
             if classes else module)
    started = time.monotonic()
    try:
        result = _bounded_process(command, timeout=limit)
    except FileNotFoundError:
        gate = Gate("python-unittest", SKIP, f"{GATE_PYTHON} is not installed")
    except subprocess.TimeoutExpired as expired:
        stderr = expired.stderr if isinstance(expired.stderr, str) else ""
        stdout = expired.output if isinstance(expired.output, str) else ""
        stop_failure = getattr(expired, "stop_failure", None)
        last = _last_started_test(stderr)
        detail = (f"UNITTEST_TIME_LIMIT: {module} ({planned:g}s of measured work) did not finish "
                  f"within {limit}s of its own start; "
                  + (f"stopping its processes failed ({stop_failure})" if stop_failure
                     else "its processes were stopped")
                  + (f"; the last test it started: {last}" if last else ""))
        _UNIT_HALTED.set()
        gate = Gate("python-unittest", FAIL, detail, (stdout + stderr).strip())
    else:
        plain = _plain(result.stderr)
        summary = list(_UNITTEST_RAN.finditer(plain))
        verdict = _UNITTEST_OK.search(plain, summary[-1].end()) if summary else None
        passed = verdict is not None
        skipped = _wholly_skipped(plain, summary[-1], verdict) if summary and verdict else None
        if result.returncode == 0 and passed and skipped is not None:
            # SKIP is not a pass: no test of the module is known to have run (AGENTS.md, CONTRIBUTING.md).
            gate = Gate("python-unittest", SKIP, f"{module}: {skipped}")
        elif result.returncode == 0 and passed:
            gate = Gate("python-unittest", PASS)
        else:
            text = (result.stdout + result.stderr).strip()
            lines = text.splitlines()
            detail = " | ".join(lines[-6:]) or f"exit {result.returncode}"
            detail += "".join(f"\n    {note}" for note in _unittest_failure_notes(result.stderr))
            if lines and not summary:
                last = _last_started_test(result.stderr)
                detail += (f"\n    exited with status {_exit_status(result.returncode)} before unittest's result"
                           + (f"; the last test it started: {last}" if last else ""))
            elif result.returncode == 0:
                detail += "\n    exited with status 0 without unittest's OK line"
            gate = Gate("python-unittest", FAIL, detail, text)
    print(f"  unittest: {shown} {gate.status} in {time.monotonic() - started:.0f}s (limit {limit}s)",
          flush=True)
    return ModuleRun(module, gate)


def _unit_lane(unit: UnitBatch, data: ci_test_shards.WeightData,
               classes: dict[str, tuple[str, ...]] | None = None) -> list[ModuleRun]:
    runs: list[ModuleRun] = []
    for module, limit in zip(unit.modules, unit.limits, strict=True):
        if _UNIT_INTERRUPTED.is_set():
            break
        if _UNIT_HALTED.is_set():
            print(f"  unittest: {module} not started (a module reached its time limit)", flush=True)
            runs.append(ModuleRun(module, Gate("python-unittest", NOT_RUN, "not started")))
            continue
        try:
            runs.append(_run_test_module(module, _module_weight(module, data), limit,
                                         (classes or {}).get(module)))
        except _UnitInterrupted:
            break
    return runs


def _raise_interrupt(_signum: int, _frame: object) -> None:
    raise KeyboardInterrupt


def _await_lanes(futures: list[Future[list[ModuleRun]]]) -> list[list[ModuleRun]]:
    # Wake every half second so Ctrl+C reaches this thread on Windows too.
    while wait(futures, timeout=0.5).not_done:
        pass
    return [future.result() for future in futures]


def unit_gate(modules: list[str], classes: dict[str, tuple[str, ...]] | None = None) -> Gate:
    """Run *modules*, each in a process of its own; a module *classes* maps runs only those classes."""
    if not modules:
        return Gate("python-unittest", NOT_RUN, "no matching test module for changed paths")
    try:
        data = ci_test_shards.load_weight_data()
        parallel, alone = plan_unit_batches(modules, data, _unit_jobs())
    except (ci_test_shards.ShardDataError, ValueError) as exc:
        return Gate("python-unittest", FAIL, f"cannot plan the unittest processes: {exc}")
    if len(parallel) > 1:
        print(f"  unittest: {len(parallel)} parallel lane(s)"
              + (f", then {len(alone[0].modules)} module(s) alone" if alone else ""))
    _UNIT_INTERRUPTED.clear()
    _UNIT_HALTED.clear()
    # SIGTERM (and SIGBREAK, Windows's Ctrl+Break) stop the step as Ctrl+C does. Only the main thread
    # can take a signal handler.
    handled = [sig for sig in (getattr(signal, "SIGTERM", None), getattr(signal, "SIGBREAK", None)) if sig]
    previous = ({sig: signal.signal(sig, _raise_interrupt) for sig in handled}
                if threading.current_thread() is threading.main_thread() else {})
    try:
        with ThreadPoolExecutor(max_workers=max(1, len(parallel))) as pool:
            try:
                lanes = _await_lanes([pool.submit(_unit_lane, unit, data, classes) for unit in parallel])
                if alone:
                    lanes += _await_lanes([pool.submit(_unit_lane, alone[0], data, classes)])
            except BaseException:
                # Every lane stops starting modules, and every module still running is stopped with
                # all it started, before the pool waits for its lanes to return.
                _UNIT_INTERRUPTED.set()
                _stop_live_test_processes()
                raise
    finally:
        for sig, handler in previous.items():
            signal.signal(sig, handler)
    if _UNIT_INTERRUPTED.is_set():
        # A console interrupt that ended a module before it reached this thread.
        raise KeyboardInterrupt
    runs = [run for lane in lanes for run in lane]
    failed = [run for run in runs if run.gate.status not in (PASS, NOT_RUN)]
    not_started = [run.module for run in runs if run.gate.status == NOT_RUN]
    narrowed = sorted(module for module in (classes or {}) if module in modules and (classes or {})[module])
    partial = (f"{len(narrowed)} module(s) ran only some classes ({', '.join(narrowed)}); "
               "hosted CI runs every module whole") if narrowed else ""
    if not failed:
        return Gate("python-unittest", PASS, partial)
    details = []
    for run in failed:
        detail = run.gate.detail
        if run.gate.status == FAIL and len(runs) > 1 and not detail.startswith("UNITTEST_TIME_LIMIT"):
            detail = f"[{run.module}] {detail}"
        details.append(detail)
    if not_started:
        details.append(f"not started after the time limit: {', '.join(not_started)}")
    if partial:
        details.append(partial)
    status = FAIL if any(run.gate.status == FAIL for run in failed) else failed[0].gate.status
    output = "\n".join(run.gate.output for run in failed if run.gate.output)
    return Gate("python-unittest", status, "\n".join(details), output)


#: The package.json and lock file that hosted CI and the development container install markdownlint from.
MARKDOWNLINT_FOLDER = ".github/markdownlint"


def markdown_gate(paths: list[str]) -> Gate:
    markdown = [p for p in paths if ci_paths._is_markdown(p)]
    if not markdown:
        return Gate("markdownlint", NOT_RUN, "no changed Markdown")
    node = find_tool("node")
    if node is None:
        return Gate("markdownlint", SKIP, "Node.js is not installed")
    # The version hosted CI installs, from the same file. Nothing is fetched here.
    folder = ROOT / MARKDOWNLINT_FOLDER
    try:
        version = json.loads((folder / "package.json").read_text(encoding="utf-8"))["dependencies"]["markdownlint-cli2"]
    except (OSError, ValueError, KeyError, TypeError) as exc:
        return Gate("markdownlint", FAIL, f"cannot read the version in {MARKDOWNLINT_FOLDER}/package.json: {exc!r}")
    if not isinstance(version, str) or not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", version):
        return Gate("markdownlint", FAIL, f"expected one exact version in {MARKDOWNLINT_FOLDER}/package.json")
    install = f"npm ci --prefix {MARKDOWNLINT_FOLDER} --ignore-scripts"
    script = folder / "node_modules" / "markdownlint-cli2" / "markdownlint-cli2-bin.mjs"
    # The development container carries its own copy, on PATH.
    installed = find_tool("markdownlint-cli2")
    if script.is_file():
        command = [node, str(script)]
    elif installed is not None:
        command = [installed]
    else:
        return Gate("markdownlint", FAIL, f"markdownlint-cli2 is not installed; run {install}")
    gate = _run("markdownlint", [*command, "--no-globs", *markdown],
                timeout=600, expected_banner=f"markdownlint-cli2 v{version}")
    if gate.status == FAIL and gate.detail.startswith("expected markdownlint-cli2 "):
        gate.detail += f"; run {install}"
    return gate


def build_locations() -> dict[str, str]:
    """The Makefile's ``BUILD_ROOT`` and ``BUILD_DIR``, as make resolves them.

    ``BUILD_ROOT ?= build``, ``GAME_NAME ?= mygame`` and
    ``BUILD_DIR ?= $(BUILD_ROOT)/$(GAME_NAME)``; make takes each from the
    environment when it is set there, and so does this.
    """
    build_root = os.environ.get("BUILD_ROOT") or "build"
    game_name = os.environ.get("GAME_NAME") or "mygame"
    build_dir = os.environ.get("BUILD_DIR") or f"{build_root}/{game_name}"
    return {"build_root": build_root, "build_dir": build_dir}


def vulkan_include_flags() -> tuple[list[str], str]:
    """The Makefile's ``VULKAN_INC_FLAGS``, from the same SDK discovery.

    Returns the flags and, when no SDK was found, the discovery's own reason.
    On Linux the default is no SDK at all: the headers are system headers and
    the compiler finds them without a flag, exactly as the Makefile expects.
    """
    try:
        sdk = discover_vulkan_sdk()
    except VulkanSdkError as error:
        return [], str(error)
    root = sdk.as_posix()
    if os.name == "nt":
        return [f"-I{root}/Include", f"-I{root}/include"], ""
    return [f"-I{root}/include"], ""


def strict_compile_command(compiler: str, source: str, vulkan_flags: list[str]) -> tuple[list[str] | None, str]:
    """The strict compile line for *source*, or ``None`` and why it cannot run.

    It cannot run when the source includes a header that only a build step
    writes and that step has not run here.  Imported upstream code takes its
    vendored build's flags instead (`VENDORED_BUILDS`).
    """
    vendored = vendored_build(source)
    if vendored is not None:
        return [compiler, "-fsyntax-only", *vendored.flags, source], ""
    unit = STRICT_C_UNITS.get(source)
    extra: list[str] = []
    leading = [f"-I{include}" for include in unit.leading_includes] if unit is not None else []
    if unit is not None:
        extra.extend(f"-D{define}" for define in unit.defines)
        extra.extend(f"-I{include}" for include in unit.includes)
        extra.extend(unit.warnings)
        locations = build_locations()
        for header in unit.generated:
            directory = header.directory.format(**locations)
            if not (ROOT / directory / header.name).is_file():
                producer = header.producer.format(**locations)
                return None, (
                    f"needs the generated header {directory}/{header.name}, which only "
                    f"`{producer}` writes"
                )
            flag = f"-I{directory}"
            if flag not in extra:
                extra.append(flag)
    return [compiler, *leading, *STRICT_C_FLAGS, *vulkan_flags, *extra, source], ""


def _missing_sdk(output: str) -> str | None:
    """The SDK a failed compile could not find, if that is why it failed."""
    match = _MISSING_HEADER.search(output)
    if not match:
        return None
    if _REAL_ERROR.search(output):
        # The compiler also reported an error that is not the missing header,
        # so the change is broken whether or not the SDK is installed.
        return None
    header = match.group(1)
    for prefix, sdk in _SDK_HEADER_PREFIXES.items():
        if header.startswith(prefix):
            return f"{sdk} ({header}) is not installed"
    if _PSPSDK_HEADER.fullmatch(header):
        return f"the PSPSDK ({header}) is not installed"
    if header == "SDL.h":
        # SDL 2's, which only a PSP program of the homebrew corpus includes: the host code uses SDL3/SDL.h.
        return f"the PSPDEV's SDL 2 ({header}) is not on the host's include path"
    if _LIBCTRU_HEADER.fullmatch(header):
        return f"libctru ({header}) is not installed"
    return None


def c_gate(paths: list[str]) -> Gate:
    sources = [
        p for p in paths
        if PurePosixPath(p).suffix.lower() == ".c" and (ROOT / p).is_file()
    ]
    if not sources:
        headers = [p for p in paths if PurePosixPath(p).suffix.lower() in (".h", ".hpp") and (ROOT / p).is_file()]
        if headers:
            # A header-only change: this gate compiles changed sources only, so the headers
            # are unchecked here and the summary says so (an OK must not read as covering them).
            return Gate("strict-c-compile", NOT_RUN,
                        f"changed header(s) not compiled: {', '.join(headers)}; hosted CI "
                        "(or a local make check) builds them", unchecked=True)
        if ci_paths.classify(paths)["native_runtime"] == "true":
            # A native change with no C file: hosted CI builds it, this local gate compiles sources only.
            return Gate("strict-c-compile", NOT_RUN,
                        "no changed C source; the native_runtime surface changed, which only hosted CI "
                        "(or a local make check) builds", unchecked=True)
        return Gate("strict-c-compile", NOT_RUN, "no changed C source")
    compiler = os.environ.get("CC") or find_tool("gcc") or find_tool("cc")
    if compiler is None:
        return Gate("strict-c-compile", SKIP, "no C compiler on PATH (set CC)")
    vulkan_flags, vulkan_missing = vulkan_include_flags()
    results: list[tuple[str, str, str]] = []
    for source in sources:
        command, reason = strict_compile_command(compiler, source, vulkan_flags)
        if command is None:
            results.append((NOT_RUN, source, reason))
            continue
        gate = _run(f"cc {source}", command, timeout=600)
        if gate.status == FAIL:
            # The whole output: a real error printed before the missing header's last lines still fails.
            sdk = _missing_sdk(gate.output)
            if sdk is not None:
                # A missing SDK header is the environment, not the change: the
                # file was not compiled, so it is a skip and never a pass.
                why = f"{sdk}; {vulkan_missing}" if vulkan_missing and "Vulkan" in sdk else sdk
                results.append((SKIP, source, why))
                continue
        results.append((gate.status, source, gate.detail))
    passed = sum(1 for status, _source, _detail in results if status == PASS)
    for status in (FAIL, SKIP, NOT_RUN):
        named = [f"{source}: {detail}" for found, source, detail in results if found == status]
        if not named:
            continue
        others = [
            f"{found} {source}: {detail}"
            for found, source, detail in results if found not in (PASS, status)
        ]
        summary = " || ".join(named + others)
        return Gate("strict-c-compile", status, f"{summary} || {passed} other file(s) passed"
                    if passed else summary)
    # Beside a source, a header is compiled only where that source includes it, so the pass names it.
    headers = [p for p in paths if PurePosixPath(p).suffix.lower() in (".h", ".hpp") and (ROOT / p).is_file()]
    return Gate("strict-c-compile", PASS, f"{len(sources)} file(s)" + (
        f"; changed header(s) compiled only where these include them: {', '.join(headers)}" if headers else ""))


def docs_gate(paths: list[str]) -> Gate:
    if not any(ci_paths._is_markdown(p) for p in paths):
        return Gate("documentation-freshness", NOT_RUN, "no changed Markdown")
    return _run("documentation-freshness", [GATE_PYTHON, "tools/lint_docs.py"], timeout=300)


def purity_gate(paths: list[str]) -> Gate:
    """Hosted hygiene runs tools/purity_gate.py on every change; locally, when it can matter."""
    if not any(p.startswith("src/rt/") or p == "tools/purity_gate.py" for p in paths):
        return Gate("core-purity", NOT_RUN, "no changed src/rt/ file")
    return _run("core-purity", [GATE_PYTHON, "tools/purity_gate.py"], timeout=300)


def publication_gate() -> tuple[Gate, Gate]:
    """Publication safety, split into contributor and maintainer obligations."""
    try:
        result = _capture([GATE_PYTHON, "tools/policy_sync.py"], timeout=600)
    except subprocess.TimeoutExpired:
        return Gate("publication-policy", FAIL, "policy_sync timed out"), Gate(
            "publication-safety", NOT_RUN, "policy classification did not complete",
        )
    if result.returncode != 0:
        return Gate("publication-policy", FAIL, (result.stdout + result.stderr).strip()[-400:]), Gate(
            "publication-safety", NOT_RUN, "policy classification failed",
        )
    policy = Gate("publication-policy", PASS)

    try:
        audit = _capture(
            [GATE_PYTHON, "tools/publish_audit.py", "--tracked-only", "--worktree",
             "--public-scope", "--provenance-self-consistency"],
            timeout=1800,
        )
    except subprocess.TimeoutExpired:
        return policy, Gate("publication-safety", FAIL, "publish_audit timed out")
    lines = [line.strip() for line in (audit.stdout + audit.stderr).splitlines() if line.strip()]
    # Only the audit's own ``CODE: path: detail`` lines are findings; its hints (such as the
    # stale-control fix) and summary line are not.
    findings = [line for line in lines if AUDIT_FINDING.match(line)]
    maintainer = [line for line in findings if line.split(":", 1)[0] in MAINTAINER_SIDE_CODES]
    contributor = [line for line in findings if line not in maintainer]
    completed = any(line.startswith("publication audit: ") for line in lines)
    clean = audit.returncode == 0 and any(line.startswith("publication audit: OK") for line in lines)
    if contributor:
        return policy, Gate("publication-safety", FAIL, " || ".join(contributor[:6]))
    if not completed or (not maintainer and not clean):
        # Killed, crashed or silent: an audit that did not report its verdict is never a pass.
        return policy, Gate(
            "publication-safety", FAIL,
            f"publish_audit exited {audit.returncode} without a complete verdict: "
            + (" | ".join(lines[-6:]) or "no output"),
        )
    if maintainer:
        codes = sorted({line.split(":", 1)[0] for line in maintainer})
        return policy, Gate(
            "publication-safety", MAINTAINER_SIDE,
            f"{len(maintainer)} finding(s) a maintainer clears by regenerating the controls: "
            + ", ".join(codes),
        )
    return policy, Gate("publication-safety", PASS)


def run(base: str) -> list[Gate]:
    paths = changed_paths(base)
    routing = ci_paths.classify(paths)
    # A file the branch deleted still routes (its removal can break what remains), but the gates that open
    # each named file (ruff, markdownlint) get only the files that exist; the strict compile filters likewise.
    present = [path for path in paths if (ROOT / path).is_file()]
    python_paths = [
        path for path in present
        if path.endswith(".py") and path.startswith(("tools/", "tests/fixtures/"))
    ]
    print(f"contrib-check: base {base}, {len(paths)} changed path(s)")
    for path in paths:
        print(f"  {path}")
    if not paths:
        return [Gate("changed-paths", NOT_RUN, "nothing changed against the base")]
    print("  routing: " + " ".join(
        f"{key}={routing[key]}"
        for key in ("docs_only", "python_tools", "native_runtime", "markdown")
    ))
    set_changes = source_set_changes(base)
    # A moved source is listed under its new name only; the tests that read the old one run too.
    selection = python_test_selection(sorted({*paths, *set_changes}), source_set_changed=bool(set_changes))
    modules = list(selection)
    narrowed = {module: classes for module, classes in selection.items() if classes}
    if modules:
        print("  test modules: " + ", ".join(modules))
    if set_changes and modules:
        print(f"  every test module runs whole: the change adds or removes {', '.join(set_changes)}")
    blockers = narrowing_blockers(paths)
    if blockers and any(module in NARROWABLE_MODULES for module in modules):
        shown = ", ".join(blockers[:3]) + (f" and {len(blockers) - 3} more" if len(blockers) > 3 else "")
        print(f"  every test module runs whole: the change also touches {shown}, which a class "
              "narrowing would leave out could read")
    for module, classes in narrowed.items():
        print(f"  {module}: NARROWED locally to the classes that name a changed file or always run "
              f"(hosted CI runs the whole module): {', '.join(classes)}")
    left = modules_left_to_hosted(paths, modules)
    if left:
        print("  modules that read a changed file, not run whole here: " + ", ".join(left))
    left = hosted_tree_readers(paths, modules)
    if left:
        print("  tree readers left to hosted CI: " + ", ".join(left))
    untested = untested_changes(paths, modules)

    def python_gates(unit: Gate) -> list[Gate]:
        """The Python step's line and, when it does not cover the change, what it leaves out: a
        line of its own beside a result, so that no pass reads as covering those files."""
        if not untested:
            return [unit]
        if not modules:
            return [Gate(unit.name, unit.status, "; ".join(untested), unchecked=True)]
        return [unit, Gate(UNTESTED_GATE, NOT_RUN, "; ".join(untested), unchecked=True)]

    # The fixed gates, each its own job, in the order the summary reports them (ruff first, then
    # the Python step, then the rest), whatever order they finish in.
    fixed: list[Callable[[], list[Gate]]] = [
        lambda: [ruff_gate(python_paths)],
        lambda: [c_gate(paths)],
        lambda: [markdown_gate(present)],
        lambda: [docs_gate(paths)],
        lambda: [purity_gate(paths)],
        lambda: list(publication_gate()),
    ]
    apart = _modules_that_edit_tracked_files(modules)
    alongside = bool(modules) and apart is not None and not apart
    try:
        workers = _gate_jobs(_unit_lanes(modules) if alongside else 0)
    except ValueError as exc:
        return [Gate("gate-jobs", FAIL, str(exc))]
    if not alongside:
        if modules:
            why = ("the test weights could not be read" if apart is None
                   else f"{', '.join(apart)} edit(s) tracked files")
            print(f"  the other gates run after the Python step: {why}; at most {workers} at once")
        else:
            print(f"  the fixed gates run at most {workers} at once")
        unit = unit_gate(modules, classes=narrowed)
        rest = _Background(fixed, workers).result()
        return [rest[0], *python_gates(unit), *rest[1:]]
    print(f"  the other gates run alongside the Python step, at most {workers} at once")
    others = _Background(fixed, workers)
    unit = unit_gate(modules, classes=narrowed)
    rest = others.result()
    return [rest[0], *python_gates(unit), *rest[1:]]


#: Environment variable that sets how many fixed gates (ruff, the strict compile, markdownlint,
#: the documentation lint, the core-purity gate and the publication gates) run at once.
GATE_JOBS_ENV = "CONTRIB_GATE_JOBS"
#: The most heavy jobs a run starts at once by default: the Python step's lanes and the fixed
#: gates together.  The workstation shares its cores with other builds, so this stays small.
DEFAULT_HEAVY_JOBS = 3


def _unit_lanes(modules: list[str]) -> int:
    """Reserve only the lanes the weighted planner will run concurrently."""
    try:
        parallel, alone = plan_unit_batches(modules, ci_test_shards.load_weight_data(), _unit_jobs())
        return max(len(parallel), len(alone))
    except (ci_test_shards.ShardDataError, ValueError):
        return 1  # unit_gate reports the planning error


def _gate_jobs(busy: int) -> int:
    """How many fixed gates run at once beside *busy* test-module processes: ``CONTRIB_GATE_JOBS``
    when set, else what is left of ``DEFAULT_HEAVY_JOBS``, and never fewer than one."""
    raw = os.environ.get(GATE_JOBS_ENV, "").strip()
    if raw:
        try:
            jobs = int(raw)
        except ValueError:
            jobs = 0
        if jobs < 1:
            raise ValueError(f"{GATE_JOBS_ENV} must be a positive integer, got {raw!r}")
        return jobs
    return max(1, DEFAULT_HEAVY_JOBS - busy)


class _Background:
    """Run each of *works* in daemon threads, at most *workers* at once, so an interrupt of the
    main thread is not held up by them.  ``result`` returns their gates in the order of *works*,
    whatever order they finished in."""

    def __init__(self, works: list[Callable[[], list[Gate]]], workers: int = 1) -> None:
        self._works = works
        self._values: list[list[Gate]] = [[] for _ in works]
        self._errors: list[BaseException | None] = [None for _ in works]
        self._next = 0
        self._lock = threading.Lock()
        self._threads = [
            threading.Thread(target=self._drain, name=f"contrib-check-gates-{index}", daemon=True)
            for index in range(max(1, min(workers, len(works))) if works else 0)
        ]
        for thread in self._threads:
            thread.start()

    def _drain(self) -> None:
        while True:
            with self._lock:
                index = self._next
                if index >= len(self._works):
                    return
                self._next += 1
            try:
                self._values[index] = self._works[index]()
            except BaseException as error:  # noqa: BLE001 -- handed to the main thread as raised
                self._errors[index] = error

    def result(self) -> list[Gate]:
        # Wake every half second so Ctrl+C reaches the main thread on Windows too.
        for thread in self._threads:
            while thread.is_alive():
                thread.join(0.5)
        for error in self._errors:
            if error is not None:
                raise error
        return [gate for value in self._values for gate in value]


def _modules_that_edit_tracked_files(modules: list[str]) -> list[str] | None:
    """The selected modules the test weights' ``separate`` groups name, which edit tracked files
    (hosted runners keep them on checkouts of their own); ``None`` when the weights cannot be
    read.  The publication audit reads the tracked tree, so it must not run while they do."""
    try:
        data = ci_test_shards.load_weight_data()
    except ci_test_shards.ShardDataError:
        return None
    names = frozenset().union(*data.separate) if data.separate else frozenset()
    return [module for module in modules if module.rsplit(".", 1)[-1] in names]


def set_gate_python(interpreter: str) -> None:
    """Point the sub-gates at one interpreter for the whole run."""
    global GATE_PYTHON
    GATE_PYTHON = interpreter


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--base", default=os.environ.get("CONTRIB_BASE", "origin/main"),
        help="branch or commit the change is measured against (default: origin/main)",
    )
    parser.add_argument(
        "--python", default=GATE_PYTHON,
        help="interpreter that runs the sub-gates (default: CONTRIB_PYTHON, else this one)",
    )
    args = parser.parse_args(sys.argv[1:] if argv is None else argv)
    set_gate_python(args.python)
    # A sub-gate's output can hold a character the console's encoding lacks; print an escape for it.
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")

    try:
        gates = run(args.base)
    except KeyboardInterrupt:
        print("\ncontrib-check: interrupted; the test processes it had started were stopped", flush=True)
        return 130
    print("")
    for gate in gates:
        detail = f" -- {gate.detail}" if gate.detail else ""
        print(f"  {gate.status:<14} {gate.name}{detail}")
    failed = [gate.name for gate in gates if gate.status == FAIL]
    maintainer = [gate.name for gate in gates if gate.status == MAINTAINER_SIDE]
    skipped = [gate.name for gate in gates if gate.status == SKIP]
    unchecked = [gate.name for gate in gates if gate.status == NOT_RUN and gate.unchecked]
    if maintainer:
        print("\n  a maintainer regenerates PUBLIC_EXPORT.json and the public ledger from the "
              "private trusted ledger (make provenance-refresh); a contributor cannot do that, and these findings are "
              "reported rather than counted as a local failure.")
    if skipped:
        print(f"  SKIPPED (a skipped gate is not a pass): {', '.join(skipped)} -- "
              "each gate's line above gives its reason.")
    if unchecked:
        print(f"  NOT CHECKED here, although the change touches it: {', '.join(unchecked)} -- "
              "hosted CI may check it; OK does not cover it.")
    print(f"\ncontrib-check: {'FAIL (' + ', '.join(failed) + ')' if failed else 'OK'}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
