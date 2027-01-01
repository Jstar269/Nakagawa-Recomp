#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Run the host-backend native tests from the Python gate.

`mingw32-make native-core-tests` builds and runs these on a developer's own
machine, but hosted CI does not invoke that target, so on its own it gives the
Windows host's answer and nothing else. Two of the behaviours these tests cover
are precisely the ones that differ per host:

  * the launch resolver deriving `<executable>_image.bin` for an extensionless
    POSIX binary, not only for a name ending in `.exe`;
  * the POSIX process backend honouring a finite wait timeout, which the Win32
    backend has always done.

Driving them from here puts both on the Linux runner that the Python tooling
job already uses, which is where the POSIX half actually means something.
"""

from __future__ import annotations

from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, HTTPServer
import inspect
import os
import re
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from typing import ClassVar, cast
from unittest import mock

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools"))

import scratch_dir  # noqa: E402
import hle_sources  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

#: The host platform backend, chosen the same way the Makefile chooses it.
_WINDOWS = os.name == "nt"
PLATFORM_SRC = "src/core/nk_platform_win32.c" if _WINDOWS else "src/core/nk_platform_posix.c"
ISOLATION_SRC = "tests/native/native_test_isolation.c"
EXE_EXT = ".exe" if _WINDOWS else ""

CORE_SOURCES = [
    "src/core/nk_shared_helpers.c",
    "src/core/nk_iso.c",
    "src/core/nk_library.c",
    "src/core/nk_launch.c",
    "src/core/nk_title_manifest.c",
    "src/core/nk_xb.c",
    "src/core/nk_json.c",
    "src/core/nk_adhoc_relay.c",
    "src/core/nk_font.c",
    "src/core/nk_input_profile.c",
    "src/core/nk_psp_crypto.c",
    "src/core/nk_psp_keystore.c",
    "src/core/nk_psp_builtin_keys.c",
    "src/core/nk_psp_aes.c",
    "src/core/nk_psp_sha1.c",
    "src/core/nk_psp_ec.c",
    "src/core/nk_psp_kirk.c",
    "src/core/nk_psp_prx.c",
    "src/core/nk_psp_kle.c",
    "src/core/nk_psp_inflate.c",
    "src/core/nk_psp_container.c",
    "src/core/nk_psp_amctrl.c",
    "src/core/nk_psp_lzrc.c",
    "src/core/nk_psp_npumdimg.c",
    "src/core/nk_psp_psar_fonts.c",
    "src/core/nk_pbp_homebrew.c",
    "src/core/nk_disc_expand.c",
    "src/core/nk_disc_verify.c",
    "src/core/nk_zip.c",
    "src/core/nk_steam_shortcuts.c",
    "src/core/nk_data_migrate.c",
    "src/core/nk_memstick_layout.c",
    "src/core/generated/nk_title_catalog.c",
]
#: The PGF reader and its host stubs: the reader's own test brings its own (_build_and_run).
PGF_SOURCES = ("src/rt/pgf_public.c", "src/core/nk_pgf_host.c")
#: What test_player_state needs besides. All of them together are what Make builds it from
#: (SourceListTests), so a file that the player starts to need belongs here too. The names stand here,
#: not only in the Makefile, because contrib-check picks this module for a change to a file it names.
PLAYER_STATE_SOURCES = (
    "src/player/player_state.c",
    "src/player/discord_presence.c",
    "src/player/cover_art.c",
    "src/player/input_settings.c",
    "src/player/iso_reader.c",
    "src/player/player_collection.c",
    "src/player/package_builder.c",
    "src/player/setup_staging.c",
    # The cheat database: the test opens a Cheats panel on a file that is held.
    "src/player/cheat_db.c",
    "src/core/nk_cheats.c",
    # Local play's LAN host (#4085): the player lists this device's home-network addresses with it
    # for the Local play card.
    "src/core/nk_adhoc_lan_host.c",
    # The texture pack reader: the player reads a title's pack as the runtime will
    # (player_texture_pack_inspect).
    "src/rt/texrepl.c",
    "src/rt/texrepl_dds.c",
)


def _compile_object(
    owner: type[NativeHostBackendTests],
    source: str,
    object_name: str,
    extra_flags: tuple[str, ...] = (),
) -> Path:
    out = owner._object_dir / object_name
    compile_cmd = [
        "gcc", "-std=c99", "-Wall", "-Wextra", "-Werror",
        *(("-D_DARWIN_C_SOURCE",) if sys.platform == "darwin" else ()),
        # As the make and CMake builds of test_player_state set them, for every object it links:
        # without all three the test leaves cases out and reports a skip (#5236, #5852).
        "-DNK_TITLE_MANIFEST_TEST_SEAMS", "-DNK_SAVES_TEST_SEAMS", "-DNK_PLAYER_STATE_TEST_SEAMS",
        "-Isrc/core", "-Isrc/core/generated", "-Isrc/rt", *extra_flags,
        "-c", source, "-o", str(out),
    ]
    build = subprocess.run(compile_cmd, cwd=ROOT, capture_output=True, text=True)
    if build.returncode:
        raise AssertionError(
            f"compiling {source} failed:\n{build.stdout}\n{build.stderr}"
        )
    return out


def _build_and_run(
    test_case: NativeHostBackendTests,
    test_source: str,
    exe_stem: str,
    extra_sources: tuple[str, ...] = (),
    extra_runs: tuple[tuple[str, ...], ...] = (),
    passed_marker: str | None = None,
    args: tuple[str, ...] = (),
) -> str:
    owner = type(test_case)
    if shutil.which("gcc") is None:
        raise unittest.SkipTest(
            "TOOLCHAIN_MISSING: gcc is unavailable, so the native host-backend test cannot be built; "
            "reporting SKIP rather than passing without having run it"
        )

    tmp = test_case.enterContext(scratch_dir.TemporaryDirectory(prefix=f"nk_backend_{exe_stem}_"))
    out = Path(tmp) / f"{exe_stem}{EXE_EXT}"
    link_cmd = ["gcc", "-o", str(out)]
    link_cmd.extend(str(owner._objects[source]) for source in CORE_SOURCES)
    link_cmd.append(str(owner._objects[PLATFORM_SRC]))
    if test_source != "tests/native/test_pgf_public.c":
        # This harness owns its guest-memory and dirty-span stubs. Linking the
        # shared isolation object would define the same GE-hook seam twice.
        link_cmd.append(str(owner._objects[ISOLATION_SRC]))
    link_cmd.extend(str(owner._objects[source]) for source in extra_sources)
    if "src/rt/pgf_public.c" not in extra_sources:
        # nk_font.c calls the reader's validator. A caller that supplies the reader itself (the
        # reader's own test defines the guest globals it needs) gets no second copy or host stub.
        link_cmd.extend(str(owner._objects[source]) for source in PGF_SOURCES)
    link_cmd.append(str(owner._objects[test_source]))
    if _WINDOWS:
        # The same host libraries the player links (Makefile PLAYER_EXTRA_LIBS):
        # package_builder.c fetches verified prerequisites through WinHTTP/BCrypt, and
        # nk_adhoc_lan_host.c lists Local play's addresses through Winsock.
        link_cmd.extend(("-lshell32", "-lole32", "-luuid", "-lwinhttp", "-lbcrypt", "-lws2_32"))

    build = subprocess.run(link_cmd, cwd=ROOT, capture_output=True, text=True)
    test_case.assertEqual(
        build.returncode, 0,
        f"linking {test_source} failed:\n{build.stdout}\n{build.stderr}",
    )

    # The binaries run from the repository root and write their reports and pid files
    # under build/ (for example build/test_posix_grandchild.pid); a fresh checkout has no
    # build/ until something creates it, so create it here rather than rely on test order.
    (ROOT / "build").mkdir(exist_ok=True)

    # Each test isolates its own per-user roots, so it runs here against a decoy
    # profile that must stay free of application folders: anything that lands
    # in it would have landed in the developer's real profile.
    profile = Path(tmp) / "developer-profile"
    home = profile / "home"
    env = dict(os.environ)
    env.update({
        "LOCALAPPDATA": str(profile / "localappdata"),
        "APPDATA": str(profile / "appdata"),
        "USERPROFILE": str(home),
        "HOME": str(home),
        "XDG_CACHE_HOME": str(home / ".cache"),
        "XDG_CONFIG_HOME": str(home / ".config"),
        "XDG_DATA_HOME": str(home / ".local" / "share"),
        "XDG_STATE_HOME": str(home / ".local" / "state"),
    })
    return _run_harness([str(out), *args], env, test_case, test_source, profile, extra_runs,
                        passed_marker)


def _run_harness(
    argv: list[str],
    env: dict[str, str],
    test_case: unittest.TestCase,
    label: str,
    profile: Path,
    extra_runs: tuple[tuple[str, ...], ...] = (),
    passed_marker: str | None = None,
) -> str:
    """Run one harness and apply the gate's contract to it (see _finish_harness_run).

    This is the spawn step of _build_and_run, which every native test below goes through,
    so a test that drives this with a real command covers the delegation that carries the
    contract to the real harnesses.
    """
    # The limit ends a hang only: test_player_state, with every saves case, took 397 s on a busy
    # Windows 11 PC (2026-12-27).
    # The native diagnostics use UTF-8 even when Windows defaults to a legacy
    # code page. Preserve stray bytes from OS messages as escapes.
    run = subprocess.run(argv, cwd=ROOT, env=env, capture_output=True,
                         encoding="utf-8", errors="backslashreplace", timeout=1200)
    return _finish_harness_run(test_case, run, argv, env, label, profile, extra_runs,
                               passed_marker)


def _named_not_run(returncode: int, stdout: str) -> str | None:
    """The harness's own NOT_RUN reason, or None.

    A harness that could not run one leg on this host names that leg with a "SKIP " line
    and exits 77. A bare 77 names nothing and is a failure, so this cannot be used to hide
    one: the reason text must come from the harness itself.
    """
    if returncode != 77:
        return None
    named = [line.strip() for line in stdout.splitlines()
             if line.startswith("SKIP ") and line[len("SKIP "):].strip()]
    return " ".join(named[:2]) if named else None


def _finish_harness_run(
    test_case: unittest.TestCase,
    run: subprocess.CompletedProcess[str],
    argv: list[str],
    env: dict[str, str],
    label: str,
    profile: Path,
    extra_runs: tuple[tuple[str, ...], ...] = (),
    passed_marker: str | None = None,
) -> str:
    """The gate's contract for one harness run. Returns its stdout.

    A named NOT_RUN (see _named_not_run) is reported as a unittest skip carrying the
    harness's reason, after the extra modes and the developer-profile check still run, so
    a red run never stands for a missing leg and a green one never does either. A bare
    non-zero exit fails, and a 0 run must print `passed_marker` when one is given.
    """
    reason = _named_not_run(run.returncode, run.stdout)
    if reason is None:
        test_case.assertEqual(
            run.returncode, 0,
            f"{label} failed:\n{run.stdout}\n{run.stderr}",
        )
        if passed_marker is not None:
            test_case.assertIn(passed_marker, run.stdout)
    # Other command-line modes of the same binary run against the same profile.
    for args in extra_runs:
        mode = subprocess.run([*argv, *args], cwd=ROOT, env=env, capture_output=True,
                              encoding="utf-8", errors="backslashreplace", timeout=300)
        test_case.assertEqual(
            mode.returncode, 0,
            f"{label} {args[0]} failed:\n{mode.stdout}\n{mode.stderr}",
        )
    leaked = sorted(str(path.relative_to(profile)) for path in profile.rglob("*")
                    if "nakagawa" in path.name.lower())
    test_case.assertEqual(
        leaked, [], f"{label} wrote into the developer's profile before isolating it")
    if reason is not None:
        test_case.skipTest(reason)
    return cast(str, run.stdout)


def _function_body(source: str, head: str) -> str:
    """One C function, from its definition line to its closing brace at column 0."""
    if source.count(head) != 1:
        raise AssertionError(f"expected exactly one definition: {head}")
    start = source.index(head)
    return source[start:source.index("\n}\n", start) + 3]


#: gui.c's GDI window functions, run hidden and read back (test_gdi_window_shows_the_whole_title).
_GDI_CAPTION_HARNESS = r'''
#include "recomp.h"
#include <windows.h>
#include "dialog_ui.h"   /* the dialog's keys, DIALOG_UI_WINDOW_MIN_W and _H */
#include <wchar.h>
static void gui_render_notice_dismiss(void) {}
@FUNCTIONS@
static int check(const char *title, const wchar_t *want) {
    wchar_t got[256] = L"";
    HWND window = gdi_window_create(title, WS_OVERLAPPEDWINDOW, 0, 0, 200, 100);
    if (!window) {
        printf("no window: Win32 error %lu\n", (unsigned long)GetLastError());
        return 1;
    }
    GetWindowTextW(window, got, 256);
    int failed = !IsWindowUnicode(window) || wcscmp(got, want) != 0;
    if (failed) {
        printf("unicode %d, caption in UTF-16:", IsWindowUnicode(window) != 0);
        for (const wchar_t *p = got; *p; p++) printf(" %04x", (unsigned)*p);
        printf("\n");
    }
    DestroyWindow(window);
    return failed;
}
int main(void) {
    DWORD error = gdi_window_class_register();
    if (error) {
        printf("no class: Win32 error %lu\n", (unsigned long)error);
        return 1;
    }
    int failed = gdi_window_class_register() != 0;   /* a second gui_init finds the class there */
    failed += check("Ast\xc3\xa9rix", L"Ast\x00e9" L"rix");
    failed += check("\xe3\x83\xa2\xe3\x83\xb3 3rd", L"\x30e2\x30f3 3rd");
    failed += check(NULL, L"Nakagawa Recomp");
    failed += check("Ast\xe9rix", L"Nakagawa Recomp");
    return failed != 0;
}
'''


#: What gui.c takes from SDL3 in a build without Vulkan, so that the question test needs no SDL3.
_SDL_CLOCK = r'''
#include <stdint.h>
#include <windows.h>
static inline uint64_t SDL_GetTicksNS(void) { return GetTickCount64() * 1000000ull; }
static inline void SDL_DelayPrecise(uint64_t ns) { Sleep((DWORD)(ns / 1000000u)); }
static inline const char *SDL_GetCurrentVideoDriver(void) { return NULL; }
'''


class HarnessExitContractTests(unittest.TestCase):
    """The gate's contract for one native harness run (#3862).

    A harness that names a leg it could not run prints "SKIP ..." and exits 77; the gate
    reports that as a skip carrying the reason. A bare 77 fails, and a 0 run must print
    the passed marker its test names. Each outcome is asserted here against a fake run,
    so deleting any half of the handling breaks a test on every host.
    """

    _MARKER = "ALL LAUNCH RESOLUTION TESTS PASSED"

    def _finish(self, returncode: int, stdout: str, marker: str | None = None) -> str:
        proxy = unittest.TestCase()
        with tempfile.TemporaryDirectory(prefix="nk_backend_contract_") as tmp:
            root = Path(tmp)
            run = subprocess.CompletedProcess(["harness"], returncode, stdout, "")
            return _finish_harness_run(proxy, run, [str(root / "harness")], {}, "harness",
                                       root, (), marker)

    def test_only_a_skip_line_names_a_not_run(self) -> None:
        self.assertIsNone(_named_not_run(77, "nothing was skipped\n"))
        self.assertIsNone(_named_not_run(0, "SKIP a zero exit is not a not-run\n"))
        reason = _named_not_run(77, "SKIP ms-limit-over: the test folder is already 200 characters\n")
        self.assertIsNotNone(reason)
        self.assertIn("SKIP ms-limit-over", cast(str, reason))

    def test_a_named_not_run_is_reported_as_a_skip(self) -> None:
        with self.assertRaises(unittest.SkipTest) as caught:
            self._finish(77, "SKIP ms-limit-over: the test folder is already 200 characters\n")
        self.assertIn("SKIP ms-limit-over", str(caught.exception))

    def test_a_77_without_a_named_skip_fails(self) -> None:
        with self.assertRaises(AssertionError):
            self._finish(77, "the harness stopped without naming a leg\n")

    def test_a_skip_line_with_no_reason_names_nothing(self) -> None:
        # A SKIP line must name its leg or reason: the prefix alone, however many spaces
        # follow it, is a bare 77.
        for text in ("SKIP \n", "SKIP    \n", "SKIP \t\n", "before\nSKIP  \nafter\n"):
            with self.subTest(text=text):
                self.assertIsNone(_named_not_run(77, text))
                with self.assertRaises(AssertionError):
                    self._finish(77, text)

    def test_a_zero_run_without_the_marker_fails(self) -> None:
        with self.assertRaises(AssertionError):
            self._finish(0, "[LAUNCH_TEST] every subtest ran\n", self._MARKER)

    def test_a_zero_run_with_the_marker_passes(self) -> None:
        text = self._MARKER + "\n"
        self.assertEqual(self._finish(0, text, self._MARKER), text)

    def test_a_named_not_run_still_checks_the_profile_first(self) -> None:
        # A leg the harness could not run must not hide a developer-profile leak: the
        # profile check runs before the skip, so a leaked "nakagawa" folder fails the run
        # instead of being skipped past.
        with tempfile.TemporaryDirectory(prefix="nk_backend_contract_") as tmp:
            root = Path(tmp)
            (root / "nakagawa-leak").mkdir()
            run = subprocess.CompletedProcess(
                ["harness"], 77, "SKIP ms-limit-over: the test folder is already 200 characters\n", ""
            )
            # A SkipTest here would be reported as a skip, not a failure, so it is caught
            # by name: the skip must come after the leak check, not before it.
            try:
                _finish_harness_run(unittest.TestCase(), run, [str(root / "harness")], {},
                                    "harness", root)
            except unittest.SkipTest:
                self.fail("the skip was raised before the developer-profile check")
            except AssertionError:
                pass
            else:
                self.fail("a leaked developer-profile folder did not fail the run")

    def test_native_failure_keeps_utf8_and_unrecognised_bytes(self) -> None:
        # The Windows player-state harness prints non-ASCII filenames. A failed
        # pipe reader used to lose the entire diagnostic, including the assertion.
        command = [sys.executable, "-c",
                   r"import sys; sys.stderr.buffer.write(b'\xe3\x81\x82.iso \x81 failed'); "
                   "raise SystemExit(1)"]
        with tempfile.TemporaryDirectory(prefix="nk_backend_contract_") as tmp:
            with self.assertRaises(AssertionError) as caught:
                _run_harness(command, dict(os.environ), unittest.TestCase(), "harness", Path(tmp))
        self.assertIn("\u3042.iso \\x81 failed", str(caught.exception))

    def test_a_real_command_is_held_to_the_same_contract(self) -> None:
        # Drives the one function the gate spawns a harness through, with a real process.
        # That _build_and_run uses it is held by the next test.
        command = [sys.executable, "-c",
                   "print('SKIP ms-limit-over: the test folder is already 200 characters'); "
                   "raise SystemExit(77)"]
        with tempfile.TemporaryDirectory(prefix="nk_backend_contract_") as tmp:
            with self.assertRaises(unittest.SkipTest) as caught:
                _run_harness(command, {}, unittest.TestCase(), "harness", Path(tmp))
        self.assertIn("SKIP ms-limit-over", str(caught.exception))

    def test_a_failed_extra_run_fails_even_after_a_named_skip(self) -> None:
        # The first run names a leg it could not run and exits 77; the extra mode of the
        # same binary then exits 17. The skip must not stand for that failure.
        script = ("import sys\n"
                  "if '--extra' in sys.argv:\n"
                  "    raise SystemExit(17)\n"
                  "print('SKIP ms-limit-over: the test folder is already 200 characters')\n"
                  "raise SystemExit(77)\n")
        command = [sys.executable, "-c", script]
        with tempfile.TemporaryDirectory(prefix="nk_backend_contract_") as tmp:
            try:
                _run_harness(command, {}, unittest.TestCase(), "harness", Path(tmp),
                             (("--extra",),))
            except unittest.SkipTest:
                self.fail("a failed extra run was reported as a skip")
            except AssertionError as error:
                self.assertIn("17", str(error))
            else:
                self.fail("a failed extra run did not fail the gate")

    def test_every_native_harness_is_spawned_through_the_contract(self) -> None:
        # _build_and_run is what every native test below runs its harness through. One that
        # spawned the harness itself would run without this contract, and a host that names a
        # NOT_RUN would then fail there while every test above stays green.
        body = inspect.getsource(_build_and_run)
        self.assertIn("return _run_harness(", body)
        self.assertNotIn("subprocess.run([str(out)]", body)


@unittest.skipUnless(sys.platform.startswith("linux"), "needs Linux")
@unittest.skipUnless(shutil.which("gcc"), "TOOLCHAIN_MISSING: no gcc on PATH")
class ConsoleHostTests(unittest.TestCase):
    def test_latency(self) -> None:
        """#3406 host reserve with the PSP-HLE-AUDIO-REST-002 regular channel offset."""
        with tempfile.TemporaryDirectory() as scratch:
            exe = Path(scratch) / "latency"
            subprocess.run(["gcc", "-std=gnu11", "-Isrc/rt", "-Isrc/core", "-Isrc/rt/atrac3p",
                            "-include", hle_sources.defining_file("audio_host_hold_frames"), "-ffunction-sections",
                            "-fdata-sections", "-Wl,--gc-sections", "-x", "c", "-", "-o", str(exe)],
                           input=r"""
#include <assert.h>
int sr_audio_host_pull_frames(void) { return 441; }
int main(void) {
    assert(audio_host_hold_frames(0, 256) == 441 + 736 - 256 - 64);
    sr_audio_set_latency_frames(4410);
    assert(audio_host_hold_frames(0, 256) == 441 + 4410 - 256 - 64);
    sr_audio_set_latency_frames(441);
    assert(audio_host_hold_frames(0, 256) == 441 + 441 - 256 - 64);
}
""", cwd=ROOT, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_software_runtime(self) -> None:
        """Host contract #3406. No title, device, SDL, Vulkan or process launcher."""
        sources = subprocess.check_output(
            [sys.executable, "tools/hle_sources.py", "--software"], cwd=ROOT, text=True).splitlines()
        with tempfile.TemporaryDirectory() as scratch:
            exe = Path(scratch) / "host"
            (Path(scratch) / "host_threads.h").write_text(r"""
#include <pthread.h>
#include <time.h>
#include <threads.h>
typedef pthread_mutex_t NkHostMutex;
typedef pthread_cond_t NkHostCondition;
typedef thrd_t NkHostThread;
typedef thrd_t NkHostThreadID;
#define NK_THREAD_CALL
#define nk_lock pthread_mutex_lock
#define nk_unlock pthread_mutex_unlock
#define nk_wait pthread_cond_wait
#define nk_signal pthread_cond_signal
#define nk_broadcast pthread_cond_broadcast
#define nk_thread_id thrd_current
#define nk_thread_join(t) thrd_join(*(t), NULL)
#define nk_mutex_destroy pthread_mutex_destroy
#define nk_condition_destroy pthread_cond_destroy
#define nk_high_priority() 0
#define nk_thread_error() "no priority change"
#define nk_video_driver() NULL
static NkHostMutex *nk_mutex_create(void) {
    static NkHostMutex m = PTHREAD_MUTEX_INITIALIZER;
    return &m;
}
static NkHostCondition *nk_condition_create(void) {
    static NkHostCondition c = PTHREAD_COND_INITIALIZER;
    return &c;
}
static NkHostThread *nk_thread_create(thrd_start_t fn, const char *name, void *arg) {
    static NkHostThread t;
    return thrd_create(&t, fn, arg) == thrd_success ? &t : NULL;
}
static void nk_delay_ns(uint64_t ns) {
    struct timespec t = {ns / 1000000000, ns % 1000000000};
    thrd_sleep(&t, NULL);
}
#define nk_delay_precise nk_delay_ns
static void nk_wait_ms(NkHostCondition *c, NkHostMutex *m, int ms) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    t.tv_nsec += ms * 1000000L;
    t.tv_sec += t.tv_nsec / 1000000000;
    t.tv_nsec %= 1000000000;
    pthread_cond_timedwait(c, m, &t);
}
""", encoding="ascii")
            subprocess.run([sys.executable, "tools/title_runtime_config.py", "--output",
                            f"{scratch}/sr_title_config.h"], cwd=ROOT, check=True)
            subprocess.run(["gcc", "-std=gnu11", "-Isrc/rt", "-Isrc/core", "-Isrc/rt/atrac3p",
                            f"-I{scratch}", "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections",
                            '-DNK_SCHED_HOST_HEADER="host_threads.h"', "-DSR_HOST_CLOCK=test_clock",
                            "-DSR_CORO_HOST_STACK", "-DSR_RUNTIME_LIBRARY", "-DSR_SOFTWARE_ONLY",
                            "-DSR_NULL_HOST", "-DSR_OFFLINE_ONLY", "-DSR_CD_FAT", "-DSR_CD_TEST_FAT",
                            "-DNK_NEWLIB_MEMALIGN",
                            "-DSR_GUEST_CORO_STACK_SIZE=4194304", "-DSR_PUBLIC_SAFE",
                            *sources, "src/rt/harness_stubs.c", "src/core/nk_platform_n3ds.c",
                            f'-DNK_NEWLIB_DATA="{scratch}/app"', "-x", "c", "-", "-lm", "-o", str(exe)],
                           input=r"""
#define _GNU_SOURCE
#include "hle_internal.h"
#include "sr_coro.h"
#include <assert.h>
#include <sys/mman.h>
#include <pthread.h>
static int allocated, deny;
uint64_t test_clock(void) { return 123456789; }
static void mark(void *p) { *(int *)p = 1; }
void *sr_coro_host_alloc(size_t bytes, size_t guard) {
    if (deny) return NULL;
    assert(guard >= 65536 && bytes - guard == 4194304);
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(map != MAP_FAILED && !mprotect(map, guard, PROT_NONE));
    ++allocated;
    return map;
}
void sr_coro_host_free(void *map, size_t bytes) {
    assert(!munmap(map, bytes));
    --allocated;
}
int sr_coro_host_bounds(void **low, size_t *size) {
    pthread_attr_t attr;
    assert(!pthread_getattr_np(pthread_self(), &attr));
    assert(!pthread_attr_getstack(&attr, low, size));
    pthread_attr_destroy(&attr);
    return 1;
}
static void child(void *arg) {
    size_t left;
    assert(allocated == 1 && sr_coro_stack_remaining(&left) && left && left < 4194304);
    sr_coro_switch(arg);
}
int sr_cd_fat_commit(const char *dir) { return strcmp(dir, getenv("SR_MEMSTICK")); }
static int entered;
static void entry(CpuState *cpu) {
    assert(cpu->pc == 0x08800000 && MEM_R8(cpu->pc) == 42);
    entered = 1;
}
void sr_register_all(void) {
    assert(sr_exec_span_register(0x08800000, 0x08800004));
    sr_register(0x08800000, entry);
}
int main(int argc, char **argv) {
    char dir[4096];
    assert(!NK_HAS_SPAWN && nk_platform_get_path(NK_PATH_LOGS, dir, sizeof dir));
    assert(nk_platform_dir_exists(dir) && !nk_platform_mkdir_p(NK_NEWLIB_DATA "/../escape"));
    assert(sched_host_now_ns() == test_clock());
    int ran = 0;
    SrHostWork *work = sched_host_work_submit(mark, NULL, &ran);
    assert(work);
    while (!sched_host_work_done(work)) sched_yield();
    sched_host_work_finish(work);
    sched_host_work_stop();
    assert(ran);
    assert(SR_GUEST_CORO_STACK_SIZE == 4194304);
    SrCoro *parent = sr_coro_main();
    assert(parent);
    deny = 1;
    assert(!sr_coro_create(child, parent, SR_GUEST_CORO_STACK_SIZE));
    deny = 0;
    SrCoro *c = sr_coro_create(child, parent, SR_GUEST_CORO_STACK_SIZE);
    assert(c);
    sr_coro_switch(c);
    sr_coro_destroy(c);
    assert(!allocated);
    assert(sr_audio_init() < 0 && sr_audio_queued(0) < 0 && !sr_audio_host_pull_frames());
    uint8_t x, y;
    gui_analog(&x, &y);
    assert(x == 128 && y == 128 && !gui_on() && !gui_present(0, 0, 0));
    assert(!gui_headless_acceptance_ready() && !gui_pause_presenter());
    assert(sr_host_data_prepare() == SR_DATA_STATE_READY && sr_host_data_entry_count() == 1);
    FILE *f;
    uint32_t size;
    assert(data_loose_file_open("one.bin", &f, &size) == 1 && size == 4 && fgetc(f) == 42);
    fclose(f);
    sr_cd_root root;
    assert(!strcmp(sr_cd_backend_name(), "newlib-fat"));
    assert(sr_cd_root_open(sr_ms0_root(), &root) == SR_CD_OK);
    assert(sr_cd_mkdir_leaf(&root, "..") == SR_CD_INVALID_PATH);
    assert(sr_cd_open_file(&root, "", "one", SR_CD_FILE_READ_WRITE_NEW, &f) == SR_CD_OK);
    assert(fputc(42, f) == 42 && !fclose(f));
    assert(sr_cd_rename_file(&root, "one", "two") == SR_CD_OK);
    assert(sr_cd_open_file(&root, "", "two", SR_CD_FILE_READ, &f) == SR_CD_OK);
    assert(fgetc(f) == 42 && !fclose(f));
    assert(sr_cd_sync_dir(&root, "") == SR_CD_OK);
    assert(sr_cd_mkdir_leaf(&root, "PSP") == SR_CD_OK);
    assert(sr_cd_sync_dir(&root, "PSP") == SR_CD_IO_ERROR);
    SrRuntimeArgs args = {argc, argv, SR_GUEST_CORO_STACK_SIZE};
    assert(sr_runtime_run(&args) == 2 && !entered);
    args.stack_required = 0;
    assert(sr_runtime_run(&args) == 2 && !entered);
    args.stack_required = 1024;
    assert(sr_runtime_run(&args) == 0 && entered);
    return 0;
}
""", cwd=ROOT, text=True, check=True)
            data = Path(scratch) / "data"
            data.mkdir()
            (data / "one.bin").write_bytes(b"*\0\0\0")
            symbols = subprocess.check_output(["nm", "-u", str(exe)], text=True)
            self.assertNotRegex(symbols, r"SDL_|gegpu_|posix_spawn|openat|fstatat|socket@")
            run = subprocess.run([str(exe), "--image", "data/one.bin", "08800000", "08800000", "none", "none"],
                                 cwd=scratch, text=True, capture_output=True,
                                 env={"SR_MEMSTICK": f"{scratch}/stick", "SR_DATAROOT": str(data)})
            self.assertEqual(run.returncode, 0, run.stderr)
            self.assertIn("HOST_STACK_TOO_SMALL", run.stderr)
            self.assertIn("HOST_STACK_BUDGET_UNAVAILABLE", run.stderr)
            self.assertIn("done (hit_hle=0)", run.stderr)


class SourceListTests(unittest.TestCase):
    """The C files that this module builds test_player_state from are the ones Make builds it from."""

    def test_player_state_is_built_from_the_makefiles_sources(self) -> None:
        # Without this a source that the player starts to need ended in "undefined reference".
        makefile = read_makefile(ROOT)
        core = re.search(r"^PLAYER_CORE_SOURCES := (.+)$", makefile, re.MULTILINE)
        recipe = re.search(r"^define PLAYER_STATE_TEST_BIN_CMD\n(.+?)^endef$", makefile, re.MULTILINE | re.DOTALL)
        if core is None or recipe is None:
            self.fail("the Makefile has no PLAYER_CORE_SOURCES or no PLAYER_STATE_TEST_BIN_CMD")
        self.assertIn("$(PLAYER_CORE_SOURCES) $(PLAYER_PLAT_SOURCES)", recipe[1])
        make = {*core[1].split(), *re.findall(r"(?<!\S)src/\S+\.c", recipe[1])}
        here = {*CORE_SOURCES, *PGF_SOURCES, *PLAYER_STATE_SOURCES}
        self.assertEqual(
            (sorted(make - here), sorted(here - make)), ([], []),
            "add the first list to CORE_SOURCES or PLAYER_STATE_SOURCES of this module and take the second one out")


class NativeHostBackendTests(unittest.TestCase):
    _object_dir: ClassVar[Path]
    _objects: ClassVar[dict[str, Path]]

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        if shutil.which("gcc") is None:
            raise unittest.SkipTest(
                "TOOLCHAIN_MISSING: gcc is unavailable, so the native host-backend test cannot be built; "
                "reporting SKIP rather than passing without having run it"
            )

        # The harnesses write their scratch files under SR_SELFTEST_BUILD_ROOT, the
        # checkout's build/ by default. A fresh checkout has no build/ until something
        # makes it, so these failed whenever their CI shard ran no earlier test that did.
        # A temporary root would not do: the error report redacts the user's profile,
        # and the temp directory sits inside it.
        (ROOT / "build").mkdir(exist_ok=True)

        cls._object_dir = Path(tempfile.mkdtemp(prefix="nk_backend_objects_"))
        # unittest skips tearDownClass when setUpClass raises, so a failed compile below
        # would leave this directory behind; a class cleanup runs either way.
        cls.addClassCleanup(shutil.rmtree, cls._object_dir, ignore_errors=True)
        cls._objects = {}
        common_sources = [*CORE_SOURCES, PLATFORM_SRC, *PGF_SOURCES]
        for source in common_sources:
            cls._objects[source] = _compile_object(
                cls, source, f"{Path(source).stem}.o"
            )

        # Compile the shared per-run isolation helper used by every test except
        # the PGF reader, whose source-owned stubs collect dirty spans itself.
        cls._objects[ISOLATION_SRC] = _compile_object(
            cls, ISOLATION_SRC, "native_test_isolation.o", ("-Itests/native",)
        )
        for source in PLAYER_STATE_SOURCES:
            flags: tuple[str, ...] = ("-Isrc/player",) if source.startswith("src/player/") else ()
            if source == "src/player/package_builder.c":
                flags += ("-DNK_PLAYER_UI_REGRESSION_TEST",)
            cls._objects[source] = _compile_object(cls, source, f"{Path(source).stem}.o", flags)
        harnesses = {
            "tests/native/test_launch_resolution.c": (),
            "tests/native/test_player_state.c": ("-Isrc/player",),
            # Its build sets the define that declares the lock-probe test hook.
            "tests/native/test_package_builder.c": (
                "-Isrc/player", "-DNK_PLAYER_UI_REGRESSION_TEST",
            ),
            "tests/native/test_pgf_public.c": ("-Isrc/rt",),
        }
        if not _WINDOWS:
            harnesses["tests/native/test_posix_process.c"] = ()
        for source, includes in harnesses.items():
            cls._objects[source] = _compile_object(
                cls, source, f"{Path(source).stem}.o", includes
            )

    def test_launch_resolution(self) -> None:
        """Sibling image discovery and writable save routing, on this host."""
        stdout = _build_and_run(
            self, "tests/native/test_launch_resolution.c", "test_launch_resolution",
            passed_marker="ALL LAUNCH RESOLUTION TESTS PASSED",
        )
        self.assertIn("ALL LAUNCH RESOLUTION TESTS PASSED", stdout)

    def test_player_state(self) -> None:
        """Library entry lookup and honest add results, with no SDL involved."""
        from tools.test_psp_decrypt import (
            PSAR_DISC_MEMBER, build_disc_image, psar_font_entries, psar_pgfs,
            psar_sealer, synthetic_psar, wrap_psar,
        )

        # The package-validator mode, which the production smoke and player package
        # route tests run, must leave the developer's profile alone too.
        runtime_root = self.enterContext(
            scratch_dir.TemporaryDirectory(prefix="nk_backend_runtime_"))
        disc = Path(runtime_root) / "fonts.iso"
        archive, _ = synthetic_psar(psar_font_entries(psar_pgfs()), seal=psar_sealer(type1=True))
        disc.write_bytes(build_disc_image({PSAR_DISC_MEMBER: wrap_psar(archive)}))
        # Its scratch files go in a folder of the run's own, which a run that passes or skips
        # removes, so runs at once in one checkout share nothing. Below build/ and relative, as
        # the make target's.
        (ROOT / "build").mkdir(exist_ok=True)
        scratch = Path(self.enterContext(tempfile.TemporaryDirectory(
            prefix="nk_backend_state_", dir=ROOT / "build")))
        self.enterContext(mock.patch.dict(
            os.environ, {"NK_TEST_SCRATCH_DIR": scratch.relative_to(ROOT).as_posix()}))
        self.addCleanup(lambda: self.assertEqual(
            sorted(path.name for path in scratch.iterdir()), [],
            "test_player_state left files in its scratch folder"))
        stdout = _build_and_run(
            self, "tests/native/test_player_state.c", "test_player_state",
            extra_sources=PLAYER_STATE_SOURCES,
            extra_runs=(
                ("--fonts-disc-action", str(disc)),
                ("--validate-package", runtime_root, "ULUS99998", "SYNTH00001", "1",
                 "EBOOT.BIN"),
            ),
        )
        self.assertIn("ALL PLAYER STATE TESTS PASSED", stdout)

    def test_package_builder(self) -> None:
        """Package builder progress line parser and state machine."""
        stdout = _build_and_run(
            self, "tests/native/test_package_builder.c", "test_package_builder",
            extra_sources=("src/player/package_builder.c",),
        )
        self.assertIn("ALL PACKAGE BUILDER TESTS PASSED", stdout)

    def test_native_transport_builds(self) -> None:
        """Only the regression object contains the port switch and plain HTTP route."""
        source = "src/player/package_builder.c"
        normal = _compile_object(type(self), source, "normal.o", (
            "-Isrc/player", "-DNK_UI_WITH_SDL3", "-UNK_PLAYER_STATE_TEST_SEAMS",
            "-UNK_TITLE_MANIFEST_TEST_SEAMS", "-UNK_SAVES_TEST_SEAMS")).read_bytes()
        test = self._objects[source].read_bytes()
        for name in (b"package_builder_test_http_loopback", b"s_http_test_port"):
            self.assertIn(name, test)
            self.assertNotIn(name, normal)
        for name in (b"NK_UI_TEST_HTTP_PORT", b"NK_UI_TEST_NATIVE_HTTP", b"package_http_test_loopback",
                     b"127.0.0.1", "127.0.0.1".encode("utf-16le")):
            self.assertNotIn(name, normal)

    @unittest.skipUnless(_WINDOWS or sys.platform == "linux", "needs WinHTTP or libcurl")
    def test_native_http(self) -> None:
        """#4760. Only the native client can end the two stalled requests."""
        requests: list[tuple[str, str, str]] = []
        stalls: dict[str, float] = {}

        class Server(BaseHTTPRequestHandler):
            def log_message(self, format: str, *args: object) -> None:
                pass

            def do_GET(self) -> None:
                requests.append((self.headers["Host"], self.path, self.headers["User-Agent"]))
                start = time.monotonic()
                if self.path == "/file":
                    self.send_response(302)
                    self.send_header("Location", "https://two.invalid/answer")
                    self.end_headers()
                    return
                if self.path != "/slow":
                    self.send_response(200)
                    self.send_header("Content-Length", "1" if self.path == "/answer" else "2")
                    self.end_headers()
                    self.wfile.write(b"x")
                if self.path in ("/slow", "/cancel"):
                    self.connection.settimeout(60)
                    try:
                        if self.connection.recv(1):
                            return
                    except ConnectionResetError:
                        pass
                    stalls[self.path] = time.monotonic() - start

        with HTTPServer(("127.0.0.1", 0), Server) as server, socket.socket() as closed:
            closed.bind(("127.0.0.1", 0))
            thread = threading.Thread(target=server.serve_forever)
            thread.start()
            try:
                _build_and_run(self, "tests/native/test_package_builder.c", "test_package_builder",
                               extra_sources=("src/player/package_builder.c",),
                               args=("--native-http", str(server.server_port), str(closed.getsockname()[1])))
            finally:
                server.shutdown()
                thread.join()
        self.assertEqual(requests, [(host + ".invalid", "/" + path, "NakagawaRecomp/Test")
                                    for host, path in (("one", "file"), ("one", "file"), ("two", "answer"),
                                                       ("one", "file"), ("one", "short"), ("one", "slow"),
                                                       ("one", "cancel"))])
        # The client gives up after 30 seconds. Its clock starts before the server's, by more on a busy computer.
        self.assertGreaterEqual(stalls["/slow"], 25)
        self.assertLess(stalls["/slow"], 45)
        self.assertLess(stalls["/cancel"], 5)

    def test_public_pgf_reader(self) -> None:
        """Synthetic PGF reader contract on the current host compiler."""
        stdout = _build_and_run(
            self, "tests/native/test_pgf_public.c", "test_pgf_public",
            extra_sources=("src/rt/pgf_public.c",),
        )
        self.assertIn("ALL PUBLIC PGF READER TESTS PASSED", stdout)

    def test_synthetic_pgf_passes_public_validator(self) -> None:
        """The C-side base fixture also passes the public structural validator."""
        from tools.nk_core.fonts import validate_pgf_data

        owner = type(self)
        tmp = self.enterContext(scratch_dir.TemporaryDirectory(prefix="nk_backend_pgf_fixture_"))
        executable = Path(tmp) / f"test_pgf_fixture{EXE_EXT}"
        fixture = Path(tmp) / "synthetic.pgf"
        build = subprocess.run(
            [
                "gcc", "-o", str(executable),
                str(owner._objects["src/rt/pgf_public.c"]),
                str(owner._objects["tests/native/test_pgf_public.c"]),
            ],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            build.returncode, 0,
            f"linking the synthetic PGF fixture writer failed:\n{build.stdout}\n{build.stderr}",
        )
        write = subprocess.run(
            [str(executable), "--write-base", str(fixture)],
            cwd=ROOT,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            write.returncode, 0,
            f"writing the synthetic PGF fixture failed:\n{write.stdout}\n{write.stderr}",
        )
        result = validate_pgf_data(fixture.read_bytes(), filename=fixture.name)
        self.assertGreater(result["size"], 392)
        self.assertEqual(len(result["sha256"]), 64)

    @unittest.skipIf(_WINDOWS, "the POSIX process backend is not built on Windows")
    def test_posix_process_backend(self) -> None:
        """Finite wait timeouts and exit-status reporting on the POSIX backend."""
        stdout = _build_and_run(
            self, "tests/native/test_posix_process.c", "test_posix_process"
        )
        self.assertIn("ALL POSIX PROCESS TESTS PASSED", stdout)

    def test_audio_host_backend(self) -> None:
        """Public SDL3 host audio output backend: dummy driver handoff and no-device safety."""
        check_sdl = subprocess.run(
            ["gcc", "-E", "-x", "c", "-", "-o", os.devnull],
            input="#include <SDL3/SDL.h>\n",
            capture_output=True,
            text=True,
        )
        if check_sdl.returncode != 0:
            raise unittest.SkipTest("SDL3 headers not available on this host")

        tmp = self.enterContext(scratch_dir.TemporaryDirectory(prefix="nk_backend_audio_"))
        out = Path(tmp) / f"audio_selftest{EXE_EXT}"
        cmd = [
            "gcc", "-std=c99", "-Wall", "-Wextra",
            "-Isrc/rt", "-DSR_AUDIO_SELFTEST",
            "src/rt/audio_sdl3.c", "src/rt/perf.c",
            "-lSDL3", "-lm",
            "-o", str(out),
        ]
        build = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(
            build.returncode, 0,
            f"compiling audio selftest failed:\n{build.stdout}\n{build.stderr}",
        )

        # Four at once in one temporary folder: each records to its own files (#5434).
        env = dict(os.environ, TEMP=tmp, TMPDIR=tmp)
        with ThreadPoolExecutor(max_workers=4) as pool:
            runs = list(pool.map(
                lambda _: subprocess.run([str(out)], cwd=ROOT, env=env, capture_output=True,
                                         text=True, timeout=30),
                range(4),
            ))
        for run in runs:
            self.assertEqual(
                run.returncode, 0,
                f"audio selftest failed:\n{run.stdout}\n{run.stderr}",
            )
            self.assertIn("ALL AUDIO HOST TESTS PASSED", run.stdout)


class NativeHostExitSourceTests(unittest.TestCase):
    """Source-text pins on the exit and quit paths. They read hle, gui, driver and audio
    source only, so they run on every host: the gcc requirement of NativeHostBackendTests
    must not turn them into SKIP."""

    def test_vblank_exit_closes_the_audio_dump_outside_the_stat_gate(self) -> None:
        """SR_EXIT_AT_VBLANK leaves through _Exit, which skips atexit, so the runtime closes the
        SR_AUDIODUMP file itself on that path whether or not SR_AUDIOSTAT is set (#802). The
        exit goes through the run end, sr_run_end, which every stop shares (audit 2026-11-17,
        F-1ee85ec7), and the close goes through hle_exit_close_audio_dump. The audio selftest
        pins what sr_audio_dump_finish does; this pins that the exit reaches the run end, that the
        run end calls the helper after the audio statistics rather than inside them and before
        _Exit, that the helper sits under the public-backend guard, and that the backend defines
        the function it calls. The statistics come from the shared block (#827), which keeps the
        SR_AUDIOSTAT gate."""
        hle = hle_sources.text()
        start = hle.index("BOOT_EVENT phase=exit_at_vblank")
        self.assertIn('sr_run_end(0, "exit_at_vblank", "SR_EXIT_AT_VBLANK");', hle[start:start + 1200],
                      "the vblank exit must end through the run end")
        run_end = hle.index("_Noreturn void sr_run_end(int status, const char *label, const char *reason) {")
        block = hle[run_end:hle.index("_Exit(status);", run_end)]
        stats = block.find("hle_exit_audio_stats();")
        self.assertNotEqual(stats, -1, "the vblank exit must print its audio statistics through the shared block")
        self.assertNotIn("audio_stat_on()", block, "the SR_AUDIOSTAT gate belongs to the shared block")
        call = block.find("hle_exit_close_audio_dump();")
        self.assertGreater(call, stats, "the dump close must run after the audio statistics")
        helper_start = hle.index("void hle_exit_close_audio_dump(void) {")
        helper = hle[helper_start:hle.index("\n}\n", helper_start)]
        guard = "#if !defined(SR_HLE_THREAD_SELFTEST) && defined(SR_PUBLIC_SAFE)\n"
        self.assertIn(guard + "    sr_audio_dump_finish();\n#endif", helper,
                      "the helper must call the dump close directly under the public-backend guard")
        backend = (ROOT / "src" / "rt" / "audio_sdl3.c").read_text(encoding="utf-8")
        self.assertIn("\nvoid sr_audio_dump_finish(void) {\n", backend)

    def test_route_fail_closes_the_audio_dump_before_exit(self) -> None:
        """route_fail leaves through the run end with ROUTE_FAIL_EXIT, which skips atexit, so it
        closes the SR_AUDIODUMP file through the same helper as the SR_EXIT_AT_VBLANK exit (#827),
        in the run end both share (audit 2026-11-17, F-1ee85ec7). The run end sits inside the exit
        branch, and the close runs before its _Exit. Under SR_ROUTE_NO_EXIT the run carries on,
        so the close must not run there. Like the vblank pin, this reads the source: no native
        target runs a route failure with the public audio backend linked."""
        hle = hle_sources.text()
        start = hle.index("static void route_fail(const char *fmt, ...) {")
        body = hle[start:hle.index("\n}\n", start)]
        call = body.find("sr_run_end(ROUTE_FAIL_EXIT,")
        self.assertNotEqual(call, -1,
                            "route_fail exits without the run end, which closes the SR_AUDIODUMP file")
        branch = body.index('if (!getenv("SR_ROUTE_NO_EXIT")) {')
        self.assertGreater(call, branch,
                           "the run end must sit inside the exit branch, not under SR_ROUTE_NO_EXIT")
        run_end = hle.index("_Noreturn void sr_run_end(int status, const char *label, const char *reason) {")
        run_end_body = hle[run_end:hle.index("\n}\n", run_end)]
        close = run_end_body.find("hle_exit_close_audio_dump();")
        self.assertNotEqual(close, -1, "the run end does not close the SR_AUDIODUMP file")
        self.assertLess(close, run_end_body.index("_Exit(status);"),
                        "the dump close must run before the run end's _Exit")

    def test_route_fail_reports_the_audio_stats_the_vblank_exit_reports(self) -> None:
        """A failed route leaves through _Exit and so loses whatever the SR_AUDIOSTAT block would
        have printed. route_fail must print the same audio statistics as the SR_EXIT_AT_VBLANK
        exit, inside the exit branch, before it finalises the SR_AUDIODUMP file (#827). Both exits
        go through the one run end (audit 2026-11-17, F-1ee85ec7), which calls the one helper, so
        the two cannot drift, and the helper keeps the SR_AUDIOSTAT gate. Like the vblank pin,
        this reads the source: no native target runs a route failure with the public audio
        backend linked."""
        hle = hle_sources.text()
        start = hle.index("static void route_fail(const char *fmt, ...) {")
        body = hle[start:hle.index("\n}\n", start)]
        call = body.find("sr_run_end(ROUTE_FAIL_EXIT,")
        self.assertNotEqual(call, -1,
                            "route_fail exits without the run end, which prints the audio statistics")
        branch = body.index('if (!getenv("SR_ROUTE_NO_EXIT")) {')
        self.assertGreater(call, branch,
                           "the audio statistics must print inside the exit branch")
        run_end = hle.index("_Noreturn void sr_run_end(int status, const char *label, const char *reason) {")
        run_end_body = hle[run_end:hle.index("\n}\n", run_end)]
        stats = run_end_body.find("hle_exit_audio_stats();")
        self.assertNotEqual(stats, -1, "the run end does not print the audio statistics")
        self.assertLess(stats, run_end_body.find("hle_exit_close_audio_dump();"),
                        "the audio statistics must print before the dump is finalised")
        self.assertEqual(hle.count("void hle_exit_audio_stats(void) {"), 1,
                         "the vblank exit and route_fail must share one definition of the stats block")
        helper_start = hle.index("void hle_exit_audio_stats(void) {")
        helper = hle[helper_start:hle.index("\n}\n", helper_start)]
        self.assertIn("    if (!audio_stat_on()) return;\n", helper,
                      "the shared stats block must keep the SR_AUDIOSTAT gate")
        self.assertIn("#ifndef SR_HLE_THREAD_SELFTEST\n", helper,
                      "the stats call must keep the selftest-harness guard the vblank exit uses")
        self.assertIn("    sr_audio_dump_stats();\n", helper)

    def test_every_guest_thread_hard_exit_writes_the_perf_summary_first(self) -> None:
        """sr_perf_shutdown writes the SR_PERF_JSON summary and the final CSV row from an atexit
        hook, and _Exit skips atexit. Every _Exit reached on the guest thread in hle.c calls
        sr_perf_shutdown itself, or a scripted route that ends through SR_EXIT_AT_VBLANK, a route
        failure or the watchdog loses its summary while its CSV stops at the last whole second.
        The call is idempotent and a no-op without SR_PERF. ge.c has no _Exit left: its
        SR_GE_CAPTURE_EXIT run stops at a scheduler boundary, and its fallback with no scheduler
        loop leaves through exit() after the summary (#1377)."""
        lines = hle_sources.text().splitlines()
        found = 0
        for index, line in enumerate(lines):
            code = line.split("//", 1)[0]
            if "_Exit(" not in code or code.lstrip().startswith("*"):
                continue
            found += 1
            window = "\n".join(lines[max(0, index - 6):index + 1])
            self.assertIn("sr_perf_shutdown();", window,
                          f"hle.c:{index + 1} exits without the perf shutdown: {line.strip()}")
        self.assertGreater(found, 0, "hle.c has no _Exit site; the pin is stale")
        ge = (ROOT / "src" / "rt" / "ge.c").read_text(encoding="utf-8")
        ge_exits = [line for line in ge.splitlines()
                    if "_Exit(" in line.split("//", 1)[0] and not line.lstrip().startswith("*")]
        self.assertEqual(ge_exits, [], "ge.c exits past the atexit handlers")
        set_frame = _function_body(ge, "void ge_set_frame(uint32_t frame) {")
        due = set_frame.find("s_capture_exit_due = 1;")
        self.assertNotEqual(due, -1, "the GE capture exit no longer asks the scheduler to stop")
        fallback = set_frame[due:]
        self.assertLess(fallback.index("sr_perf_shutdown();"), fallback.index("exit(0);"),
                        "the no-scheduler capture exit skips the perf summary")

    def test_every_guest_thread_hard_exit_writes_the_profile_dump_first(self) -> None:
        """SR_PROFILE=1 prints its hot-path table from an atexit hook, and _Exit skips atexit, so a
        repro that ends at SR_EXIT_AT_VBLANK, a capture exit, the watchdog or a refused import
        printed no profile at all. Every _Exit reached on the guest thread in the hle sources calls
        sr_profile_dump_final right after its perf shutdown. The final dump prints once, the
        atexit hook uses it too, so a normal exit is not dumped twice, and it is a no-op with
        profiling off. The periodic SR_PROFILE_DUMP_VBLANKS dump keeps sr_profile_dump.

        The scan covers every source under src/rt and every call that ends the process without
        atexit: _Exit, _exit, quick_exit, ExitProcess and TerminateProcess. Plain exit() runs the
        atexit hook, which is the final dump, so its sites need no call of their own; abort() is a
        crash and out of scope. One site is excluded on purpose: verify_harness.c is the verifier's
        own test executable, whose main never calls sr_profile_init (driver.c does), so profiling
        is never on there and its --hard-exit has no table to lose."""
        hard_exit = re.compile(
            r"(?<![A-Za-z0-9_])(?:_Exit|_exit|quick_exit|ExitProcess|TerminateProcess)\s*\(")
        excluded = {"verify_harness.c": "_Exit(0);"}
        rt = ROOT / "src" / "rt"
        found = 0
        seen_excluded = set()
        for path in sorted(rt.rglob("*")):
            if path.suffix not in (".c", ".h", ".inc"):
                continue
            lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
            name = path.relative_to(rt).as_posix()
            for index, line in enumerate(lines):
                code = re.sub(r"/\*.*?\*/", "", line).split("//", 1)[0]
                if code.lstrip().startswith(("*", "/*")) or not hard_exit.search(code):
                    continue
                if excluded.get(name) == line.strip():
                    seen_excluded.add(name)
                    continue
                found += 1
                window = "\n".join(lines[max(0, index - 7):index + 1])
                self.assertIn("sr_profile_dump_final();", window,
                              f"{name}:{index + 1} exits without the profile dump: {line.strip()}")
                self.assertIn("sr_perf_shutdown();", window,
                              f"{name}:{index + 1} exits without the perf shutdown: {line.strip()}")
                self.assertLess(window.index("sr_perf_shutdown();"),
                                window.index("sr_profile_dump_final();"),
                                f"{name}:{index + 1}: the profile dump must follow the perf shutdown")
        self.assertGreater(found, 0, "src/rt has no hard exit site; the pin is stale")
        self.assertEqual(seen_excluded, set(excluded), "an excluded hard exit is gone; drop it")
        harness = (rt / "verify_harness.c").read_text(encoding="utf-8")
        self.assertNotIn("sr_profile_init", harness,
                         "verify_harness now enables profiling, so its hard exit needs the dump")
        recomp = (rt / "recomp.c").read_text(encoding="utf-8")
        init = _function_body(recomp, "void sr_profile_init(void) {")
        self.assertIn("atexit(sr_profile_dump_final);", init,
                      "the atexit hook must be the once-only final dump")
        final = _function_body(recomp, "void sr_profile_dump_final(void) {")
        self.assertIn("if (!g_prof_enabled || g_prof_final_dumped) return;", final,
                      "the final dump must print once, and only with profiling on")

    def test_quit_requests_stop_the_scheduler_instead_of_exiting(self) -> None:
        """Closing the window (SDL3 quit, a Win32 WM_QUIT, or a presenter that reports the window
        gone) and the pause overlay's Quit are quit requests (#1377, #1392). gui.c exits nowhere:
        every site goes through gui_quit_request, which notifies the guest's exit callback
        (hle.c) and, once sr_exit_request_stop_due allows, makes gui_stop_requested report a stop
        that the scheduler honours at its next boundary. The driver then writes the SR_PERF
        summary, releases the presenter (gui_shutdown) and returns from main, so stdio is flushed
        and every atexit handler runs. gui_pump, gui_present and the pause hooks run on the
        scheduler's OS thread (guest threads are coroutines on it, sr_coro.h), which owns the
        perf counters, the CSV handle and the presenter: gui.c starts no host thread."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        for spawn in ("CreateThread(", "SDL_CreateThread(", "thrd_create(", "pthread_create("):
            self.assertNotIn(spawn, gui,
                             "gui.c started a host thread; its quit may no longer run on the "
                             "thread that owns the perf counters")
        # The quit paths themselves end nothing; a deliberate fail-closed stop elsewhere in gui.c
        # would still be allowed (AGENTS.md section 6).
        heads = ("void gui_init(const char *title) {",
                 "void gui_pump(void) {",
                 "static void gui_pump_sdl3(void) {",
                 "void gui_ace_vblank(uint32_t vcount) {",
                 "int gui_present(uint32_t fbaddr, int fmt, uint32_t stride) {",
                 "static void gui_pause_act(NkOverlayAction action) {",
                 "SrPauseFrame gui_pause_frame(void) {",
                 "void gui_pause_leave(void) {",
                 "static void gui_quit_request(void) {",
                 "static SrPauseFrame gui_pause_quit(void) {",
                 "int gui_stop_requested(void) {",
                 "static void gui_graphics_restart(void) {",
                 "static void gui_renderer_lost_check(void) {",
                 "static uint64_t gui_match_pump(uint64_t now) {")
        # A quit site that moves to another function takes this check with it.
        definition = ""
        for line in gui.splitlines():
            if re.match(r"[A-Za-z_].*\) \{$", line):
                definition = line
            elif line == "}":
                definition = ""
            elif "gui_quit_request();" in line:
                self.assertIn(definition, heads, "a function with a quit site is not checked here")
        for head in heads:
            body = _function_body(gui, head)
            code = [line.split("//", 1)[0] for line in body.splitlines()
                    if not line.lstrip().startswith("*")]
            exits = [line for line in code
                     if re.search(r"(?<![A-Za-z0-9_])(_Exit|exit|abort)\(", line)]
            self.assertEqual(exits, [], f"{head} ends the process from inside the presenter")
        self.assertNotIn("gui_window_closed_exit", gui)
        # gui_pump (SDL3, Win32), gui_present (GPU and software presenters), the pause overlay's
        # frame (poll, present) and leave (poll), its Quit to library (#1159), the pause's own
        # quit helper, and the named stop of a renderer that turned terminal (#3741), after
        # either of its two stop lines (a lost device, or a display it cannot use, #4545); and a
        # start the player closed while it waited for the window's surface (#5500). A held picture
        # shown again between two of the game's own (#5196).
        sites = {"if (!sdl3vk_poll()) gui_quit_request();": 2,
                 "GUI_RENDERER_LOST_BOUNDARY);\n    }\n    gui_quit_request();\n}": 1,
                 "if (msg.message == WM_QUIT) { gui_quit_request(); continue; }": 1,
                 "if (gpu_action == GUI_GPU_CLOSED) gui_quit_request();": 1,
                 "if (cpu_result == 0) gui_quit_request();": 1,
                 "if (back == 0) gui_quit_request();": 1,
                 "if (result == 0) gui_quit_request();": 1,
                 "if (!result) gui_quit_request();": 1,
                 "if (!sdl3vk_poll()) return gui_pause_quit();": 1,
                 "if (presented == 0) return gui_pause_quit();": 1,
                 "gui_quit_request();\n        if (!gui_stop_requested()) s_pause_resume = 1;": 1,
                 "    gui_quit_request();\n    return gui_stop_requested() ?": 1,
                 "gui_quit_request();\n                return;": 1}
        for site, count in sites.items():
            self.assertEqual(gui.count(site), count, f"quit site missing: {site}")
        self.assertEqual(gui.count("gui_quit_request();"),
                         sum(n for site, n in sites.items() if "gui_quit_request();" in site),
                         "a quit call site is not pinned here")
        request = _function_body(gui, "static void gui_quit_request(void) {")
        self.assertIn("sr_exit_request_stop_due()", request)
        stop = _function_body(gui, "int gui_stop_requested(void) {")
        self.assertIn("gui_headless_acceptance_complete()", stop)
        self.assertIn("sr_exit_request_stop_due()", stop)
        present = _function_body(gui, "int gui_present(uint32_t fbaddr, int fmt, uint32_t stride) {")
        self.assertLess(present.index("if (s_quit_requested) {"), present.index("present_slot_due()"),
                        "a frame is presented after a quit request")
        # A renderer that turns terminal is a named stop (#3741) on both presents: every flip ends
        # in gui_present_end, which the selftest drives, and Ace's held frame checks after its own.
        self.assertIn("gui_present_end(accepted, gui_present_busy(gpu_action, cpu_result));",
                      present)
        end = _function_body(gui, "static void gui_present_end(int accepted, int display_busy) {")
        self.assertIn("gui_renderer_lost_check();", end)
        held = _function_body(gui, "void gui_ace_vblank(uint32_t vcount) {")
        self.assertIn("if (result == 0) gui_quit_request();\n    gui_renderer_lost_check();", held)

        shutdown = _function_body(gui, "void gui_shutdown(void) {")
        self.assertLess(shutdown.index("sr_perf_shutdown();"), shutdown.index("gui_release_presenter();"),
                        "the presenter must be released after the perf summary is written")
        self.assertIn("atexit(gui_shutdown)", gui, "guest process exit must release the presenter too")
        release_body = _function_body(gui, "static void gui_release_presenter(void) {")
        order = [release_body.find(call) for call in
                 ("gui_pause_free_canvas();", "gegpu_shutdown();", "sdl3vk_shutdown();")]
        self.assertNotIn(-1, order, "the presenter release skips a teardown step")
        self.assertEqual(order, sorted(order),
                         "the GPU GE objects live on the presenter's device: release them first")

        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        hook = _function_body(driver, "static int driver_stop_requested(void) {")
        for check in ("gui_stop_requested()", "ge_capture_exit_due()"):
            self.assertIn(check, hook)
        self.assertIn("    if (use_sched) {\n        sr_sched_stop_requested = driver_stop_requested;\n"
                      "        ge_capture_exit_set_deferred(1);\n", driver)
        self.assertIn("if (driver_stop_requested() || gui_quit_requested()) {", driver,
                      "a run the person quit is continued after the scheduler returns")
        teardown_body = _function_body(driver, "static void driver_run_teardown(void) {")
        order = [teardown_body.find(call) for call in
                 ("sr_perf_shutdown();", "gui_shutdown();", "sr_trace_close();")]
        self.assertNotIn(-1, order, "the run teardown skips a step")
        self.assertEqual(order, sorted(order),
                         "the run teardown writes the perf summary, then releases the presenter, "
                         "then closes the trace")
        # Both scheduler failure paths go through the driver's ordered teardown.
        run = driver.index("const int sched_status = sched_run(entry, s.r[4], s.r[5]);")
        deadlock = driver.index("if (sched_status == SCHED_RUN_GUEST_DEADLOCK)", run)
        no_entry = driver.index("if (sched_status != 0)", deadlock)
        self.assertGreater(driver.rindex("    driver_run_teardown();\n"), no_entry,
                           "the driver must tear down after handling the scheduler result")

    def test_gdi_window_is_hidden_when_sr_window_hidden_asks(self) -> None:
        """#3347: the GDI fallback window honours SR_WINDOW_HIDDEN as the SDL3/Vulkan presenter
        does (sdl3vk.c), so a headless route on it opens no window on the desktop. No native
        harness opens a GDI window, so the contract is pinned in gui_init's source: the same
        reading of the variable, and WS_VISIBLE only when it does not ask for a hidden window.
        display-smoke-quit checks the visibility of the window a real run made."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        init = _function_body(gui, "void gui_init(const char *title) {")
        gdi = init[init.index("const DWORD class_error = gdi_window_class_register();"):init.index("if (!s_hwnd) {")]
        sdl = (ROOT / "src" / "rt" / "gpu_sdl3vk" / "sdl3vk.c").read_text(encoding="utf-8")
        rule = 'hidden_env && hidden_env[0] && strcmp(hidden_env, "0") != 0'
        self.assertIn(f"s_window_hidden = {rule};", sdl, "the SDL3/Vulkan presenter's reading moved")
        self.assertIn('const char *hidden_env = getenv("SR_WINDOW_HIDDEN");', gdi)
        self.assertIn(f"const bool window_hidden = {rule};", gdi)
        create = gdi[gdi.index("s_hwnd = gdi_window_create(title,"):]
        self.assertIn("WS_OVERLAPPEDWINDOW | (window_hidden ? 0 : WS_VISIBLE)", create)
        self.assertNotIn("WS_OVERLAPPEDWINDOW | WS_VISIBLE", gui, "a GDI window is always shown")
        production = gui.split("/* A gate, not a debug aid: keep the assertions under release CFLAGS. */", 1)[0]
        for call in ("ShowWindow(", "SetWindowPos(", "AnimateWindow("):
            self.assertNotIn(call, production, f"{call} could show a window made hidden")

    def test_gdi_window_uses_no_ansi_window_function(self) -> None:
        """#5636: gui_init's title is UTF-8. One ANSI call among the class, the window, its default
        procedure and the message pump makes Windows read it in the PC's code page, so the GDI
        window shows other letters for an accented or Japanese title."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        ansi = re.compile(r"\b(?:RegisterClass(?:Ex)?|CreateWindow(?:Ex)?|DefWindowProc|SetWindowText|"
                          r"PeekMessage|GetMessage|DispatchMessage)A?\s*\(|\bWNDCLASS(?:EX)?A?\b")
        self.assertEqual(ansi.findall(gui), [])
        for call in ("RegisterClassW(", "CreateWindowW(", "DefWindowProcW(", "PeekMessageW(",
                     "DispatchMessageW("):
            # HEAD added the GDI dialog's key drain and the selftest's quit drain.
            self.assertEqual(gui.count(call), 3 if call == "PeekMessageW(" else 1, call)

    @unittest.skipUnless(_WINDOWS, "WINDOWS_ONLY: the GDI window is a Win32 one")
    def test_gdi_window_shows_the_whole_title(self) -> None:
        """#5636: gui.c's own class, procedure and creation make a hidden window whose caption is
        read back as UTF-16: accented and Japanese letters whole on any code page, and the plain
        name for no title or one that is not UTF-8."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        functions = "\n".join(_function_body(gui, head) for head in (
            "static int gdi_dialog_key(WPARAM key, LPARAM state) {",
            "static int gui_gdi_dialog_take_key(WPARAM key, LPARAM state) {",
            "static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {",
            "static DWORD gdi_window_class_register(void) {",
            "static HWND gdi_window_create(const char *title, DWORD style, int x, int y, int w, int h) {"))
        tmp = self.enterContext(scratch_dir.TemporaryDirectory(prefix="nk_backend_gdi_caption_"))
        source, exe = Path(tmp) / "gdi_caption.c", Path(tmp) / "gdi_caption.exe"
        source.write_text(_GDI_CAPTION_HARNESS.replace("@FUNCTIONS@", functions), encoding="utf-8")
        cc = shutil.which("gcc") or shutil.which("cc")
        if cc is None:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler")
        build = subprocess.run([cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT / "src" / "rt"),
                                str(source), str(ROOT / "src/rt/dialog_ui.c"), str(ROOT / "src/rt/msgdialog_overlay.c"),
                                "-o", str(exe), "-luser32", "-lgdi32"],
                               capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr)
        run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    @unittest.skipUnless(_WINDOWS, "WINDOWS_ONLY: the GDI window is a Win32 one")
    def test_gdi_window_shows_a_question_before_the_first_picture(self) -> None:
        """#5899: a build without Vulkan, its window hidden. The question of a game that has shown
        no picture yet is drawn, early Enter does not answer it, and Right and Enter answer No.
        A hidden run that does not ask for the dialogs keeps its answer at once."""
        cc = shutil.which("gcc") or shutil.which("cc")
        if cc is None:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler")
        tmp = Path(self.enterContext(scratch_dir.TemporaryDirectory(prefix="nk_backend_gdi_question_")))
        (tmp / "SDL3").mkdir()
        (tmp / "SDL3" / "SDL_timer.h").write_text(_SDL_CLOCK, encoding="ascii")
        (tmp / "SDL3" / "SDL_video.h").write_text("", encoding="ascii")
        exe = tmp / "gdi_question.exe"
        # -flto, as in the manual's command: it drops the calls into the runtime this test never makes.
        build = subprocess.run([cc, "-O2", "-flto", "-Wall", "-Wextra", "-DSR_DIALOG_UI_SELFTEST",
                                "-DSR_GDI_DIALOG_SELFTEST", "-I", str(tmp), "-Isrc/rt", "-Isrc/core", "-Isrc/ui",
                                "tests/native/dialog_ui_selftest.c",
                                "src/rt/gui.c", "src/rt/dialog_ui.c", "src/rt/msgdialog_overlay.c",
                                "src/core/nk_shared_helpers.c", "-o", str(exe), "-luser32", "-lgdi32"],
                               cwd=ROOT, capture_output=True, text=True)
        self.assertEqual(build.returncode, 0, build.stderr)
        for show in ("1", None):
            with self.subTest(SR_DIALOG_UI=show):
                env = {name: value for name, value in os.environ.items() if not name.startswith("SR_")}
                env["SR_WINDOW_HIDDEN"] = "1"
                if show:
                    env["SR_DIALOG_UI"] = show
                run = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60)
                self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
                self.assertIn("window_ready backend=gdi", run.stderr)

    def test_a_launch_that_needs_a_window_stops_when_none_opens(self) -> None:
        """#5083: gui_init is outside every native harness, so its wiring is pinned here (the
        stop itself runs in gui-present-selftest, the driver's end in
        tools.test_native_driver_hardening). Every place gui_init gives up the window, the
        explicit offscreen sink aside, offers the named stop right after its window_unavailable
        event, before it returns; the lines that say what failed claim "running without a window"
        only through gui_no_window_outcome, which says the game is not started when the launch
        needs a window; and the driver ends a refused launch before the game starts."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        init = _function_body(gui, "void gui_init(const char *title) {")
        events = re.findall(r'sr_gui_boot_event\("BOOT_EVENT phase=window_unavailable backend=(\w+)"\);'
                            r'\n(\s*)(\S[^\n]*)', init)
        self.assertEqual(sorted(backend for backend, _, _ in events),
                         ["gdi", "gdi", "none", "offscreen", "vulkan"])
        for backend, _, following in events:
            with self.subTest(backend=backend):
                if backend == "offscreen":
                    self.assertEqual(following, "return;", "the explicit offscreen sink stops")
                else:
                    self.assertEqual(following, "gui_window_unavailable_stop();")
        self.assertNotIn("running without a window", init)
        self.assertEqual(init.count("gui_no_window_outcome()"), 3)
        outcome = _function_body(gui, "static const char *gui_no_window_outcome(void) {")
        self.assertIn("gui_window_required() ? \"the game is not started\"", outcome)
        stop = _function_body(gui, "static void gui_window_unavailable_stop(void) {")
        self.assertIn("if (!gui_window_required() || s_window_refused) return;", stop)
        self.assertIn('getenv("SR_WINDOW_REQUIRED")',
                      _function_body(gui, "static int gui_window_required(void) {"))
        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        refused = driver.index("if (gui_requested && gui_window_refused()) {")
        self.assertLess(refused, driver.index("sr_sched_stop_requested = driver_stop_requested;"))
        self.assertIn("return driver_run_end(2, ", driver[refused:refused + 200])

    def test_presenter_claims_and_choices_match_what_happened(self) -> None:
        """Three presenter paths no native harness reaches (gui.c's gui_init, pause overlay and
        release are outside gui-present-selftest), pinned in the source (audit 2026-11-17).
        A GDI window that CreateWindowW could not make is refused, not reported ready: s_on stays
        0 and the boot event is window_unavailable, as on a host without GDI. A choice the overlay
        host made on a frame it then could not draw is still carried out (overlay_host.h: *action
        is the person's choice this frame), so Resume or Quit is never lost. The presenter's
        release destroys the overlay host (its fonts, layout core and prompt images) before SDL
        shuts down."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        init = _function_body(gui, "void gui_init(const char *title) {")
        gdi = init[init.index("s_hwnd = gdi_window_create(title,"):]
        refusal = gdi.index("if (!s_hwnd) {")
        self.assertLess(refusal, gdi.index("s_on = 1;"),
                        "a GDI window that was never made is claimed (s_on = 1)")
        block = gdi[refusal:gdi.index("return;", refusal)]
        self.assertIn("s_on = 0;", block)
        self.assertIn('sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=gdi");', block)
        register = _function_body(gui, "static DWORD gdi_window_class_register(void) {")
        self.assertIn("DWORD error = RegisterClassW(&wc) ? 0u : GetLastError();", register,
                      "the window class result is ignored")
        self.assertIn("const DWORD class_error = gdi_window_class_register();", init)

        compose = _function_body(gui, "static int gui_pause_compose(int w, int h, int rgba) {")
        draw = compose.index("nk_overlay_host_draw(")
        act = compose.index("gui_pause_act(action);", draw)
        self.assertLess(act, compose.index("if (!drawn) return 0;", draw),
                        "a choice made on a frame that could not be drawn is thrown away")
        # #4621: with the pages up, the image is the canvas nk_overlay_canvas_for picks (a
        # window at a high display scale is composed on fewer pixels and scaled up on the GPU),
        # the base and the pages are composed at its size, the pages laid out for the window
        # (the canvas passed to the host), and only that image is presented and uploaded. The
        # native tests reach none of this, so it is pinned here (round 2: leaving out the
        # canvas choice composed every changed frame at the window's size again, and every
        # check passed).
        choice = "if (s_pause_host) canvas = nk_overlay_canvas_for(w, h, display_scale);"
        made = "s_pause_surface = SDL_CreateSurface(canvas.w, canvas.h, format);"
        self.assertIn(choice, compose, "the pages are composed at the window's size again")
        self.assertIn(made, compose, "the pause image is not made at the canvas's size")
        self.assertLess(compose.index(choice), compose.index(made),
                        "the pause image is made before its size is picked")
        self.assertIn("gui_pause_compose_base(canvas.w, canvas.h, format, w, h)", compose)
        self.assertNotIn("SDL_BlitSurface(s_pause_base,", compose,
                         "gui_pause_compose still copies the whole base surface on the CPU")
        self.assertIn("s_pause_base_dirty = 0;\n        s_pause_base_upload = 1;", compose,
                      "a recomposed base is not marked for upload")
        # #5041: the host keeps the pages' layer and draws again only what changed, so the
        # presenter clears it only for the notice, which draws all of it.
        clear_menu = "SDL_FillSurfaceRect(s_pause_surface, NULL, 0)"
        pages, notice = compose.split("        if (!drawn) return 0;\n    } else {\n")
        self.assertNotIn(clear_menu, pages, "the pages' layer is cleared, so all of it is drawn again")
        self.assertLess(notice.index("SDL_SetSurfaceClipRect(s_pause_surface, NULL);"),
                        notice.index(clear_menu),
                        "the notice's layer is cleared inside the last clip, not the whole layer")
        self.assertLess(notice.index(clear_menu), notice.index("pause_notice_layout("),
                        "the notice's layer must be cleared before drawing")
        self.assertIn("nk_overlay_host_draw(s_pause_host, s_pause_ren, canvas.display_scale,\n"
                      "                                          pixels_per_point * canvas.share, &canvas, &model,",
                      compose, "the pages are drawn for another image than the canvas")
        frame = _function_body(gui, "SrPauseFrame gui_pause_frame(void) {")
        failed = frame[frame.index("gui_pause_compose(w, h, rgba)"):]
        failed = failed[failed.index("if (!composed) {"):failed.index("menu_px = s_pause_surface->pixels;")]
        self.assertIn("return s_pause_resume ? SR_PAUSE_FRAME_RESUME : SR_PAUSE_FRAME_CONTINUE;",
                      failed)
        for layered in ("base_px = s_pause_base_upload ? s_pause_base->pixels : NULL;",
                        "pw = s_pause_surface->w;", "ph = s_pause_surface->h;",
                        "sdl3vk_present_overlay_layers(base_px, base_pitch, menu_px, menu_pitch, pw, ph);"):
            self.assertIn(layered, frame, "the presenter is not given both pause layers and their size")
        self.assertEqual(frame.count("s_pause_base_upload = 0;"), 1,
                         "the base upload flag is cleared in more than one place")
        after_present = frame[frame.index("sdl3vk_present_overlay_layers("):]
        self.assertIn("SDL3VK_OVERLAY_BUSY", after_present)
        self.assertIn("gui_pause_settings_changed()", frame)
        backend = (ROOT / "src/rt/gpu_sdl3vk/sdl3vk.c").read_text(encoding="utf-8")
        for name in ("scaled", "layers"):
            present = backend.split(f"int sdl3vk_present_overlay_{name}(", 1)[1].split("\n}", 1)[0]
            self.assertNotIn("UINT64_MAX", present)
            self.assertNotIn("wait_present_frame(", present)
            self.assertIn("overlay_acquire(", present)
        self.assertLess(after_present.index("if (presented == 1) {"),
                        after_present.index("s_pause_base_upload = 0;"))
        self.assertLess(after_present.index("s_pause_base_upload = 0;"),
                        after_present.index("if (presented == 0)"),
                        "the base upload flag is cleared only after a successful present")

        leave = _function_body(gui, "void gui_pause_leave(void) {")
        self.assertIn("gui_pause_stats_log();", leave,
                      "pause stats summary is not logged once on pause leave")
        stats_log = _function_body(gui, "static void gui_pause_stats_log(void) {")
        self.assertIn("SR_PAUSE: stats canvas=%dx%d display=%dx%d", stats_log)
        for private_field in ("SR_GAME_TITLE", "SR_DISC_ID", "game_title"):
            self.assertNotIn(private_field, stats_log,
                             "pause stats line must print numbers and dimensions only")

        release = _function_body(gui, "static void gui_release_presenter(void) {")
        destroy = release.find("nk_overlay_host_destroy(s_pause_host);")
        self.assertNotEqual(destroy, -1, "the pause overlay host is never destroyed")
        self.assertLess(release.index("gui_pause_free_canvas();"), destroy)
        self.assertLess(destroy, release.index("sdl3vk_shutdown();"),
                        "the overlay host's fonts must go before SDL shuts down")
        self.assertIn("s_pause_host = NULL;", release)
        self.assertIn("s_pause_host_tried = 0;", release)

    def test_an_active_timing_package_refuses_the_acceptance_checkpoint(self) -> None:
        """#3946 review: an active timing package rewrites game logic, so the acceptance checkpoint
        must refuse it by name and never reach PASS. No selftest reaches gui_init or the checkpoint's
        parse (both are outside gui-present-selftest); the full runtime is run for it, without a
        window, by display-smoke-timing-package. This pins the source beside that run, as the Ace
        refusal is pinned: dropping or inverting either check in these lines fails here."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        parse = _function_body(gui, "static void gui_headless_acceptance_parse(void) {")
        refusal = ("    if (g_timing_package_on) {\n"
                   '        fprintf(stderr, "TIMING_PACKAGE: the acceptance checkpoint needs an '
                   'authentic run; refused\\n");\n'
                   "        s_headless_accept_invalid = 1;\n"
                   "        s_headless_accept_timing = 1;\n"
                   "        return;\n"
                   "    }\n")
        self.assertTrue(refusal in parse, "an active timing package no longer refuses the checkpoint")
        self.assertLess(parse.index("s_headless_accept_requested = 1;"), parse.index(refusal),
                        "the timing refusal runs before the checkpoint is known to be asked for")
        self.assertLess(parse.index(refusal), parse.index("strtoull("),
                        "a frame target is read for a run whose timing package is active")
        self.assertEqual(gui.count("s_headless_accept_timing = 1;"), 1,
                         "the timing refusal is set somewhere other than the checkpoint's parse")
        ready = _function_body(gui, "int gui_headless_acceptance_ready(void) {")
        self.assertTrue("return s_headless_accept_requested && !s_headless_accept_invalid &&" in ready,
                      "a refused checkpoint can still become ready")

        init = _function_body(gui, "void gui_init(const char *title) {")
        event = ("    if (s_headless_accept_requested && s_headless_accept_timing) {\n"
                 '        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL '
                 'reason=timing_package");\n'
                 "        return;\n"
                 "    }\n")
        self.assertTrue(event in init, "a timing-package refusal is no longer named in the boot events")
        self.assertLess(init.index("gui_headless_acceptance_parse();"), init.index(event))
        for later in ("reason=invalid_frame_target", "reason=offscreen_presenter"):
            self.assertLess(init.index(event), init.index(later),
                            f"a timing-package run is reported as {later} instead")


    def test_pause_notice_is_wired_when_the_menu_is_unavailable(self) -> None:
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        compose = _function_body(gui, "static int gui_pause_compose(int w, int h, int rgba) {")
        self.assertIn("    if (s_pause_host) {", compose)
        pages_end = "        if (!drawn) return 0;\n    } else {\n"
        self.assertIn(pages_end, compose)
        notice = compose.split(pages_end, 1)[1]
        self.assertIn("pause_notice_layout(&notice, w, h, display_scale, s_pause_host_error)", notice)
        self.assertIn("if (!pause_notice_paint(s_pause_ren, &notice)) {", notice)
        self.assertNotIn("SDL_BlitSurface(s_pause_base,", notice,
                         "notice failure fallback still re-blits the base surface")
        self.assertIn("SDL_FillSurfaceRect(s_pause_surface, NULL, 0)) return 0;\n            return 1;", notice,
                      "notice failure fallback does not clear the menu layer to transparent and go on")

        # Both menus load the pages in one place: the pause, and the menu over a running game (#5853).
        load = _function_body(gui, "static void gui_pause_pages_load(void) {")
        create = load.index("nk_overlay_host_create(")
        self.assertIn("s_pause_host_error, sizeof(s_pause_host_error)", load[create:load.index(";", create)])
        self.assertIn("gui_pause_pages_load();", _function_body(gui, "void gui_pause_enter(void) {"))
        self.assertEqual(gui.count("    gui_pause_pages_load();\n"), 2)

        route = _function_body(gui, "static void gui_pause_input(const void *event, void *user) {")
        opened = route.index("if (nk_overlay_host_is_open(s_pause_host)) {")
        after_host = route.index("        return;\n    }\n", opened)
        self.assertIn("if (pause_bare_key_resumes(ev, nk_overlay_confirm_east())) s_pause_resume = 1;",
                      route[after_host:])

    def test_a_lost_graphics_device_takes_the_running_menus_drawing_with_it(self) -> None:
        """#5857 with #5853: what draws the menu over a running game outlives the menu, so the
        recovery must give it back before the device goes, and make it again for an open menu."""
        gui = (ROOT / "src" / "rt" / "gui.c").read_text(encoding="utf-8")
        release = _function_body(gui, "static void gui_graphics_release(void) {")
        self.assertLess(release.index("ace_ui_destroy(s_running_ui);\n    s_running_ui = NULL;"),
                        release.index("gegpu_shutdown();"))
        self.assertIn("if (s_running_menu) (void)gui_running_menu_make();",
                      _function_body(gui, "static int gui_graphics_make(void) {"))

    def test_both_pause_menus_show_every_row_of_the_page_model(self) -> None:
        """The pause and the menu over a running game (#5853) show what gui_pause_model gives them.

        No self-test builds that function, and a row whose lines a merge of gui.c drops is gone from
        both menus without an error. So every field of NkOverlayModel is set there, once, but for those
        the page host sets itself, and both menus take the model from there.
        MUTANT: drop one model.render_scale line -- the first check names the field.
        """
        rt = ROOT / "src" / "rt"

        def code(*parts: str) -> str:
            text = rt.joinpath(*parts).read_text(encoding="utf-8")
            return re.sub(r"/\*.*?\*/", "", text, flags=re.S)

        header, host, gui = code("overlay", "nk_overlay.h"), code("overlay", "overlay_host.c"), code("gui.c")
        end = header.index("} NkOverlayModel;")
        members = header[header.rindex("typedef struct", 0, end):end].partition("{")[2]
        # A plain field, an array, or a function pointer: bool (*cheat_info)(size_t index, ...);
        fields = re.findall(r"(\w+)\s*(?:\[[^\]]*\]\s*|\)\s*\([^;]*\)\s*)?;", members)
        self.assertLessEqual({"render_scale", "cheat_info"}, set(fields))
        self.assertEqual(len(fields), members.count(";"), "a field of NkOverlayModel is not read here")

        model = _function_body(gui, "static NkOverlayModel gui_pause_model(void) {")
        for field in fields:
            if re.search(rf"\bmodel->{field} = ", host):
                continue   # the page host's own: the layout's size, and whether a pad is connected
            with self.subTest(field=field):
                given = re.findall(rf"\bmodel\.{field} = |&model\.{field}\b", model)
                self.assertEqual(len(given), 1, f"gui_pause_model must set {field} once")
        # What says that the game runs on (#5853), and the Render scale row (#3391): the scale in force, a
        # refused change's note, and who keeps it.
        for line in ("model.running = s_running_menu != 0;",
                     "model.render_scale = gui_pause_render_scale_row();",
                     "model.render_scale_note = s_pause_render_scale_note;",
                     "model.render_scale_saved = gui_pause_render_scale_saved();"):
            self.assertIn(line, model)

        for menu, head, show in (
            ("the pause", "static int gui_pause_compose(int w, int h, int rgba) {", "nk_overlay_host_draw("),
            ("the menu over a running game", "static const NkUiDrawList *gui_running_pages_build(float *density) {",
             "nk_overlay_host_build("),
        ):
            with self.subTest(menu=menu):
                pages = gui[gui.index(head):]
                pages = pages[:pages.index("\n}\n")]
                shown = pages.index(show)
                self.assertIn("model = gui_pause_model();", pages[:shown])
                self.assertIn("&model", pages[shown:pages.index(";", shown)])


class VulkanPortabilitySourceTests(unittest.TestCase):
    """#3390: only macOS may ask the Vulkan loader for portability drivers (MoltenVK). On another
    system the loader could list a translation driver next to the real one. The lifecycle selftest
    checks the presenter's own instance; the standalone Vulkan tests make instances nothing reads
    back, so every request in the C sources is pinned to an __APPLE__ branch here."""

    _REQUEST = re.compile(r'"VK_KHR_portability_enumeration"|\(VkInstanceCreateFlags\)\s*0x0*1u?\b|'
                          r"VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME|"
                          r"VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR")

    @classmethod
    def _requests(cls, source: str) -> list[tuple[int, bool]]:
        """Each line that names the extension or its flag, and whether only Apple compiles it."""
        found: list[tuple[int, bool]] = []
        branches: list[bool] = []
        for number, line in enumerate(source.splitlines(), 1):
            directive = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*)", line)
            if directive is None:
                if cls._REQUEST.search(line):
                    found.append((number, any(branches)))
                continue
            word, condition = directive.group(1), directive.group(2).split("/*")[0].strip()
            if word in ("elif", "else", "endif"):
                branches.pop()
            if word != "endif":
                branches.append(condition == "defined(__APPLE__)" or
                                (word == "ifdef" and condition == "__APPLE__"))
        return found

    def test_the_scan_tells_an_apple_branch_from_the_others(self) -> None:
        use = 'ext = "VK_KHR_portability_enumeration";'
        source = "\n".join((use, "#if defined(__APPLE__)", "#if 1", use, "#endif", "#else", use,
                            "#endif", "#ifndef __APPLE__", use, "#elif defined(__APPLE__)", use, "#endif", use))
        self.assertEqual([apple for _, apple in self._requests(source)],
                         [False, True, False, False, True, False])

    def test_only_apple_builds_ask_for_portability_drivers(self) -> None:
        asking: set[str] = set()
        for folder in ("src", "tests/native"):
            for path in sorted((ROOT / folder).rglob("*")):
                if path.suffix not in (".c", ".h", ".inc", ".m", ".mm", ".cpp"):
                    continue
                name = path.relative_to(ROOT).as_posix()
                for number, apple in self._requests(path.read_text(encoding="utf-8", errors="replace")):
                    asking.add(name)
                    self.assertTrue(apple, f"{name}:{number} asks for portability drivers outside __APPLE__")
        self.assertIn("src/rt/gpu_sdl3vk/sdl3vk.c", asking, "the presenter no longer asks on macOS (MoltenVK)")
        self.assertIn("tests/native/test_nk_ui_vk.c", asking, "the UI Vulkan test no longer asks on macOS")


class NativeHostSetupGuardTests(unittest.TestCase):
    """The compiler gate covers only what compiles, and a failed setup cleans up after itself."""

    SOURCE_PINS = (
        "test_vblank_exit_closes_the_audio_dump_outside_the_stat_gate",
        "test_route_fail_closes_the_audio_dump_before_exit",
        "test_route_fail_reports_the_audio_stats_the_vblank_exit_reports",
        "test_every_guest_thread_hard_exit_writes_the_perf_summary_first",
        "test_every_guest_thread_hard_exit_writes_the_profile_dump_first",
        "test_quit_requests_stop_the_scheduler_instead_of_exiting",
    )

    def test_source_pins_run_without_a_compiler(self) -> None:
        with mock.patch.object(shutil, "which", lambda *_args, **_kwargs: None):
            with self.assertRaises(unittest.SkipTest):
                NativeHostBackendTests.setUpClass()
            NativeHostExitSourceTests.setUpClass()
        for name in self.SOURCE_PINS:
            with self.subTest(test=name):
                self.assertIn(name, vars(NativeHostExitSourceTests))
                self.assertNotIn(name, vars(NativeHostBackendTests))

    def test_a_failed_compile_still_removes_the_object_directory(self) -> None:
        scratch = Path(self.enterContext(tempfile.TemporaryDirectory()))
        objects = scratch / "nk_backend_objects_probe"

        def make_objects(*_args: object, **_kwargs: object) -> str:
            objects.mkdir()
            return str(objects)

        def failed_compile(_owner: object, source: str, object_name: str, *_args: object) -> Path:
            (objects / object_name).write_bytes(b"")
            raise AssertionError(f"compiling {source} failed")

        probe: type[NativeHostBackendTests] = type("NativeHostBackendProbe", (NativeHostBackendTests,), {})
        with mock.patch.object(shutil, "which", lambda name, *_args, **_kwargs: f"/usr/bin/{name}"), \
             mock.patch.object(tempfile, "mkdtemp", make_objects), \
             mock.patch.object(sys.modules[__name__], "_compile_object", failed_compile):
            with self.assertRaises(AssertionError):
                probe.setUpClass()
        self.assertTrue(objects.exists(), "the probe never created the object directory")
        probe.doClassCleanups()
        self.assertFalse(objects.exists(), "a failed setUpClass left its object directory in temp")


class LiteCoroutineGuardTests(unittest.TestCase):
    """Exercise the guard backend against a synthetic same-process page map."""

    def test_guard_creation_refusal_and_release(self) -> None:
        compiler = shutil.which("gcc") or shutil.which("clang")
        if not compiler:
            self.skipTest("TOOLCHAIN_MISSING: C compiler unavailable")
        source = (ROOT / "src/rt/sr_coro.c").read_text(encoding="utf-8")
        helpers = "\n".join(_function_body(source, head) for head in (
            "void __wrap_mappableInit(",
            "static int ctr_check_span(", "static void ctr_release_stack(",
            "static int ctr_map_stack(",
            "static int ctr_allocate_stack(", "static size_t ctr_observe_peak(",
        ))
        harness = r"""
#include "sr_coro.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SR_CTR_PAGE_BYTES = 4096, SR_CTR_STACK_PATTERN = 0xab, MEMPERM_READWRITE = 3 };
enum { MEMOP_MAP, MEMOP_UNMAP };
typedef enum { MEMSTATE_FREE, MEMSTATE_PRIVATE, MEMSTATE_ALIAS, MEMSTATE_ALIASED } MemState;
typedef struct { uintptr_t base_addr; size_t size; uint32_t perm; MemState state; } MemInfo;
typedef int PageInfo;
typedef int Result;
#define R_FAILED(x) ((x) < 0)
struct SrCoro { void *map, *stack; SrCoro *slot_next; size_t map_size, stack_size, observed_peak; };
static size_t s_guest_min_free = SIZE_MAX;
static unsigned long s_guest_observations;

enum { MAX_BACKINGS = 4, MAX_STACK_BYTES = 2 * SR_CTR_PAGE_BYTES };
enum { ARENA_HALF = (MAX_BACKINGS + 1) * (SR_CORO_STACK_GUARD_BYTES + MAX_STACK_BYTES) };
static _Alignas(SR_CTR_PAGE_BYTES) unsigned char arena[2 * ARENA_HALF];
static _Alignas(SR_CTR_PAGE_BYTES) unsigned char storage[MAX_BACKINGS][MAX_STACK_BYTES];
#define OS_MAP_AREA_BEGIN ((uintptr_t)arena)
#define OS_MAP_AREA_END (OS_MAP_AREA_BEGIN + sizeof arena)
#define SR_CTR_STACK_ARENA_BEGIN (OS_MAP_AREA_BEGIN + (OS_MAP_AREA_END - OS_MAP_AREA_BEGIN) / 2u)
static SrCoro *s_stack_slots;
static int s_stack_arena_lock = 1, s_stack_arena_ready;
static int defect, released, maps, allocator_inits;
static struct {
    size_t bytes;
    uintptr_t alias;
    uint32_t perm;
    unsigned unmap_calls;
} backings[MAX_BACKINGS];

static void LightLock_Lock(int *lock) { if (*lock != 1) exit(20); *lock = 0; }
static void LightLock_Unlock(int *lock) { if (*lock != 0) exit(21); *lock = 1; }
static void __real_mappableInit(uintptr_t min, uintptr_t max) {
    if (min != OS_MAP_AREA_BEGIN || max != SR_CTR_STACK_ARENA_BEGIN || s_stack_arena_lock) exit(22);
    ++allocator_inits;
}
static void *memalign(size_t alignment, size_t bytes) {
    if (alignment != SR_CTR_PAGE_BYTES || !bytes || bytes > MAX_STACK_BYTES ||
        bytes % SR_CTR_PAGE_BYTES) return NULL;
    for (int i = 0; i < MAX_BACKINGS; ++i) {
        if (backings[i].bytes) continue;
        backings[i].bytes = bytes;
        backings[i].perm = MEMPERM_READWRITE;
        backings[i].unmap_calls = 0;
        return storage[i];
    }
    return NULL;
}
static void release_bytes(void *p) {
    for (int i = 0; i < MAX_BACKINGS; ++i) {
        if (p != storage[i] || !backings[i].bytes || backings[i].alias) continue;
        if (backings[i].perm != MEMPERM_READWRITE) exit(26);
        backings[i].bytes = 0;
        ++released;
        return;
    }
    exit(7);
}
#define free release_bytes
static Result svcControlMemory(uint32_t *out, uintptr_t dst, uintptr_t src, size_t n, int op, int perm) {
    if (s_stack_arena_lock || dst < SR_CTR_STACK_ARENA_BEGIN + SR_CORO_STACK_GUARD_BYTES ||
        dst + n > OS_MAP_AREA_END || dst % SR_CTR_PAGE_BYTES) exit(23);
    for (int i = 0; i < MAX_BACKINGS; ++i) {
        if (src != (uintptr_t)storage[i] || n != backings[i].bytes) continue;
        if (op == MEMOP_MAP) {
            if (backings[i].alias || perm != MEMPERM_READWRITE || defect == 1) return -1;
            backings[i].alias = dst;
            ++maps;
            if (defect == 14) return -1;
        } else {
            ++backings[i].unmap_calls;
            if (defect == 16 && backings[i].unmap_calls > 1) exit(25);
            if (backings[i].alias != dst || defect == 4 ||
                (defect == 6 && backings[i].unmap_calls == 1))
                return -1;
            if (defect != 13) backings[i].alias = 0;
            /* The New 3DS reported PRIVATE with the unmap permission, even
             * when passing zero returned success. Apply that result here. */
            if (defect == 6 || defect == 15) backings[i].perm = perm;
            if (defect == 16) return -1;
        }
        *out = defect == 5 && op == MEMOP_MAP ? 0 : (uint32_t)dst;
        return 0;
    }
    exit(24);
}
static Result svcQueryMemory(MemInfo *info, PageInfo *page, uintptr_t p) {
    (void)page;
    uintptr_t query_page = p & ~((uintptr_t)SR_CTR_PAGE_BYTES - 1u);
    for (int i = 0; i < MAX_BACKINGS; ++i) {
        uintptr_t alias = backings[i].alias;
        size_t bytes = backings[i].bytes;
        if (p - (uintptr_t)storage[i] < bytes) {
            /* Source descriptors can retain RW after MAP. The usable stack is elsewhere. */
            MemState state = alias ? MEMSTATE_ALIASED : MEMSTATE_PRIVATE;
            if (defect == 3) state = MEMSTATE_ALIAS;
            *info = (MemInfo){query_page, SR_CTR_PAGE_BYTES, backings[i].perm, state};
            return 0;
        }
        if (alias && p - alias < bytes) {
            uint32_t perm = defect == 8 && p - alias >= bytes - SR_CTR_PAGE_BYTES
                ? 0 : MEMPERM_READWRITE;
            *info = (MemInfo){query_page, SR_CTR_PAGE_BYTES, perm, MEMSTATE_ALIAS};
            return 0;
        }
        if (alias && defect == 2 && query_page == alias - SR_CTR_PAGE_BYTES) {
            *info = (MemInfo){query_page, SR_CTR_PAGE_BYTES, MEMPERM_READWRITE, MEMSTATE_PRIVATE};
            return 0;
        }
    }
    if (p - OS_MAP_AREA_BEGIN >= sizeof arena) return -1;
    if (defect == 7 && query_page == SR_CTR_STACK_ARENA_BEGIN + SR_CORO_STACK_GUARD_BYTES - SR_CTR_PAGE_BYTES) {
        *info = (MemInfo){query_page, SR_CTR_PAGE_BYTES, MEMPERM_READWRITE, MEMSTATE_PRIVATE};
    } else {
        *info = (MemInfo){query_page, SR_CTR_PAGE_BYTES, 0, MEMSTATE_FREE};
    }
    return 0;
}
"""
        # The harness's synthetic addresses are actual pointers, including on 64-bit hosts.
        helpers = helpers.replace(
            "void __wrap_mappableInit(uint32_t addr_min, uint32_t addr_max)",
            "void __wrap_mappableInit(uintptr_t addr_min, uintptr_t addr_max)",
        )
        main = r"""
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    defect = atoi(argv[1]);
    if (defect != 9) {
        __wrap_mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
        __wrap_mappableInit(OS_MAP_AREA_BEGIN, UINTPTR_MAX);
        __wrap_mappableInit(OS_MAP_AREA_BEGIN, OS_MAP_AREA_END);
        if (allocator_inits != 1) return 11;
    }
    SrCoro c = {.stack_size = MAX_STACK_BYTES - 16};
    if (defect == 11) {
        c.stack_size = 0;
        if (ctr_allocate_stack(&c) || maps || released || backings[0].bytes) return 15;
        return 0;
    }
    if (ctr_allocate_stack(&c)) {
        if (defect && defect != 4 && defect != 5 && defect != 6 &&
            defect != 10 && defect != 12 && defect != 13 &&
            defect != 15 && defect != 16) return 3;
        if ((uintptr_t)c.stack != SR_CTR_STACK_ARENA_BEGIN + SR_CORO_STACK_GUARD_BYTES ||
            c.map != storage[0] || c.map_size != MAX_STACK_BYTES || maps != 1) return 5;
        ((uint8_t *)c.stack)[c.stack_size - 192] = 0;
        if (ctr_observe_peak(&c) != 192 || s_guest_min_free != c.stack_size - 192) return 6;
        if (defect == 10) {
            SrCoro left = {.stack_size = SR_CTR_PAGE_BYTES};
            SrCoro hole = {.stack_size = SR_CTR_PAGE_BYTES};
            SrCoro right = {.stack_size = SR_CTR_PAGE_BYTES};
            if (!ctr_allocate_stack(&left) || !ctr_allocate_stack(&hole) || !ctr_allocate_stack(&right))
                return 12;
            void *retired_stack = hole.stack;
            ctr_release_stack(&hole);
            /* A larger replacement fits only when accounting for the right
             * coroutine's inaccessible guard as occupied address space. */
            SrCoro larger = {.stack_size = MAX_STACK_BYTES};
            if (!ctr_allocate_stack(&larger) ||
                (uintptr_t)larger.stack != (uintptr_t)right.stack + right.map_size + SR_CORO_STACK_GUARD_BYTES)
                return 13;
            ctr_release_stack(&larger);
            SrCoro same = {.stack_size = SR_CTR_PAGE_BYTES};
            if (!ctr_allocate_stack(&same) || same.stack != retired_stack) return 14;
            ctr_release_stack(&same);
            ctr_release_stack(&right);
            ctr_release_stack(&left);
        }
        if (defect == 12) {
            SrCoro impostor = c;
            ctr_release_stack(&impostor);
            return 16;
        }
        ctr_release_stack(&c);
        if (defect == 6 && backings[0].unmap_calls != 2) return 17;
        if (defect == 15 && backings[0].unmap_calls != 1) return 18;
    } else if (!defect || defect == 4 || defect == 5 || defect == 6 ||
               defect == 10 || defect >= 12) return 9;
    int expected_maps = defect == 10 ? 6 : (defect != 1 && defect != 3 && defect != 7 && defect != 9);
    return released == (defect == 10 ? 6 : 1) && maps == expected_maps && !s_stack_slots ? 0 : 10;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            code = directory / "guard.c"
            exe = directory / "guard.exe"
            code.write_text(harness + helpers + main, encoding="utf-8")
            build = subprocess.run([compiler, "-std=c11", "-Wall", "-Wextra", "-Werror",
                                    f"-I{ROOT / 'src/rt'}", str(code), "-o", str(exe)],
                                   capture_output=True, text=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            for defect, status, diagnostic in (
                (0, 0, ""), (1, 0, "LITE_STACK_GUARD_MAPPING_UNAVAILABLE"),
                (2, 0, "LITE_STACK_GUARD_PERMISSIONS_UNAVAILABLE"),
                (3, 0, "LITE_STACK_BACKING_PERMISSIONS_UNAVAILABLE"),
                (4, 1, "LITE_STACK_GUARD_UNMAP_FAILED"), (5, 0, ""), (6, 0, ""),
                (7, 0, "LITE_STACK_GUARD_ADDRESS_UNAVAILABLE"),
                (8, 0, "LITE_STACK_GUARD_PERMISSIONS_UNAVAILABLE"),
                (9, 0, "LITE_STACK_ARENA_UNAVAILABLE"), (10, 0, ""),
                (11, 0, "LITE_STACK_SIZE_INVALID"), (12, 1, "LITE_STACK_SLOT_NOT_OWNED"),
                (13, 1, "LITE_STACK_GUARD_UNMAP_FAILED"),
                (14, 1, "LITE_STACK_GUARD_MAP_STATE_UNCERTAIN"),
                (15, 0, ""), (16, 1, "LITE_STACK_GUARD_UNMAP_FAILED"),
            ):
                with self.subTest(defect=defect):
                    run = subprocess.run([str(exe), str(defect)], capture_output=True, text=True)
                    self.assertEqual(run.returncode, status, run.stderr)
                    self.assertIn(diagnostic, run.stderr)


class CoroutineAsmTargetTests(unittest.TestCase):
    """The stack-switch routine in src/rt/sr_coro.c, assembled for each object format it
    serves: ELF for Linux and Android, Mach-O for macOS (#329). Mach-O prefixes C names with an
    underscore and has no .type or .size, so the ELF spelling does not assemble there. No macOS
    SDK is needed: the source is preprocessed for each target with empty system headers (only
    the top-level __asm__ statements are kept), and the extracted assembly is assembled by
    clang's integrated assembler and its symbols read with llvm-nm and llvm-readobj. Android
    and macOS select the routine themselves; glibc keeps ucontext unless SR_CORO_BACKEND_ASM
    asks for the routine, as `make coro-selftest-asm` does."""

    TARGETS = {
        "armv6k-none-eabihf": ("sr_coro_stack_switch", "sr_coro_call_with_stack"),
        "arm64-apple-macos11": ("_sr_coro_stack_switch", "_sr_coro_call_with_stack"),
        "x86_64-apple-macos11": ("_sr_coro_stack_switch", "_sr_coro_call_with_stack"),
        "aarch64-linux-android29": ("sr_coro_stack_switch", "sr_coro_call_with_stack"),
        "x86_64-linux-gnu": ("sr_coro_stack_switch", "sr_coro_call_with_stack"),
    }
    clang: ClassVar[str]
    nm: ClassVar[str]
    readobj: ClassVar[str]

    @classmethod
    def setUpClass(cls) -> None:
        super().setUpClass()
        clang = shutil.which("clang")
        if clang is None:
            raise unittest.SkipTest("clang is unavailable; the cross-assembly check did not run")
        tool_dir = Path(os.path.realpath(clang)).parent

        def llvm_tool(name: str) -> str:
            found = next((str(candidate) for candidate in (tool_dir / name, tool_dir / f"{name}.exe")
                          if candidate.is_file()), shutil.which(name))
            if found is None:
                raise unittest.SkipTest(f"{name} is unavailable; the cross-assembly check did not run")
            return found

        cls.clang, cls.nm, cls.readobj = clang, llvm_tool("llvm-nm"), llvm_tool("llvm-readobj")

    def _assembly(self, target: str, stubs: Path) -> str:
        source = ROOT / "src" / "rt" / "sr_coro.c"
        for header in re.findall(r"#include <([^>]+)>",
                                 source.read_text(encoding="utf-8")
                                 + (ROOT / "src" / "rt" / "sr_coro.h").read_text(encoding="utf-8")):
            (stubs / header).parent.mkdir(parents=True, exist_ok=True)
            (stubs / header).touch()
        selection = ["-DSR_CORO_BACKEND_ASM"] if target.endswith("-linux-gnu") else []
        if target == "armv6k-none-eabihf":
            selection = ["-D__3DS__", "-mfpu=vfp", "-mfloat-abi=hard"]
        completed = subprocess.run(
            [self.clang, f"--target={target}", "-E", "-P", "-nostdinc", f"-I{stubs}",
             f"-I{ROOT / 'src' / 'rt'}", *selection, str(source)],
            capture_output=True, text=True, check=False,
        )
        self.assertEqual(completed.returncode, 0, completed.stderr)
        blocks = re.findall(r"^__asm__\((.*?)\);", completed.stdout, flags=re.M | re.S)
        literals = [re.findall(r'"((?:[^"\\]|\\.)*)"', block) for block in blocks]
        return "".join(part.encode("latin-1").decode("unicode_escape")
                       for block in literals for part in block)

    def test_each_target_assembles_the_routine_under_its_own_names(self) -> None:
        for target, symbols in self.TARGETS.items():
            with self.subTest(target=target), tempfile.TemporaryDirectory(
                    prefix="nakagawa-coro-asm-") as temp:
                directory = Path(temp)
                (directory / "include").mkdir()
                assembly = self._assembly(target, directory / "include")
                self.assertTrue(assembly, f"{target} selects no stack-switch routine")
                (directory / "coro.s").write_text(assembly, encoding="utf-8")
                assembled = subprocess.run(
                    [self.clang, f"--target={target}", *(["-mfpu=vfp"] if target.startswith("armv6k") else []),
                     "-c", str(directory / "coro.s"),
                     "-o", str(directory / "coro.o")],
                    capture_output=True, text=True, check=False,
                )
                self.assertEqual(assembled.returncode, 0, assembled.stderr)
                # Each routine is a defined, hidden text symbol: no other image binds to it.
                for symbol in symbols:
                    if "apple" in target:
                        self.assertIn(f"(__TEXT,__text) private external {symbol}",
                                      self._run(self.nm, "-m", directory / "coro.o"))
                    else:
                        listing = self._run(self.readobj, "--symbols", directory / "coro.o")
                        block = re.search(r"Name: " + re.escape(symbol) + r" \(.*?\n  \}",
                                          listing, flags=re.S)
                        self.assertIsNotNone(block, listing)
                        assert block is not None
                        for expected in ("Type: Function", "STV_HIDDEN", "Section: .text"):
                            self.assertIn(expected, block.group(0), symbol)

    def _run(self, *command: object) -> str:
        completed = subprocess.run([str(part) for part in command],
                                   capture_output=True, text=True, check=False)
        self.assertEqual(completed.returncode, 0, completed.stderr)
        return completed.stdout

    def test_apple_assembly_carries_no_elf_directive(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nakagawa-coro-asm-") as temp:
            assembly = self._assembly("arm64-apple-macos11", Path(temp))
        self.assertTrue(assembly.strip(), "no coroutine routine was produced for Apple")
        self.assertNotIn(".type", assembly)
        self.assertNotIn(".size", assembly)
        self.assertNotIn(".hidden", assembly)
        self.assertNotRegex(assembly, r"\bx18\b")


if __name__ == "__main__":
    unittest.main()
