# SPDX-License-Identifier: GPL-3.0-or-later

"""Source-level guards for scheduler / thread-lifecycle invariants (2026-07-18 campaign).

Scheduler semantics are covered by the native ``make sched-selftest`` harness.
The ExitThread production boundary is additionally executed by
``make hle-thread-selftest`` through the registered NID path. These source tests
remain narrow cross-platform structural tripwires against reintroducing behavior
the campaign removed:

* an "anti-starvation" rotation in pick_next() that let a lower-priority READY
  thread preempt a higher-priority READY thread (PSP scheduling is strict priority);
* a thread entry returning without full exit bookkeeping (stranded WaitThreadEnd
  joiners, stale exit status);
* undefined coroutine fallbacks (Windows fiber self-switch, POSIX busy spin);
* literal thread-UID special cases (0x110/0x111/0x115) in executable code -- UID
  allocation drifts between runs, so roles must resolve via sched_*_uid();
* silently clamping a thread-stack request instead of failing the create.

Scope, and what these checks are NOT.

These are secondary diagnostics. Source scanning cannot prove a runtime invariant:
backslash-newline line splicing, a macro alias, an indirect alias or a reordered
guard all defeat a textual scan, and the mere textual presence of an equality check
or an ``abort()`` proves nothing about whether any control flow depends on it.

The coroutine lifecycle rules -- adopt the main coroutine exactly once, never adopt
from inside a child, park only on that one established identity, never self-switch,
destroy each coroutine exactly once and never while it is running -- are therefore
proved by executable instrumentation instead. ``src/rt/sr_coro.c`` counts those
operations as the real implementation performs them when built with
``-DSR_CORO_LIFECYCLE_TEST``, hard-caps adoptions and suppressed self-switches so a
reintroduced defect aborts in milliseconds rather than exhausting host RAM, and
``hle_thread_selftest`` asserts the exact totals. Treat anything below as a cheap
early warning, never as the safety argument.
"""

import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path
import sys
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import hle_sources  # noqa: E402
from makefile_text import read_makefile, selftest_object_rules  # noqa: E402
from scratch_dir import TemporaryDirectory  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
SCHED = (ROOT / "src" / "rt" / "sched.c").read_text(encoding="utf-8")
CORO = (ROOT / "src" / "rt" / "sr_coro.c").read_text(encoding="utf-8")
HLE = hle_sources.text()


def strip_comments(source):
    """Remove /* */ and // comments so assertions only see executable text."""
    source = re.sub(r"/\*.*?\*/", " ", source, flags=re.S)
    return re.sub(r"//[^\n]*", " ", source)


def function_body(source, name):
    match = re.search(rf"\b{name}\s*\([^;{{)]*\)\s*\{{", source)
    if not match:
        raise AssertionError(f"{name} not found")
    start = match.end() - 1
    depth = 0
    for pos in range(start, len(source)):
        char = source[pos]
        if char == "{":
            depth += 1
        elif char == "}":
            depth -= 1
            if depth == 0:
                return source[start : pos + 1]
    raise AssertionError(f"{name} has no closing brace")


class PickNextStrictPriorityTests(unittest.TestCase):
    def test_place_in_the_queue_only_orders_equal_priorities(self):
        self.assertRegex(
            strip_comments(function_body(SCHED, "pick_next")),
            r"sched_ready_head\(-1\)",
            "pick_next must take the head of the best priority's ready queue",
        )
        body = re.sub(r"\s+", " ", strip_comments(function_body(SCHED, "sched_ready_head")))
        self.assertIn(
            "head < 0 || t->priority < s_tcb[head].priority || "
            "(t->priority == s_tcb[head].priority && t->ready_place < s_tcb[head].ready_place)",
            body,
            "priority comes first; the place in the queue may only decide between equals",
        )

    def test_anti_starvation_override_is_gone(self):
        body = strip_comments(function_body(SCHED, "pick_next"))
        self.assertNotIn(
            "same_count",
            body,
            "the anti-starvation counter allowed priority inversion; do not reintroduce it",
        )
        self.assertNotIn("SCHED_ROT", strip_comments(SCHED))

    def test_only_ready_threads_are_selectable(self):
        body = strip_comments(function_body(SCHED, "sched_ready_head"))
        self.assertRegex(
            body, r"if \(t->state != TH_READY \|\| t->suspended \|\|[^;]*\) continue;"
        )


class DisplayWaitIsReadinessIndependentTests(unittest.TestCase):
    """The display wait must not consult any other thread's scheduling state.

    Measured on PSP-3001/6.61-ARK (record PSP-DISPLAY-003): with an always-runnable
    lower-priority peer present, the high-priority caller's total wall time moved by
    2 us over 2.006 s and its summed wait by 220 us over 120 waits, with identical
    VCOUNT progression. The syscall does not read the ready queue.

    A superseded candidate blocked the caller whenever any other thread was
    TH_READY, so that a lower-priority asset loader would be scheduled. The
    executable proof lives in sched_selftest.c
    (test_display_wait_ignores_other_ready_threads, which fails against that
    design); this is the cheap textual tripwire against reintroducing it in the
    same place, and nothing more.
    """

    def _wait_bodies(self):
        return {
            name: strip_comments(function_body(SCHED, name))
            for name in ("sched_wait_vblank_start", "sched_wait_vblank",
                         "sched_vblank_block")
        }

    def test_no_ready_state_scan_in_the_display_wait(self):
        for name, body in self._wait_bodies().items():
            self.assertNotIn(
                "TH_READY", body,
                f"{name} must not consult another thread's READY state; "
                "the PSP display wait is readiness-independent (PSP-DISPLAY-003)",
            )

    def test_display_wait_has_no_missed_edge_latch(self):
        self.assertNotIn(
            "vbl_seen", strip_comments(SCHED),
            "the per-thread missed-vblank latch is disproven by PSP-DISPLAY-002; "
            "a late display wait blocks to the next edge",
        )

    def test_the_two_display_nids_have_separate_handlers(self):
        hle = strip_comments(HLE)
        self.assertRegex(
            hle,
            r'sr_hle_register\(0x984c27e7,\s*"sceDisplayWaitVblankStart",\s*h_DisplayWaitVblankStart\)',
            "sceDisplayWaitVblankStart must resolve to the always-block handler",
        )
        self.assertRegex(
            hle,
            r'sr_hle_register\(0x36cdfade,\s*"sceDisplayWaitVblank",\s*h_DisplayWaitVblank\)',
            "sceDisplayWaitVblank must resolve to the in-vblank fast-return handler",
        )


