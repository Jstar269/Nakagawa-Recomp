# SPDX-License-Identifier: GPL-3.0-or-later
"""LLE Phase 1 (PR 3) gates: domain mode table and the import-call seam.

Failing-before evidence (spec section 11, PR 3): on the base tree generated
imports call sr_syscall directly, there is no per-domain LLE selection, no
domain_mode.h/.c, no --lle-import-seam flag, no import_stub_text helper, and
the Makefile has no domain-mode-selftest target. Every LLE test below fails
there and passes here; the HLE-default tests pin the default direct-syscall
stub path (no import seam) so the production-smoke, hle-thread, sched,
dispatch, and cosim gates pass unchanged.
"""

import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import codegen
from makefile_text import read_makefile  # noqa: E402
# The link-surface audits are shared with test_cpu_lle.py (same drift class).
from test_cpu_lle import _names_source, makefile_link_recipes, python_link_harnesses  # noqa: E402

GCC = shutil.which("gcc")
SELFTEST = ROOT / "tests" / "native" / "domain_mode_selftest.c"

DOMAIN_H = ROOT / "src" / "rt" / "domain_mode.h"
DOMAIN_C = ROOT / "src" / "rt" / "domain_mode.c"
MAKEFILE = read_makefile(ROOT)


class DefaultStubsUnchangedTests(unittest.TestCase):
    """Default-profile codegen emits the direct sr_syscall stub (no import seam)."""

    DEFAULT_STUB = (
        "void f_00001000(CpuState *s) {  /* import: ThreadManForUser nid 0x27a6b7cd */\n"
        "    sr_begin(s, 0x00001000u, MEM_R32(0x00001000u)); sr_end(s, 0u, 0);\n"
        "    sr_begin(s, 0x00001004u, MEM_R32(0x00001004u));\n"
        "    sr_syscall(s, 0x27a6b7cdu);\n"
        "    sr_end(s, 0u, 0);\n}"
    )

    def test_helper_default_emits_direct_syscall_stub(self):
        self.assertEqual(
            codegen.import_stub_text(0x1000, "ThreadManForUser", 0x27A6B7CD),
            self.DEFAULT_STUB,
        )

    def test_seam_is_off_by_default(self):
        self.assertFalse(codegen.CodegenOptions().lle_import_seam)

    def test_default_stub_has_no_seam_call(self):
        text = codegen.import_stub_text(0x1000, "ThreadManForUser", 0x27A6B7CD)
        self.assertIn("sr_syscall(s, 0x27a6b7cdu);", text)
        self.assertNotIn("sr_import_call", text)

    def test_every_emit_site_routes_through_the_helper(self):
        # Three images carry import stubs: the primary image, each fixed-address
        # extra module, and each runtime-placed module (translated in its own link
        # space). Every one emits its stubs through import_stub_text, and the helper
        # is the only place the sr_syscall stub body is spelled.
        source = (ROOT / "tools" / "codegen.py").read_text(encoding="utf-8")
        self.assertEqual(len(re.findall(r"text = import_stub_text\(", source)), 3)
        self.assertEqual(len(re.findall(r"sr_syscall\(s, 0x\{nid", source)), 1)

    def test_production_fixture_recipes_do_not_opt_into_the_seam(self):
        for target in ("production-smoke:", "cosim-selftest:"):
            recipe = MAKEFILE.split(target, 1)[1].split("\n\n", 1)[0]
            self.assertNotIn("--lle-import-seam", recipe)


