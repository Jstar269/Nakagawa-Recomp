# SPDX-License-Identifier: GPL-3.0-or-later

from pathlib import Path
import shutil
import subprocess
import sys
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import codegen
import scratch_dir


CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")


class VfpuFallbackTests(unittest.TestCase):
    def test_all_vfpu_control_registers_are_translated(self):
        for sub in (3, 7):  # mfvc / mtvc
            for imm in range(128, 144):
                word=(0x12<<26)|(sub<<21)|(5<<16)|imm
                with self.subTest(sub=sub, imm=imm):
                    effect, _, span = codegen.effect(0x1200 + imm, word)
                    self.assertEqual(span, 0)
                    self.assertNotIn("sr_vfpu_interp", effect)
                    self.assertIn(f"s->vfpuCtrl[{imm - 128}]", effect)

    def test_mfvc_into_zero_is_a_no_op_but_real_gpr_stays_unsupported(self):
        # `mfvc $zero, 255` (0x486000ff) is a compiler VFPU-sync idiom: writes to r0 are
        # discarded, so it must not reach the fail-closed interpreter fallback.
        effect, _, _ = codegen.vfpu_effect(0x08804000, 0x486000FF)
        self.assertNotIn("sr_vfpu_interp", effect)
        self.assertNotIn("s->r[", effect)
        with self.assertRaises(codegen.Unsupported):
            codegen.vfpu_effect(0x08804000, 0x486200FF)  # mfvc $v0, 255

    def test_unknown_vfpu_form_stays_inside_translated_function(self):
        word=(0x34<<26)|(31<<21)|0x8080  # vwbn.q: no measured rule (issue #326)
        line=codegen.normal_line(0x1234,word)
        self.assertIn("s->pc=0x00001234u",line)
        self.assertIn("sr_vfpu_interp(s,0xd3e08080u)",line)
        self.assertIn("SR_VFPU_OTHER",line)
        self.assertIn("VFPU_UNSUPPORTED",line)
        self.assertIn("sr_unimplemented",line)
        self.assertIn("issue=326",line)
        self.assertIn("sr_end",line)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: a host C compiler is required")
    def test_unknown_vfpu_form_stops_before_following_instruction(self):
        word = (0x34 << 26) | (31 << 21) | 0x8080  # vwbn.q: no measured rule
        line = codegen.normal_line(0x1234, word)
        source = f'''#include <stdint.h>
#include <stdio.h>
#define SR_VFPU_OTHER 0
typedef struct CpuState {{ uint32_t pc; uint32_t r[32]; }} CpuState;
static void sr_begin(CpuState *s, uint32_t pc, uint32_t op) {{ (void)s; (void)pc; (void)op; }}
static void sr_end(CpuState *s, uint32_t addr, uint32_t size) {{ (void)s; (void)addr; (void)size; }}
static int sr_vfpu_interp(CpuState *s, uint32_t op) {{ (void)s; return op == 0xd3e08080u ? SR_VFPU_OTHER : 1; }}
static int unsupported;
static void sr_unimplemented(uint32_t pc, const char *reason) {{ (void)pc; (void)reason; unsupported = 1; }}
static void generated(CpuState *s) {{ {line} s->r[0] = 0xdeadbeefu; }}
int main(void) {{ CpuState s = {{0}}; generated(&s); return unsupported == 1 && s.r[0] == 0u ? 0 : 1; }}
'''
        with scratch_dir.TemporaryDirectory(prefix="vfpu_census_fallback_") as tmp:
            root = Path(tmp)
            source_path = root / "fallback.c"
            exe_path = root / ("fallback.exe" if Path(CC).suffix.lower() == ".exe" else "fallback")
            source_path.write_text(source, encoding="ascii", newline="\n")
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", str(source_path), "-o", str(exe_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            ran = subprocess.run([str(exe_path)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_measured_vfpu7_forms_route_to_the_interpreter(self):
        # vrnds.s, vrndi/vrndf1/vrndf2 at .p/.t/.q, vf2h.p/.q and vc2i.s follow the
        # 2026-10-29 PSP-3000 measurement PSP-VFPU-FORMS2-001 (issue #326), implemented
        # once in sr_vfpu_interp. The AOT routes exactly those widths and raises
        # Unsupported for the rest, which still fail closed through the interpreter.
        routed = (0xD0200000, 0xD0210080, 0xD0218000, 0xD0218080, 0xD0220080,
                  0xD0238080, 0xD0320088, 0xD0328088, 0xD0390008)
        for word in routed:
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertIn("s->pc=0x00003400u", body)
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", body)
                self.assertIn("VFPU_UNSUPPORTED", body)
        for word in (0xD0200080, 0xD0320008, 0xD0328008, 0xD0390088):
            with self.subTest(word=f"0x{word:08x}"):
                with self.assertRaises(codegen.Unsupported):
                    codegen.vfpu_effect(0x3400, word)
                line = codegen.normal_line(0x3400, word)
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", line)
                self.assertIn("SR_VFPU_OTHER", line)
                self.assertIn("issue=326", line)
                self.assertIn("return;", line)

    def test_vrndi_single_steps_the_random_unit_directly(self):
        # vrndi.s follows the PSP-HLE-ISSUES-001 step rule (issue #326): the AOT emits it
        # without the interpreter, through the shared sr_vfpu_rnd_step kernel.
        for word, lane in ((0xD0210000, 0), (0xD021006E, 59)):
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertNotIn("sr_vfpu_interp", body)
                self.assertIn(f"s->vi[{lane}]=sr_vfpu_rnd_step(&s->vfpuCtrl[8]);", body)
                for token in ("VFPU_UNSUPPORTED", "issue=326", "sr_unimplemented", "return;"):
                    self.assertIn(token, body)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: a host C compiler is required")
    def test_vrndi_single_under_a_prefix_runs_in_the_interpreter(self):
        # With a pending S, T or D prefix the generated body leaves vrndi.s to sr_vfpu_interp
        # (PSP-VFPU-PREFIX-002) and goes on; if that refuses the word, the run stops with the
        # state untouched, before the next instruction. With identity
        # prefixes it draws once into the destination lane and the next instruction runs.
        line = codegen.normal_line(0x1234, 0xD021006E)
        source = f'''#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct CpuState {{ uint32_t pc; uint32_t r[32]; uint32_t vi[128]; uint32_t vfpuCtrl[16]; }} CpuState;
static void sr_begin(CpuState *s, uint32_t pc, uint32_t op) {{ (void)s; (void)pc; (void)op; }}
static void sr_end(CpuState *s, uint32_t addr, uint32_t size) {{ (void)s; (void)addr; (void)size; }}
static uint32_t sr_vfpu_rnd_step(uint32_t *rcx) {{ rcx[0] += 1u; return 0x5eed1234u; }}
#define SR_VFPU_OTHER 0
static int refuses, unsupported;
static int sr_vfpu_prefixed(CpuState *s, uint32_t op) {{
    if (refuses) return SR_VFPU_OTHER;
    s->vi[59] = op;
    return 1;
}}
static void sr_unimplemented(uint32_t pc, const char *reason) {{ (void)pc; (void)reason; unsupported = 1; }}
static void generated(CpuState *s) {{ {line} s->r[1] = 0xdeadbeefu; }}
static int run(uint32_t sp, uint32_t tp, uint32_t dp, int expect_draw) {{
    CpuState s, before;
    memset(&s, 0, sizeof(s));
    s.vfpuCtrl[0] = sp; s.vfpuCtrl[1] = tp; s.vfpuCtrl[2] = dp; s.vfpuCtrl[8] = 7u;
    before = s;
    unsupported = 0;
    generated(&s);
    if (expect_draw)
        return !unsupported && s.vi[59] == 0x5eed1234u && s.vfpuCtrl[8] == 8u &&
               s.r[1] == 0xdeadbeefu && s.pc == 0u && memcmp(s.vfpuCtrl, before.vfpuCtrl, 8 * sizeof(uint32_t)) == 0;
    if (!refuses)
        return !unsupported && s.vi[59] == 0xd021006eu && s.r[1] == 0xdeadbeefu && s.pc == 0x1234u;
    return unsupported && s.r[1] == 0u && s.pc == 0x1234u && s.vi[59] == 0u &&
           memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) == 0;
}}
int main(void) {{
    int ok = 1;
    for (refuses = 0; refuses < 2; refuses++) {{
        ok &= run(0xe4u, 0xe4u, 0u, 1);
        ok &= run(0xf00e4u, 0xe4u, 0u, 0);
        ok &= run(0xe4u, 0x1bu, 0u, 0);
        ok &= run(0xe4u, 0xe4u, 0x100u, 0);
        ok &= run(0xe4u, 0xe4u, 0x1u, 0);
    }}
    return ok ? 0 : 1;
}}
'''
        with scratch_dir.TemporaryDirectory(prefix="vfpu_vrndi_prefix_") as tmp:
            root = Path(tmp)
            source_path = root / "vrndi.c"
            exe_path = root / ("vrndi.exe" if Path(CC).suffix.lower() == ".exe" else "vrndi")
            source_path.write_text(source, encoding="ascii", newline="\n")
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", str(source_path), "-o", str(exe_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            ran = subprocess.run([str(exe_path)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_vfpu_forms_are_direct_at_their_measured_widths(self):
        # PSP-VFPU-FORMS-001 (issue #326): vh2f.s/.p, vuc2i.s, vsocp.s/.p, vwbn.s and
        # vrndf1.s/vrndf2.s are emitted without the interpreter, through the recomp.h
        # helpers sr_vfpu_interp also calls. Every other width raises Unsupported.
        direct = {
            0xD0330080: ("sr_vread(_s,s,(const uint8_t[]){0,1},2,s->vfpuCtrl[0]);",
                         "_d[3]=sr_vfpu_h2f(_x[1]>>16);",
                         "sr_vwrite(s,(const uint8_t[]){0,1,2,3},_o,4,s->vfpuCtrl[2]);"),  # FF III's vh2f.p
            0xD0330008: ("_d[1]=sr_vfpu_h2f(_x[0]>>16);", "sr_vwrite(s,(const uint8_t[]){32,33},_o,2,"),
            0xD0380100: ("sr_vread(_s,s,(const uint8_t[]){4},1,s->vfpuCtrl[0]);", "_d[3]=sr_vfpu_uc2i(_x[0]>>24);"),
            0xD0456041: ("_x[0]=s->vi[3];", "s->vi[7]=_d[1];"),          # SSP's vsocp.s
            0xD0450088: ("sr_vfpu_socp(_x[1],&_d[2]);", "s->vi[35]=_d[3];"),
            0xD37F0007: ("s->vi[28]=sr_vfpu_wbn(s->vi[0]^(((s->vfpuCtrl[0]>>16)&1u)<<31),127u);",),  # SSP's vwbn.s
            0xD0220000: ("s->vi[0]=sr_vfpu_rndf_step(&s->vfpuCtrl[8],0);",),
            0xD0230000: ("s->vi[0]=sr_vfpu_rndf_step(&s->vfpuCtrl[8],1);",),
        }
        for word, fragments in direct.items():
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertNotIn("sr_vfpu_interp", body)
                for fragment in fragments:
                    self.assertIn(fragment, body)
                # vh2f runs under every prefix; the others leave some to the interpreter.
                for token in ("VFPU_UNSUPPORTED", "issue=326", "sr_unimplemented", "return;"):
                    self.assertEqual(token in body, word >> 16 != 0xD033)
        # The in-place vh2f.p reads both source words before the first write.
        body = codegen.vfpu_effect(0x3400, 0xD0330080)[0]
        self.assertLess(body.index("memcpy(_x,_s,8);"), body.index("sr_vwrite("))
        for word in (0xD0338008, 0xD0338088, 0xD0380088, 0xD0458008, 0xD0458088,
                     0xD37F0088, 0xD3E08080):
            with self.subTest(word=f"0x{word:08x}"):
                with self.assertRaises(codegen.Unsupported):
                    codegen.vfpu_effect(0x3400, word)
                line = codegen.normal_line(0x3400, word)
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", line)
                self.assertIn("issue=326", line)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: a host C compiler is required")
    def test_vfpu_forms_under_a_prefix_run_in_the_interpreter(self):
        # A form whose body models no prefix leaves a pending one to sr_vfpu_interp: here
        # vdet.p. If that refuses the word, the run stops with the state untouched. With
        # identity prefixes the destination lane changes and the next instruction runs.
        line = codegen.normal_line(0x1234, 0x67040080)  # vdet.p S000, C000, C100
        source = f'''#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef struct CpuState {{ uint32_t pc; uint32_t r[32]; union {{ uint32_t vi[128]; float v[128]; }}; uint32_t vfpuCtrl[16]; }} CpuState;
static void sr_begin(CpuState *s, uint32_t pc, uint32_t op) {{ (void)s; (void)pc; (void)op; }}
static void sr_end(CpuState *s, uint32_t addr, uint32_t size) {{ (void)s; (void)addr; (void)size; }}
static float sr_vfpu_det(const float *a, const float *b, int n) {{ return a[0] * b[1] - a[1] * b[0] + (float)(n - 2); }}
#define SR_VFPU_OTHER 0
static int refuses, unsupported;
static int sr_vfpu_prefixed(CpuState *s, uint32_t op) {{
    if (refuses) return SR_VFPU_OTHER;
    s->vi[0] = op;
    return 1;
}}
static void sr_unimplemented(uint32_t pc, const char *reason) {{ (void)pc; (void)reason; unsupported = 1; }}
static void generated(CpuState *s) {{ {line} s->r[1] = 0xdeadbeefu; }}
static int run(uint32_t sp, uint32_t tp, uint32_t dp, int expect_write) {{
    CpuState s, before;
    memset(&s, 0, sizeof(s));
    s.v[0] = 1.0f; s.v[1] = 2.0f; s.v[16] = 3.0f; s.v[17] = 5.0f;
    s.vfpuCtrl[0] = sp; s.vfpuCtrl[1] = tp; s.vfpuCtrl[2] = dp;
    before = s;
    unsupported = 0;
    generated(&s);
    if (expect_write)
        return !unsupported && s.v[0] == -1.0f && s.v[1] == 2.0f && s.r[1] == 0xdeadbeefu &&
               s.pc == 0u && memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) == 0;
    if (!refuses)
        return !unsupported && s.vi[0] == 0x67040080u && s.r[1] == 0xdeadbeefu && s.pc == 0x1234u;
    return unsupported && s.r[1] == 0u && s.pc == 0x1234u &&
           memcmp(s.vi, before.vi, sizeof(s.vi)) == 0 &&
           memcmp(s.vfpuCtrl, before.vfpuCtrl, sizeof(s.vfpuCtrl)) == 0;
}}
int main(void) {{
    int ok = 1;
    for (refuses = 0; refuses < 2; refuses++) {{
        ok &= run(0xe4u, 0xe4u, 0u, 1);
        ok &= run(0xf00e4u, 0xe4u, 0u, 0);
        ok &= run(0xe4u, 0x1bu, 0u, 0);
        ok &= run(0xe4u, 0xe4u, 0x100u, 0);
        ok &= run(0xe4u, 0xe4u, 0x1u, 0);
    }}
    return ok ? 0 : 1;
}}
'''
        with scratch_dir.TemporaryDirectory(prefix="vfpu_forms_prefix_") as tmp:
            root = Path(tmp)
            source_path = root / "forms.c"
            exe_path = root / ("forms.exe" if Path(CC).suffix.lower() == ".exe" else "forms")
            source_path.write_text(source, encoding="ascii", newline="\n")
            compiled = subprocess.run(
                [CC, "-std=c11", "-O0", str(source_path), "-o", str(exe_path)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(compiled.returncode, 0, compiled.stderr)
            ran = subprocess.run([str(exe_path)], capture_output=True, text=True)
            self.assertEqual(ran.returncode, 0, ran.stderr)

    def test_measured_vfpu9_forms_route_to_the_interpreter(self):
        # vsgn, vbfy1, vbfy2 and vt4444 follow the 2026-10-24 PSP-3000 measurement
        # (issue #326), implemented once in sr_vfpu_interp. The AOT routes exactly
        # the widths the interpreter accepts and raises Unsupported for the rest.
        routed = (0xD04A0405, 0xD04A0020, 0xD04A8080, 0xD0420183, 0xD0428080,
                  0xD0438183, 0xD0599090)
        for word in routed:
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertIn("s->pc=0x00003400u", body)
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", body)
                self.assertIn("VFPU_UNSUPPORTED", body)
        for word in (0xD0420000, 0xD0428000, 0xD0430080, 0xD0590080, 0xD0598000):
            with self.subTest(word=f"0x{word:08x}"):
                with self.assertRaises(codegen.Unsupported):
                    codegen.vfpu_effect(0x3400, word)
                line = codegen.normal_line(0x3400, word)
                self.assertIn("issue=326", line)
                self.assertIn("return;", line)

    def test_pspautotests_recorded_forms_translate_at_their_recorded_widths(self):
        # pspautotests e37443a6 tests/cpu/vfpu (recorded on a PSP) holds results for
        # vdet.p/.t/.q, vsbn.s, vuc2i.q, vc2i.q and vt5551.q/vt5650.q. Before this
        # change each word below raised Unsupported and ran as a VFPU_UNSUPPORTED stop.
        # Direct forms route pending prefixes through sr_vfpu_prefixed. The other
        # forms use sr_vfpu_interp even with identity prefixes.
        direct = {
            0x67080480: ("float _s[4]={s->v[16],s->v[17]},_t[4]={s->v[32],s->v[33]};",
                         "sr_vfpu_det(_s,_t,2)", "s->v[0]=_dd[0];"),
            0x67088400: ("sr_vfpu_det(_s,_t,3)",),
            0x67088480: ("sr_vfpu_det(_s,_t,4)",),
            0x61040001: ("s->vi[4]=sr_vfpu_sbn(s->vi[0],s->vi[16]);",),
            0xD0388081: ("sr_vread(_s,s,(const uint8_t[]){0},1,", "_d[0]=sr_vfpu_uc2i(_x[0]>>0);",
                         "sr_vwrite(s,(const uint8_t[]){4,5,6,7},_o,4,"),
        }
        for word, fragments in direct.items():
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertNotIn("sr_vfpu_interp", body)
                self.assertIn(f"sr_vfpu_prefixed(s,0x{word:08x}u)", body)
                for fragment in fragments:
                    self.assertIn(fragment, body)
                for token in ("s->vfpuCtrl[0]!=0xe4u", "s->vfpuCtrl[2]!=0u",
                              "VFPU_UNSUPPORTED", "sr_unimplemented", "return;"):
                    self.assertIn(token, body)
        for word in (0xD0398081, 0xD05A8081, 0xD05B8081):
            with self.subTest(word=f"0x{word:08x}"):
                body, saddr, ssize = codegen.vfpu_effect(0x3400, word)
                self.assertEqual((saddr, ssize), (None, 0))
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", body)
                self.assertIn("VFPU_UNSUPPORTED", body)
        # Unrecorded widths, and .q sources whose register field transposes or offsets
        # the column, stay unsupported and fail closed through the interpreter.
        for word in (0x67080400, 0x61040081, 0x61048081, 0xD0388001, 0xD038C081,
                     0xD0398001, 0xD039A081, 0xD05A0080, 0xD05B8000):
            with self.subTest(word=f"0x{word:08x}"):
                with self.assertRaises(codegen.Unsupported):
                    codegen.vfpu_effect(0x3400, word)
                line = codegen.normal_line(0x3400, word)
                self.assertIn(f"sr_vfpu_interp(s,0x{word:08x}u)", line)
                self.assertIn("issue=326", line)
                self.assertIn("return;", line)

    def test_left_right_quad_ops_always_use_single_step_decoder(self):
        for op in (0x35,0x3d):
            word=(op<<26)|(4<<21)|(7<<16)|2
            line=codegen.normal_line(0x2000,word)
            self.assertIn("s->pc=0x00002000u",line)
            self.assertIn("sr_vfpu_interp(s",line)

    def test_quad_register_bit_is_not_part_of_address_offset(self):
        # Bit zero extends vt from 5 to 6 bits.  It must be masked before sign-extending
        # the immediate, otherwise C code reads base+1 for registers 32..63.
        word=(0x36<<26)|(4<<21)|(1<<16)|1
        effect,_,_=codegen.vfpu_effect(0x3000,word)
        self.assertIn("s->r[4] + 0x00000000u",effect)
        self.assertNotIn("s->r[4] + 0x00000001u",effect)

    def test_quad_write_back_flag_leaves_the_base_register_alone(self):
        # PSP-VFPU-QUADWB-001 (PSP-3000, 2026-11-08, issue #326, probe case vfpu-quad-wb):
        # bit 1 of an
        # aligned lv.q/sv.q, the write-back flag, did not change the base register in any
        # form (offsets 0, +16, +32, -16; four in a row from one base did not drift), and
        # the access used base + offset. The generated code therefore emits the same access
        # as the plain word and never assigns the base register (the register entry is
        # PSP-VFPU-QUADWB-001).
        for op, plain_word in ((0x36, 0xD9400000), (0x3E, 0xF9400000)):
            for offset in (0x0000, 0x0010, 0x0020, 0xFFF0):
                for lle_cpu in (False, True):
                    with self.subTest(op=hex(op), offset=hex(offset), lle_cpu=lle_cpu):
                        plain = plain_word | offset
                        base, _, _ = codegen.vfpu_effect(0x3000, plain, lle_cpu=lle_cpu)
                        wb, _, _ = codegen.vfpu_effect(0x3000, plain | 2, lle_cpu=lle_cpu)
                        # The unaligned fallback names its own word; everything else is equal.
                        self.assertEqual(wb.replace(f"{plain | 2:08x}", "W"), base.replace(f"{plain:08x}", "W"))
                        self.assertNotRegex(wb, r"s->r\[\d+\]\s*=[^=]")
                        self.assertIn("s->r[10] + ", wb)

    def test_mtvc_stores_the_bits_the_psp_keeps(self):
        # VFPU_CC: PSP-VFPU-CCCMOV-001 (PSP-3000, 2026-11-08, issue #326, probe case
        # vfpu-cc-cmov), mtvc then mfvc read back the written value and 0x3f in every cell.
        # S/T/D prefixes: pspautotests e37443a6 tests/cpu/vfpu/prefix_ctrl.expected (recorded
        # on a PSP), 0xffffffff reads back 000fffff, 000fffff, 00000fff. RCX0-7: pspautotests
        # e37443a6 tests/cpu/vfpu/vrnd.expected (recorded on a PSP), 0xffffffff reads back
        # 3f8fffff and 0x12345678 reads 3f845678. Controls 4-7 have no recorded row.
        mtvc = lambda reg, rt=5: (0x12 << 26) | (7 << 21) | (rt << 16) | (128 + reg)
        want = {0: "s->r[5] & 0xfffffu", 1: "s->r[5] & 0xfffffu", 2: "s->r[5] & 0xfffu",
                3: "s->r[5] & 0x3fu"}
        want.update({reg: "s->r[5]" for reg in range(4, 8)})
        want.update({reg: "(s->r[5] & 0xfffffu) | 0x3f800000u" for reg in range(8, 16)})
        for reg, value in want.items():
            with self.subTest(reg=reg):
                effect, _, _ = codegen.vfpu_effect(0x3000, mtvc(reg))
                self.assertEqual(effect, f"s->vfpuCtrl[{reg}] = {value};")
        zero, _, _ = codegen.vfpu_effect(0x3000, mtvc(8, rt=0))
        self.assertEqual(zero, "s->vfpuCtrl[8] = (0u & 0xfffffu) | 0x3f800000u;")

    def test_vrot_overlap_recomputes_cosine_from_written_lane(self):
        # vt/op subfields select vrot; choose vd/vs in one matrix with scalar vs
        # present in the destination vector.
        word=(0x3c<<26)|(7<<23)|(29<<21)|(1<<16)|(0<<8)|0
        effect,_,_=codegen.vfpu_effect(0x4000,word)
        self.assertIn("sr_vfpu_cos(_d[0])",effect)
        self.assertRegex(effect,r"vfpuCtrl\[2\]&~0x[0-9a-f]+u")

    def test_vrexp2_is_exp2_of_the_negated_operand_at_every_width(self):
        # PSP-VFPU-TRANSCENDENTAL-001: a PSP-3000 returned exp2(-x) for vrexp2.s (1.0 for
        # zero, 2.0 for -1.0). Optype 28 of the VV2 group is that instruction, not a negated
        # exp2; vexp2 (optype 20) stays the plain exp2.
        for size in (1, 2, 3, 4):
            lo, hi = (size - 1) & 1, (size - 1) >> 1
            for optype, want in ((28, "sr_vfpu_exp2(-_s[_i])"), (20, "sr_vfpu_exp2(_s[_i])")):
                word = ((0x34 << 26) | (optype << 16) | (0 << 8) | 0x40 | (lo << 7) | (hi << 15))
                with self.subTest(size=size, optype=optype):
                    effect, _, _ = codegen.vfpu_effect(0x4200, word)
                    self.assertIn(want, effect)
                    self.assertNotIn("-sr_vfpu_exp2(", effect)

    def test_vrot_cosine_lane_drops_its_own_d_prefix_fields(self):
        # The D prefix keeps lane i's saturation in bits 2i..2i+1 and its write mask in bit
        # 8+i; the cosine lane drops both (PPSSPP Int_Vrot), so the mask for lane cl is
        # (3 << 2*cl) | (1 << 8+cl), not (3 << cl), which hit lane cl-1's field for cl >= 1.
        for cl in range(4):
            word = ((0x3c << 26) | (7 << 23) | (29 << 21) | (1 << 15) | (1 << 7)
                    | (cl << 16) | (4 << 8) | 0)
            with self.subTest(cosine_lane=cl):
                effect, _, _ = codegen.vfpu_effect(0x4000, word)
                mask = (3 << (2 * cl)) | (1 << (8 + cl))
                self.assertIn(f"s->vfpuCtrl[2]&~0x{mask:x}u", effect)

    @unittest.skipUnless(CC, "TOOLCHAIN_MISSING: a host C compiler is required")
    def test_out_of_range_vfpu_memory_access_stops_by_its_own_name(self):
        # sr_vfpu_interp refuses an lv.q/sv.q/lvl/lvr/svl/svr span outside guest memory with
        # SR_VFPU_ACCESS_REFUSED. The generated fallback stops the run as that access, before
        # the next instruction, and never reports it as a missing encoding on issue #326.
        words = {
            "lv.q": (0x36 << 26) | (4 << 21) | 0x10,
            "sv.q": (0x3E << 26) | (4 << 21) | 0x10,
            "lvl.q": (0x35 << 26) | (4 << 21) | 0x8,
            "svr.q": (0x3D << 26) | (4 << 21) | 0x8 | 2,
        }
        for name, word in words.items():
            line = codegen.normal_line(0x1234, word)
            source = f'''#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define SR_VFPU_OTHER 0
#define SR_VFPU_ACCESS_REFUSED 3
typedef struct CpuState {{ uint32_t pc; uint32_t r[32]; uint32_t vi[128]; }} CpuState;
static void sr_begin(CpuState *s, uint32_t pc, uint32_t op) {{ (void)s; (void)pc; (void)op; }}
static void sr_end(CpuState *s, uint32_t addr, uint32_t size) {{ (void)s; (void)addr; (void)size; }}
static int sr_guest_span_readable(uint32_t a, uint32_t n) {{ (void)a; (void)n; return 0; }}
static int sr_guest_span_writable(uint32_t a, uint32_t n) {{ (void)a; (void)n; return 0; }}
static uint32_t MEM_R32(uint32_t a) {{ (void)a; return 0u; }}
static void MEM_W32_PC(uint32_t a, uint32_t v, uint32_t pc) {{ (void)a; (void)v; (void)pc; }}
static int sr_vfpu_interp(CpuState *s, uint32_t op) {{ (void)s; (void)op; return SR_VFPU_ACCESS_REFUSED; }}
static const char *reason;
static void sr_unimplemented(uint32_t pc, const char *why) {{ (void)pc; reason = why; }}
static void generated(CpuState *s) {{ {line} s->r[0] = 0xdeadbeefu; }}
int main(void) {{
    CpuState s; memset(&s, 0, sizeof s); s.r[4] = 0x7ffffff0u;
    generated(&s);
    return reason && strcmp(reason, "VFPU load or store outside guest memory") == 0 && s.r[0] == 0u ? 0 : 1;
}}
'''
            with self.subTest(form=name):
                with scratch_dir.TemporaryDirectory(prefix="vfpu_refused_fallback_") as tmp:
                    root = Path(tmp)
                    source_path = root / "refused.c"
                    exe_path = root / ("refused.exe" if Path(CC).suffix.lower() == ".exe" else "refused")
                    source_path.write_text(source, encoding="ascii", newline="\n")
                    compiled = subprocess.run(
                        [CC, "-std=c11", "-O0", str(source_path), "-o", str(exe_path)],
                        capture_output=True, text=True)
                    self.assertEqual(compiled.returncode, 0, compiled.stderr)
                    ran = subprocess.run([str(exe_path)], capture_output=True, text=True)
                    self.assertEqual(ran.returncode, 0, ran.stderr)
                    self.assertIn("VFPU_ACCESS_OUT_OF_RANGE: pc=0x00001234", ran.stderr)
                    self.assertNotIn("VFPU_UNSUPPORTED", ran.stderr)

    def test_vrot_overlap_ignores_inactive_lanes(self):
        # A scalar source register 0 must not match a zero-filled inactive
        # lane of a pair destination.
        word=(0x3c<<26)|(1<<7)|(7<<23)|(29<<21)|(1<<16)|(0<<8)|1
        effect,_,_=codegen.vfpu_effect(0x4100,word)
        self.assertNotRegex(effect,r"sr_vfpu_cos\(_d\[[23]\]\)")

    def test_vcrs_rejects_reserved_vector_widths(self):
        base=(0x19<<26)|(5<<23)|(1<<16)|(2<<8)|3
        for width_bits in (0, 1<<7, 1<<14 | 1<<7):
            with self.assertRaises(codegen.Unsupported):
                codegen.vfpu_effect(0x4200,base|width_bits)

    def test_allegrex_wsbw_is_translated(self):
        word=0x7C0A50E0
        effect,_,_=codegen.effect(0x32200254,word)
        self.assertIn("0xFF000000u",effect)
        self.assertIn("s->r[10] =",effect)

    def test_vmmul_accumulates_into_a_local_like_the_interpreter(self):
        # Issue #40: a single chained expression (0.0f+t0+t1+...) compiles to a
        # different addss operand order at -O0 than sr_vfpu_interp's loop, and
        # x86-64 SSE selects the *first* NaN source on NaN+NaN, so the two paths
        # kept different NaN payloads for exotic matrix inputs. The emission must
        # stay one local per output element, each from a single sr_vfpu_sop() call over
        # its terms (issue #326: the PSP's sum of truncated products, in src/rt/recomp.h).
        word=(0x3c<<26)|(0<<23)|(4<<16)|(2<<8)|(1<<15)  # vmmul 3x3, vs=1, vt=0, vd=0
        effect,_,_=codegen.vfpu_effect(0x5000,word)
        self.assertIn("float _m0_0=sr_vfpu_sop((const float[]){s->v[",effect)
        self.assertNotIn("float _m0_0=0.0f;",effect)
        self.assertNotRegex(effect, r"float _m[0-9]_[0-9]=0\.0f\+",
                            "chained vmmul expression reintroduces the NaN payload split")

    def test_vtfm_accumulates_into_a_local_like_the_interpreter(self):
        word=(0x3c<<26)|(1<<23)|(1<<16)|(2<<8)|0  # vtfm3 3-lane, ins=1
        effect,_,_=codegen.vfpu_effect(0x5100,word)
        self.assertIn("float _v0=sr_vfpu_sop((const float[]){s->v[",effect)
        self.assertNotIn("float _v0=0.0f;",effect)
        self.assertNotRegex(effect, r"float _v[0-9]=0\.0f\+",
                            "chained vtfm expression reintroduces the NaN payload split")

    def test_vhdp_accumulates_into_a_local_with_ordered_loop(self):
        # Issue #40: vhdp must not be a chained expression the host compiler can
        # reassociate. Issue #326: it is one sr_vfpu_sop() call over a0..a(n-2) and 1.0.
        word=(0x19<<26)|(4<<23)|(0<<16)|(1<<15)|(0x20<<8)|(0x20)  # vhdp.t 3-lane, vd=0x20, vs=0x20, vt=0x00
        effect,_,_=codegen.vfpu_effect(0x5200,word)
        # sr_vfpu_dot4 sums the four lanes with sr_vfpu_sop; lane 2 of S is the constant 1.
        self.assertRegex(effect, r"float _dd\[1\]=\{sr_vfpu_dot4\(_s,_t,s,\(const uint8_t\[\]\)\{0,4,8\},"
                                 r"sr_vfpu_one_lane\(s->vfpuCtrl\[0\],2\),\(const uint8_t\[\]\)\{0,1,2\},"
                                 r"s->vfpuCtrl\[1\],3\)\};")
        self.assertNotIn("float _d=0.0f;",effect)
        self.assertNotRegex(effect, r"float _d=0\.0f\+",
                            "chained vhdp expression reintroduces the NaN payload split")

    def test_vmscl_reads_the_scalar_once_per_column(self):
        # PSP-VFPU-PREFIX-004. Apply the same order to the Matrix1 alias.
        for word, scalar in ((0xF200A020, 0), (0xF381A020, 4)):
            with self.subTest(word=word):
                effect = codegen.vfpu_effect(0x5300, word)[0]
                self.assertEqual(effect.count(f"float _sc = s->v[{scalar}];"), 3)
                self.assertLess(effect.index("{2,6,10}"), effect.index("{0,4,8}"))
                self.assertEqual(effect.count("_d[0] = sr_vfpu_mul(_s[0], _sc);"), 3)
        # The scalar alone under the destination, then no overlap: one read.
        self.assertEqual(codegen.vfpu_effect(0x5300, 0xF2040084)[0].count("float _sc = s->v[16];"), 2)
        self.assertEqual(codegen.vfpu_effect(0x5300, 0xF2080084)[0].count("float _sc = s->v[32];"), 1)

    def test_vmmul_and_vtfm_write_each_lane_before_they_read_the_next(self):
        # The overlap cells of issue #40: the last lane of every column first, the last column before the others.
        def steps(word):
            effect = codegen.vfpu_effect(0x5300, word)[0]
            return re.findall(r"float (_[mv][0-9_]+)=sr_vfpu_sop\([^;]*\);(?: s->v\[\d+\]=(_[mv][0-9_]+);)?", effect)

        for n, over, apart in ((2, 0xF0080080, 0xF0080084), (3, 0xF008C040, 0xF008C004), (4, 0xF008C0C0, 0xF008C084),
                               (4, 0xF008C088, 0xF008C084)):   # the last one lies over T
            lanes = [f"_m{a}_{b}" for b in reversed(range(n)) for a in reversed(range(n))]
            with self.subTest(form="vmmul", n=n):
                self.assertEqual(steps(over), [(lane, lane) for lane in lanes])
                self.assertEqual(steps(apart), [(lane, "") for lane in sorted(lanes)])
        for form, n, over, apart in (("vtfm2.p", 2, 0xF0880080, 0xF0880084), ("vtfm3.t", 3, 0xF108C040, 0xF108C004),
                                     ("vtfm4.q", 4, 0xF188C0C0, 0xF188C084), ("vhtfm4.q", 4, 0xF1898001, 0xF1848008),
                                     ("vtfm4.q over T", 4, 0xF188C088, 0xF188C084),
                                     ("vhtfm2.p over the constant's column", 2, 0xF09C2101, 0xF09C2104)):
            lanes = [f"_v{i}" for i in range(n)]
            with self.subTest(form=form):
                self.assertEqual(steps(over), [(lane, lane) for lane in reversed(lanes)])
                self.assertEqual(steps(apart), [(lane, "") for lane in lanes])

    def test_vmmov_and_the_last_lane_forms_follow_the_destination(self):
        # PSP-VFPU-PREFIX-004: vmmov a column at a time, vrcp and vdiv a lane at a time, the last one first.
        moved = codegen.vfpu_effect(0x5300, 0xF380A000)[0]
        at = [moved.index(piece) for piece in ("{2,6,10},3", "{8,9,10},_s", "{1,5,9},3", "{4,5,6},_s", "{0,4,8},3", "{0,1,2},_s")]
        self.assertEqual(at, sorted(at))
        self.assertNotIn("s->v[0] = ", moved)
        for form, n, over, apart in (("vrcp.p", 2, 0xD0102180, 0xD0100088), ("vrcp.t", 3, 0xD010A200, 0xD0108008),
                                     ("vrcp.q", 4, 0xD010A380, 0xD0108088), ("vdiv.q over S", 4, 0x6384A380, 0x63818088),
                                     ("vdiv.q over T", 4, 0x63A38480, 0x63818088), ("vsin.q", 4, 0xD012A380, 0xD0128088)):
            with self.subTest(form=form):
                effect = codegen.vfpu_effect(0x5300, over)[0]
                loop = f"for(int _i={n - 1};_i>=0;_i--){{"
                self.assertIn(loop, effect)
                body = effect[effect.index(loop):effect.index("sr_vwrite(") + 10]
                self.assertIn("sr_vread(_s+_i,", body)
                self.assertIn("_d[_i]=", body)
                self.assertNotIn("sr_vfpu_last_lane_read(", effect)
                self.assertIn("sr_vfpu_last_lane_read(", codegen.vfpu_effect(0x5300, apart)[0])

    def test_vcmp_without_a_lane_and_the_exponent_forms(self):
        # PSP-VFPU-PREFIX-004. vcmp leaves VFPU_CC alone when no lane has both operands; .q always has four.
        for word in (0x6C010001, 0x6C010081, 0x6C018001):
            with self.subTest(word=f"0x{word:08x}"):
                self.assertIn("if(_lanes) s->vfpuCtrl[3]=", codegen.vfpu_effect(0x5300, word)[0])
        self.assertNotIn("_lanes", codegen.vfpu_effect(0x5300, 0x6C018081)[0])
        self.assertIn("sr_vfpu_exponent(s,0,16,0);", codegen.vfpu_effect(0x5300, 0xD0360400)[0])  # vsbz.s
        self.assertIn("sr_vfpu_exponent(s,0,16,1);", codegen.vfpu_effect(0x5300, 0xD0370400)[0])  # vlgb.s

    def test_lane_arithmetic_goes_through_the_nan_rule_helpers(self):
        # Issue #326: C leaves the NaN a NaN-producing + - * / returns to the host, and an
        # optimiser may swap the operands of + and *. The generated code and sr_vfpu_interp
        # disagreed on NaN words at -O1/-O2 until every lane operation went through the
        # sr_vfpu_* helpers in src/rt/recomp.h, so no form may emit a bare float operator.
        words = {
            "vadd.q": 0x60048800 | 0x8080, "vsub.t": 0x60848800 | 0x8000, "vdiv.p": 0x63848880,
            "vmul.s": 0x64048800, "vdot.q": 0x64848880 | 0x8000, "vhdp.t": 0x66048800 | 0x8000,
            "vscl.q": 0x65048880 | 0x8000, "vcrs.t": 0x66848800 | 0x8000,
            "vcrsp.t": 0xF2848800 | 0x8000, "vqmul.q": 0xF2848880 | 0x8000,
            "vmmul.t": 0xF0048800 | 0x8000, "vtfm2.t": 0xF0848800 | 0x8000,
            "vmscl.t": 0xF2048800 | 0x8000, "vmscl alias": 0xF3818800 | 0x8000,
        }
        bare = re.compile(r"(\]|_sc|_d|_m\d_\d|_v\d)\s*[-+*/]=?\s*(-?_[st]\[|s->v\[|_sc|1\.0f)")
        for name, word in words.items():
            with self.subTest(form=name, word=f"0x{word:08x}"):
                effect, _, _ = codegen.vfpu_effect(0x5500, word)
                self.assertNotIn("sr_vfpu_interp", effect)
                self.assertIn("sr_vfpu_", effect)
                if name in ("vadd.q", "vsub.t", "vdiv.p", "vmul.s", "vscl.q", "vcrs.t", "vmscl.t", "vmscl alias"):
                    # The PSP-3000 lane rule of the vfpu-basic-arith read (PSP-VFPU-BASICARITH-001, 2026-11-08);
                    # vcrs.t uses the measured vmul rule for each product.
                    self.assertRegex(effect, r"sr_vfpu_(add|sub|mul|div)\(")
                if name == "vcrs.t":
                    self.assertEqual(effect.count("sr_vfpu_mul("), 3)
                if name in ("vdot.q", "vhdp.t"):
                    self.assertIn("sr_vfpu_dot4(", effect)
                if name in ("vcrsp.t", "vqmul.q", "vmmul.t", "vtfm2.t"):
                    self.assertIn("sr_vfpu_sop(", effect)
                self.assertIsNone(bare.search(effect), effect)

    def test_vocp_and_vfim_emit_the_measured_words(self):
        # vocp of a NaN lane is 0x7f800001 (PSP-VFPU-WIDEROPS-001) and vfim.s maps its half as vh2f
        # does (PSP-VFPU-PREFIX-001); viim.s still converts the signed integer at translation time.
        vocp, _, _ = codegen.vfpu_effect(0x5500, 0xD0448088)
        self.assertIn("isnan(_s[_i])?sr_vfpu_from_bits(0x7f800001u):", vocp)
        self.assertNotIn("fabsf", vocp)
        vfim, _, _ = codegen.vfpu_effect(0x5500, 0xDF807C01)
        self.assertIn("uint32_t _bits=sr_vfpu_h2f(0x7c01u);", vfim)
        viim, _, _ = codegen.vfpu_effect(0x5500, 0xDF00FFFF)
        self.assertIn("uint32_t _bits=0xbf800000u;", viim)


class UnverifiedVfpuFormReportTests(unittest.TestCase):
    """#1877: the build lists the unverified VFPU forms a title translated; the runtime prints
    each once at start-up. The patterns come from src/rt/hle_evidence.h (tools/verification_ledger.py)."""

    LV_S_ZERO = (0x32 << 26)                  # lv.s S000, 0($zero): base $zero is unverified
    LV_S_T5 = (0x32 << 26) | (13 << 21)       # lv.s S000, 0($t5): has evidence
    SV_Q_ZERO = (0x3E << 26)                  # sv.q: base $zero is unverified

    def setUp(self):
        codegen.reset_unverified_vfpu_uses()
        self.addCleanup(codegen.stop_collecting_unverified_vfpu_uses)

    def test_the_generated_header_table_parses_and_is_not_empty(self):
        text = (ROOT / "src" / "rt" / "hle_evidence.h").read_text(encoding="utf-8")
        count = int(re.search(r"#define SR_VFPU_UNVERIFIED_FORM_COUNT (\d+)u", text).group(1))
        patterns = codegen.unverified_vfpu_patterns()
        self.assertGreater(count, 0)
        self.assertEqual(len(patterns), count)
        for mask, match, forms in patterns:
            self.assertEqual(match & ~mask, 0)
            self.assertRegex(forms, r"^[A-Za-z0-9./ ]+ \[vfpu-[0-9a-f]{2}-[^\]]+\]$")

    def test_a_translated_unverified_form_is_listed_once_at_its_lowest_address(self):
        codegen.normal_line(0x08804020, self.LV_S_ZERO)
        codegen.normal_line(0x08804010, self.LV_S_ZERO)
        codegen.normal_line(0x08804030, self.LV_S_T5)
        lines = codegen.unverified_vfpu_report_lines()
        self.assertEqual(len(lines), 1)
        self.assertEqual(
            lines[0],
            "    sr_vfpu_report_unverified_uses((const SrVfpuUse[]){ { 0x%08xu, 0x08804010u } }, 1u);"
            % self.LV_S_ZERO,
        )

    def test_two_patterns_are_listed_in_address_order(self):
        codegen.normal_line(0x08804040, self.SV_Q_ZERO)
        codegen.normal_line(0x08804000, self.LV_S_ZERO)
        line = codegen.unverified_vfpu_report_lines()[0]
        self.assertIn("{ 0x%08xu, 0x08804000u }, { 0x%08xu, 0x08804040u } }, 2u);"
                      % (self.LV_S_ZERO, self.SV_Q_ZERO), line)

    def test_nothing_is_collected_outside_a_translation(self):
        codegen.stop_collecting_unverified_vfpu_uses()
        codegen.normal_line(0x08804000, self.LV_S_ZERO)
        self.assertEqual(codegen.unverified_vfpu_report_lines(), [])

    def test_forms_with_evidence_are_not_listed(self):
        codegen.normal_line(0x08804000, self.LV_S_T5)
        codegen.normal_line(0x08804004, 0x24020001)  # addiu v0, zero, 1
        self.assertEqual(codegen.unverified_vfpu_report_lines(), [])

    def test_codegen_registers_the_list_only_for_a_title_that_uses_a_form(self):
        from test_codegen_runtime_modules import TEXT_VADDR, _elf, _text
        import contextlib
        import io
        import tempfile

        def build(words):
            text = bytearray(_text())
            self.assertLessEqual(4 * len(words) + 8, 0x40)  # below SceModuleInfo
            for i, word in enumerate(words + [0x03E00008, 0]):  # then jr ra; nop
                text[4 * i:4 * i + 4] = word.to_bytes(4, "little")
            with tempfile.TemporaryDirectory() as tmp:
                elf = Path(tmp) / "main.elf"
                elf.write_bytes(_elf(bytes(text)))
                out_c = Path(tmp) / "game_recomp.c"
                with contextlib.redirect_stdout(io.StringIO()), \
                        contextlib.redirect_stderr(io.StringIO()) as err:
                    status = codegen.main(["codegen.py", str(elf), str(out_c)])
                self.assertEqual(status, 0, err.getvalue())
                return out_c.read_text(encoding="ascii")

        used = build([self.LV_S_ZERO, self.LV_S_ZERO, self.LV_S_T5])
        self.assertEqual(used.count("sr_vfpu_report_unverified_uses("), 1)
        self.assertIn("{ 0x%08xu, 0x%08xu } }, 1u);" % (self.LV_S_ZERO, TEXT_VADDR), used)
        measured = build([self.LV_S_T5, self.LV_S_T5])
        self.assertNotIn("sr_vfpu_report_unverified_uses", measured)


if __name__ == "__main__":
    unittest.main()