class DisplayObservationTests(unittest.TestCase):
    def test_get_vcount_refreshes_before_returning(self):
        body = strip_comments(function_body(HLE, "h_DisplayGetVcount"))
        self.assertIn(
            "sched_vtime_refresh()",
            body,
            "sceDisplayGetVcount must sample time and latch due display edges",
        )
        self.assertLess(body.index("sched_vtime_refresh()"), body.index("return s_vcount"))

    def test_isvblank_refresh_does_not_advance_turbo_time(self):
        for name in ("sched_display_is_vblank", "sched_display_is_vsync"):
            self.assertRegex(strip_comments(function_body(SCHED, name)), r"^\{\s*return display_blank_after\(\d+\);\s*\}$")
        body = strip_comments(function_body(SCHED, "display_blank_after"))
        self.assertRegex(
            body,
            r"^\{\s*vtime_refresh\(\);",
            "sceDisplayIsVblank and sceDisplayIsVsync must sample time and latch due display edges",
        )
        self.assertNotIn(
            "scheduler_progress_time()",
            body,
            "a display observation must not inject a turbo scheduler quantum",
        )


class IdleProgressGuardTests(unittest.TestCase):
    """A finite timer is progress even when the display source is not."""

    def test_vblank_watchdog_does_not_abort_finite_waits(self):
        body = strip_comments(function_body(SCHED, "sched_run"))
        self.assertRegex(
            body,
            r"if\s*\(\s*soonest\s*==\s*SCHED_WAIT_FOREVER\s*&&\s*"
            r"s_vbl_count\s*==\s*idle_vbl_mark",
            "the VBLANK watchdog must be scoped to all-infinite waits",
        )


class ThreadLifecycleTests(unittest.TestCase):
    def test_entry_return_routes_through_full_exit(self):
        body = strip_comments(function_body(SCHED, "coro_body"))
        self.assertIn(
            "sched_exit_current",
            body,
            "an entry that returns must exit like sceKernelExitThread(v0): "
            "status recorded, joiners woken, libc state unregistered",
        )

    def test_exit_thread_is_terminal_and_role_based(self):
        body = strip_comments(function_body(HLE, "h_ExitThread"))
        self.assertIn("sched_exit_current", body)
        self.assertIn(
            "sched_exit_current_delete",
            body,
            "ExitDeleteThread must retain the raw delete-exit seam",
        )
        self.assertNotIn(
            "sched_thread_wakeup",
            body,
            "ExitThread may release joiners but must not fabricate a wakeup for an "
            "unrelated launcher thread",
        )
        self.assertNotRegex(
            body,
            r"0x11[0-9]u?\b",
            "h_ExitThread must resolve roles via sched_*_uid(), never literal UIDs",
        )

    def test_stop_unload_self_module_is_terminal_without_role_cases(self):
        body = strip_comments(function_body(HLE, "h_StopUnloadSelfModuleWithStatus"))
        self.assertIn("sched_exit_current_unchecked", body)
        self.assertNotIn(
            "sched_exit_current((int32_t)A0)",
            body,
            "module self-unload remains outside the measured non-delete normalization",
        )
        self.assertNotRegex(body, r"\buid\s*[!=]=", "no per-role survival special cases")
        self.assertNotRegex(body, r"0x11[0-9]u?\b")

    def test_no_executable_literal_uid_comparisons_remain(self):
        for name, source in (("sched.c", SCHED), ("runtime HLE sources", HLE)):
            stripped = strip_comments(source)
            self.assertNotRegex(
                stripped,
                r"[!=]=\s*0x11[015]u?\b",
                f"{name} must not compare thread UIDs against historical literals",
            )

    def test_new_thread_gets_the_measured_k0_block_and_no_host_reent(self):
        """Thread creation builds the k0 block a PSP-3000 hands a new thread (PSP-THREAD-K0-001).

        k0 is the top 0x100 bytes of the thread's own stack: zero except the UID (+0xc0), the
        stack base (+0xc8) and two all-ones words (+0xf8, +0xfc). k0+4 starts at 0, so the
        scheduler must not pre-seed it or copy any libc reent into the thread.
        """
        body = strip_comments(function_body(SCHED, "sched_create_thread_finish"))
        self.assertIn("user_base + user_sz - SCHED_K0_BLOCK_SIZE", body)
        for field in ("SCHED_K0_UID", "SCHED_K0_STACK_BASE", "SCHED_K0_ONES_0", "SCHED_K0_ONES_1"):
            self.assertIn(field, body)
        self.assertNotRegex(body, r"k0\s*\+\s*4\b", "k0+4 belongs to the title's libc")
        code = strip_comments(SCHED)
        for removed in ("register_libc_thread", "init_guest_reent", "g_master_reent", "s_libc_threads"):
            self.assertNotIn(removed, code)

    def test_role_uids_start_uncaptured(self):
        """No role global may be seeded with a value the UID allocator can hand out."""
        stripped = strip_comments(SCHED)
        for role in ("g_root_uid", "g_worker_uid", "g_launcher_uid"):
            self.assertRegex(
                stripped,
                rf"(?m)^uint32_t\s+{role}\s*=\s*SR_ROLE_UID_NONE;",
                f"{role} must start uncaptured, not at a historical allocation",
            )

    def test_no_source_compares_a_uid_against_a_role_global(self):
        """Every role question in the runtime goes through a fail-closed predicate."""
        for name, source in (("sched.c", SCHED), ("runtime HLE sources", HLE)):
            stripped = strip_comments(source)
            self.assertNotRegex(
                stripped,
                r"[!=]=\s*g_(root|worker|launcher)_uid\b",
                f"{name} must not compare a UID against a role global directly",
            )
            self.assertNotRegex(
                stripped,
                r"[!=]=\s*sched_(root|worker|launcher)_uid\s*\(\s*\)",
                f"{name} must not compare a UID against a role accessor directly",
            )


class CoroutineFallbackTests(unittest.TestCase):
    def test_no_fiber_self_switch(self):
        stripped = strip_comments(CORO)
        self.assertNotRegex(
            stripped,
            r"SwitchToFiber\s*\(\s*GetCurrentFiber\s*\(\s*\)\s*\)",
            "SwitchToFiber to the running fiber is documented-undefined",
        )

    def test_no_busy_spin_park(self):
        stripped = strip_comments(CORO)
        self.assertNotRegex(
            stripped,
            r"for\s*\(\s*;\s*;\s*\)\s*\{\s*\}",
            "an empty for(;;) park burns a host core",
        )

    def test_self_switch_guard_on_both_backends(self):
        stripped = strip_comments(CORO)
        guards = re.findall(r"to\s*==\s*s_current", stripped)
        self.assertGreaterEqual(
            len(guards), 2, "sr_coro_switch must no-op on self-switch on both backends"
        )

    def test_already_fiber_adoption_uses_documented_condition(self):
        stripped = strip_comments(CORO)
        self.assertIn("ERROR_ALREADY_FIBER", stripped)
        self.assertIn("IsThreadAFiber", stripped)