class ImportSeamCodegenTests(unittest.TestCase):
    """Seam-enabled stubs honor the domain table with flow propagation."""

    def test_seam_stub_calls_import_call_with_nid_and_stub_pc(self):
        text = codegen.import_stub_text(
            0x1000, "ThreadManForUser", 0x27A6B7CD, lle_import_seam=True)
        self.assertIn("sr_import_call(s, 0x27a6b7cdu, 0x00001000u);", text)
        self.assertNotIn("sr_syscall", text)

    def test_seam_stub_unwinds_on_flow(self):
        text = codegen.import_stub_text(
            0x1000, "ThreadManForUser", 0x27A6B7CD, lle_import_seam=True)
        self.assertIn("if (s->flow_kind != 0u)", text)
        self.assertIn("sr_end(s, 0u, 0); return;", text)
        self.assertTrue(text.rstrip().endswith("sr_end(s, 0u, 0);\n}"))

    def test_module_flag_drives_the_helper_default(self):
        options = codegen.CodegenOptions(lle_import_seam=True)
        text = codegen.import_stub_text(
            0x1000, "ThreadManForUser", 0x27A6B7CD, options=options)
        self.assertIn("sr_import_call(s, 0x27a6b7cdu, 0x00001000u);", text)

    def test_seam_cli_flag_exists(self):
        source = (ROOT / "tools" / "codegen.py").read_text(encoding="utf-8")
        self.assertIn('"--lle-import-seam"', source)
        self.assertIn("enable_lle_import_seam(options)", source)

    def test_seam_flag_also_enables_caller_flow_propagation(self):
        # A fail-closed seam stub returns with flow_kind set; only --lle-cpu
        # output checks flow_kind after direct calls, so the seam implies it.
        options = codegen.CodegenOptions()
        codegen.enable_lle_import_seam(options)
        self.assertTrue(options.lle_import_seam)
        self.assertTrue(options.lle_cpu)


