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
With ``CONTRIB_TEST_JOBS`` above 1 the modules run in that many parallel lanes
planned from the measured weights (``plan_unit_batches``).  A module on the reviewed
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
import builtins
import fnmatch
from collections.abc import Mapping, Sequence
from concurrent.futures import Future, ThreadPoolExecutor, wait
from dataclasses import dataclass
from functools import lru_cache
import math
import os
from pathlib import Path, PurePosixPath
from typing import IO, Callable, NamedTuple
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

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
        recipes=("hle-thread-selftest-build", "$(PSP_ORACLE_SMOKE_EXE)"),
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
               "-Isrc/rt", "-Isrc/core", "-Isrc/rt/atrac3p",
               "-Isrc/rt/atrac3p/libavcodec", "-Isrc/rt/atrac3p/libavutil"),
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
#: (``quick_checks`` in ``.github/workflows/ci.yml``).  Entries are exact paths or ``dir/``
#: prefixes.
DOC_TESTS = {
    "README.md": ("tools.test_readme_images",),
    "docs/images/": ("tools.test_readme_images",),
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
#: ``tests/native/`` but are intentionally NOT selected by ``contrib-check``
#: when those source files change.  Every exclusion carries its explicit reason
#: and is verified by ``tools/test_contrib_check.py`` so no miss hides here.
SOURCE_TEST_EXCLUSIONS: dict[str, str] = {
    "tools.test_production_smoke": (
        "too slow for the local fast path (~971 s in hosted CI); runs full "
        "multi-fixture codegen and native smoke builds"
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
        "writes synthetic src/player/main.c links in temporary Markdown "
        "fixtures; contrib-check runs tools/lint_docs.py directly on docs"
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
             "tools.test_third_party_notices"),
    "src/core/": ("tools.test_dispatch_fatal_policy", "tools.test_title_manifest"),
    "src/rt/": ("tools.test_env_registry", "tools.test_dispatch_c", "tools.test_dispatch_fatal_policy",
                "tools.test_title_manifest"),
    "src/rt/*.c": ("tools.test_perf_attribution",),
    "src/rt/*.h": ("tools.test_perf_attribution",),
    "src/rt/hle*.c": ("tools.test_hle_sources",),
    "tests/native/*_selftest.c": ("tools.test_env_registry",),
}

#: Tree reads ``tree_reading_modules`` cannot see in a module's source, each as
#: ``(directory, pattern, recursive)`` scans with how the module reaches the folder (review of #3706).
#: They count as the module's scans, so ``tree_reader_drift`` holds them to the keys above, and it
#: reports a declared module that no longer globs at all.
TREE_READER_DECLARED_SCANS: dict[str, tuple[tuple[tuple[str, str, bool], ...], str]] = {
    "tools.test_platform_seam": (
        (("src", "*", True),),
        "tree_sources() rglobs root / scope for each scope its caller passes, the default SCOPES or, "
        "for the message-box guard, src",
    ),
    "tools.test_third_party_notices": (
        tuple(("src", pattern, True) for pattern in
              ("LICENSE*", "LICENCE*", "COPYING*", "License*", "MIT*", "Apache*")),
        "_vendored_directory() globs each folder from a runtime source's up to src/rt for its licence text, "
        "a list it takes from the build files",
    ),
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
    "tools.test_compat_manifest": "globs src/rt/*.c for a few of its tests; 47 s hosted",
    "tools.test_contrib_check": (
        "globs src/player/*.h and tests/native/*.c for its strict-compile cases, which contrib-check "
        "runs itself (c_gate); 42 s hosted"),
    "tools.test_cpu_lle": "rglobs src/**/*.c for a few of its tests; 12 s hosted",
    "tools.test_enhancement_package": "globs src/rt/*.c for a few of its tests; 8.5 s hosted",
    "tools.test_native_host_backends": "rglobs src/rt for a few of its tests; 39 s hosted",
    "tools.test_nk_core": "globs src/player/*.c and src/player/ui/*.c for a few of its tests; 6.7 s hosted",
    "tools.test_prereq_fetcher": (
        "rglobs src, src/player and src/rt for a few of its tests (its TestNetworkEgressAllowlist class is "
        "in TREE_READER_TESTS); 39 s hosted"),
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


def _git(*args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run(
        ["git", *args], cwd=ROOT, capture_output=True, text=True, check=check,
    )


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
    """Read ``tools/test_*.py`` sources once per root for literal path matching."""
    tools_dir = root / "tools"
    if not tools_dir.is_dir():
        return ()
    entries: list[tuple[str, Path, str]] = []
    for path in sorted(tools_dir.glob("test_*.py")):
        if not path.is_file():
            continue
        entries.append((f"tools.{path.stem}", path, path.read_text(encoding="utf-8")))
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


#: Names another module gives the checkout's root (``hle_sources.ROOT``, ``from x import ROOT``).
_ROOT_NAMES = frozenset({"ROOT", "REPO_ROOT"})


def _is_checkout_root(node: ast.AST, anchors: frozenset[str]) -> bool:
    """True when *node* in a ``tools/`` module is the checkout's root: ``Path(__file__)...parent.parent``,
    ``Path(__file__)...parents[1]``, a name in *anchors* (``_root_anchors``), ``<module>.ROOT``, or
    ``str()`` or ``Path()`` of one."""
    if _file_parent_depth(node) == 2:
        return True
    if isinstance(node, ast.Subscript):
        return (isinstance(node.value, ast.Attribute) and node.value.attr == "parents"
                and isinstance(node.slice, ast.Constant) and node.slice.value == 1
                and any(isinstance(n, ast.Name) and n.id == "__file__" for n in ast.walk(node.value)))
    if isinstance(node, ast.Name):
        return node.id in anchors
    if isinstance(node, ast.Attribute):
        return node.attr in _ROOT_NAMES
    if (isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id in {"str", "Path"}
            and len(node.args) == 1 and not node.keywords):
        return _is_checkout_root(node.args[0], anchors)
    return False


def _walk(tree: ast.AST) -> list[ast.AST]:
    """``list(ast.walk(tree))``, kept on the tree: the scans below each walk a module several times."""
    cached = getattr(tree, "_nk_walk", None)
    if cached is None:
        cached = list(ast.walk(tree))
        try:
            tree._nk_walk = cached  # type: ignore[attr-defined]
        except AttributeError:
            pass
    return cached  # type: ignore[no-any-return]


def _root_anchors(tree: ast.AST) -> frozenset[str]:
    """Names a ``tools/`` module binds to the checkout's root: ``ROOT = Path(__file__).resolve().parents[1]``,
    ``ROOT = TOOLS.parent``, ``from x import ROOT``, ``REPO = ROOT``, and a parameter whose default is one
    (``def unlisted_hle_files(root: Path = ROOT)``).  A temporary folder (``tmp = Path(d)``) is not one,
    so ``tmp / "src" / "rt"`` is not the checkout's ``src/rt`` (#3609)."""
    anchors: set[str] = set()
    tools_dirs: set[str] = set()
    for node in _walk(tree):
        if isinstance(node, ast.ImportFrom):
            anchors.update(alias.asname or alias.name for alias in node.names if alias.name in _ROOT_NAMES)
    assigns = [(b.target.id, b.value) for b in _bindings(tree)
               if isinstance(b.target, ast.Name) and b.value is not None and not b.aug]
    for _ in range(3):
        for name, value in assigns:
            if _file_parent_depth(value) == 1:
                tools_dirs.add(name)
            elif (_is_checkout_root(value, frozenset(anchors))
                  or (isinstance(value, ast.Attribute) and value.attr == "parent"
                      and isinstance(value.value, ast.Name) and value.value.id in tools_dirs)
                  or (isinstance(value, ast.Call) and isinstance(value.func, ast.Attribute)
                      and value.func.attr == "dirname" and len(value.args) == 1
                      and isinstance(value.args[0], ast.Name) and value.args[0].id in tools_dirs)):
                anchors.add(name)
    names = frozenset(anchors)
    for node in _walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.Lambda)):
            args = node.args
            positional = [*args.posonlyargs, *args.args]
            pairs: list[tuple[ast.arg, ast.expr | None]] = list(
                zip(positional[len(positional) - len(args.defaults):], args.defaults, strict=True))
            pairs += list(zip(args.kwonlyargs, args.kw_defaults, strict=True))
            anchors.update(arg.arg for arg, default in pairs
                           if default is not None and _is_checkout_root(default, names))
    return frozenset(anchors)


def _attribute_key(attr: str, anchors: frozenset[str] | None) -> str:
    """The ``_source_path_env`` key of ``x.<attr>``.  With *anchors* an attribute (``self.root``) is its
    own name, apart from a plain name (``root = ROOT / "src" / "rt"`` in another function)."""
    return attr if anchors is None else "." + attr


def _join_path_div(node: ast.BinOp, env: dict[str, str], anchors: frozenset[str] | None) -> str | None:
    """The repository path ``base / "part" / ...`` names, before ``_extract_source_prefix``.

    Without *anchors* any base the module did not bind is taken as the root, as the literal file
    scan of ``_module_source_paths`` always has (a missed exact file name costs more than a module
    selected by mistake).  With *anchors* that base must be the checkout's root (``_is_checkout_root``),
    a name in *env* or a relative string, or there is no path."""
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
    elif isinstance(cur, ast.Attribute) and _attribute_key(cur.attr, anchors) in env:
        parts.append(env[_attribute_key(cur.attr, anchors)])
    elif anchors is not None and not _is_checkout_root(cur, anchors):
        return None
    parts.reverse()
    return "/".join(_normalise_repo_path(p) for p in parts if p)


def _resolve_path_div(
    node: ast.BinOp, env: dict[str, str], anchors: frozenset[str] | None = None,
) -> str | None:
    joined = _join_path_div(node, env, anchors)
    return None if joined is None else _extract_source_prefix(joined)


def _resolve_path_call(
    node: ast.Call, env: dict[str, str], anchors: frozenset[str] | None = None,
) -> str | None:
    """The ``src/`` or ``tests/native/`` path a ``joinpath``, ``os.path.join`` or ``Path(...)`` call names;
    *anchors* as in ``_join_path_div``."""
    fn = node.func
    base: str | None = None
    if isinstance(fn, ast.Attribute) and fn.attr == "joinpath":
        owner = fn.value
        if isinstance(owner, ast.Name) and owner.id in env:
            base = env[owner.id]
        elif isinstance(owner, ast.BinOp) and isinstance(owner.op, ast.Div):
            base = _resolve_path_div(owner, env) if anchors is None else _join_path_div(owner, env, anchors)
        elif anchors is not None and _is_checkout_root(owner, anchors):
            base = ""
        if anchors is not None and base is None:
            return None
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
        elif not isinstance(arg, ast.Constant) and (known := _folder_of(arg, env, anchors)) is not None:
            parts.append(known)
        elif index == 0 and base is None and (anchors is None or _is_checkout_root(arg, anchors)):
            # Leading anchor such as ROOT or str(ROOT) in os.path.join(ROOT, "src", ...)
            continue
        else:
            return None
    if not parts:
        return None
    joined = "/".join(_normalise_repo_path(p) for p in parts if p)
    return _extract_source_prefix(joined)


def _source_path_env(
    tree: ast.AST, anchors: frozenset[str] | None = None, seed: Mapping[str, str] | None = None,
) -> dict[str, str]:
    """Names a test module assigns a path under ``src/`` or ``tests/native/`` (``RT = ROOT / "src" / "rt"``,
    annotated, in a chain ``A = B = RT``, unpacked ``A, B = RT, CORE``, a walrus); *anchors* as in
    ``_join_path_div``, and *seed* the folders its imports give it (``_import_seed``).  With *anchors* an
    attribute is keyed apart from a plain name (``_attribute_key``), and a class attribute is both."""
    env: dict[str, str] = dict(seed or {})
    bindings = [b for b in _bindings(tree) if b.value is not None and not b.aug]
    in_class = {id(stmt) for node in _walk(tree) if isinstance(node, ast.ClassDef) for stmt in node.body}
    for _ in range(3):
        for binding in bindings:
            target, value = binding.target, binding.value
            assert value is not None
            keys = (
                [target.id] + ([_attribute_key(target.id, anchors)] if id(binding.stmt) in in_class else [])
                if isinstance(target, ast.Name)
                else [_attribute_key(target.attr, anchors)]
            )
            resolved: str | None = None
            if isinstance(value, (ast.BinOp, ast.Call, ast.Name, ast.Attribute)) or (
                    isinstance(value, ast.Constant) and isinstance(value.value, str)):
                resolved = _folder_of(value, env, anchors)
            if resolved:
                env.update(dict.fromkeys(keys, resolved))
    return env


@lru_cache(maxsize=512)
def _module_source_paths(root: Path, module_path: Path, text: str) -> frozenset[str]:
    """Extract existing ``src/`` and ``tests/native/`` paths referenced by *module_path*."""
    return frozenset().union(*_module_source_scopes(root, module_path, text).values())


#: The scope of a reference made outside every top-level class: module constants, helpers,
#: ``setUpModule``. Such a reference can reach any test in the module.
MODULE_SCOPE = ""


@lru_cache(maxsize=512)
def _module_source_scopes(root: Path, module_path: Path, text: str) -> dict[str, frozenset[str]]:
    """Existing ``src/`` and ``tests/native/`` paths referenced by *module_path*, by scope.

    The key is the name of the top-level class whose body (its decorators and bases included)
    holds the reference, or ``MODULE_SCOPE`` for one anywhere else.  Name resolution is the
    same for every scope: a path bound to a name anywhere in the module resolves everywhere,
    so the union of the scopes is exactly what the whole-module scan finds."""
    existing, by_basename = _existing_source_files(root)
    tree = ast.parse(text, filename=str(module_path))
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
                            matches = by_basename.get(inc, ())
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
    changed document, with its run-time reads and why none of them can see a prose document.
    Every class it does not list runs for a document change, and a module with none runs whole."""

    keep: dict[str, str]
    drop: dict[str, tuple[tuple[str, ...], str]]
    document_drop: Mapping[str, tuple[tuple[str, ...], str]] | None = None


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
    """True for a prose document (``PROSE_ROOT_DOCUMENTS`` or ``docs/*.md``): a page people read
    that no build step, package step or Makefile parse reads.  ``TestNarrowableModuleReviews``
    checks that the Makefile names none of them outside an error message, and that no package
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

#: The only test modules whose classes are narrowed; every other module runs whole when
#: selected.  Listing a module is a review of every class in it (``NarrowableModule``);
#: ``TestNarrowableModuleReviews`` fails when a listed module gains a class or a dropped
#: class gains a run-time read the review did not cover.
NARROWABLE_MODULES: dict[str, NarrowableModule] = {
    # Reviewed against the per-class times of one local run of the whole module (1114 s): the
    # eight dropped classes took 769 s of it.
    "tools.test_build_truth": NarrowableModule(
        keep={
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


def _folder_of(node: ast.AST, env: dict[str, str], anchors: frozenset[str] | None) -> str | None:
    """The ``src/`` or ``tests/native/`` folder an expression names (see ``_scans_of``), or None."""
    if isinstance(node, ast.Name):
        return env.get(node.id)
    if isinstance(node, ast.Attribute):
        return env.get(_attribute_key(node.attr, anchors))
    if isinstance(node, ast.NamedExpr):
        return _folder_of(node.value, env, anchors)
    if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
        return _resolve_path_div(node, env, anchors)
    if isinstance(node, ast.Call):
        fn = node.func
        if isinstance(fn, ast.Attribute) and fn.attr in _SAME_FOLDER_METHODS and not node.args:
            return _folder_of(fn.value, env, anchors)
        if isinstance(fn, ast.Name) and fn.id == "str" and len(node.args) == 1 and not node.keywords:
            return _folder_of(node.args[0], env, anchors)
        return _resolve_path_call(node, env, anchors)
    if isinstance(node, ast.Constant) and isinstance(node.value, str):
        candidate = _normalise_repo_path(node.value)
        if candidate in {"src", "tests/native"} or candidate.startswith(SOURCE_TEST_ROOTS):
            return candidate
    return None


#: ``Path`` methods that return the same folder (``RT.resolve()``).
_SAME_FOLDER_METHODS = frozenset({"resolve", "absolute", "expanduser"})


def _folders_of(node: ast.AST, env: dict[str, str], anchors: frozenset[str] | None) -> list[str]:
    """Every folder an expression can name: ``_folder_of``, or each branch of ``RT if x else CORE``,
    ``a or b`` and a walrus."""
    if isinstance(node, ast.IfExp):
        return _folders_of(node.body, env, anchors) + _folders_of(node.orelse, env, anchors)
    if isinstance(node, ast.BoolOp):
        return [folder for value in node.values for folder in _folders_of(value, env, anchors)]
    if isinstance(node, ast.NamedExpr):
        return _folders_of(node.value, env, anchors)
    folder = _folder_of(node, env, anchors)
    return [] if folder is None else [folder]


class _Binding(NamedTuple):
    """One binding of a name or attribute: ``target`` takes ``value`` (None when the module computes it
    in a way that gives no value per target, an unpacked call), ``whole`` is the whole right-hand side,
    ``aug`` is true for ``+=`` and its kin, and ``stmt`` is the statement that binds it."""
    target: ast.Name | ast.Attribute
    value: ast.expr | None
    whole: ast.expr
    aug: bool
    stmt: ast.AST


def _flatten_target(
    target: ast.AST, value: ast.expr | None, whole: ast.expr, aug: bool, stmt: ast.AST, out: list[_Binding],
) -> None:
    if isinstance(target, (ast.Name, ast.Attribute)):
        out.append(_Binding(target, value, whole, aug, stmt))
    elif isinstance(target, (ast.Tuple, ast.List)):
        if (isinstance(value, (ast.Tuple, ast.List)) and len(value.elts) == len(target.elts)
                and not any(isinstance(e, ast.Starred) for e in (*value.elts, *target.elts))):
            for part, item in zip(target.elts, value.elts, strict=True):
                _flatten_target(part, item, whole, aug, stmt, out)
        else:
            for part in target.elts:
                _flatten_target(part, None, whole, aug, stmt, out)
    elif isinstance(target, ast.Starred):
        _flatten_target(target.value, None, whole, aug, stmt, out)


def _bindings(tree: ast.AST) -> list[_Binding]:
    """Every name or attribute a module binds by ``=`` (a chain ``A = B = x`` and an unpacking
    ``A, B = x, y`` included), an annotated ``=``, an augmented ``=`` and a walrus."""
    cached = getattr(tree, "_nk_bindings", None)
    if cached is not None:
        return list(cached)
    out: list[_Binding] = []
    for node in _walk(tree):
        if isinstance(node, ast.Assign):
            for target in node.targets:
                _flatten_target(target, node.value, node.value, False, node, out)
        elif isinstance(node, ast.AnnAssign) and node.value is not None:
            _flatten_target(node.target, node.value, node.value, False, node, out)
        elif isinstance(node, ast.AugAssign):
            _flatten_target(node.target, node.value if isinstance(node.op, ast.Add) else None,
                            node.value, True, node, out)
        elif isinstance(node, ast.NamedExpr):
            _flatten_target(node.target, node.value, node.value, False, node, out)
        elif isinstance(node, (ast.With, ast.AsyncWith)):
            for item in node.items:
                if item.optional_vars is not None:
                    _flatten_target(item.optional_vars, None, item.context_expr, False, node, out)
    try:
        tree._nk_bindings = list(out)  # type: ignore[attr-defined]
    except AttributeError:
        pass
    return out


def _dotted_key(node: ast.AST) -> str | None:
    """The key of a name or attribute in the sequence and taint maps: ``FOLDERS`` or ``.FOLDERS``."""
    if isinstance(node, ast.Name):
        return node.id
    if isinstance(node, ast.Attribute):
        return "." + node.attr
    return None


def _target_keys(target: ast.AST) -> list[str]:
    return [key for node in ast.walk(target) if isinstance(node, (ast.Name, ast.Attribute))
            and (key := _dotted_key(node)) is not None]


#: The calls that hand their (first or second) argument's items on unchanged, for the purpose of which folders
#: a loop visits (an order, a type or a copy does not matter).
_SEQUENCE_WRAPPERS = frozenset({"list", "tuple", "set", "frozenset", "sorted", "reversed", "iter", "filter"})

#: One loop or comprehension generator: the loop node, its target, its iterable and its body.
_Region = tuple[ast.AST, ast.expr, ast.expr, Sequence[ast.AST]]

_Items = tuple[list[ast.expr], bool]


def _loop_regions(tree: ast.AST) -> list[_Region]:
    """Each ``for`` loop and comprehension generator in *tree*."""
    regions: list[_Region] = []
    for loop in _walk(tree):
        if isinstance(loop, (ast.For, ast.AsyncFor)):
            regions.append((loop, loop.target, loop.iter, loop.body))
        elif isinstance(loop, (ast.ListComp, ast.SetComp, ast.GeneratorExp, ast.DictComp)):
            regions.extend((loop, generator.target, generator.iter, [loop]) for generator in loop.generators)
    return regions


def _all_arguments(args: ast.arguments) -> list[ast.arg]:
    return [*args.posonlyargs, *args.args, *args.kwonlyargs, *([args.vararg] if args.vararg else []),
            *([args.kwarg] if args.kwarg else [])]


def _scope_maps(tree: ast.AST) -> tuple[dict[int, int], dict[int, int]]:
    """For each node, the id of the innermost function it is in (0 for the module), and for each function the
    scope it is defined in."""
    scope_of: dict[int, int] = {}
    outer: dict[int, int] = {}
    stack: list[tuple[ast.AST, int]] = [(tree, 0)]
    while stack:
        node, scope = stack.pop()
        scope_of[id(node)] = scope
        inner = scope
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            outer[id(node)] = scope
            inner = id(node)
        stack.extend((child, inner) for child in ast.iter_child_nodes(node))
    return scope_of, outer


#: ``Path`` methods that give back the folder or a path under it.
_PATH_METHODS = frozenset({"joinpath", "resolve", "absolute", "expanduser", "with_name", "relative_to"})

#: The attributes of a path that are paths too, and the names Python gives every module.
_PATH_ATTRIBUTES = frozenset({"parent", "parents", "with_suffix", "with_stem"})
_BUILTIN_NAMES = frozenset(dir(builtins)) | {"__file__", "__name__"}

#: The standard modules whose calls give back a result object with fields of its own (a process, a temporary
#: folder) that never holds a folder of the checkout.
_RESULT_MODULES = frozenset({"subprocess", "tempfile", "shutil", "hashlib", "json", "re", "zipfile", "tarfile"})

#: The expression forms the proof in ``_expression_facts`` accepts; any other node (a form this table does not
#: list, a new one in a later Python) makes the owner unaccounted for and is reported.
_MODELLED_NODES = (
    ast.Constant, ast.Name, ast.Attribute, ast.Subscript, ast.Slice, ast.Tuple, ast.List, ast.Set, ast.Dict,
    ast.BinOp, ast.UnaryOp, ast.BoolOp, ast.Compare, ast.IfExp, ast.Call, ast.keyword, ast.Starred, ast.JoinedStr,
    ast.FormattedValue, ast.NamedExpr, ast.Lambda, ast.ListComp, ast.SetComp, ast.DictComp, ast.GeneratorExp,
    ast.comprehension, ast.arguments, ast.arg, ast.Yield, ast.YieldFrom, ast.Await, ast.operator, ast.unaryop,
    ast.boolop, ast.cmpop, ast.expr_context)

#: The calls that read a name or an attribute by a string or list the module's constants do not show.
_REFLECTION = frozenset({"getattr", "vars", "globals", "locals", "eval", "exec", "__import__"})

#: The methods that hand back a container's contents, or a copy or a combination of them.
_CONTAINER_METHODS = frozenset({
    "keys", "values", "items", "get", "copy", "pop", "popitem", "setdefault", "union", "intersection",
    "difference", "symmetric_difference"})


class _Mutation(NamedTuple):
    """A container filled in place after it is bound: ``key`` is the container, ``elements`` the values added
    one at a time (``append``, ``add``, ``insert``, an item assignment), ``items`` the sequences whose items are
    added (``extend``, a slice assignment), ``pairs`` the (key, value) entries added to a mapping
    (``setdefault``, ``update``, an item assignment) and ``opaque`` the added values whose shape is not known."""
    key: str
    scope: int
    elements: list[ast.expr]
    items: list[ast.expr]
    pairs: list[tuple[ast.expr, ast.expr]]
    opaque: list[ast.expr]


def _mutations(tree: ast.AST, scope_of: Mapping[int, int]) -> list[_Mutation]:
    """The in-place fills of a container in *tree*: ``F.append(x)``, ``F.extend(xs)``, ``D["k"] = x``,
    ``F[:] = xs``, ``D.setdefault(k, x)``, ``D.update(...)``, and the unbound ``list.append(F, x)``."""
    out: list[_Mutation] = []
    for node in _walk(tree):
        scope = scope_of.get(id(node), 0)
        if isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute):
            target: ast.AST = node.func.value
            args = list(node.args)
            if isinstance(target, ast.Name) and target.id in {"list", "dict", "set", "deque"} and args:
                target, args = args[0], args[1:]
            key = _dotted_key(target)
            if key is None:
                continue
            method = node.func.attr
            if method in {"append", "add", "appendleft"} and args:
                out.append(_Mutation(key, scope, [args[0]], [], [], []))
            elif method == "insert" and len(args) >= 2:
                out.append(_Mutation(key, scope, [args[1]], [], [], []))
            elif method in {"extend", "extendleft", "symmetric_difference_update"} and args:
                out.append(_Mutation(key, scope, [], [args[0]], [], []))
            elif method == "setdefault" and len(args) >= 2:
                out.append(_Mutation(key, scope, [args[1]], [], [(args[0], args[1])], []))
            elif method == "update":
                pairs: list[tuple[ast.expr, ast.expr]] = [
                    (ast.Constant(k.arg), k.value) for k in node.keywords if k.arg is not None]
                opaque = [k.value for k in node.keywords if k.arg is None]
                for arg in args:
                    if isinstance(arg, ast.Dict) and all(k is not None for k in arg.keys):
                        pairs += [(k, v) for k, v in zip(arg.keys, arg.values, strict=True) if k is not None]
                    else:
                        opaque.append(arg)
                out.append(_Mutation(key, scope, [v for _, v in pairs], [], pairs, opaque))
            continue
        targets: list[ast.expr] = []
        value: ast.expr | None = None
        if isinstance(node, ast.Assign):
            targets, value = list(node.targets), node.value
        elif isinstance(node, (ast.AnnAssign, ast.AugAssign)) and node.value is not None:
            targets, value = [node.target], node.value
        for target_expr in targets:
            if not isinstance(target_expr, ast.Subscript) or value is None:
                continue
            key = _dotted_key(target_expr.value)
            if key is None:
                continue
            if isinstance(target_expr.slice, ast.Slice):
                out.append(_Mutation(key, scope, [], [value], [], []))
            else:
                out.append(_Mutation(key, scope, [value], [], [(target_expr.slice, value)], []))
    return out


def _share_mutations(mutations: list[_Mutation], tree: ast.AST) -> list[_Mutation]:
    """Each in-place fill, repeated for every name that holds the same container: ``G = F`` (then ``G.append(x)``
    fills ``F``) and a container passed to a function of the module (``fill(F)`` where ``fill`` appends to its
    parameter)."""
    if not mutations:
        return mutations
    parent: dict[str, str] = {}

    def find(key: str) -> str:
        while parent.get(key, key) != key:
            key = parent[key]
        return key

    def union(a: str | None, b: str | None) -> None:
        if a is not None and b is not None:
            parent[find(a)] = find(b)

    defs: dict[str, list[ast.FunctionDef | ast.AsyncFunctionDef]] = {}
    for node in _walk(tree):
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
            defs.setdefault(node.name, []).append(node)
    for binding in _bindings(tree):
        if not binding.aug and isinstance(binding.value, (ast.Name, ast.Attribute)):
            union(_dotted_key(binding.target), _dotted_key(binding.value))
    for node in _walk(tree):
        if not isinstance(node, ast.Call):
            continue
        fn = node.func
        callee = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
        for definition in defs.get(callee, ()):
            params = [a.arg for a in (*definition.args.posonlyargs, *definition.args.args)]
            if params and params[0] in {"self", "cls"} and isinstance(fn, ast.Attribute):
                params = params[1:]
            for arg, param in zip(node.args, params, strict=False):
                union(_dotted_key(arg), param)
            by_name = {a.arg for a in definition.args.kwonlyargs} | set(params)
            for keyword in node.keywords:
                if keyword.arg in by_name:
                    union(_dotted_key(keyword.value), keyword.arg)
    members: dict[str, list[str]] = {}
    for key in {*parent, *parent.values()}:
        members.setdefault(find(key), []).append(key)
    shared: list[_Mutation] = []
    for mutation in mutations:
        shared.append(mutation)
        shared.extend(mutation._replace(key=other)
                      for other in members.get(find(mutation.key), ()) if other != mutation.key)
    return shared


class _TreeFacts:
    """What the scan of one module knows besides its folder aliases (*env*): the sequences its constants bind
    (``FOLDERS = (RT, CORE)``, annotated, ``+=``, unpacked, walrus, a class attribute), and the names that
    hold a folder (or a sequence of them) the scan does not resolve (*bearing*, by function): a name bound to
    an expression that derives from a folder, a loop target over one, a function that returns one, a parameter
    a call hands one to.  A glob of a bearing name that no scan accounts for is reported by
    ``tree_reader_unfollowed``."""

    def __init__(self, tree: ast.AST, env: dict[str, str], anchors: frozenset[str],
                 foreign: frozenset[str] = frozenset(), modules: Mapping[str, frozenset[str]] | None = None,
                 seed: Mapping[str, str] | None = None) -> None:
        self.tree = tree
        self.seed: Mapping[str, str] = seed or {}
        self._stores: dict[str, list[bool]] | None = None
        self._imported: set[str] = set()
        self._module_holders: set[str] = set()
        self._dirty: set[str] | None = None
        self._called_attributes: set[int] | None = None
        self._reflective_fill = False
        self._source_map: dict[str, list[ast.AST]] | None = None
        self._global_names: dict[int, set[str]] = {}
        self._import_module: dict[str, str] = {}
        self.env, self.anchors, self.foreign = env, anchors, foreign
        self.modules: Mapping[str, frozenset[str]] = modules or {}
        self.bindings = _bindings(tree)
        self.regions = _loop_regions(tree)
        self.scope_of, self.outer = _scope_maps(tree)
        self.class_bound = {id(stmt) for node in _walk(tree) if isinstance(node, ast.ClassDef)
                            for stmt in node.body}
        self.mutations = _share_mutations(_mutations(tree, self.scope_of), tree)
        self.dict_incomplete: set[str] = set()
        self._live: tuple[dict[str, list[ast.Dict]], set[str]] = ({}, set())
        self.bearing: set[tuple[int, str]] = set()
        self.constructors: set[str] = set()
        self.rebound = {key for binding in self.bindings if binding.aug
                        and not (isinstance(binding.stmt, ast.AugAssign) and isinstance(binding.stmt.op, ast.Add))
                        for key in _target_keys(binding.target)}
        self.constants: dict[str, _Items] = {}
        self.dicts: dict[str, list[ast.Dict]] = {}
        #: the (function, name) pairs a function binds itself: a name it binds shadows the module's
        self.local_names = {(self.scope(n), n.id) for n in _walk(tree)
                            if isinstance(n, ast.Name) and isinstance(n.ctx, ast.Store) and self.scope(n) != 0}
        self.local_names |= {(self.scope(n), n.arg) for n in _walk(tree) if isinstance(n, ast.arg)}
        self.local_names -= {(self.scope(n), name) for n in _walk(tree) if isinstance(n, (ast.Global, ast.Nonlocal))
                             for name in n.names}
        self._derive_bearing(tree)
        self.ambiguous = self._spread_ambiguous(self._names_bound_to_different_folders())
        self.rebound |= self.ambiguous
        self._derive_constants()

    def _spread_ambiguous(self, names: set[str]) -> set[str]:
        """A name bound from a name that took two folders (``X = R`` after ``R`` took two) took them too."""
        again = True
        while again:
            again = False
            for binding in self.bindings:
                key = _dotted_key(binding.target)
                if key is None or key in names or binding.value is None:
                    continue
                if any(_dotted_key(n) in names for n in ast.walk(binding.value)
                       if isinstance(n, (ast.Name, ast.Attribute))):
                    names.add(key)
                    again = True
        return names

    def _names_bound_to_different_folders(self) -> set[str]:
        """A name the module binds to two folders (``X = RT`` in one branch and ``X = CORE`` in another): which
        one a glob of it reads depends on where it runs."""
        seen: dict[str, set[str | None]] = {
            name: {folder} for name, folder in self.seed.items() if not name.startswith(".")}
        for binding in self.bindings:
            key = _dotted_key(binding.target)
            if key is None or binding.aug or binding.value is None:
                continue
            folder = (_folder_of(binding.value, self.env, self.anchors)
                      if isinstance(binding.value, (ast.BinOp, ast.Call, ast.Name, ast.Attribute)) else None)
            if folder is not None:
                seen.setdefault(key, set()).add(folder)
                if isinstance(binding.target, ast.Name) and id(binding.stmt) in self.class_bound:
                    seen.setdefault("." + key, set()).add(folder)
        return {key for key, folders in seen.items() if len(folders) > 1}

    @property
    def carries_folders(self) -> bool:
        """The module binds, imports or passes on a ``src/`` or ``tests/native/`` folder in some form."""
        return bool(self.env or self.foreign or any(self.modules.values()) or self.bearing)

    def _bound_scope(self, node: ast.AST, name: str) -> int:
        """The scope a name that *node* binds belongs to: its function, or the module for a ``global`` name."""
        scope = self.scope(node)
        return 0 if scope and name in self._global_names.get(scope, ()) else scope

    def _resolve(self, name: str, scope: int, stores: Mapping[str, object] | None = None) -> str | None:
        """The key of the binding *name* reads in *scope*: the innermost enclosing scope that binds it."""
        known = self._store_sites() if stores is None else stores
        while True:
            key = f"{scope}:{name}"
            if key in known:
                return key
            if scope == 0:
                return None
            scope = self.outer.get(scope, 0)

    def _store_sites(self) -> dict[str, list[bool]]:
        """For each name (``scope:x``) and attribute (``.x``) the module binds, one flag per binding site: True
        when a form the guard models binds it (an assignment it follows, a loop or comprehension target, a
        ``with`` target, a parameter, a ``def`` or ``class``, an import, an ``except ... as``), False for a form
        it does not (a ``match`` capture, an attribute as a loop target, a name that is also bound by an import)."""
        if self._stores is not None:
            return self._stores
        self._global_names = {self.scope(n): set(n.names) for n in _walk(self.tree) if isinstance(n, ast.Global)}
        modeled = {id(b.target) for b in self.bindings}
        for _loop, target, iterable, _body in self.regions:
            if not any(isinstance(n, ast.Name) and n.id in _REFLECTION for n in ast.walk(iterable)):
                modeled.update(id(n) for n in ast.walk(target) if isinstance(n, ast.Name))
        stores: dict[str, list[bool]] = {}
        imported: set[str] = set()
        declared = {id(n.target) for n in _walk(self.tree) if isinstance(n, ast.AnnAssign) and n.value is None}

        def add(key: str, ok: bool) -> None:
            stores.setdefault(key, []).append(ok)

        for node in _walk(self.tree):
            if id(node) in declared:
                continue  # ``x: int`` declares a name without binding it
            if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store):
                add(f"{self._bound_scope(node, node.id)}:{node.id}", id(node) in modeled)
            elif isinstance(node, ast.Attribute) and isinstance(node.ctx, ast.Store):
                add("." + node.attr, id(node) in modeled)
            elif isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)):
                add(f"{self.scope(node)}:{node.name}", True)
                add("." + node.name, True)
                if isinstance(node, ast.ClassDef):
                    for stmt in node.body:
                        for target in (stmt.targets if isinstance(stmt, ast.Assign) else
                                       [stmt.target] if isinstance(stmt, ast.AnnAssign) and stmt.value is not None
                                       else []):
                            if isinstance(target, ast.Name):
                                add("." + target.id, True)
            elif isinstance(node, ast.arg):
                add(f"{self.scope(node)}:{node.arg}", True)
            elif isinstance(node, (ast.Import, ast.ImportFrom)):
                for alias in node.names:
                    bound = alias.asname or alias.name.split(".")[0]
                    key = f"{self.scope(node)}:{bound}"
                    imported.add(key)
                    add(key, bound not in self.foreign)
                    module = alias.name if isinstance(node, ast.Import) else (node.module or "")
                    self._import_module[key] = module.split(".")[0]
            elif isinstance(node, ast.ExceptHandler) and node.name:
                add(f"{self.scope(node)}:{node.name}", True)
            elif isinstance(node, (ast.MatchAs, ast.MatchStar)) and node.name:
                add(f"{self.scope(node)}:{node.name}", False)
            elif isinstance(node, ast.MatchMapping) and node.rest:
                add(f"{self.scope(node)}:{node.rest}", False)
        modeled_ids = {id(b.target) for b in self.bindings}
        for node in _walk(self.tree):  # ``from paths import RT as R`` and also ``R = CORE``
            if isinstance(node, ast.Name) and isinstance(node.ctx, ast.Store) and id(node) in modeled_ids:
                key = f"{self._bound_scope(node, node.id)}:{node.id}"
                if key in imported and node.id not in self.seed:
                    stores[key].append(False)
        for _loop, target, iterable, _body in self.regions:  # a loop over a name nothing binds (``import *``)
            scope = self.scope(_loop)
            if any(isinstance(n, ast.Name) and self._resolve(n.id, scope, stores) is None
                   and n.id not in _BUILTIN_NAMES and n.id not in self.anchors for n in ast.walk(iterable)):
                for n in ast.walk(target):
                    if isinstance(n, ast.Name):
                        stores.setdefault(f"{self._bound_scope(n, n.id)}:{n.id}", []).append(False)
        # ``self.nk_cli = nk_cli``: a name or attribute that only ever holds an imported module
        holders: dict[str, bool] = {}
        for binding in self.bindings:
            spelled = _dotted_key(binding.target)
            if spelled is None:
                continue
            key = spelled if spelled.startswith(".") else f"{self._bound_scope(binding.target, spelled)}:{spelled}"
            value = binding.value
            is_module = False
            if not binding.aug and isinstance(value, ast.Name):
                source = self._resolve(value.id, self.scope(value), stores)
                is_module = source in imported and len(stores.get(source or "", ())) == 1
            holders[key] = holders.get(key, True) and is_module
        self._stores = stores
        self._imported = imported
        self._module_holders = {key for key, only in holders.items() if only}
        return stores

    def _target_key(self, node: ast.AST) -> str | None:
        """The key a target node binds: ``scope:x`` for a name, ``.x`` for an attribute."""
        if isinstance(node, ast.Name):
            return f"{self._bound_scope(node, node.id)}:{node.id}"
        if isinstance(node, ast.Attribute):
            return "." + node.attr
        return None

    def _sources(self) -> dict[str, list[ast.AST]]:
        """What each name or attribute is bound from: the value of an assignment, the iterable of a loop or a
        comprehension, the context of a ``with``, the arguments of every call of a function of the module (for
        its parameter), the defaults of a parameter, and what a function or an iterable class returns."""
        if self._source_map is not None:
            return self._source_map
        sources: dict[str, list[ast.AST]] = {}
        self._source_map = sources

        def add(key: str | None, node: ast.AST | None) -> None:
            if key is not None and node is not None:
                sources.setdefault(key, []).append(node)

        for binding in self.bindings:
            value = binding.value if binding.value is not None else binding.whole
            add(self._target_key(binding.target), value)
            if id(binding.stmt) in self.class_bound and isinstance(binding.target, ast.Name):
                add("." + binding.target.id, value)
        for _loop, target, iterable, _body in self.regions:
            for n in ast.walk(target):
                add(self._target_key(n), iterable)
        defs: dict[str, list[ast.FunctionDef | ast.AsyncFunctionDef]] = {}
        in_class: set[int] = set()
        for node in _walk(self.tree):
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
                defs.setdefault(node.name, []).append(node)
                for n in _walk(node):
                    if isinstance(n, (ast.Return, ast.Yield, ast.YieldFrom)):
                        add(f"{self.scope(node)}:{node.name}", n.value)
                        add("." + node.name, n.value)
                args = node.args
                positional = [*args.posonlyargs, *args.args]
                for a, default in zip(positional[len(positional) - len(args.defaults):], args.defaults, strict=True):
                    add(f"{id(node)}:{a.arg}", default)
                for kwarg, kw_default in zip(args.kwonlyargs, args.kw_defaults, strict=True):
                    add(f"{id(node)}:{kwarg.arg}", kw_default)
            elif isinstance(node, ast.Lambda):
                args = node.args
                positional = [*args.posonlyargs, *args.args]
                for a, default in zip(positional[len(positional) - len(args.defaults):], args.defaults, strict=True):
                    add(f"{self.scope(node)}:{a.arg}", default)
            elif isinstance(node, ast.ClassDef):
                in_class.update(id(stmt) for stmt in node.body)
                for stmt in node.body:
                    if isinstance(stmt, (ast.FunctionDef, ast.AsyncFunctionDef)):
                        if stmt.name == "__init__":
                            defs.setdefault(node.name, []).append(stmt)
                        if stmt.name in {"__iter__", "__getitem__", "__next__"}:
                            for n in _walk(stmt):
                                if isinstance(n, (ast.Return, ast.Yield, ast.YieldFrom)):
                                    add(f"{self.scope(node)}:{node.name}", n.value)
        for node in _walk(self.tree):
            if not isinstance(node, ast.Call):
                continue
            fn = node.func
            name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
            for definition in defs.get(name, ()):
                static = any(isinstance(d, ast.Name) and d.id == "staticmethod" for d in definition.decorator_list)
                params = [a.arg for a in (*definition.args.posonlyargs, *definition.args.args)]
                if params and not static and (
                        (id(definition) in in_class and isinstance(fn, ast.Attribute)) or name in self.constructors):
                    params = params[1:]
                every = [*params, *(a.arg for a in definition.args.kwonlyargs),
                         *(a.arg for a in (definition.args.vararg, definition.args.kwarg) if a is not None)]
                for index, arg in enumerate(node.args):
                    reaches = every if isinstance(arg, ast.Starred) or index >= len(params) else [params[index]]
                    for param in reaches:
                        add(f"{id(definition)}:{param}", arg)
                for keyword in node.keywords:
                    named = ([keyword.arg] if keyword.arg in every else
                             ([definition.args.kwarg.arg] if definition.args.kwarg else [])
                             ) if keyword.arg is not None else every
                    for param in named:
                        add(f"{id(definition)}:{param}", keyword.value)
        return sources

    def _dirty_keys(self) -> set[str]:
        """The names and attributes whose value the guard cannot account for: bound by a form it does not model,
        or bound from something it cannot account for (an alias, a loop over a list, a parameter a call hands
        one, what a function returns).  The proof is closed: a form this method does not list is dirty."""
        if self._dirty is not None:
            return self._dirty
        stores = self._store_sites()
        dirty = {key for key, sites in stores.items() if not all(sites)}
        dirty |= self._deep_fills()
        dirty |= {key for key in stores if key.split(":")[-1] in self.ambiguous or key in self.ambiguous}
        depends: dict[str, set[str]] = {}
        for key, nodes in self._sources().items():
            if key in dirty:
                continue
            for node in nodes:
                immediate, keys = self._expression_facts(node)
                if immediate is not None:
                    dirty.add(key)
                    break
                depends.setdefault(key, set()).update(keys)
        again = True
        while again:
            again = False
            for key, keys in depends.items():
                if key not in dirty and not keys.isdisjoint(dirty):
                    dirty.add(key)
                    again = True
        self._dirty = dirty
        return dirty

    def _deep_fills(self) -> set[str]:
        """The containers filled through a call or a subscript the guard does not follow: ``D.setdefault(k, []).append(RT)``,
        ``D[k].append(RT)``, ``D.get(k).add(RT)``.  The name at the root of the receiver is not accounted for."""
        found: set[str] = set()
        for node in _walk(self.tree):
            if not (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute)):
                continue
            receiver = node.func.value
            if not isinstance(receiver, (ast.Call, ast.Subscript)):
                continue
            if not any(self.derives(a, self.scope(node)) for a in (*node.args, *(k.value for k in node.keywords))):
                continue
            while True:
                if isinstance(receiver, ast.Call):
                    receiver = receiver.func
                elif isinstance(receiver, ast.Subscript):
                    receiver = receiver.value
                elif isinstance(receiver, ast.Attribute) and receiver.attr in _CONTAINER_METHODS:
                    receiver = receiver.value
                else:
                    break
            if isinstance(receiver, ast.Name):
                key = self._resolve(receiver.id, self.scope(node))
                if key is not None:
                    found.add(key)
            elif isinstance(receiver, ast.Attribute):
                found.add("." + receiver.attr)
        return found

    def _expression_facts(self, expr: ast.AST) -> tuple[str | None, set[str]]:
        """Why *expr* is not accounted for on its own (a form that is not modelled, a name nothing binds, an
        attribute nothing binds, ``getattr`` and its kin), and the names and attributes it reads."""
        stores = self._store_sites()
        keys: set[str] = set()
        reason: list[str] = []
        reflective_calls: set[int] = set()

        def visit(node: ast.AST) -> None:
            if reason:
                return
            if isinstance(node, ast.Name):
                if isinstance(node.ctx, ast.Store):
                    return
                if node.id in _REFLECTION and id(node) not in reflective_calls:
                    reason.append(f"{node.id} reads a name or attribute the guard cannot see")
                    return
                if node.id in _REFLECTION:
                    return
                if node.id in self.anchors:
                    return
                key = self._resolve(node.id, self.scope(node), stores)
                if key is not None:
                    keys.add(key)
                elif node.id not in _BUILTIN_NAMES:
                    reason.append(f"{node.id} is bound by a form the guard does not follow")
                return
            if not isinstance(node, _MODELLED_NODES):
                reason.append(f"a {type(node).__name__} is not a form the guard follows")
                return
            named = self._global_read(node)
            if named is not None:
                key = self._resolve(named, 0, stores)
                if key is not None:
                    keys.add(key)
                return
            if isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id in _REFLECTION:
                # ``getattr(C, n)``, ``vars(C)``, ``globals()[n]`` read what no name shows: a reason only when a
                # folder can be behind it (a derived argument, the namespace itself, or an instance of a class of
                # the module whose attributes hold folders)
                reflective_calls.add(id(node.func))
                if not node.args or any(self.derives(a, self.scope(node)) for a in node.args) or (
                        self._reflective_fill or self._instance_of_module_class(node.args[0])):
                    reason.append(f"{node.func.id}() reads a name or attribute the guard cannot see")
                    return
            if isinstance(node, ast.Attribute) and isinstance(node.ctx, ast.Load):
                called = id(node) in (self._called_attributes or ())
                if not called and node.attr not in _PATH_METHODS | _PATH_ATTRIBUTES and not self._of_module(node):
                    if "." + node.attr not in stores:
                        # a field of an object the module builds from a folder (``p.a`` of a ``namedtuple``,
                        # ``m.value`` of an enum member) has no binding to follow; one of a foreign object
                        # (``TemporaryDirectory().name``) holds no folder
                        if (self._reflective_fill or self.derives(node.value, self.scope(node))) and not (
                                self._foreign_result(node.value)):
                            reason.append(f".{node.attr} is read without a binding the guard follows")
                            return
                    else:
                        keys.add("." + node.attr)
                elif called and "." + node.attr in stores:
                    keys.add("." + node.attr)
            for child in ast.iter_child_nodes(node):
                visit(child)

        visit(expr)
        return (reason[0] if reason else None), keys

    @staticmethod
    def _global_read(node: ast.AST) -> str | None:
        """``globals().get("X")`` and ``globals()["X"]``: a read of the module's name ``X``."""
        def is_globals(call: ast.AST) -> bool:
            return (isinstance(call, ast.Call) and isinstance(call.func, ast.Name) and call.func.id == "globals"
                    and not call.args)

        if (isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == "get"
                and is_globals(node.func.value) and node.args and isinstance(node.args[0], ast.Constant)
                and isinstance(node.args[0].value, str)):
            return node.args[0].value
        if (isinstance(node, ast.Subscript) and is_globals(node.value) and isinstance(node.slice, ast.Constant)
                and isinstance(node.slice.value, str)):
            return node.slice.value
        return None

    def _foreign_result(self, node: ast.AST, depth: int = 0) -> bool:
        """*node* is what a call of a function of a standard module that builds no record from its arguments
        gives back (``subprocess.run(...)``, ``tempfile.TemporaryDirectory()``), or a name bound only to such."""
        if depth > 6:
            return False
        if isinstance(node, ast.Call):
            fn = node.func
            while isinstance(fn, ast.Attribute):
                fn = fn.value
            if not isinstance(fn, ast.Name):
                return False
            key = self._resolve(fn.id, self.scope(fn))
            return key in self._import_module and self._import_module[key] in _RESULT_MODULES
        key = self._target_key(node) if isinstance(node, ast.Attribute) else (
            self._resolve(node.id, self.scope(node)) if isinstance(node, ast.Name) else None)
        sources = self._sources().get(key or "", [])
        return bool(sources) and all(self._foreign_result(src, depth + 1) for src in sources)

    def _instance_of_module_class(self, node: ast.AST) -> bool:
        """*node* is a name or attribute the module binds to a call of one of its own classes, and the module
        binds a folder to an attribute: ``t = T(); t.a = RT; getattr(t, n)``."""
        if not any(scope_key.startswith(".") for _scope, scope_key in self.bearing):
            return False
        classes = {n.name for n in _walk(self.tree) if isinstance(n, ast.ClassDef)}
        key = self._target_key(node) if isinstance(node, ast.Attribute) else (
            self._resolve(node.id, self.scope(node)) if isinstance(node, ast.Name) else None)
        return key is not None and any(
            isinstance(src, ast.Call) and isinstance(src.func, ast.Name) and src.func.id in classes
            for src in self._sources().get(key, ()))

    def _of_module(self, node: ast.Attribute) -> bool:
        """``tools.paths.RT``, ``self.nk_cli.X``: an attribute of an imported module, or of a name or attribute
        that only ever holds one."""
        stores = self._store_sites()
        chain: ast.AST = node.value
        while True:
            if isinstance(chain, ast.Name):
                key = self._resolve(chain.id, self.scope(chain), stores)
                return (key in self._module_holders
                        or (key in self._imported and len(stores.get(key or "", ())) == 1))
            if not isinstance(chain, ast.Attribute):
                return False
            if "." + chain.attr in self._module_holders:
                return True
            chain = chain.value

    def unknown_owner(self, owner: ast.AST) -> str | None:
        """Why a glob of *owner* cannot be trusted to read the folders the scan names, or None: the proof that
        every step behind it (each assignment, alias, loop iterable, argument and return) is a form the guard
        models fails.  Anything the proof does not list is reported."""
        self._store_sites()
        if self._called_attributes is None:
            self._called_attributes = {id(n.func) for n in _walk(self.tree)
                                       if isinstance(n, ast.Call) and isinstance(n.func, ast.Attribute)}
            # ``setattr(obj, name, RT)`` binds an attribute no name shows
            self._reflective_fill = any(
                isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "setattr"
                and any(self.derives(a, self.scope(n)) for a in n.args[2:]) for n in _walk(self.tree))
        reason, keys = self._expression_facts(owner)
        if reason is not None:
            return reason
        dirty = self._dirty_keys()
        for key in sorted(keys & dirty):
            return f"{key.split(':')[-1].lstrip('.')} is bound from a form the guard does not follow"
        return None

    def scope(self, node: ast.AST) -> int:
        return self.scope_of.get(id(node), 0)

    def bears(self, key: str, scope: int) -> bool:
        """True when *key* is a bearing name in *scope* or one it is nested in; ``.attr`` keys are global."""
        if key.startswith("."):
            return (0, key) in self.bearing
        while True:
            if (scope, key) in self.bearing:
                return True
            if scope == 0 or (scope, key) in self.local_names:
                return False  # a name the function binds itself shadows the enclosing ones
            scope = self.outer.get(scope, 0)

    def global_bearing(self) -> frozenset[str]:
        """The module-level names that bear a folder (for the modules that import them)."""
        return frozenset(key for scope, key in self.bearing if scope == 0 or key.startswith("."))

    def _keys_of(self, binding: _Binding) -> list[tuple[int, str]]:
        """The (scope, key) a binding sets: its name in its scope, and for an attribute or a name bound in a
        class body also ``.name`` (``self.name``), which is global."""
        target = binding.target
        if isinstance(target, ast.Attribute):
            return [(0, "." + target.attr)]
        keys = [(self.scope(binding.stmt), target.id)]
        if id(binding.stmt) in self.class_bound:
            keys.append((0, "." + target.id))
        return keys

    def derives(self, node: ast.AST, scope: int, depth: int = 0) -> bool:
        """True when *node* is a checkout folder, a path under one, or a sequence or mapping of them, in a shape
        the scan may not follow: the names *env* and *bearing* hold, ``RT / name``, ``RT.parent``,
        ``Path(RT)``, ``sorted(...)`` of them, a conditional, a subscript, a call to a function that returns
        one, a comprehension that yields one."""
        if depth > 40:
            return True
        sub = self.derives
        if isinstance(node, ast.Name):
            return node.id in self.env or node.id in self.foreign or self.bears(node.id, scope)
        if isinstance(node, ast.Attribute):
            return (_attribute_key(node.attr, self.anchors) in self.env or self.bears("." + node.attr, scope)
                    or node.attr in self.modules.get(_dotted_name(node.value) or "", ())
                    or (node.attr == "parent" and sub(node.value, scope, depth + 1)))
        if isinstance(node, ast.BinOp):
            if isinstance(node.op, ast.Div):
                return (_folder_of(node, self.env, self.anchors) is not None or self._computed_source_path(node)
                        or sub(node.left, scope, depth + 1))
            if isinstance(node.op, (ast.BitOr, ast.BitXor, ast.BitAnd, ast.Sub)):
                # a union of folders (``{RT} | {CORE}``): only when the guard can list what it holds, so a
                # union of strings or of unrelated sets does not spread the name through the module
                items = self.items_of(node, scope)
                if items is not None and any(sub(e, scope, depth + 1) for e in items[0]):
                    return True
                return any(isinstance(side, (ast.Set, ast.Dict)) and sub(side, scope, depth + 1)
                           for side in (node.left, node.right)) or all(
                    isinstance(side, (ast.Name, ast.Attribute)) and sub(side, scope, depth + 1)
                    for side in (node.left, node.right))
            return isinstance(node.op, (ast.Add, ast.Mult)) and (
                sub(node.left, scope, depth + 1) or sub(node.right, scope, depth + 1))
        if isinstance(node, ast.Call):
            if _folder_of(node, self.env, self.anchors) is not None or self._computed_source_path(node):
                return True
            fn = node.func
            name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
            if isinstance(fn, ast.Attribute) and (name in _PATH_METHODS or name in _CONTAINER_METHODS):
                if sub(fn.value, scope, depth + 1) or (
                        name in _CONTAINER_METHODS and any(sub(arg, scope, depth + 1) for arg in node.args)):
                    return True
                if name in _PATH_METHODS:
                    return False
            if self._string_built_source_path(node):
                return True
            if any(sub(arg, scope, depth + 1) for arg in (*node.args, *(k.value for k in node.keywords))):
                return True
            return self.bears(name if isinstance(fn, ast.Name) else "." + name, scope) if name else False
        if isinstance(node, ast.Subscript):
            return sub(node.value, scope, depth + 1)
        if isinstance(node, ast.IfExp):
            return sub(node.body, scope, depth + 1) or sub(node.orelse, scope, depth + 1)
        if isinstance(node, ast.BoolOp):
            return any(sub(value, scope, depth + 1) for value in node.values)
        if isinstance(node, (ast.NamedExpr, ast.Starred, ast.FormattedValue)):
            return sub(node.value, scope, depth + 1)
        if isinstance(node, ast.JoinedStr):
            return any(sub(part, scope, depth + 1) for part in node.values)
        if isinstance(node, (ast.Tuple, ast.List, ast.Set)):
            return any(sub(element, scope, depth + 1) for element in node.elts)
        if isinstance(node, ast.Dict):
            return any(sub(part, scope, depth + 1) for part in (*node.keys, *node.values) if part is not None)
        if isinstance(node, (ast.ListComp, ast.SetComp, ast.GeneratorExp)):
            return sub(node.elt, scope, depth + 1)
        if isinstance(node, ast.DictComp):
            return any(sub(part, scope, depth + 1) for part in (node.key, node.value) if part is not None)
        if isinstance(node, ast.Lambda):
            return sub(node.body, scope, depth + 1)
        return False

    def _string_built_source_path(self, node: ast.Call) -> bool:
        """``Path(f"src/{name}")``, ``Path(str(ROOT) + "/src/rt")``, ``Path("{}/src/rt".format(ROOT))``,
        ``Path("%s/src/rt" % ROOT)``, ``Path("/".join([str(ROOT), "src", name]))`` and ``os.path.join(ROOT,
        "src", name)``: a path made from text that shows ``src/`` or ``tests/native``, either relative or under
        the checkout root, whose folder the scan cannot name."""
        fn = node.func
        name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
        if name not in {"Path", "PurePath", "join"} or not node.args:
            return False
        texts: list[str] = []
        rooted = computed = False
        for part in (n for arg in node.args for n in ast.walk(arg)):
            if isinstance(part, ast.Constant) and isinstance(part.value, str):
                texts.append(part.value)
            elif isinstance(part, (ast.Name, ast.Attribute)):
                computed = True
                rooted = rooted or _is_checkout_root(part, self.anchors)
        if not computed:
            return False
        text = "/".join(t.strip("/") for t in texts if t).replace("\\", "/")
        if not any(text == head or text.startswith(head + "/") or "/" + head + "/" in "/" + text + "/"
                   for head in ("src", "tests/native")):
            return False
        return rooted or text.startswith(("src/", "tests/native")) or text in {"src", "tests/native"}

    def _computed_source_path(self, node: ast.AST) -> bool:
        """``ROOT / "src" / name``: a path under the checkout's ``src/`` or ``tests/native/`` whose last parts
        the module computes, so no folder is known."""
        parts: list[ast.expr] = []
        cur: ast.AST = node
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Div):
            while isinstance(cur, ast.BinOp) and isinstance(cur.op, ast.Div):
                parts.append(cur.right)
                cur = cur.left
            parts.reverse()
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Attribute) and node.func.attr == "joinpath":
            parts, cur = list(node.args), node.func.value
        elif isinstance(node, ast.Call) and isinstance(node.func, ast.Name) and node.func.id == "Path" and node.args:
            parts, cur = list(node.args[1:]), node.args[0]
        else:
            return False
        if not _is_checkout_root(cur, self.anchors):
            return False
        leading: list[str] = []
        for part in parts:
            if not (isinstance(part, ast.Constant) and isinstance(part.value, str)):
                joined = "/".join(_normalise_repo_path(p) for p in leading if p)
                return bool(joined) and (_extract_source_prefix(joined) is not None
                                         or "tests/native".startswith(joined))
            leading.append(part.value)
        return False

    def _derive_bearing(self, tree: ast.AST) -> None:
        defs: dict[str, list[ast.FunctionDef | ast.AsyncFunctionDef]] = {}
        in_class: set[int] = set()
        for node in _walk(tree):
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)):
                defs.setdefault(node.name, []).append(node)
            elif isinstance(node, ast.ClassDef):
                in_class.update(id(stmt) for stmt in node.body)
        for node in _walk(tree):
            if isinstance(node, ast.ClassDef):
                # ``Scanner(RT)`` runs ``Scanner.__init__``: the class name stands for it, as a plain call.
                defs.setdefault(node.name, []).extend(
                    stmt for stmt in node.body if isinstance(stmt, (ast.FunctionDef, ast.AsyncFunctionDef))
                    and stmt.name == "__init__")
                self.constructors.add(node.name)
        local_names = self.local_names
        classes = [n for n in _walk(tree) if isinstance(n, ast.ClassDef)]
        calls = [n for n in _walk(tree) if isinstance(n, ast.Call)]
        lambdas = [n for n in _walk(tree) if isinstance(n, ast.Lambda)]
        returned = {id(fn): [n.value for n in _walk(fn)
                             if isinstance(n, (ast.Return, ast.Yield, ast.YieldFrom)) and n.value is not None]
                    for nodes in defs.values() for fn in nodes}
        for _ in range(8):
            before = len(self.bearing)
            for binding in self.bindings:
                if self.derives(binding.whole, self.scope(binding.stmt)):
                    self.bearing.update(self._keys_of(binding))
            for loop, target, iterable, _body in self.regions:
                if self.derives(iterable, self.scope(loop)):
                    scope = self.scope(loop)
                    self.bearing.update((scope, n.id) for n in ast.walk(target) if isinstance(n, ast.Name))
            for cls in classes:
                if any(isinstance(stmt, (ast.Assign, ast.AnnAssign)) and stmt.value is not None
                       and self.derives(stmt.value, self.scope(cls)) for stmt in cls.body):
                    self.bearing.add((self.scope(cls), cls.name))
                for stmt in cls.body:
                    if isinstance(stmt, (ast.FunctionDef, ast.AsyncFunctionDef)) and stmt.name in {
                            "__iter__", "__getitem__", "__next__"} and any(
                            self.derives(n.value, id(stmt)) for n in _walk(stmt)
                            if isinstance(n, (ast.Return, ast.Yield, ast.YieldFrom)) and n.value is not None):
                        self.bearing.add((self.scope(cls), cls.name))
            for name, nodes in defs.items():
                for fn in nodes:
                    outer = self.scope(fn)
                    if any(self.derives(value, id(fn)) for value in returned[id(fn)]):
                        self.bearing.update({(outer, name), (0, "." + name)})
                    args = fn.args
                    positional = [*args.posonlyargs, *args.args]
                    defaults = list(zip(positional[len(positional) - len(args.defaults):], args.defaults,
                                        strict=True))
                    defaults += [(a, d) for a, d in zip(args.kwonlyargs, args.kw_defaults, strict=True)
                                 if d is not None]
                    self.bearing.update((id(fn), a.arg) for a, default in defaults if self.derives(default, outer))
            for lam in lambdas:
                lam_scope = self.scope(lam)
                self.bearing.update((lam_scope, a.arg) for a, default in zip(
                    [*lam.args.posonlyargs, *lam.args.args][len(lam.args.posonlyargs) + len(lam.args.args)
                                                              - len(lam.args.defaults):], lam.args.defaults,
                    strict=True) if self.derives(default, lam_scope))
            for call in calls:
                self._bear_parameters(call, defs, in_class)
            for mutation in self.mutations:
                added = [*mutation.elements, *mutation.items, *mutation.opaque]
                if any(self.derives(value, mutation.scope) for value in added):
                    # a name the function binds itself is its own; only a module-level or attribute one is shared
                    owner_scope = mutation.scope
                    while owner_scope and (owner_scope, mutation.key) not in local_names:
                        owner_scope = self.outer.get(owner_scope, 0)
                    self.bearing.update({(owner_scope, mutation.key), (mutation.scope, mutation.key)}
                                        if owner_scope and not mutation.key.startswith(".")
                                        else {(0, mutation.key), (mutation.scope, mutation.key)})
            if len(self.bearing) == before:
                break

    def _bear_parameters(
        self, call: ast.Call, defs: dict[str, list[ast.FunctionDef | ast.AsyncFunctionDef]], in_class: set[int],
    ) -> None:
        name = call.func.id if isinstance(call.func, ast.Name) else (
            call.func.attr if isinstance(call.func, ast.Attribute) else None)
        scope = self.scope(call)
        values = [*call.args, *(k.value for k in call.keywords)]
        if any(self.derives(v, scope) for v in values if not isinstance(v, ast.Lambda)) or (
                isinstance(call.func, ast.Attribute) and self.derives(call.func.value, scope)):
            # A function handed to a call that also gets a folder runs on it (``map(lambda d: ..., FOLDERS)``,
            # ``partial(scan, RT)``).
            for value in values:
                if isinstance(value, ast.Lambda):
                    self.bearing.update((scope, a.arg) for a in _all_arguments(value.args))
                else:
                    callee = value.id if isinstance(value, ast.Name) else (
                        value.attr if isinstance(value, ast.Attribute) else None)
                    for fn in defs.get(callee or "", ()):
                        self.bearing.update((id(fn), a.arg) for a in _all_arguments(fn.args))
        for fn in defs.get(name or "", ()):
            params = [a.arg for a in (*fn.args.posonlyargs, *fn.args.args)]
            static = any(isinstance(d, ast.Name) and d.id == "staticmethod" for d in fn.decorator_list)
            if params and not static and (
                    (id(fn) in in_class and isinstance(call.func, ast.Attribute)) or name in self.constructors):
                params = params[1:]
            every = [*params, *(a.arg for a in fn.args.kwonlyargs),
                     *(a.arg for a in (fn.args.vararg, fn.args.kwarg) if a is not None)]
            for index, arg in enumerate(call.args):
                if not self.derives(arg, scope):
                    continue
                if isinstance(arg, ast.Starred) or index >= len(params):
                    self.bearing.update((id(fn), p) for p in every)
                else:
                    self.bearing.add((id(fn), params[index]))
            for keyword in call.keywords:
                if self.derives(keyword.value, scope):
                    named = [keyword.arg] if keyword.arg in every else ([fn.args.kwarg.arg] if fn.args.kwarg else [])
                    self.bearing.update((id(fn), p) for p in (every if keyword.arg is None else named))

    def items_of(self, node: ast.AST, scope: int = 0, depth: int = 0) -> _Items | None:
        """The elements iterating *node* yields, and whether that list is complete, or None for a form that
        is not followed.  Followed: a written tuple, list or set (a ``*`` part too), a constant bound to one,
        a dict's keys, ``.keys()``, ``.values()`` and ``.items()``, ``enumerate`` (a positional or keyword
        ``start``), ``zip``, ``reversed``, ``sorted``, ``list``, ``tuple``, ``set``, ``frozenset``, ``iter``,
        ``filter``, ``itertools.chain``, a slice, ``+``, ``*``, ``|``, ``^`` (``&`` and ``-`` in part) and a conditional of those, a one-generator
        comprehension that yields its own target, and a walrus."""
        if depth > 12:
            return None

        def sub(part: ast.AST) -> _Items | None:
            return self.items_of(part, scope, depth + 1)

        if isinstance(node, (ast.Tuple, ast.List, ast.Set)):
            out: list[ast.expr] = []
            complete = True
            for element in node.elts:
                if isinstance(element, ast.Starred):
                    inner = sub(element.value)
                    if inner is None:
                        complete = False
                    else:
                        out += inner[0]
                        complete = complete and inner[1]
                else:
                    out.append(element)
            return out, complete
        if isinstance(node, ast.NamedExpr):
            return sub(node.value)
        if isinstance(node, (ast.Name, ast.Attribute)):
            key = _dotted_key(node)
            if key not in self.constants and key not in self.dicts:
                return None
            elements, complete = self.constants.get(key or "", ([], True))
            keys = [k for d in self.dicts.get(key or "", []) for k in d.keys if k is not None]
            return elements + keys, complete and key not in self.dict_incomplete
        if isinstance(node, ast.Dict):
            return [k for k in node.keys if k is not None], all(k is not None for k in node.keys)
        if isinstance(node, ast.IfExp):
            a, b = sub(node.body), sub(node.orelse)
            return None if a is None or b is None else (a[0] + b[0], a[1] and b[1])
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Add):
            a, b = sub(node.left), sub(node.right)
            return None if a is None or b is None else (a[0] + b[0], a[1] and b[1])
        if isinstance(node, ast.BinOp) and isinstance(node.op, (ast.BitOr, ast.BitXor)):
            a, b = sub(node.left), sub(node.right)
            if a is None and b is None:
                return None
            both = a is not None and b is not None
            return (a[0] if a else []) + (b[0] if b else []), both and a[1] and b[1]  # type: ignore[index]
        if isinstance(node, ast.BinOp) and isinstance(node.op, (ast.BitAnd, ast.Sub)):
            a = sub(node.left)
            return None if a is None else (a[0], False)
        if isinstance(node, ast.BinOp) and isinstance(node.op, ast.Mult):
            return sub(node.right if isinstance(node.left, ast.Constant) else node.left)
        if isinstance(node, ast.Subscript) and isinstance(node.slice, ast.Slice):
            return sub(node.value)
        if isinstance(node, (ast.ListComp, ast.SetComp, ast.GeneratorExp)):
            generator = node.generators[0] if len(node.generators) == 1 else None
            if (generator is not None and isinstance(generator.target, ast.Name)
                    and isinstance(node.elt, ast.Name) and node.elt.id == generator.target.id):
                return sub(generator.iter)
            return None
        if isinstance(node, ast.Call):
            return self._items_of_call(node, scope, depth)
        return None

    def _items_of_call(self, node: ast.Call, scope: int, depth: int) -> _Items | None:
        fn = node.func
        name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
        keyword = {k.arg: k.value for k in node.keywords if k.arg is not None}
        first = node.args[0] if node.args else keyword.get("iterable", keyword.get("seq"))

        def sub(part: ast.AST) -> _Items | None:
            return self.items_of(part, scope, depth + 1)

        if isinstance(fn, ast.Attribute) and name in {"keys", "values", "items"} and not node.args:
            dicts = ([fn.value] if isinstance(fn.value, ast.Dict)
                     else list(self.dicts.get(_dotted_key(fn.value) or "", [])))
            if not dicts:
                return None
            pairs = [(k, v) for d in dicts for k, v in zip(d.keys, d.values, strict=True) if k is not None]
            held = _dotted_key(fn.value) or ""
            whole = held not in self.dict_incomplete and self.constants.get(held, ([], True))[1]
            if name == "keys":
                return [k for k, _ in pairs], whole
            if name == "values":
                return [v for _, v in pairs], whole
            tuples: list[ast.expr] = [ast.Tuple([k, v], ast.Load()) for k, v in pairs]
            return tuples, whole
        if name in _SEQUENCE_WRAPPERS and first is not None:
            if name == "filter":
                return sub(node.args[1]) if len(node.args) > 1 else None
            return sub(first)
        if name == "enumerate" and first is not None:
            inner = sub(first)
            if inner is None:
                return None
            numbered: list[ast.expr] = [ast.Tuple([ast.Constant(index), element], ast.Load())
                                        for index, element in enumerate(inner[0])]
            return numbered, inner[1]
        if name == "zip" and node.args:
            parts = [sub(arg) for arg in node.args]
            known = [part for part in parts if part is not None]
            if not known:
                return None
            complete = all(part[1] for part in known) and all(
                part is not None or not self.derives(arg, scope) for part, arg in zip(parts, node.args, strict=True))
            length = min(len(part[0]) for part in known)
            rows: list[ast.expr] = [ast.Tuple([part[0][i] if part is not None else ast.Constant(None) for part in parts],
                              ast.Load()) for i in range(length)]
            return rows, complete
        if name == "chain" and node.args and not node.keywords:
            chained = [sub(arg) for arg in node.args]
            if any(part is None for part in chained):
                return None
            present = [part for part in chained if part is not None]
            return [e for part in present for e in part[0]], all(part[1] for part in present)
        return None

    def _dicts_of(self, node: ast.AST | None, scope: int, depth: int = 0) -> tuple[list[ast.Dict], bool] | None:
        """The written mappings a mapping expression is made of, and whether that is all of it, or None for a
        form that is not followed: a written dict (its ``**`` parts too), a constant bound to one, ``A | B``
        (``A & B``, ``A - B`` and ``A ^ B`` are partly followed), ``A.copy()``, ``dict(A, k=v)``."""
        if depth > 12 or node is None:
            return None
        if isinstance(node, ast.Dict):
            found: list[ast.Dict] = [node]
            whole = True
            for key, value in zip(node.keys, node.values, strict=True):
                if key is None:
                    inner = self._dicts_of(value, scope, depth + 1)
                    if inner is None:
                        whole = False
                    else:
                        found += inner[0]
                        whole = whole and inner[1]
            return found, whole
        if isinstance(node, (ast.Name, ast.Attribute)):
            name = _dotted_key(node) or ""
            for held, unfinished in (self._live, (self.dicts, self.dict_incomplete)):
                if name in held:
                    return list(held[name]), name not in unfinished
            return None
        if isinstance(node, ast.BinOp) and isinstance(node.op, (ast.BitOr, ast.BitXor, ast.BitAnd, ast.Sub)):
            left = self._dicts_of(node.left, scope, depth + 1)
            right = self._dicts_of(node.right, scope, depth + 1)
            if left is None or right is None:
                known = left if left is not None else (right if isinstance(node.op, (ast.BitOr, ast.BitXor)) else None)
                return None if known is None else (known[0], False)
            if isinstance(node.op, ast.BitOr):
                return left[0] + right[0], left[1] and right[1]
            if isinstance(node.op, ast.BitXor):
                return left[0] + right[0], False
            return left[0], False
        if isinstance(node, ast.Call):
            fn = node.func
            if isinstance(fn, ast.Attribute) and fn.attr == "copy" and not node.args and not node.keywords:
                return self._dicts_of(fn.value, scope, depth + 1)
            if isinstance(fn, ast.Name) and fn.id == "dict" and not any(k.arg is None for k in node.keywords):
                found = []
                whole = True
                for arg in node.args:
                    inner = self._dicts_of(arg, scope, depth + 1)
                    if inner is None:
                        return None
                    found += inner[0]
                    whole = whole and inner[1]
                if node.keywords:
                    found.append(ast.Dict([ast.Constant(k.arg) for k in node.keywords],
                                          [k.value for k in node.keywords]))
                return found, whole
        return None

    def _derive_constants(self) -> None:
        for _ in range(5):
            constants: dict[str, _Items] = {}
            dicts: dict[str, list[ast.Dict]] = {}
            incomplete: set[str] = set()
            self._live = (dicts, incomplete)
            for binding in self.bindings:
                scope = self.scope(binding.stmt)
                items = self.items_of(binding.value, scope) if binding.value is not None else None
                parts = None if binding.aug else self._dicts_of(binding.value, scope)
                for _scope, key in self._keys_of(binding):
                    if parts is not None:
                        held = dicts.setdefault(key, [])
                        held += [d for d in parts[0] if all(d is not other for other in held)]
                        if not parts[1]:
                            incomplete.add(key)
                    elif items is not None:
                        elements, complete = constants.get(key, ([], True))
                        constants[key] = (elements + items[0], complete and items[1])
                    elif binding.aug or self.derives(binding.whole, scope):
                        elements, _complete = constants.get(key, ([], True))
                        constants[key] = (elements, False)
            for mutation in self.mutations:
                elements, complete = constants.get(mutation.key, ([], True))
                elements = elements + mutation.elements
                if any(self.derives(value, mutation.scope) and not _folders_of(value, self.env, self.anchors)
                       for value in mutation.elements):
                    complete = False  # a value the scan cannot name (a parameter a call hands a folder)
                for added in mutation.items:
                    found = self.items_of(added, mutation.scope)
                    if found is None:
                        complete = False
                    else:
                        elements, complete = elements + found[0], complete and found[1]
                constants[mutation.key] = (elements, complete)
                if mutation.pairs:
                    dicts.setdefault(mutation.key, []).append(
                        ast.Dict([k for k, _ in mutation.pairs], [v for _, v in mutation.pairs]))
                if mutation.opaque:
                    incomplete.add(mutation.key)
            shape = ({k: (len(v[0]), v[1]) for k, v in constants.items()}, {k: len(v) for k, v in dicts.items()},
                     incomplete)
            settled = shape == ({k: (len(v[0]), v[1]) for k, v in self.constants.items()},
                                {k: len(v) for k, v in self.dicts.items()}, self.dict_incomplete)
            self.constants, self.dicts, self.dict_incomplete = constants, dicts, incomplete
            if settled:
                break


def _bind_target(target: ast.AST, element: ast.expr, out: dict[str, ast.expr]) -> None:
    """Bind the names of a loop *target* to the parts of *element*: ``i, d`` against ``(0, RT)``."""
    if isinstance(target, ast.Name):
        out[target.id] = element
    elif (isinstance(target, (ast.Tuple, ast.List)) and isinstance(element, (ast.Tuple, ast.List))
          and len(target.elts) == len(element.elts)
          and not any(isinstance(e, ast.Starred) for e in (*target.elts, *element.elts))):
        for part, item in zip(target.elts, element.elts, strict=True):
            _bind_target(part, item, out)


def _scan_candidates(node: ast.AST) -> list[ast.AST]:
    """The nodes under *node* that can list a folder: each call, and each ``glob`` or ``rglob`` attribute that
    is not called (``map(RT.glob, ...)``, ``g = RT.glob``).  A called attribute belongs to its call, so it is
    not counted twice."""
    nodes = _walk(node)
    called = {id(n.func) for n in nodes if isinstance(n, ast.Call)}
    return [n for n in nodes if isinstance(n, ast.Call) or (isinstance(n, ast.Attribute) and id(n) not in called)]


class _GlobUse(NamedTuple):
    """A candidate that lists a folder: the folder expression (None when the call does not show it), the
    method (``glob`` or ``rglob``) and its constant pattern (None when the module computes it or passes it later)."""
    owner: ast.expr | None
    attr: str
    pattern: str | None


#: The classes whose unbound ``glob`` takes the folder as its first argument (``Path.glob(RT, "*.c")``).
_PATH_CLASSES = frozenset({"Path", "PurePath", "PosixPath", "WindowsPath", "PurePosixPath", "PureWindowsPath"})


def _constant_string(node: ast.AST | None) -> str | None:
    return node.value if isinstance(node, ast.Constant) and isinstance(node.value, str) else None


def _glob_use(node: ast.AST) -> _GlobUse | None:
    """What a candidate *node* lists: ``X.glob(p)``, ``X.rglob(p)``, the method named without a call
    (``map(X.glob, ...)``), the unbound ``Path.glob(X, p)``, ``getattr(X, "glob")`` and
    ``operator.methodcaller("glob", p)`` (whose folder is not shown)."""
    if isinstance(node, ast.Call):
        fn = node.func
        if isinstance(fn, ast.Attribute) and fn.attr in {"glob", "rglob"}:
            if isinstance(fn.value, ast.Name) and fn.value.id in _PATH_CLASSES:
                if not node.args:
                    return _GlobUse(None, fn.attr, None)
                return _GlobUse(node.args[0], fn.attr, _constant_string(node.args[1]) if len(node.args) > 1 else None)
            return _GlobUse(fn.value, fn.attr, _constant_string(node.args[0]) if node.args else None)
        name = fn.id if isinstance(fn, ast.Name) else (fn.attr if isinstance(fn, ast.Attribute) else "")
        if name == "getattr" and len(node.args) >= 2 and _constant_string(node.args[1]) in {"glob", "rglob"}:
            return _GlobUse(node.args[0], str(_constant_string(node.args[1])), None)
        if name == "methodcaller" and node.args and _constant_string(node.args[0]) in {"glob", "rglob"}:
            return _GlobUse(None, str(_constant_string(node.args[0])), None)
        return None
    if isinstance(node, ast.Attribute) and node.attr in {"glob", "rglob"}:
        if isinstance(node.value, ast.Name) and node.value.id in _PATH_CLASSES:
            return _GlobUse(None, node.attr, None)
        return _GlobUse(node.value, node.attr, None)
    return None


def _scans_of(
    node: ast.AST, env: dict[str, str], anchors: frozenset[str], root: Path,
) -> tuple[set[_Scan], bool]:
    """The checkout folders a ``glob`` or ``rglob`` *node* lists, and whether its folder is known at all.

    The owner is a name or attribute bound to a ``src/`` or ``tests/native/`` path (``RT.glob``,
    ``self.rt.glob``), a ``/``, ``joinpath`` or ``Path(...)`` path built on the checkout's root, or the
    root itself with a constant pattern (``ROOT.glob("src/rt/*.c")``).  A pattern the module computes
    could match anything, so it is ``*``, and so is a method named without a call (``map(RT.glob, ...)``),
    whose pattern the module passes later.  A folder the checkout does not have is left out of the scans
    but is still a known folder."""
    use = _glob_use(node)
    if use is None or use.owner is None:
        return set(), False
    owner, pattern = use.owner, use.pattern
    folders = [(folder, pattern) for folder in _folders_of(owner, env, anchors)]
    if not folders and pattern is not None and _is_checkout_root(owner, anchors):
        # ROOT.glob("src/rt/*.c"): the pattern's leading plain folders are the directory.
        pieces = pattern.split("/")
        leading: list[str] = []
        while len(pieces) > 1 and not any(ch in pieces[0] for ch in "*?["):
            leading.append(pieces.pop(0))
        joined = "/".join(leading)
        if joined and _extract_source_prefix(joined) == joined:
            folders = [(joined, "/".join(pieces))]
    scans = {(folder, "*" if remaining is None else remaining, use.attr == "rglob")
             for folder, remaining in folders if (root / folder).is_dir()}
    return scans, bool(folders)


def _unfollowed_text(node: ast.AST, why: str) -> str:
    use = _glob_use(node)
    spelled = (ast.unparse(use.owner) + "." + use.attr
               if use is not None and use.owner is not None else ast.unparse(node))
    return f"line {getattr(node, 'lineno', 0)}: {spelled} ({why})"


def _tree_scans_and_findings(node: ast.AST, facts: _TreeFacts, root: Path) -> tuple[set[_Scan], set[str]]:
    """Every folder scan under *node*: a glob, a glob method named without a call, and a loop over folders
    (``for directory in (RT, CORE): directory.rglob("*.c")``; review of #3706 and #3934), for each folder
    the loop variable takes.  With them, one finding for each glob of something derived from a folder, of a
    name another module defines, or of the checkout's root that no scan accounts for (see
    ``tree_reader_unfollowed``)."""
    env, anchors = facts.env, facts.anchors
    scans: set[_Scan] = set()
    covered: set[int] = set()
    candidates = [c for c in _scan_candidates(node) if _glob_use(c) is not None]
    def rebound(candidate: ast.AST) -> bool:
        """The folder is a name the module rebinds with ``/=``: the folder it names depends on where it is read."""
        use = _glob_use(candidate)
        return use is not None and use.owner is not None and any(
            (isinstance(n, (ast.Name, ast.Attribute)) and _dotted_key(n) in facts.rebound)
            for n in ast.walk(use.owner))

    for candidate in candidates:
        got, known = _scans_of(candidate, env, anchors, root)
        scans |= got
        if known and not rebound(candidate):
            covered.add(id(candidate))
    findings: set[str] = set()
    inside = {id(sub) for sub in _walk(node)}
    for loop, target, iterable, body in facts.regions:
        if id(loop) not in inside:
            continue
        items = facts.items_of(iterable, facts.scope(loop))
        if items is None:
            continue
        elements, complete = items
        names = {n.id for n in ast.walk(target) if isinstance(n, ast.Name)}
        body_candidates = [c for stmt in body for c in _scan_candidates(stmt) if _glob_use(c) is not None]
        if not body_candidates:
            continue
        unresolved = False
        for element in elements:
            bound: dict[str, ast.expr] = {}
            _bind_target(target, element, bound)
            for name, expr in bound.items():
                named = _folders_of(expr, env, anchors)
                if not isinstance(expr, (ast.Constant, ast.Tuple, ast.List, ast.Set, ast.Dict)) and (
                        (not named and facts.derives(expr, facts.scope(loop))) or (
                            facts.rebound and any(isinstance(n, (ast.Name, ast.Attribute))
                                                  and _dotted_key(n) in facts.rebound for n in ast.walk(expr)))):
                    unresolved = True  # a folder the loop takes that the scan cannot name (a parameter's value)
                for folder in named:
                    scoped = {**env, name: folder}
                    for candidate in body_candidates:
                        got, known = _scans_of(candidate, scoped, anchors, root)
                        scans |= got
                        if known and not rebound(candidate):
                            covered.add(id(candidate))
        if (not complete or unresolved) and any(facts.derives(element, facts.scope(loop)) for element in elements):
            for candidate in body_candidates:
                use = _glob_use(candidate)
                if use is not None and use.owner is not None and any(
                        isinstance(n, ast.Name) and n.id in names for n in ast.walk(use.owner)):
                    findings.add(_unfollowed_text(
                        candidate, f"a loop over {ast.unparse(iterable)} that is only partly followed"))
    if facts.carries_folders:
        for candidate in candidates:
            use = _glob_use(candidate)
            why = facts.unknown_owner(use.owner) if use is not None and use.owner is not None else None
            if why is not None:
                covered.discard(id(candidate))
                findings.add(_unfollowed_text(candidate, f"{why}"))
    for candidate in candidates:
        if id(candidate) in covered:
            continue
        use = _glob_use(candidate)
        assert use is not None
        if use.owner is None:
            findings.add(_unfollowed_text(candidate, "the folder is not shown where it is listed"))
        elif facts.derives(use.owner, facts.scope(candidate)):
            findings.add(_unfollowed_text(
                candidate, "its folder comes from a src/ or tests/native/ path through a shape the guard does not follow"))
    return scans, findings


def _tree_scans(node: ast.AST, facts: _TreeFacts, root: Path) -> set[_Scan]:
    """Every folder scan under *node* (see ``_tree_scans_and_findings``)."""
    return _tree_scans_and_findings(node, facts, root)[0]


def _module_facts(tree: ast.Module, root: Path) -> _TreeFacts:
    anchors = _root_anchors(tree)
    seed, foreign, modules = _import_seed(tree, root)
    env = _source_path_env(tree, anchors, seed)
    return _TreeFacts(tree, env, anchors, foreign, modules, seed)


@lru_cache(maxsize=2048)
def _local_module_info(root: Path, stem: str) -> tuple[dict[str, str], frozenset[str]] | None:
    """A ``tools/<stem>.py`` module's names that are folders under ``src/`` or ``tests/native/``, and its
    module-level names that hold a folder the scan does not resolve; None when there is no such module."""
    path = root / "tools" / f"{stem}.py"
    if not path.is_file():
        return None
    text = path.read_text(encoding="utf-8")
    if "src" not in text and "tests" not in text:
        return {}, frozenset()
    parsed = _parsed_tools_module(root, stem)
    assert parsed is not None
    tree = parsed[1]
    anchors = _root_anchors(tree)
    env = _source_path_env(tree, anchors)
    folders = {name: folder for name, folder in env.items() if not name.startswith(".")}
    bearing = _TreeFacts(tree, env, anchors).global_bearing() - folders.keys()
    return folders, bearing


def _import_seed(
    tree: ast.AST, root: Path,
) -> tuple[dict[str, str], frozenset[str], dict[str, frozenset[str]]]:
    """What a module's imports of other ``tools/`` modules give it: the folders it imports by name
    (``from tools.x import RT``) or reads off the module (``x.RT``), the imported names the module holds
    a folder in that the scan does not resolve, and for each name a ``tools/`` module is bound to
    (``x``, ``tools.x``) its such names."""
    seed: dict[str, str] = {}
    foreign: set[str] = set()
    modules: dict[str, frozenset[str]] = {}

    def bind_module(stem: str, spelled: str) -> None:
        info = _local_module_info(root, stem)
        if info is not None:
            seed.update({"." + name: folder for name, folder in info[0].items()})
            modules[spelled] = frozenset(info[1])

    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                stem = alias.name.removeprefix("tools.")
                bind_module(stem, alias.asname or alias.name)
        elif isinstance(node, ast.ImportFrom) and node.module and node.level == 0:
            if node.module == "tools":
                for alias in node.names:
                    bind_module(alias.name, alias.asname or alias.name)
                continue
            info = _local_module_info(root, node.module.removeprefix("tools."))
            if info is None:
                continue
            for alias in node.names:
                local = alias.asname or alias.name
                if alias.name in info[0]:
                    seed[local] = info[0][alias.name]
                elif alias.name in info[1]:
                    foreign.add(local)
    return seed, frozenset(foreign), modules


@lru_cache(maxsize=512)
def _module_scanned_trees(root: Path, module_path: Path, text: str) -> tuple[frozenset[_Scan], tuple[str, ...]]:
    """Every ``glob`` or ``rglob`` of a ``src/`` or ``tests/native/`` folder of the checkout in *module_path*
    (see ``_scans_of``), and the reads of one it cannot follow (``tree_reader_unfollowed``).  A folder built
    on a temporary directory (``tmp / "src" / "rt"``) is not the checkout's, so it is left out."""
    tree = ast.parse(text, filename=str(module_path))
    scans, findings = _tree_scans_and_findings(tree, _module_facts(tree, root), root)
    return frozenset(scans), tuple(sorted(findings))


@lru_cache(maxsize=2048)
def _parsed_tools_module(root: Path, stem: str) -> tuple[str, ast.Module] | None:
    """The text and tree of ``tools/<stem>.py``, or None when there is no such file."""
    path = root / "tools" / f"{stem}.py"
    if not path.is_file():
        return None
    text = path.read_text(encoding="utf-8")
    return text, ast.parse(text, filename=str(path))


@lru_cache(maxsize=4)
def _helper_analysis(
    root: Path,
) -> dict[str, tuple[frozenset[_Scan], dict[str, frozenset[_Scan]], tuple[str, ...]]]:
    """The tools helpers (``tools/*.py`` other than tests) that glob a ``src/`` or ``tests/native/``
    folder.  For each: the scans importing it runs, the scans each of its top-level functions runs, itself
    or through another of its functions (``hle_sources.unlisted_hle_files`` globs ``src/rt/hle*.c``), and the
    reads of a folder the scan cannot follow (``tree_reader_unfollowed``)."""
    helpers: dict[str, tuple[frozenset[_Scan], dict[str, frozenset[_Scan]], tuple[str, ...]]] = {}
    tools_dir = root / "tools"
    if not tools_dir.is_dir():
        return helpers
    for path in sorted(tools_dir.glob("*.py")):
        if path.name.startswith("test_") or not path.is_file():
            continue
        parsed = _parsed_tools_module(root, path.stem)
        if parsed is None or "glob(" not in parsed[0]:
            continue
        tree = parsed[1]
        facts = _module_facts(tree, root)
        functions = {n.name: n for n in tree.body if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef))}
        on_import = frozenset(
            scan for stmt in tree.body
            if not isinstance(stmt, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef))
            for scan in _tree_scans(stmt, facts, root))
        reads = {name: _tree_scans(fn, facts, root) for name, fn in functions.items()}
        calls = {
            name: {n.func.id for n in ast.walk(fn)
                   if isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id in functions}
            for name, fn in functions.items()
        }
        changed = True
        while changed:
            changed = False
            for name, callees in calls.items():
                for callee in callees:
                    if not reads[callee] <= reads[name]:
                        reads[name] |= reads[callee]
                        changed = True
        per_function = {name: frozenset(scans) for name, scans in reads.items() if scans}
        findings = tuple(sorted(_tree_scans_and_findings(tree, facts, root)[1]))
        if on_import or per_function or findings:
            helpers[path.stem] = (on_import, per_function, findings)
    return helpers


def _helper_tree_scans(root: Path) -> dict[str, tuple[frozenset[_Scan], dict[str, frozenset[_Scan]]]]:
    """``_helper_analysis`` without the findings, for the helpers that run a scan."""
    return {stem: (on_import, per_function)
            for stem, (on_import, per_function, _findings) in _helper_analysis(root).items()
            if on_import or per_function}


def _dotted_name(node: ast.AST) -> str | None:
    if isinstance(node, ast.Name):
        return node.id
    if isinstance(node, ast.Attribute):
        base = _dotted_name(node.value)
        return None if base is None else f"{base}.{node.attr}"
    return None


def _helper_scans_used(
    tree: ast.AST, helpers: dict[str, tuple[frozenset[_Scan], dict[str, frozenset[_Scan]]]],
) -> frozenset[_Scan]:
    """The helper scans a test module runs: those of importing a helper, and those of each helper
    function it names (``hle_sources.unlisted_hle_files``, ``from hle_sources import ...``)."""
    local: dict[str, str] = {}
    found: set[_Scan] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for alias in node.names:
                helper = alias.name.removeprefix("tools.")
                if helper in helpers:
                    local[alias.asname or alias.name] = helper
                    found |= helpers[helper][0]
        elif isinstance(node, ast.ImportFrom) and node.module:
            if node.module == "tools":
                for alias in node.names:
                    if alias.name in helpers:
                        local[alias.asname or alias.name] = alias.name
                        found |= helpers[alias.name][0]
                continue
            module = node.module.removeprefix("tools.")
            if module in helpers:
                on_import, functions = helpers[module]
                found |= on_import
                for alias in node.names:
                    found |= functions.get(alias.name, frozenset())
    for node in ast.walk(tree):
        if isinstance(node, ast.Attribute):
            used = local.get(_dotted_name(node.value) or "")
            if used is not None:
                found |= helpers[used][1].get(node.attr, frozenset())
    return frozenset(found)


def tree_reading_modules(
    root: Path | None = None,
    declared: Mapping[str, tuple[tuple[_Scan, ...], str]] | None = None,
) -> dict[str, frozenset[_Scan]]:
    """Every ``tools/test_*.py`` module that globs a ``src/`` or ``tests/native/`` folder of the checkout,
    itself or through a tools helper, with the scans it runs (#3609).

    Followed to their folders: a folder named by a name, an attribute or a path expression; its aliases
    (an assignment, annotated, chained, unpacked or walrus, ``resolve()``, ``Path(...)``, ``str(...)``,
    a ``tools/`` module's folder imported by name or read off the module); a loop or comprehension over a
    written tuple, list, set or dict, or over a module, class or instance constant bound to one (plain,
    annotated, ``+=``, unpacked, walrus, ``*``), through ``enumerate`` (a positional or keyword ``start``),
    ``zip``, ``reversed``, ``sorted``, ``list``, ``tuple``, ``set``, ``frozenset``, ``iter``, ``filter``,
    ``itertools.chain``, a slice, ``+``, ``*``, a conditional, ``.keys()``, ``.values()`` and ``.items()``; a
    container filled in place after it is bound (``append``, ``add``, ``insert``, ``extend``, ``setdefault``,
    ``update``, an item or slice assignment, the unbound ``list.append(F, x)``), also through an alias
    (``G = F``) or a parameter of a function of the module (``fill(F)``); sets and dicts combined with ``|``
    (also ``^``, a ``**`` part, ``.copy()`` and ``dict(A, k=v)``), where both operands are written or named
    constants; a mapping or set cut with ``&`` or ``-``, grown with ``|=``, ``^=`` or ``D = D | other()``, or filled
    with a parameter that a call hands a folder (``def add(x): F.append(x)``), a name bound to two different
    folders, a ``*args`` or ``**kwargs`` parameter a call hands a folder, a lambda default, a ``with ... as``
    target and a path built from text that shows ``src/`` or ``tests/native`` (``Path(f"src/{name}")``,
    ``Path(str(ROOT) + "/src/rt")``) are reported as only partly followed or unfollowed;
    ``X.glob``, ``X.rglob``, either method named without a call (``map(X.glob, ...)``), ``Path.glob(X, p)``
    and ``getattr(X, "glob")``.  A glob of anything derived from such a folder that is not followed (a
    function's result, a parameter or a callback that a call hands one, ``RT.parent``, ``RT / name``,
    ``ROOT / "src" / name``, a conditional alias, a name rebound with ``/=``, a partly computed constant, a
    name another ``tools/`` module holds one in, ``methodcaller``) is reported by ``tree_reader_unfollowed``
    and by ``tree_reader_drift``, never passed over.

    The default is closed, and the proof is transitive.  In a module that binds, imports or passes on a folder, a
    glob is followed only when every step behind its owner (each assignment value, alias, loop or comprehension
    iterable, argument handed to a parameter, default, return, and class ``__iter__`` or ``__getitem__``) is
    itself a form the guard models; a step it does not model, a name nothing binds and an expression type it does
    not list make the whole glob reported, wherever in the chain they sit.  So a ``match`` capture, an attribute as
    a loop target, a name that an import and an assignment both bind, an attribute nothing binds (a ``namedtuple``
    field, ``enum`` ``.value``, ``SimpleNamespace``, a dataclass field), a loop over a name nothing binds
    (``import *``), a container filled through a call or subscript (``D.setdefault(k, []).append(RT)``),
    ``getattr``, ``vars``, ``globals``, ``locals``, ``eval`` and ``exec`` are reported one step away as they are
    when direct.  A name a function binds itself is its own: it does not take the module's name.

    Not seen, and not reported: ``iterdir``, ``os.walk`` and ``glob.glob`` (``glob.glob(str(ROOT / "src" /
    "rt" / "*.c"))``), a glob of the root whose pattern the module computes, a path built on the root from
    a computed name that shows no ``src/`` or ``tests/`` part (``ROOT / name``), a folder from a parameter that
    no call in the module hands a folder, a container filled through a call the module does not define or
    through an expression (``fill(list(F))``, ``setattr``, ``globals()``), a helper loaded with ``importlib``, and
    a helper chain: a helper
    that reaches the tree through another helper module or through a method of one of its classes (only
    calls between a helper's own top-level functions are followed).  *declared* (``TREE_READER_DECLARED_SCANS`` for
    this checkout, none for another *root*) adds the scans of such a read to a module that still
    globs.  This only checks ``TREE_READER_TESTS`` and ``TREE_READER_HOSTED_ONLY``
    (``tree_reader_drift``); it selects nothing."""
    active_root = ROOT if root is None else root
    if declared is None:
        declared = TREE_READER_DECLARED_SCANS if root is None else {}
    helpers = _helper_tree_scans(active_root)
    found: dict[str, frozenset[_Scan]] = {}
    for module_name, module_path, text in _test_module_texts(active_root):
        scans = set(_module_scanned_trees(active_root, module_path, text)[0]) if "glob" in text else set()
        if any(helper in text for helper in helpers):
            scans |= _helper_scans_used(ast.parse(text, filename=str(module_path)), helpers)
        if module_name in declared and "glob" in text:
            scans |= set(declared[module_name][0])
        if scans:
            found[module_name] = frozenset(scans)
    return found


def _helper_unfollowed(root: Path) -> dict[str, tuple[str, ...]]:
    """The tools helpers (``tools/*.py`` other than tests) with a read of a checkout folder the scan cannot follow."""
    return {stem: findings for stem, (_on_import, _per_function, findings) in _helper_analysis(root).items()
            if findings}


def _helpers_imported(tree: ast.AST, helpers: Mapping[str, object]) -> set[str]:
    """The names of *helpers* a module imports (``import tools.x``, ``from tools import x``, ``from x import y``)."""
    names: set[str] = set()
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            names.update(alias.name.removeprefix("tools.") for alias in node.names)
        elif isinstance(node, ast.ImportFrom) and node.module:
            if node.module == "tools":
                names.update(alias.name for alias in node.names)
            else:
                names.add(node.module.removeprefix("tools."))
    return names & helpers.keys()


def tree_reader_unfollowed(
    root: Path | None = None,
    declared: Mapping[str, tuple[tuple[_Scan, ...], str]] | None = None,
) -> dict[str, tuple[str, ...]]:
    """Every ``tools/test_*.py`` module with a ``glob`` or ``rglob`` that ``tree_reading_modules`` cannot follow
    to a folder, each with its findings (``line N: <owner>.glob (<why>)``), except a module in *declared*
    (``TREE_READER_DECLARED_SCANS``), whose author has named what it reads (#3934).

    A finding is a glob that no scan accounts for (``tree_reading_modules``) in one of these cases: its owner
    derives from a ``src/`` or ``tests/native/`` folder the module names, through a shape the scan does not follow
    (a name bound to such an expression, a loop target over one, a function that returns one, a parameter or a
    callback a call hands one, ``RT.parent``, ``ROOT / "src" / name``, a name rebound with ``/=``, a name another
    ``tools/`` module holds one in); the folder is not shown where it is listed (``Path.glob`` mapped over a list,
    ``methodcaller``); or its loop is only partly followed (``FOLDERS += compute()``).  A tools helper's findings
    count for each module that imports it."""
    active_root = ROOT if root is None else root
    if declared is None:
        declared = TREE_READER_DECLARED_SCANS if root is None else {}
    helper_findings = _helper_unfollowed(active_root)
    found: dict[str, tuple[str, ...]] = {}
    for module_name, module_path, text in _test_module_texts(active_root):
        if module_name in declared:
            continue
        findings = list(_module_scanned_trees(active_root, module_path, text)[1]) if "glob" in text else []
        if helper_findings and any(helper in text for helper in helper_findings):
            for helper in sorted(_helpers_imported(ast.parse(text, filename=str(module_path)), helper_findings)):
                findings += [f"imports tools/{helper}.py: {finding}" for finding in helper_findings[helper]]
        if findings:
            found[module_name] = tuple(sorted(findings))
    return found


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
    declared: Mapping[str, tuple[tuple[_Scan, ...], str]] | None = None,
) -> list[str]:
    """Where ``TREE_READER_TESTS`` and ``TREE_READER_HOSTED_ONLY`` disagree with ``tree_reading_modules``:
    a tree reader in neither, a reader in the table whose keys miss a folder it lists, an entry that
    no longer reads a tree, and a module in both.  A ``tools.test_x.TestClass`` entry names one class
    of a module in ``TREE_READER_HOSTED_ONLY``; the class must exist.  The keys are checked against
    sample paths, one in each folder a scan lists and, for ``rglob``, one in a subfolder, not against
    every file a pattern matches; a class entry's keys are not checked against its module's scans
    (the module is hosted-only), so ``tools/test_contrib_check.py`` pins what they select."""
    active_root = ROOT if root is None else root
    table = TREE_READER_TESTS if table is None else table
    hosted_only = TREE_READER_HOSTED_ONLY if hosted_only is None else hosted_only
    if declared is None:
        declared = TREE_READER_DECLARED_SCANS if root is None else {}
    readers = tree_reading_modules(active_root, declared)
    unfollowed = tree_reader_unfollowed(active_root, declared)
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
    for module, findings in sorted(unfollowed.items()):
        problems.extend(
            f"{module}: {finding}; the guard cannot follow this read, so write it in a shape it follows or name "
            "what it reads in TREE_READER_DECLARED_SCANS" for finding in findings)
    for module, scans in sorted(readers.items()):
        if module in hosted_only:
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
    problems.extend(
        f"{module} has TREE_READER_DECLARED_SCANS but no longer globs a folder"
        for module in sorted(declared) if module not in readers)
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
    modules: dict[str, tuple[str, ...] | None] = {}
    for module_name, module_path, text in _test_module_texts(active_root):
        if module_name in SOURCE_TEST_EXCLUSIONS:
            continue
        if not any(name in text for name in basenames):
            continue
        scopes = _module_source_scopes(active_root, module_path, text)
        if frozenset().union(*scopes.values()) & targets:
            modules[module_name] = _narrowed_classes(module_name, module_path, text, scopes, targets)
    return modules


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
        if _module_tools_paths(module_path, text) & targets:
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
        droppable = _document_droppable_classes(module_name, module_path, text)
        if sources:
            droppable &= _droppable_classes(module_name, module_path, text, sources)
        modules[module_name] = _narrowed_classes(
            module_name, module_path, text, _module_document_scopes(module_path, text, named), set(named),
            droppable=droppable, require_reader=False) if droppable else None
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
    ``DOC_TESTS`` adds the module that checks ``docs/images/`` (#3351).  A changed ``src/`` or
    ``tests/native/`` file selects the modules that name it and the cheap tree readers that
    ``TREE_READER_TESTS`` declares for its path; the other tree readers are left to hosted CI
    (``TREE_READER_HOSTED_ONLY``, #3609)."""
    modules = set(_python_test_modules_without_sources(paths))
    modules.update(_source_tests_for_paths(paths, ROOT))
    # A class whose whole module is selected already runs with it.
    return sorted(entry for entry in modules if entry.count(".") == 1 or entry.rpartition(".")[0] not in modules)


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
        for doc, doc_modules in DOC_TESTS.items():
            if path == doc or (doc.endswith("/") and path.startswith(doc)):
                modules.update(doc_modules)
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
    modules.update(_tools_data_tests_for_paths(paths, ROOT))
    if documents:
        modules.update(_doc_reader_tests_for_paths(paths, ROOT))
    return sorted(modules)


def hosted_tree_readers(paths: list[str], modules: list[str]) -> list[str]:
    """The ``TREE_READER_HOSTED_ONLY`` modules a ``src/`` or ``tests/native/`` change leaves to hosted CI:
    every one that *modules* (the local selection) does not run whole."""
    if not any(_normalise_repo_path(path).startswith(SOURCE_TEST_ROOTS) for path in paths):
        return []
    return sorted(set(TREE_READER_HOSTED_ONLY) - set(modules))


def _run(label: str, command: list[str], *, timeout: int) -> Gate:
    try:
        result = subprocess.run(
            command, cwd=ROOT, capture_output=True, text=True, timeout=timeout,
        )
    except FileNotFoundError:
        return Gate(label, SKIP, f"{command[0]} is not installed")
    except subprocess.TimeoutExpired:
        return Gate(label, FAIL, f"timed out after {timeout}s: {' '.join(command)}")
    if result.returncode == 0:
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
#: Local seconds allowed per measured hosted second (``tools/ci_test_weights.json``).  Those weights
#: were taken under coverage on hosted runners.  A Windows workstation ran 31 selected modules in one
#: process in 2.7 times their weight; in four parallel processes, on a machine other sessions were
#: also loading, one process took 5.0 times its own, so the limit allows six.
UNIT_TIMEOUT_PER_MEASURED_SECOND = 6
#: Measured seconds of work that justify one more parallel lane of test processes.
UNIT_SECONDS_PER_PROCESS = 300
#: Environment variable that sets the parallel lanes.  The default is one: the modules
#: share one checkout and the workstation's RAM lock grants one slot, and two parallel runs of the
#: #2981 selection each failed a different test that passes alone.
UNIT_JOBS_ENV = "CONTRIB_TEST_JOBS"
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


def _unit_timeout(planned_seconds: float) -> int:
    return max(UNIT_MIN_TIMEOUT, math.ceil(UNIT_TIMEOUT_PER_MEASURED_SECOND * planned_seconds))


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
    return 1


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
        return UnitBatch(tuple(group), tuple(_unit_timeout(_module_weight(module, data)) for module in group))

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


def markdown_gate(paths: list[str]) -> Gate:
    markdown = [p for p in paths if ci_paths._is_markdown(p)]
    if not markdown:
        return Gate("markdownlint", NOT_RUN, "no changed Markdown")
    npx = find_tool("npx")
    if npx is None:
        return Gate("markdownlint", SKIP, "npx is not installed")
    return _run(
        "markdownlint",
        [npx, "--no-install", "markdownlint-cli2", "--no-globs", *markdown],
        timeout=600,
    )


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
    return Gate("strict-c-compile", PASS, f"{len(sources)} file(s)")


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
        result = subprocess.run(
            [GATE_PYTHON, "tools/policy_sync.py"],
            cwd=ROOT, capture_output=True, text=True, timeout=600,
        )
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
        audit = subprocess.run(
            [GATE_PYTHON, "tools/publish_audit.py", "--tracked-only", "--worktree",
             "--public-scope", "--provenance-self-consistency"],
            cwd=ROOT, capture_output=True, text=True, timeout=1800,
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
    selection = python_test_selection(paths, source_set_changed=bool(set_changes))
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
    left = hosted_tree_readers(paths, modules)
    if left:
        print("  tree readers left to hosted CI: " + ", ".join(left))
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
        return [rest[0], unit, *rest[1:]]
    print(f"  the other gates run alongside the Python step, at most {workers} at once")
    others = _Background(fixed, workers)
    unit = unit_gate(modules, classes=narrowed)
    rest = others.result()
    return [rest[0], unit, *rest[1:]]


#: Environment variable that sets how many fixed gates (ruff, the strict compile, markdownlint,
#: the documentation lint, the core-purity gate and the publication gates) run at once.
GATE_JOBS_ENV = "CONTRIB_GATE_JOBS"
#: The most heavy jobs a run starts at once by default: the Python step's lanes and the fixed
#: gates together.  The workstation shares its cores with other builds, so this stays small.
DEFAULT_HEAVY_JOBS = 3


def _unit_lanes(modules: list[str]) -> int:
    """The most test-module processes the Python step runs at once (``CONTRIB_TEST_JOBS``)."""
    try:
        return max(1, min(_unit_jobs(), len(modules)))
    except ValueError:
        return 1  # the Python step reports the bad value itself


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
              "hosted CI checks it; OK does not cover it.")
    print(f"\ncontrib-check: {'FAIL (' + ', '.join(failed) + ')' if failed else 'OK'}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