class LifecycleInstrumentationIsMandatoryTests(unittest.TestCase):
    """The executable proof must not be silently optional.

    This is a presence check on a preprocessor guard, which is exactly the kind of
    claim source text *can* settle: if the #error is absent, a build without
    -DSR_CORO_LIFECYCLE_TEST would produce a selftest with none of its protection
    and no indication that anything was missing.
    """

    def test_selftest_refuses_to_build_without_instrumentation(self):
        selftest = (ROOT / "tests" / "native" / "hle_thread_selftest.c").read_text(encoding="utf-8")
        self.assertIn("#ifndef SR_CORO_LIFECYCLE_TEST", selftest)
        self.assertIn("#error", selftest)

    def test_makefile_defines_it_for_that_target_only(self):
        makefile = read_makefile(ROOT)
        # Recipe lines only: a comment mentioning the macro compiles nothing.
        defines = [line for line in makefile.splitlines()
                   if line.startswith("\t") and "-DSR_CORO_LIFECYCLE_TEST" in line]
        # A per-object selftest (#4169) compiles each source and links with the flags variable its
        # rule set names, so a macro in that variable's value is that one build recipe's. Any other
        # recipe line that uses the variable compiles the instrumentation as well.
        joined = makefile.replace("\\\n", " ")
        for rules in selftest_object_rules(makefile):
            value = re.search(rf"(?m)^{re.escape(rules.flags)}\s*[:?]?=(.*)$", joined)
            if value is None or "-DSR_CORO_LIFECYCLE_TEST" not in value.group(1):
                continue
            defines.append(f"{rules.flags} (the selftest objects in {rules.folder})")
            defines += [line for line in joined.splitlines()
                        if line.startswith("\t") and f"$({rules.flags})" in line
                        and rules.response_file not in line]
        self.assertEqual(len(defines), 1,
                         "exactly one build recipe may compile the instrumentation, got "
                         + repr(defines))
        # "That target only": the one build that compiles it is the thread selftest's, the one
        # whose source refuses to build without it, not another recipe that took the macro over.
        self.assertIn("HLE_THREAD_SELFTEST", defines[0],
                      "the instrumentation moved to a build that is not the thread selftest's: "
                      + repr(defines))

    def test_instrumentation_is_macro_guarded_in_production_source(self):
        self.assertIn("#ifdef SR_CORO_LIFECYCLE_TEST", CORO)
        # Every counter helper lives inside the guard; none may be defined unconditionally.
        for symbol in ("lc_note_adopt", "lc_note_create", "lc_note_destroy", "lc_note_switch"):
            self.assertIn(symbol, CORO)
        guard_start = CORO.index("#ifdef SR_CORO_LIFECYCLE_TEST")
        guard_end = CORO.index("#endif /* SR_CORO_LIFECYCLE_TEST */")
        for symbol in ("lc_note_adopt", "lc_note_create", "lc_note_destroy", "lc_note_switch"):
            self.assertTrue(guard_start < CORO.index("static void " + symbol
                                                     if symbol != "lc_note_destroy"
                                                     else "static int " + symbol) < guard_end,
                            symbol + " is defined outside the SR_CORO_LIFECYCLE_TEST guard")

    def test_effective_compile_flags_for_hle_and_ordinary_coroutines(self):
        make = shutil.which("mingw32-make") or shutil.which("make")
        if make is None:
            self.skipTest("no make on this host")
        cc = shutil.which("gcc") or shutil.which("clang")
        if cc is None:
            self.skipTest("TOOLCHAIN_MISSING: no native GCC or Clang on PATH")
        macro = "SR_CORO_LIFECYCLE_TEST"
        for target, extra, instrumented in (
            ("hle-thread-selftest-build", (), True),
            ("hle-title-selftest-one", (), True),
            ("hle-title-selftest-one", ("HLE_TITLE_CONFIG=fixture-a",), True),
            ("coro-selftest", (), False),
        ):
            with self.subTest(target=target, extra=extra), TemporaryDirectory(prefix="nakagawa_coro_flags_") as scratch:
                # Ask Make to resolve inherited flags in the real recipes. The marker
                # identifies compiler invocations in the dry-run output.
                result = subprocess.run(
                    [make, "--no-print-directory", "-n", "CC=nk-probe-cc", "GAME_NAME=ci",
                     f"BUILD_ROOT={Path(scratch).as_posix()}", target, *extra],
                    cwd=ROOT, capture_output=True, text=True, timeout=120,
                )
                self.assertEqual(result.returncode, 0, result.stderr + result.stdout[-4000:])
                commands = [
                    shlex.split(line) for line in result.stdout.replace("\\\n", " ").splitlines()
                    if line.startswith("nk-probe-cc ")
                ]
                harness = ("tests/native/hle_thread_selftest.c" if instrumented
                           else "tests/native/sr_coro_selftest.c")
                sources = (harness, "src/rt/sr_coro.c")
                probe = Path(scratch) / "lifecycle_macro.c"
                probe.write_text(
                    '#include <stdio.h>\n'
                    'int main(void) {\n'
                    f'#ifdef {macro}\n'
                    '    puts("defined");\n'
                    '#else\n'
                    '    puts("undefined");\n'
                    '#endif\n'
                    '    return 0;\n'
                    '}\n',
                    encoding="utf-8",
                )
                for source in sources:
                    with self.subTest(source=source):
                        compiles = [words for words in commands if source in words]
                        self.assertEqual(len(compiles), 1, f"{target}: expected one compile of {source}")
                        # Substitute a probe for the inputs and discard the original
                        # output/dependency options. Preserve the order of the flags
                        # so the compiler applies every definition and undefinition.
                        flags = []
                        args = iter(compiles[0][1:])
                        for arg in args:
                            if arg in ("-o", "-MF", "-MT"):
                                next(args)
                            elif arg not in sources and arg not in ("-c", "-MMD", "-MP"):
                                flags.append(arg)
                        program = probe.with_name(f"{Path(source).stem}_macro.exe")
                        compiled = subprocess.run(
                            [cc, *flags, str(probe), "-o", str(program)],
                            cwd=ROOT, capture_output=True, text=True, timeout=30,
                        )
                        self.assertEqual(compiled.returncode, 0, compiled.stderr)
                        run = subprocess.run([str(program)], capture_output=True, text=True, timeout=30)
                        self.assertEqual(run.returncode, 0, run.stderr)
                        expected = "defined" if instrumented else "undefined"
                        self.assertEqual(run.stdout.strip(), expected,
                                         f"{target}: expected {macro} to be {expected} compiling {source}")


class StackAllocationTests(unittest.TestCase):
    def test_oversized_stack_fails_instead_of_clamping(self):
        self.assertNotIn("clamping to avail", SCHED)
        body = strip_comments(function_body(SCHED, "sched_create_thread_finish"))
        self.assertIn("failing create", body)

    def test_create_thread_maps_failure_to_no_memory(self):
        body = strip_comments(function_body(HLE, "h_CreateThread"))
        self.assertIn("0x80020190", body, "a failed create must surface NO_MEMORY to the guest")


class ThreadStateSeedingTests(unittest.TestCase):
    def test_create_thread_seeds_pc_with_entry(self):
        body = strip_comments(function_body(SCHED, "sched_create_thread_finish"))
        self.assertIn("t->saved.pc = entry;", body, "sched_create_thread_finish must seed t->saved.pc = entry")

    def test_restart_dormant_thread_seeds_pc_with_entry(self):
        body = strip_comments(function_body(SCHED, "sched_start_thread"))
        self.assertIn("t->saved.pc = t->entry;", body, "sched_start_thread must seed t->saved.pc = t->entry when restarting dormant threads")