class DomainSourcesTests(unittest.TestCase):
    """Source-owned domain table and seam match spec section 4."""

    def test_header_defines_domains_in_spec_order(self):
        text = DOMAIN_H.read_text(encoding="utf-8")
        for name, value in (("SR_DOMAIN_CPU", 0), ("SR_DOMAIN_BUS", 1),
                            ("SR_DOMAIN_INTC", 2), ("SR_DOMAIN_TIMER", 3),
                            ("SR_DOMAIN_THREADMAN", 4), ("SR_DOMAIN_IO", 5),
                            ("SR_DOMAIN_GE", 6), ("SR_DOMAIN_AUDIO", 7),
                            ("SR_DOMAIN_MEDIA", 8), ("SR_DOMAIN_COUNT", 9)):
            self.assertRegex(text, rf"{name}\s*=?\s*{value}\b")

    def test_header_defines_modes_with_hle_default_first(self):
        text = DOMAIN_H.read_text(encoding="utf-8")
        for name, value in (("SR_MODE_HLE", 0), ("SR_MODE_LLE", 1),
                            ("SR_MODE_COSIM", 2),
                            ("SR_MODE_LLE_FALLBACK_HLE", 3)):
            self.assertRegex(text, rf"{name}\s*=?\s*{value}\b")

    def test_header_declares_spec_apis(self):
        text = DOMAIN_H.read_text(encoding="utf-8")
        for proto in (
                r"sr_domain_mode_set\s*\(",
                r"sr_domain_mode_get\s*\(",
                r"sr_domain_reset_defaults\s*\(",
                r"sr_domain_for_library\s*\(",
                r"sr_domain_bind_nid\s*\(",
                r"sr_import_register_export\s*\(",
                r"sr_import_lookup_export\s*\(",
                r"sr_import_call\s*\("):
            self.assertRegex(text, proto)

    def test_hle_arm_is_exactly_the_existing_handler_path(self):
        text = DOMAIN_C.read_text(encoding="utf-8")
        self.assertIn("return (int)sr_syscall(s, nid);", text)

    def test_lle_arm_dispatches_and_fails_closed(self):
        text = DOMAIN_C.read_text(encoding="utf-8")
        self.assertIn("dispatch_call_try(s, guest_addr, stub_pc)", text)
        self.assertIn("SR_FLOW_FATAL", text)
        self.assertIn("SR_IMPORT_FATAL", text)

    def test_fallback_arm_logs_and_counts(self):
        text = DOMAIN_C.read_text(encoding="utf-8")
        self.assertIn("SR_IMPORT_FALLBACK_HLE", text)
        self.assertIn("s_fallback_count++", text)

    def test_cosim_arm_records_and_runs_both_lanes(self):
        # PR 8 (#2148): the COSIM arm runs the guest export and the HLE
        # handler from one input state and keeps the HLE lane's result.
        text = DOMAIN_C.read_text(encoding="utf-8")
        self.assertIn("s_cosim_count++", text)
        self.assertIn("return sr_import_call_cosim(s, nid, stub_pc);", text)
        body = text.split("static int sr_import_call_cosim(", 1)[1]
        body = body.split("\nint sr_import_call(", 1)[0]
        guest = body.index("rc = sr_import_call_guest(s, nid, stub_pc, 1);")
        restore = body.index("*s = input;")
        hle = body.index("ret = sr_syscall(s, nid);")
        self.assertLess(guest, restore)
        self.assertLess(restore, hle)
        for marker in ("SR_COSIM_DIFF:", "SR_COSIM_NOT_COMPARED:", "SR_COSIM_MATCH:"):
            self.assertIn(marker, text)

    def test_cosim_guest_lane_refuses_nested_imports(self):
        # An import reached from the guest lane would apply a host effect the
        # HLE lane applies again; the seam refuses it before any mode lookup.
        # The refusal is recomp.c's, shared with the late-import bridge (#2201).
        text = DOMAIN_C.read_text(encoding="utf-8")
        seam = text.split("\nint sr_import_call(", 1)[1]
        refuse = seam.index("if (sr_guest_lane_refuse_import(s, nid)) {")
        lookup = seam.index("domain = sr_domain_lookup_nid(nid);")
        self.assertLess(refuse, lookup)
        self.assertNotIn("sr_syscall", seam[refuse:lookup])
        recomp = (DOMAIN_C.parent / "recomp.c").read_text(encoding="utf-8")
        late = recomp.split("if (late == SR_HLE_LATE_BUILTIN) {", 1)[1]
        self.assertLess(late.index("if (sr_guest_lane_refuse_import(s, target))"),
                        late.index("sr_hle_call(s, target);"),
                        "the late-import bridge refuses the guest lane before any handler runs")

    def test_header_declares_the_cosim_result_api(self):
        text = DOMAIN_H.read_text(encoding="utf-8")
        for proto in (r"sr_domain_cosim_match_count\s*\(",
                      r"sr_domain_cosim_diff_count\s*\(",
                      r"sr_domain_cosim_not_compared_count\s*\(",
                      r"sr_domain_cosim_last_result\s*\(",
                      r"sr_domain_cosim_set_dead_stack\s*\(",
                      r"SR_COSIM_REASON_NESTED_IMPORT",
                      r"SR_COSIM_REASON_UNPAIRED"):
            self.assertRegex(text, proto)

    def test_cosim_keeps_the_vram_contract(self):
        # Review S2 on #2171: the snapshot reads back what the renderer holds,
        # and a rolled-back VRAM page is bracketed by write prepare and commit.
        text = DOMAIN_C.read_text(encoding="utf-8")
        snap = text.split("static int sr_cosim_snapshot_take(", 1)[1].split("\n}\n", 1)[0]
        self.assertLess(snap.index("sr_cosim_vram_current();"), snap.index("memcpy("))
        self.assertIn("sr_guest_vram_read_prepare_bytes(SR_COSIM_VRAM_BASE, SR_COSIM_VRAM_SIZE)", text)
        cap = text.split("static int sr_cosim_capture_guest_and_restore(", 1)[1].split("\n}\n", 1)[0]
        prepare = cap.index("sr_guest_vram_write_prepare_bytes(phys, SR_COSIM_PAGE);")
        copy = cap.index("memcpy(live, before, SR_COSIM_PAGE);")
        commit = cap.index("sr_guest_vram_write_commit_bytes(phys, SR_COSIM_PAGE);")
        self.assertLess(prepare, copy)
        self.assertLess(copy, commit)

    def test_cosim_does_not_compare_an_unfinished_hle_lane(self):
        # Review N2 on #2171: a pending flow after the HLE lane is NOT_COMPARED.
        text = DOMAIN_C.read_text(encoding="utf-8")
        body = text.split("static int sr_import_call_cosim(", 1)[1].split("\nint sr_import_call(", 1)[0]
        check = body.index("sr_cosim_not_compared(SR_COSIM_REASON_HLE_FLOW);")
        self.assertLess(body.index("ret = sr_syscall(s, nid);"), check)
        self.assertLess(check, body.index("sr_cosim_compare_memory("))
        self.assertIn("SR_COSIM_REASON_HLE_FLOW", DOMAIN_H.read_text(encoding="utf-8"))

    def test_selftest_covers_the_dual_run(self):
        selftest = ROOT / "tests" / "native" / "domain_mode_selftest.c"
        self.assertIn("test_cosim_dual_run();", selftest.read_text(encoding="utf-8"))

    def test_library_table_covers_the_preflight_mapping(self):
        text = DOMAIN_C.read_text(encoding="utf-8")
        for library in ("ThreadManForUser", "ThreadManForKernel",
                        "IoFileMgrForUser", "IoFileMgrForKernel",
                        "sceGe_user", "sceAudio", "sceSasCore", "sceAtrac3plus",
                        "sceMpeg", "sceVideocodec", "InterruptManager",
                        "sceSysTimer", "SysTimerForKernel", "scePsmf"):
            self.assertIn(library, text)

    def test_recomp_header_shares_the_seam_declaration(self):
        text = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        self.assertIn('#include "domain_mode.h"', text)