class PerCallPathsReadNoEnvironmentTests(unittest.TestCase):
    """Diagnostic switches on a per-call path are read once per process (#1296).

    An uncached getenv takes the C runtime's environment lock and compares the name with
    every environment variable. sr_syscall() runs for every guest import, a guest allocator
    brackets each allocation with sceKernelCpuSuspendIntr/sceKernelCpuResumeIntr, a guest
    can sleep, wake and query threads and create objects every frame, and the delay, block
    and sleep paths and the scheduler loop run on every context switch, so a
    getenv in any of them is paid on the busy host thread thousands of times a second. The
    switches keep their meaning (set before launch, they still enable their logs); only the
    repeated environment search goes.
    """

    PER_CALL = (
        ("runtime HLE sources", HLE, (
            "sr_syscall", "h_CpuSuspendIntr", "h_CpuResumeIntr", "sr_alloc_uid",
            "h_SleepThread", "h_SleepThreadCB", "h_WakeupThread", "h_CancelWakeupThread",
            "h_ReferThreadRunStatus", "sr_ctrl_sample", "ctrl_fill_n", "display_present_frame",
        )),
        ("sched.c", SCHED, (
            "sched_delay_current", "sched_block_on", "sched_thread_sleep_cb", "deliver_vblank",
        )),
    )

    def test_per_call_paths_do_not_search_the_environment(self):
        for file_name, source, functions in self.PER_CALL:
            for name in functions:
                body = strip_comments(function_body(source, name))
                self.assertNotIn(
                    "getenv(", body,
                    f"{file_name}:{name} runs per call; read its switches once (#1296)",
                )

    def test_scheduler_loop_reads_its_dump_switch_once(self):
        body = strip_comments(function_body(SCHED, "sched_run"))
        loop = body[body.index("for (;;)"):]
        self.assertNotIn("getenv(", loop, "sched_run must not search the environment per pass")
        self.assertIn('getenv("SCHED_DUMP")', body[: body.index("for (;;)")])


#: Configurations produced by `make sched-selftest` (mk/housekeeping.mk + mk/selftests.mk).
SCHED_SELFTEST_CONFIGS = ("generic", "fixture-a", "fixture-b")


def _is_executable_program(path: Path, *, is_windows: bool | None = None) -> bool:
    """Return True only for a regular file that is an executable program on this platform."""
    if not path.is_file():
        return False
    windows = (os.name == "nt") if is_windows is None else is_windows
    if windows:
        return path.suffix.lower() == ".exe"
    return os.access(path, os.X_OK)


def _find_sched_selftest_binary(
    build_root: Path, *, is_windows: bool | None = None
) -> Path | None:
    """Locate a built `sched-selftest` executable under *build_root*.

    Matches only the exact program filenames produced by `mk/selftests.mk`
    (`sched_selftest_<cfg>.exe`, plus extensionless `sched_selftest_<cfg>` on
    POSIX when executable).  Never returns directories or non-program files
    such as `.c`, `.o`, or `.d`.
    """
    if not build_root.is_dir():
        return None
    windows = (os.name == "nt") if is_windows is None else is_windows
    allowed_names: tuple[str, ...] = tuple(
        f"sched_selftest_{cfg}.exe" for cfg in SCHED_SELFTEST_CONFIGS
    )
    if not windows:
        allowed_names += tuple(f"sched_selftest_{cfg}" for cfg in SCHED_SELFTEST_CONFIGS)
    for name in allowed_names:
        for candidate in sorted(build_root.rglob(name)):
            if candidate.name == name and _is_executable_program(candidate, is_windows=windows):
                return candidate
    return None


#: `make sched-selftest` (every configuration, in the hosted native legs) exports the exact binary it
#: just built and runs the two execution tests below against it. Run any other way, the tests use a
#: real built program under build/ (`_find_sched_selftest_binary`), never a decoy, or skip and say why.
SCHED_SELFTEST_EXE_ENV = "NK_SCHED_SELFTEST_EXE"
SCHED_SELFTEST_EXECUTION_TESTS = (
    "tools.test_sched_invariants.NovbpaceSemanticsTests.test_pace_setup_binary_execution",
    "tools.test_sched_invariants.PauseRuntimeAssertionTests.test_time_refresh_aborts_inside_the_pause_loop",
)


def sched_selftest_exe(case: unittest.TestCase) -> str:
    """The binary `make sched-selftest-one` built (a named variable that points nowhere fails), else a
    real built program under build/ (`_find_sched_selftest_binary`), else the test skips."""
    exe = os.environ.get(SCHED_SELFTEST_EXE_ENV, "")
    if exe:
        path = Path(exe)
        if not path.is_absolute():
            path = ROOT / path
        case.assertTrue(path.is_file(), f"{SCHED_SELFTEST_EXE_ENV}={exe} names no built selftest")
        return str(path)
    binary = _find_sched_selftest_binary(ROOT / "build")
    if binary is None:
        case.skipTest("sched_selftest executable not found; run through `make sched-selftest`, "
                      f"which sets {SCHED_SELFTEST_EXE_ENV}")
    return str(binary)