def uncontrolled_matches(text: str) -> list[str]:
    """The functions of a C file that accept a COSIM MATCH without the wrong-result controls.

    Only ``cosim_expect_match`` may accept one, and only while it also requires a wrong return
    value and a wrong store to be reported and prints that they were (#3911). A function accepts one
    when it names the MATCH outcome or the empty difference kind, tests for "not a DIFF", or reads a
    counter other than to require no match or a stated number of differences.
    """
    accepts = re.compile(r"\bSR_COSIM_OUTCOME_MATCH\b|\bSR_COSIM_DIFF_NONE\b"
                         r"|!=\s*SR_COSIM_OUTCOME_DIFF\b|\bSR_COSIM_OUTCOME_DIFF\s*!="
                         r"|\bsr_domain_cosim_match_count\(\)\s*(?!==\s*0u?\b)\S"
                         r"|\bsr_domain_cosim_diff_count\(\)\s*(?!==\s*[1-9])\S")
    controls = ("SR_COSIM_DIFF_V0", "SR_COSIM_DIFF_MEMORY", "cosim control %s: wrong return value caught")
    found = []
    for function in re.finditer(r"(?ms)^\w[\w \t*]*?\b(\w+)\([^;{}]*\)\s*\{\n(.*?)^\}", text):
        name, body = function.groups()
        if accepts.search(body) and not (
                name == "cosim_expect_match" and all(control in body for control in controls)):
            found.append(name)
    return found


class CosimControlTests(unittest.TestCase):
    """Every HLE-against-guest comparison proves that it can fail (#3911)."""

    def test_every_accepted_match_runs_the_wrong_result_controls(self):
        users = []
        for folder in ("src", "tests"):
            for path in sorted((ROOT / folder).rglob("*")):
                if path.suffix not in (".c", ".h", ".inc", ".cpp") or path in (DOMAIN_C, DOMAIN_H):
                    continue
                text = path.read_text(encoding="utf-8", errors="replace")
                if re.search(r"\bSR_COSIM_(?:OUTCOME|DIFF)_|\bSrCosimResult\b|\bsr_domain_cosim_", text):
                    users.append(path)
                    self.assertEqual(uncontrolled_matches(text), [], path.name)
        self.assertEqual(users, [SELFTEST, SELFTEST.with_name("hle_thread_selftest.c")])

    def test_the_lint_refuses_a_match_without_controls(self):
        text = SELFTEST.read_text(encoding="utf-8")
        anchor = "    sr_domain_cosim_release();\n}\n"
        self.assertEqual(text.count(anchor), 1)
        for condition in ("r.outcome == SR_COSIM_OUTCOME_MATCH", "SR_COSIM_OUTCOME_MATCH == r.outcome",
                          "r.outcome != SR_COSIM_OUTCOME_DIFF", "SR_COSIM_OUTCOME_DIFF != r.outcome",
                          "r.first_kind == SR_COSIM_DIFF_NONE && r.diff_bytes == 0u",
                          "sr_domain_cosim_match_count() == 1u", "1u == sr_domain_cosim_match_count()",
                          "sr_domain_cosim_diff_count() == 0u", "!sr_domain_cosim_diff_count()"):
            with self.subTest(condition=condition):
                added = f"    CHECK({condition}, \"new case\");\n"
                self.assertEqual(uncontrolled_matches(text.replace(anchor, added + anchor)), ["test_cosim_dual_run"])
        self.assertEqual(uncontrolled_matches(text.replace("SR_COSIM_DIFF_MEMORY", "SR_COSIM_DIFF_V0")),
                         ["cosim_expect_match"])

    @unittest.skipUnless(GCC, "TOOLCHAIN_MISSING: gcc is required to run the comparator's mutants")
    def test_a_comparator_that_misses_a_difference_fails_the_controls(self):
        assert GCC is not None
        source = DOMAIN_C.read_text(encoding="utf-8")
        mutants = {
            "return value": ("if (guest.r[2] != ret) {", "if (0) {", "a wrong return value is not reported"),
            "store": ("    sr_cosim_compare_memory(SR_PHYS(input.r[29]));\n", "", "a wrong store is not reported"),
        }
        units = [ROOT / "src" / "rt" / f"{name}.c" for name in (
            "sr_coro", "flight_recorder", "guest_interp", "stale_code", "vfpu_tables", "title_config", "perf")]
        with tempfile.TemporaryDirectory(prefix="cosim_controls_") as tmp:
            work = Path(tmp)
            subprocess.run([sys.executable, str(ROOT / "tools" / "title_runtime_config.py"),
                            "--output", str(work / "sr_title_config.h")], check=True, capture_output=True)

            def run(name: str, text: str) -> subprocess.CompletedProcess[str]:
                folder = work / name.replace(" ", "_")
                folder.mkdir()
                (folder / "domain_mode.c").write_text(text, encoding="utf-8")
                exe = folder / "selftest.exe"
                built = subprocess.run(
                    [GCC, "-std=gnu11", "-w", "-I", str(folder), "-I", str(work), "-I", str(ROOT / "src" / "rt"),
                     "-o", str(exe), str(SELFTEST), *map(str, units), "-lm"], capture_output=True, text=True)
                self.assertEqual(built.returncode, 0, built.stderr)
                return subprocess.run([str(exe)], capture_output=True, text=True, cwd=folder)

            clean = run("unchanged", source)
            self.assertEqual(clean.returncode, 0, clean.stderr)
            cases = SELFTEST.read_text(encoding="utf-8").count("= cosim_expect_match(")
            self.assertEqual(clean.stdout.count("wrong return value caught, wrong store caught"), cases)
            for name, (old, new, reported) in mutants.items():
                with self.subTest(mutant=name):
                    self.assertEqual(source.count(old), 1)
                    broken = run(name, source.replace(old, new))
                    self.assertEqual(broken.returncode, 1, broken.stderr)
                    self.assertEqual(broken.stderr.count(reported), cases, broken.stderr)