class NovbpaceSemanticsTests(unittest.TestCase):
    """SR_NOVBPACE must enforce value semantics: unset/empty/'0' = paced, '1' = turbo, any other refused."""

    def test_pace_setup_checks_value_semantics_source(self):
        body = strip_comments(function_body(SCHED, "pace_setup"))
        self.assertIn("SR_NOVBPACE", body)
        self.assertIn('strcmp(e, "0")', body)
        self.assertIn('strcmp(e, "1")', body)
        self.assertIn("exit(1)", body)
        self.assertIn("SR_NOVBPACE: invalid value", body)

    def test_sched_selftest_lookup_ignores_decoys_and_picks_real_program(self):
        with tempfile.TemporaryDirectory() as tmp:
            build_root = Path(tmp) / "build"
            decoys = [
                build_root / "u08" / "headtree" / "tests" / "native" / "sched_selftest.c",
                build_root / "mygame" / "sched_selftest_generic.c",
                build_root / "mygame" / "sched_selftest_generic.o",
                build_root / "mygame" / "sched_selftest_generic.d",
                build_root / "mygame" / "sched_selftest_generic.exe.d",
                build_root / "mygame" / "sched_selftest_generic.log",
                build_root / "mygame" / "sched_selftest_other.exe",
                build_root / "mygame" / "sched_selftest_generic",
            ]
            for decoy in decoys:
                decoy.parent.mkdir(parents=True, exist_ok=True)
                decoy.write_text("not a program\n", encoding="utf-8")
            # A directory whose name matches the real target must never be chosen.
            dir_decoy = build_root / "aaa" / "sched_selftest_generic.exe"
            dir_decoy.mkdir(parents=True)

            # With only decoys present, lookup finds nothing on Windows or POSIX (non-exec).
            self.assertIsNone(_find_sched_selftest_binary(build_root, is_windows=True))
            with mock.patch("os.access", return_value=False):
                self.assertIsNone(_find_sched_selftest_binary(build_root, is_windows=False))

            # Even if a decoy .c/.o/.d is marked executable on POSIX, it must not be chosen.
            with mock.patch("os.access", side_effect=lambda p, mode: Path(p).suffix in {".c", ".o", ".d"}):
                self.assertIsNone(_find_sched_selftest_binary(build_root, is_windows=False))

            # Plant fake built programs beside the decoys and verify the real target is chosen.
            fixture_prog = build_root / "zzz" / "sched_selftest_fixture-a.exe"
            fixture_prog.parent.mkdir(parents=True, exist_ok=True)
            fixture_prog.write_bytes(b"MZ")
            self.assertEqual(_find_sched_selftest_binary(build_root, is_windows=True), fixture_prog)

            generic_prog = build_root / "mygame" / "sched_selftest_generic.exe"
            generic_prog.write_bytes(b"MZ")
            self.assertEqual(_find_sched_selftest_binary(build_root, is_windows=True), generic_prog)

            with mock.patch("os.access", side_effect=lambda p, mode: Path(p) == generic_prog):
                self.assertEqual(_find_sched_selftest_binary(build_root, is_windows=False), generic_prog)

            # On POSIX, an executable extensionless target is accepted when no .exe is executable.
            posix_prog = build_root / "mygame" / "sched_selftest_generic"
            with mock.patch("os.access", side_effect=lambda p, mode: Path(p) == posix_prog):
                self.assertEqual(_find_sched_selftest_binary(build_root, is_windows=False), posix_prog)

    def test_pace_setup_skips_when_only_decoys_exist(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake_root = Path(tmp)
            decoy = fake_root / "build" / "u08" / "headtree" / "tests" / "native" / "sched_selftest.c"
            decoy.parent.mkdir(parents=True)
            decoy.write_text("int main(void) { return 0; }\n", encoding="utf-8")
            # Not through `make sched-selftest`, whose exported binary would be used before any lookup.
            env = {k: v for k, v in os.environ.items() if k != SCHED_SELFTEST_EXE_ENV}
            with mock.patch.object(sys.modules[__name__], "ROOT", fake_root), \
                    mock.patch.dict(os.environ, env, clear=True):
                with self.assertRaises(unittest.SkipTest):
                    self.test_pace_setup_binary_execution()

    def test_pace_setup_binary_execution(self):
        exe = sched_selftest_exe(self)

        # Unset -> paced (s_pace_on=1)
        env = {k: v for k, v in os.environ.items() if k != "SR_NOVBPACE"}
        res = subprocess.run([exe, "--test-pace-setup"], env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("s_pace_on=1", res.stdout)

        # Empty string -> paced (s_pace_on=1)
        env["SR_NOVBPACE"] = ""
        res = subprocess.run([exe, "--test-pace-setup"], env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("s_pace_on=1", res.stdout)

        # "0" -> paced (s_pace_on=1)
        env["SR_NOVBPACE"] = "0"
        res = subprocess.run([exe, "--test-pace-setup"], env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("s_pace_on=1", res.stdout)

        # "1" -> turbo (s_pace_on=0)
        env["SR_NOVBPACE"] = "1"
        res = subprocess.run([exe, "--test-pace-setup"], env=env, capture_output=True, text=True)
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertIn("s_pace_on=0", res.stdout)

        # Invalid values -> refused (fail closed)
        for invalid in ("2", "turbo", "false", "true", "yes", "-1"):
            env["SR_NOVBPACE"] = invalid
            res = subprocess.run([exe, "--test-pace-setup"], env=env, capture_output=True, text=True)
            self.assertNotEqual(res.returncode, 0, f"Expected rejection for SR_NOVBPACE={invalid}")
            self.assertIn("SR_NOVBPACE: invalid value", res.stderr)


# ---------------------------------------------------------------------------
# Spec coverage: every scheduler symbol consumed outside sched.c is mapped by
# docs/cleanroom/SCHED_SPEC.md (issue #340).
#
# Surface: functions and globals with external linkage defined at file scope in
# sched.c. Macros are not linkage symbols and are out of scope.
#
# Consumers: C/C++ sources and headers under src/ and tools/ that do not
# #include sched.c, plus non-test Python modules under tools/ (the code generator
# emits calls to some symbols; the memory debugger resolves others by name). A
# white-box TU that #includes sched.c sees the statics directly and is not an
# outside consumer. Test modules (test_*.py) name symbols to assert on source
# text or to drive binaries, so they are not consumers either.
#
# Mapping: a SEAM: marker in SCHED_SPEC.md section 2, or a row of the section 10
# table. Section 10 rows are "| `symbol` | §N | contract |".

SPEC = (ROOT / "docs" / "cleanroom" / "SCHED_SPEC.md").read_text(encoding="utf-8")
RECOMP_H = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")

C_KEYWORDS = {"if", "for", "while", "switch", "return", "sizeof", "else", "do", "case"}
FUNCTION_HEAD = re.compile(
    r"^(?!static\b|extern\b|typedef\b|return\b)[A-Za-z_][^\n;(]*?\b([A-Za-z_]\w*)\s*\(", re.M)
GLOBAL_DEF = re.compile(
    r"^(?!static\b|extern\b|typedef\b|return\b)[A-Za-z_][\w \t\*]*?\b([A-Za-z_]\w*)\s*"
    r"(?:__attribute__\s*\(\(.*?\)\)\s*)?[=;\[]", re.M)
SEAM_MARKER = re.compile(r"SEAM: (\w+)")
MAP_ROW = re.compile(r"^\|\s*`(\w+)`\s*\|\s*§(\d+(?:\.\d+)?)\s*\|\s*(.+?)\s*\|\s*$", re.M)


def strip_c_comments(source):
    """Blank C comments but keep newlines, so line-anchored patterns still hold."""
    def blank(match):
        return re.sub(r"[^\n]", " ", match.group(0))
    source = re.sub(r"/\*.*?\*/", blank, source, flags=re.S)
    return re.sub(r"//[^\n]*", blank, source)


def scheduler_surface(source):
    """Names with external linkage defined at file scope in sched.c."""
    text = strip_c_comments(source)
    names = set()
    for match in FUNCTION_HEAD.finditer(text):
        end = text.find("\n", match.end())
        line = text[match.start():] if end == -1 else text[match.start():end]
        if line.rstrip().endswith(";"):
            continue  # a prototype, not a definition
        names.add(match.group(1))
    names.update(GLOBAL_DEF.findall(text))
    return names - C_KEYWORDS


def outside_consumers():
    """Yield (path, text) for each file that consumes the scheduler surface outside sched.c."""
    sched_path = ROOT / "src" / "rt" / "sched.c"
    for area in ("src", "tools"):
        for dirpath, dirnames, filenames in os.walk(ROOT / area):
            dirnames[:] = [d for d in dirnames if d != "__pycache__"]
            for name in filenames:
                path = Path(dirpath) / name
                if path == sched_path:
                    continue
                if name.endswith((".c", ".h", ".cc", ".cpp", ".hpp")):
                    text = path.read_text(encoding="utf-8", errors="replace")
                    if re.search(r'^\s*#\s*include\s+"sched\.c"', text, re.M):
                        continue  # white-box fixture, not an outside consumer
                    yield path, strip_c_comments(text)
                elif area == "tools" and name.endswith(".py") and not name.startswith("test_"):
                    yield path, path.read_text(encoding="utf-8", errors="replace")


def consumed_scheduler_symbols(surface):
    if not surface:
        return set()
    pattern = re.compile(r"\b(?:" + "|".join(sorted(re.escape(n) for n in surface)) + r")\b")
    used = set()
    for _path, text in outside_consumers():
        used.update(pattern.findall(text))
    return used & surface


def spec_part(start, end):
    """Text from the start heading to the end heading; empty when the start heading is absent."""
    begin = SPEC.find(start)
    if begin == -1:
        return ""
    stop = SPEC.find(end, begin + 1) if end else -1
    return SPEC[begin:stop] if stop != -1 else SPEC[begin:]


def spec_heading_pattern(section):
    if "." in section:
        return rf"^### {re.escape(section)}\b"
    return rf"^## {re.escape(section)}\. "


class SpecSeamCoverageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.surface = scheduler_surface(SCHED)
        cls.rows = MAP_ROW.findall(spec_part("## 10. ", None))
        cls.seams = set(SEAM_MARKER.findall(spec_part("## 2. Normative interface", "## 3. Behaviour")))

    def test_surface_extraction_finds_the_seam(self):
        for name in ("sched_init", "sched_wait_begin", "sched_thread_info", "s_cpu", "sr_thread_k0"):
            self.assertIn(name, self.surface)
        for name in ("pick_next", "scheduler_service_pending"):
            self.assertNotIn(name, self.surface, "static helpers are not linkage symbols")

    def test_every_consumed_symbol_is_mapped_by_the_spec(self):
        consumed = consumed_scheduler_symbols(self.surface)
        self.assertTrue(consumed, "no outside consumer found; the consumer scan is broken")
        mapped = self.seams | {symbol for symbol, _section, _contract in self.rows}
        missing = sorted(consumed - mapped)
        self.assertEqual(
            missing, [],
            "scheduler symbols consumed outside sched.c but not mapped in SCHED_SPEC.md "
            "(add a section 10 row for each): " + ", ".join(missing))

    def test_mapping_table_is_present(self):
        self.assertIn("\n## 10. ", SPEC, "SCHED_SPEC.md has no section 10 mapping table")
        self.assertTrue(self.rows, "SCHED_SPEC.md section 10 has no mapping rows")

    def test_each_symbol_has_one_row(self):
        symbols = [symbol for symbol, _section, _contract in self.rows]
        duplicates = sorted({s for s in symbols if symbols.count(s) > 1})
        self.assertEqual(duplicates, [], "symbols mapped more than once")

    def test_each_row_points_at_a_real_section(self):
        for symbol, section, _contract in self.rows:
            with self.subTest(symbol=symbol, section=section):
                self.assertRegex(SPEC, re.compile(spec_heading_pattern(section), re.M))

    def test_each_row_names_a_symbol_the_scheduler_declares(self):
        declared = SCHED + "\n" + RECOMP_H
        for symbol, _section, _contract in self.rows:
            with self.subTest(symbol=symbol):
                self.assertRegex(declared, rf"\b{re.escape(symbol)}\b")

    def test_each_row_cites_a_source_or_records_a_decision(self):
        for symbol, _section, contract in self.rows:
            with self.subTest(symbol=symbol):
                self.assertTrue(re.search(r"\[C\d+\]", contract)
                                or re.search(r"project decision", contract, re.I),
                                "the reading rule needs a [Cn] citation or a project decision")


HOST_THREAD_CREATOR_PATTERN = (
    r"(^|[^[:alnum:]_])(nk_thread_create|SDL_CreateThread|CreateThread|_beginthread(ex)?|"
    r"pthread_create|thrd_create|std::jthread|std::thread)[[:space:]]*\("
)
WIN32_PLATFORM_SOURCE = "src/core/nk_platform_win32.c"


# The functions of nk_platform_win32.c that may create a native thread, each with the one
# creation it may hold and what must follow it.
WIN32_THREAD_SITES = {
    # The RetroAchievements frame service (#1316).
    r"^bool nk_platform_guest_memory_channel_serve\(": (
        r"CreateThread\s*\([^,;]*,[^,;]*,\s*guest_memory_channel_service_main\s*,", None),
    # The launcher's game-output relay (#3750), through nk_platform_thread_start.
    r"^bool nk_platform_thread_start\(": (
        r"CreateThread\s*\([^,;]*,[^,;]*,\s*win32_thread_main\s*,", None),
    # The side-by-side file opens (#4813, #4820): every thread is joined before it returns.
    r"^size_t nk_platform_run_slots\(": (
        r"_beginthreadex\s*\([^,;]*,[^,;]*,\s*run_slots_worker\s*,",
        r"if \(started_count\) WaitForMultipleObjects\("
        r"\(DWORD\)started_count, started, TRUE, INFINITE\);"),
}


def win32_thread_creation_problems(source):
    """What is wrong with nk_platform_win32.c's thread creations, or []: one in each function of
    WIN32_THREAD_SITES, running the routine named there, and none anywhere else."""
    code = strip_comments(source)
    creations = [m.start(2) for m in re.finditer(
        _posix_classes_to_python(HOST_THREAD_CREATOR_PATTERN), code, re.M)]
    problems = []
    for signature, (creation, follows) in WIN32_THREAD_SITES.items():
        head = re.search(signature, code, re.M)
        if not head:
            problems.append(f"{signature} not found")
            continue
        start = code.index("{", head.end())
        depth = 0
        end = start
        for end in range(start, len(code)):
            if code[end] == "{":
                depth += 1
            elif code[end] == "}":
                depth -= 1
                if depth == 0:
                    break
        inside = [at for at in creations if start < at < end]
        creations = [at for at in creations if at not in inside]
        if len(inside) != 1:
            problems.append(f"{len(inside)} thread creations in {signature} where one is allowed")
        elif not re.match(creation, code[inside[0]:]):
            problems.append(f"the thread created in {signature} does not run its own routine")
        elif follows and not re.search(follows, code[inside[0]:end]):
            problems.append(f"{signature} does not join its threads before it returns")
    if creations:
        problems.append(f"{len(creations)} thread creations outside the allowed functions")
    return problems


def thread_start_callers(root):
    """The source files outside the platform backends that call nk_platform_thread_start."""
    result = subprocess.run(
        ["git", "grep", "-l", "-E", r"nk_platform_thread_start[[:space:]]*\(", "--", "src"],
        cwd=root, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False)
    return sorted(path for path in result.stdout.splitlines()
                  if not path.startswith("src/core/nk_platform"))


class HostThreadCreatorAuditTests(unittest.TestCase):
    """Only the documented OSK worker, diagnostic-stream drain, Android output pump,
    RetroAchievements frame service, Linux keep-awake request, side-by-side file opens,
    the launcher's game-output relay, game starter and file check, shown-picture watch,
    texture-scaling workers, GE thread, pipeline-prewarm and special-pipeline workers, host worker and preemption timer may
    create a native host thread (docs/ARCHITECTURE.md, "Runtime host-thread audit")."""

    def test_native_thread_creators_are_allowlisted(self):
        pattern = HOST_THREAD_CREATOR_PATTERN
        result = subprocess.run(
            ["git", "grep", "-n", "-I", "-E", pattern, "--", "src/rt", "src/core"],
            cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertIn(result.returncode, (0, 1), result.stderr)
        creators = []
        for line in result.stdout.splitlines():
            path, _line_number, _source = line.split(":", 2)
            if "selftest" not in Path(path).name.lower():
                creators.append(path)
        self.assertEqual(
            creators, ["src/core/nk_adhoc_relay_client.c",  # Win32 DNS worker (#1139)
                       "src/core/nk_adhoc_relay_client.c",  # POSIX DNS worker (#1139)
                       "src/core/nk_platform_posix.c",  # Linux's keep-awake request (#5855)
                       "src/core/nk_platform_posix.c",  # the launcher's output relay (#3750)
                       "src/core/nk_platform_posix.c",  # games end with the launcher (#5756)
                       "src/core/nk_platform_posix.c",  # Android's output pump (#360)
                       "src/core/nk_platform_win32.c",  # the RetroAchievements frame service
                       "src/core/nk_platform_win32.c",  # the launcher's output relay (#3750)
                       "src/core/nk_platform_win32.c",  # side-by-side file opens (#4813, #4820)
                       "src/rt/debug.c",
                       "src/rt/ge_thread.c",  # display lists, behind SR_GE_THREAD (#4276)
                       "src/rt/gpu_sdl3vk/ge_gpu.c",  # pipelines made ahead, nk-prewarm (#2578)
                       "src/rt/gpu_sdl3vk/ge_gpu.c",  # a pipeline for each draw state, nk-special (#4076)
                       "src/rt/gpu_sdl3vk/sdl3vk.c",  # when each picture was shown (#5856)
                       "src/rt/gpu_sdl3vk/tex_scale.c",
                       "src/rt/osk_text_entry.c",
                       "src/rt/sched.c",    # the preemption timer
                       "src/rt/sched.c"],   # the host worker (#2361)
            "native thread creation needs a documented owner and guest-state quiescence rule",
        )
        # nk_platform_win32.c's entries are the creation sites of WIN32_THREAD_SITES, nothing
        # else in that file.
        source = (ROOT / WIN32_PLATFORM_SOURCE).read_text(encoding="utf-8")
        self.assertEqual(win32_thread_creation_problems(source), [])
        # The platform's thread is the launcher's only: its output relay (#3750), the check of
        # its own files (#6172) and the library's search and saving (player_collection.c). The runtime never starts one through it.
        self.assertEqual(thread_start_callers(ROOT), [
            "src/core/nk_launch.c", "src/player/player_collection.c", "src/player/player_state.c"])

    def test_validation_errors_of_every_thread_are_counted(self):
        """The validation layer calls back on the thread that called Vulkan. The prewarm worker
        makes pipelines beside the runtime thread, so a plain counter could lose an error."""
        source = strip_comments((ROOT / "src/rt/gpu_sdl3vk/sdl3vk.c").read_text(encoding="utf-8"))
        self.assertRegex(source, r"static\s+atomic_int\s+s_validation_errors;")
        self.assertIn("atomic_fetch_add(&s_validation_errors, 1)", source)
        self.assertNotRegex(source, r"s_validation_errors\s*(\+\+|\+=)")

    def test_frame_service_allowance_admits_only_its_own_site(self):
        source = (ROOT / WIN32_PLATFORM_SOURCE).read_text(encoding="utf-8")
        site = ("CreateThread(NULL, 0u, guest_memory_channel_service_main, channel, 0u, "
                "NULL);")
        self.assertEqual(source.count(site), 1)
        other = "static DWORD WINAPI other_main(LPVOID p) { (void)p; return 0u; }\n"
        mutants = {
            "a second thread elsewhere in the file": source + "\n" + other +
                "void extra(void) { (void)CreateThread(NULL, 0u, other_main, NULL, 0u, NULL); }\n",
            "a second thread in the same function": source.replace(
                site, site + "\n    (void)CreateThread(NULL, 0u, other_main, NULL, 0u, NULL);"),
            "another routine at the same site": source.replace(
                "guest_memory_channel_service_main, channel", "other_main, channel"),
            "the site moved to another function": source.replace(site, "NULL;").replace(
                "int nk_platform_guest_memory_channel_serving(NkGuestMemoryChannel *channel) {",
                "int nk_platform_guest_memory_channel_serving(NkGuestMemoryChannel *channel) {\n"
                "    (void)" + site),
            "a commented-out site with the thread made elsewhere": source.replace(
                site, "/* " + site + " */ NULL;") + "\nvoid extra(void) { (void)" + site + " }\n",
            "another routine at the relay's site": source.replace(
                "win32_thread_main, thread, 0u", "other_main, thread, 0u"),
            "a second thread beside the relay's": source.replace(
                "thread->handle = CreateThread(",
                "(void)CreateThread(NULL, 0u, other_main, NULL, 0u, NULL);\n"
                "    thread->handle = CreateThread("),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                self.assertNotEqual(mutant, source)
                self.assertTrue(win32_thread_creation_problems(mutant), name)

    def test_file_open_allowance_admits_only_its_own_joined_site(self):
        source = (ROOT / WIN32_PLATFORM_SOURCE).read_text(encoding="utf-8")
        site = "_beginthreadex(NULL, 0u, run_slots_worker, &job, 0u, NULL);"
        join = ("if (started_count) WaitForMultipleObjects((DWORD)started_count, started, TRUE, "
                "INFINITE);")
        self.assertEqual(source.count(site), 1)
        self.assertEqual(source.count(join), 1)
        mutants = {
            "a second thread in the same function": source.replace(
                site, site + "\n        (void)" + site),
            "another routine at the same site": source.replace(
                "run_slots_worker, &job", "other_worker, &job"),
            "threads left running": source.replace(join, ""),
            "a join that can time out": source.replace(join, join.replace("INFINITE", "1000")),
        }
        for name, mutant in mutants.items():
            with self.subTest(mutant=name):
                self.assertNotEqual(mutant, source)
                self.assertTrue(win32_thread_creation_problems(mutant), name)


class HostCallbackEntryAuditTests(unittest.TestCase):
    """Code that another thread runs without the runtime creating one: SDL audio and timer
    callbacks, event watches, OS thread pools, waits, timers and asynchronous work queues.
    Each registration needs a documented owner and the reason a paused guest cannot observe
    it (docs/ARCHITECTURE.md, "Runtime host-thread audit")."""

    PATTERN = (
        r"(^|[^[:alnum:]_])(SDL_SetAudioPostmixCallback|SDL_SetAudioStream(Get|Put)Callback|"
        r"SDL_SetAudioIterationCallbacks|SDL_OpenAudioDeviceStream|SDL_AddTimer(NS)?|"
        r"SDL_AddEventWatch|SDL_SetEventFilter|SDL_AddHintCallback|SDL_Show(Open|Save)FileDialog|"
        r"SDL_ShowOpenFolderDialog|SDL_ShowFileDialogWithProperties|QueueUserWorkItem|"
        r"CreateThreadpool[[:alnum:]_]*|TrySubmitThreadpoolCallback|RegisterWaitForSingleObject|"
        r"CreateTimerQueueTimer|timeSetEvent|SetTimer|SetWaitableTimer(Ex)?|ReadFileEx|WriteFileEx|"
        r"BindIoCompletionCallback|MFPutWorkItem(Ex|2)?|MFScheduleWorkItem|MFCreateAsyncResult|"
        r"BeginGetEvent)[[:space:]]*\("
    )
    ALLOWED = {
        # The SR_AUDIODUMP postmix writer copies the device's mixed output into a host WAV
        # file; it reads no guest memory and writes no state the guest reads.
        ("src/rt/audio_sdl3.c", "SDL_SetAudioPostmixCallback"),
        # Each channel stream reports the device's pulls: the pull size the blocking output
        # queues against and the channel's played-dry flag. It reads the stream's queue depth,
        # no guest memory, and leaves its results in host atomics that the guest's audio
        # calls read on the scheduler thread, as they read the queue depth.
        ("src/rt/audio_sdl3.c", "SDL_SetAudioStreamGetCallback"),
        # The window-hold watch (#4335) acts only on the thread that pumps the window's events,
        # the runtime thread, where it runs inside a pump and no guest thread runs. It reads no
        # guest memory: it marks the pump held and stops the audio device, and the scheduler
        # takes the hold out of the guest timeline when the pump returns, on that same thread.
        # The app's background and foreground events it takes on any thread, into a locked record
        # that the runtime thread's next poll reads (#5929).
        ("src/rt/gpu_sdl3vk/sdl3vk.c", "SDL_AddEventWatch"),
    }

    def _registrations(self):
        result = subprocess.run(
            ["git", "grep", "-n", "-I", "-o", "-E", self.PATTERN, "--", "src/rt", "src/core"],
            cwd=ROOT, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False,
        )
        self.assertIn(result.returncode, (0, 1), result.stderr)
        found = set()
        for line in result.stdout.splitlines():
            path, _line_number, match = line.split(":", 2)
            if "selftest" in Path(path).name.lower():
                continue
            name = re.sub(r"^[^A-Za-z_]+", "", match).split("(")[0].strip()
            found.add((path, name))
        return found

    def test_callback_entries_are_allowlisted(self):
        self.assertEqual(
            self._registrations(), self.ALLOWED,
            "a host callback entry needs a documented owner and guest-state quiescence rule",
        )

    def test_pattern_refuses_each_entry_kind(self):
        refused = (
            "SDL_SetAudioStreamGetCallback(s, f, u);", "SDL_SetAudioStreamPutCallback(s, f, u);",
            "SDL_SetAudioPostmixCallback(d, f, u);", "SDL_OpenAudioDeviceStream(d, &spec, f, u);",
            "SDL_AddTimer(10, f, u);", "SDL_AddTimerNS(10, f, u);", "SDL_AddEventWatch(f, u);",
            "SDL_SetEventFilter(f, u);", "SDL_ShowOpenFileDialog(f, u, w, 0, 0, 0, 0);",
            "QueueUserWorkItem(f, u, 0);", "CreateThreadpoolWork(f, u, 0);",
            "TrySubmitThreadpoolCallback(f, u, 0);", "RegisterWaitForSingleObject(&h, e, f, u, 0, 0);",
            "CreateTimerQueueTimer(&t, 0, f, u, 0, 0, 0);", "timeSetEvent(1, 0, f, 0, 0);",
            "SetTimer(w, 1, 10, f);", "ReadFileEx(h, b, n, &o, f);", "MFPutWorkItem(q, cb, s);",
            "gen->lpVtbl->BeginGetEvent(gen, cb, 0);",
        )
        allowed = ("SDL_GetAudioStreamQueued(s);", "my_SetTimer_helper(1);", "SDL_PauseAudioDevice(d);")
        for text in refused + allowed:
            with self.subTest(text=text):
                matched = re.search(_posix_classes_to_python(self.PATTERN), text) is not None
                self.assertEqual(matched, text in refused)


def _posix_classes_to_python(pattern):
    return pattern.replace("[:alnum:]", "A-Za-z0-9").replace("[:space:]", " \\t")


class PauseRuntimeAssertionTests(unittest.TestCase):
    def test_time_refresh_aborts_inside_the_pause_loop(self):
        binary = sched_selftest_exe(self)
        result = subprocess.run(
            [binary, "--pause-forbidden-vtime"], cwd=ROOT, text=True,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10, check=False,
        )
        self.assertNotEqual(result.returncode, 0, "vtime_refresh unexpectedly ran while paused")
        self.assertIn(
            "sched pause invariant: vtime_refresh ran while the guest was paused",
            result.stdout,
        )



class SchedSelftestExecutionGateTests(unittest.TestCase):
    """`make sched-selftest-one` runs the argv-only modes against the binary it just built."""

    def test_two_runs_share_no_file(self):
        source = (ROOT / "tests/native/sched_selftest.c").read_text(encoding="utf-8")
        self.assertIn("getpid()", function_body(source, "own_file"))
        for name in ("run_guest_lane_child", "test_deadlock_records_the_boot_event",
                     "test_flight_recorder_thread_snapshot"):
            with self.subTest(function=name):
                self.assertIn("own_file(", source.split(f" {name}(", 1)[1].split("\n\n", 1)[0])

    def test_the_selftest_recipe_runs_the_execution_tests_on_its_own_binary(self):
        makefile = read_makefile(ROOT)
        exe = "$(BUILD_DIR)/sched_selftest_$(SCHED_SELFTEST_CONFIG).exe"
        self.assertIn(f"sched-selftest-one: export {SCHED_SELFTEST_EXE_ENV} = {exe}\n", makefile)
        start = makefile.index("\nsched-selftest-one: $(TITLE_CONFIG_TOOL)")
        recipe = makefile[start:makefile.index("\n\n", start)]
        self.assertIn(f"\t{exe}\n", recipe)
        run = '\t"$(PYTHON)" -m unittest ' + " ".join(SCHED_SELFTEST_EXECUTION_TESTS)
        self.assertIn(run, recipe)
        # The binary runs first, so the execution tests see the build that just passed.
        self.assertLess(recipe.index(f"\t{exe}\n"), recipe.index(run))


if __name__ == "__main__":
    unittest.main()