class MakefileWiringTests(unittest.TestCase):
    """The new selftest is wired like the existing native selftests."""

    def test_domain_mode_selftest_target_exists(self):
        self.assertIn("domain-mode-selftest:", MAKEFILE)
        recipe = MAKEFILE.split("domain-mode-selftest:", 1)[1].split("\n\n", 1)[0]
        self.assertIn("tests/native/domain_mode_selftest.c", recipe)
        self.assertIn("src/rt/guest_interp.c", recipe)
        self.assertIn("$(BUILD_DIR)/domain_mode_selftest.exe", recipe)

    def test_domain_mode_selftest_is_phony(self):
        block = re.search(r"(?ms)^PUBLIC_TARGETS := \\\n(.*?)(?=^INTERNAL_TARGETS :=)", MAKEFILE)
        self.assertIsNotNone(block)
        self.assertIn("domain-mode-selftest", block.group(1).split())
        self.assertIn(".PHONY: $(PUBLIC_TARGETS) $(INTERNAL_TARGETS)", MAKEFILE)

    def test_runtime_source_lists_carry_domain_mode(self):
        for var in ("RT_SRCS", "PORTABLE_CORE_SRCS"):
            block = re.search(rf"^{var}\s*:?=\s*(.*?)(?=\n\S|\Z)",
                              MAKEFILE, re.MULTILINE | re.DOTALL)
            self.assertIsNotNone(block, var)
            self.assertIn("src/rt/domain_mode.c", block.group(1))

    def test_every_guest_interp_link_also_links_domain_mode(self):
        recipes = makefile_link_recipes(MAKEFILE, "src/rt/guest_interp.c")
        commands = " ".join(command for _number, command, _linked in recipes)
        for output in ("domain_mode_selftest.exe", "heap_selftest.exe", "nkstate_selftest.exe",
                       "hle_thread_selftest.exe", "snapshot_runner.exe"):
            self.assertIn(output, commands)
        offenders = [f"inlined Makefile line {number}: {command[:160]}"
                     for number, command, linked in recipes
                     if "src/rt/domain_mode.c" not in linked]
        self.assertEqual(offenders, [])

    def test_every_python_harness_link_also_links_domain_mode(self):
        # Same drift class as the cpu_lle audit in test_cpu_lle.py: tools/*.py
        # inline gcc commands that link guest_interp.c must also link
        # domain_mode.c. Only string constants count as operands, so prose
        # mentions in docstrings are not mistaken for link surfaces.
        harnesses = python_link_harnesses("guest_interp.c")
        for known in ("codegen_gate.py", "test_dispatch_call_boundary.py",
                      "test_native_gate_stub_link.py"):
            self.assertIn(known, harnesses)
        offenders = [name for name, constants in harnesses.items()
                     if not _names_source(constants, "domain_mode.c")]
        self.assertEqual(offenders, [])

class ImportStubTraceTests(unittest.TestCase):
    """Import stubs begin and end trace steps for both of their guest words."""

    def test_default_and_seam_stubs_emit_sr_begin_for_both_stub_words(self):
        for seam in (False, True):
            with self.subTest(lle_import_seam=seam):
                text = codegen.import_stub_text(
                    0x1000, "ThreadManForUser", 0x27A6B7CD, lle_import_seam=seam)
                first = "    sr_begin(s, 0x00001000u, MEM_R32(0x00001000u)); sr_end(s, 0u, 0);\n"
                second = "    sr_begin(s, 0x00001004u, MEM_R32(0x00001004u));\n"
                call = "sr_import_call(" if seam else "sr_syscall("
                self.assertIn(first, text)
                self.assertIn(second, text)
                self.assertLess(text.index(first), text.index(second))
                self.assertLess(text.index(second), text.index(call))

    def test_relocatable_stub_uses_address_space_for_both_stub_words(self):
        class RelocModel:
            relocatable = True

            def site(self, _address):
                return None

        previous = codegen.ADDRESS_SPACE
        self.addCleanup(setattr, codegen, "ADDRESS_SPACE", previous)
        codegen.ADDRESS_SPACE = codegen.AddressSpace(
            base_symbol="sr_m0_base", prefix="m0", relocations=RelocModel())
        text = codegen.import_stub_text(0x1000, "ThreadManForUser", 0x27A6B7CD)
        self.assertIn(
            "sr_begin(s, (sr_m0_base + 0x00001000u), MEM_R32((sr_m0_base + 0x00001000u))); sr_end(s, 0u, 0);",
            text,
        )
        self.assertIn(
            "sr_begin(s, (sr_m0_base + 0x00001004u), MEM_R32((sr_m0_base + 0x00001004u)));",
            text,
        )

    def test_null_page_guard_reads_stub_words_with_sr_r32(self):
        options = codegen.CodegenOptions(null_page_guard=True)
        text = codegen.import_stub_text(
            0x1000, "ThreadManForUser", 0x27A6B7CD, options=options)
        self.assertIn("sr_begin(s, 0x00001000u, sr_r32(0x00001000u)); sr_end(s, 0u, 0);", text)
        self.assertIn("sr_begin(s, 0x00001004u, sr_r32(0x00001004u));", text)
        self.assertNotIn("MEM_R32", text)

    def test_trace_attributes_import_syscall_to_stub_pc_and_traces_delay_slot_once(self):
        gcc = shutil.which("gcc")
        if gcc is None:
            self.skipTest("TOOLCHAIN_MISSING: gcc not on PATH to build the import-stub trace harness")
        stub_pc = 0x08802000
        stub_c = codegen.import_stub_text(stub_pc, "ThreadManForUser", 0x27A6B7CD)
        harness = f"""
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct CpuState {{
    uint32_t r[32];
    uint32_t flow_kind;
}} CpuState;

static uint32_t s_r[32];
static uint32_t s_pc, s_op;

static inline uint32_t MEM_R32(uint32_t addr) {{
    if (addr == 0x{stub_pc:08x}u) return 0x03e00008u; /* jr ra */
    if (addr == 0x{stub_pc + 4:08x}u) return 0x0008000cu; /* syscall 0x2000 */
    return 0u;
}}

static void sr_begin(CpuState *s, uint32_t pc, uint32_t op) {{
    memcpy(s_r, s->r, sizeof(s_r));
    s_pc = pc;
    s_op = op;
}}

static void sr_end(CpuState *s, uint32_t mem_addr, int mem_size) {{
    (void)mem_addr;
    (void)mem_size;
    printf("pc=0x%08x op=0x%08x", s_pc, s_op);
    for (int i = 1; i < 32; i++) {{
        if (s_r[i] != s->r[i]) printf(" r%d=0x%08x", i, s->r[i]);
    }}
    putchar('\\n');
}}

static void sr_syscall(CpuState *s, uint32_t nid) {{
    (void)nid;
    s->r[2] = 0x00001234u;
}}

{stub_c}

int main(void) {{
    CpuState st;
    memset(&st, 0, sizeof(st));
    /* Caller jal + delay slot addiu a0, zero, 7, then the generated import stub. */
    sr_begin(&st, 0x08801000u, 0x0e200800u); st.r[31] = 0x08801008u; sr_end(&st, 0u, 0);
    sr_begin(&st, 0x08801004u, 0x24040007u); st.r[4] = 0x00000007u; sr_end(&st, 0u, 0);
    f_{stub_pc:08x}(&st);
    return 0;
}}
"""
        with tempfile.TemporaryDirectory(prefix="import_stub_trace_") as tmp:
            src = Path(tmp) / "trace_test.c"
            exe = Path(tmp) / "trace_test"
            src.write_text(harness, encoding="ascii")
            comp = subprocess.run(
                [gcc, "-std=c11", "-Wall", "-Wextra", "-Werror", str(src), "-o", str(exe)],
                capture_output=True, text=True, check=False,
            )
            self.assertEqual(comp.returncode, 0, comp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, check=False)
            self.assertEqual(run.returncode, 0, run.stderr)
            lines = run.stdout.strip().splitlines()
            self.assertEqual(lines, [
                "pc=0x08801000 op=0x0e200800 r31=0x08801008",
                "pc=0x08801004 op=0x24040007 r4=0x00000007",
                "pc=0x08802000 op=0x03e00008",
                "pc=0x08802004 op=0x0008000c r2=0x00001234",
            ])


if __name__ == "__main__":
    unittest.main()
