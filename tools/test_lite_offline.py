# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Run the 3DS offline HLE and recording selection against native Linux libc."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import hle_sources  # noqa: E402

RT = ROOT / "src" / "rt"
# The HLE registry the probe registers through, and the ad-hoc network HLE it refuses.
HLE_REGISTRY = ROOT / hle_sources.defining_file("sr_hle_register")
HLE_NETWORK = ROOT / hle_sources.defining_file("adhoc_online_mode")
# The 3DS contained-delete backend includes <3ds.h>, which a Linux host does not have:
# SR_CD_TEST_FAT selects the same backend over libc, as its own host tests do.
LITE_CFLAGS = ("-std=gnu11", "-O2", "-D__3DS__", "-DSR_LITE_COMPACT_MEMORY", "-DSR_CD_TEST_FAT",
               "-ffunction-sections", "-fdata-sections", f"-I{RT}",
               f"-I{ROOT / 'src/core'}", f"-I{RT / 'atrac3p'}")
PROBE = r"""
#include "videorec.h"

/* The scheduler supplies these to the real controlled-refusal reporter. */
uint32_t sr_last_nid;
uint32_t sched_current_uid(void) { return 0u; }

int main(void) {
    CpuState cpu = {0};
    sr_last_nid = 0x6f92741bu;
    sr_hle_register(sr_last_nid, "sceNetAdhocPdpCreate", h_NetAdhocPdpCreate);
    if (adhoc_online_mode() || h_NetAdhocPdpCreate(&cpu) != 0x80010086u) return 1;
    sr_videorec_set_clock(NULL);
    if (sr_videorec_active()) return 2;
    sr_videorec_guest_flip();
    sr_videorec_vblank(1u, 0u);
    sr_videorec_audio(0, NULL, 0, 0, 0, 0u);
    return sr_videorec_finish_status("exit", 0) ? 3 : 0;
}
"""


@unittest.skipUnless(sys.platform.startswith("linux"), "requires Linux libc")
@unittest.skipUnless(shutil.which("gcc"), "TOOLCHAIN_MISSING: requires GCC")
class TestLiteOffline(unittest.TestCase):
    @unittest.skipUnless(shutil.which("nm"), "requires nm")
    def test_complete_lite_objects_exclude_network_and_process_apis(self):
        forbidden = {"socket", "connect", "getaddrinfo", "freeaddrinfo", "gethostbyname",
                     "bind", "listen", "accept", "send", "recv", "sendto", "recvfrom",
                     "pipe", "fork", "execv", "execvp", "waitpid", "popen", "system"}
        with tempfile.TemporaryDirectory() as temporary:
            tmp = Path(temporary)
            for source in (HLE_NETWORK, RT / "videorec.c"):
                with self.subTest(unit=source.name):
                    obj = tmp / f"{source.stem}.o"
                    subprocess.run(["gcc", *LITE_CFLAGS, "-c", str(source), "-o", str(obj)],
                                   cwd=tmp, check=True, capture_output=True, text=True)
                    symbols = subprocess.check_output(["nm", "-u", str(obj)], text=True)
                    refs = {line.split()[-1] for line in symbols.splitlines() if line.strip()}
                    self.assertFalse(refs & forbidden, refs & forbidden)
                    self.assertFalse(any(ref.startswith(("nk_relay_", "nk_adhoc_relay_", "posix_spawn"))
                                         for ref in refs), refs)

    def test_desktop_opt_ins_leave_lite_offline(self):
        with tempfile.TemporaryDirectory() as temporary:
            tmp = Path(temporary)
            fixture = tmp / "probe.c"
            executable = tmp / "probe"
            fixture.write_text(f'#include "{HLE_NETWORK.as_posix()}"\n{PROBE}', encoding="utf-8")
            subprocess.run([
                "gcc", *LITE_CFLAGS, "-Wl,--gc-sections", str(fixture),
                str(HLE_REGISTRY), str(RT / "videorec.c"), "-lm", "-o", str(executable),
            ], check=True, cwd=tmp, capture_output=True, text=True)
            for requested in (False, True):
                with self.subTest(requested=requested):
                    env = dict(os.environ)
                    for name in ("SR_ADHOC_ENABLED", "SR_ADHOC_SERVER", "SR_VIDEOREC_DIR"):
                        env.pop(name, None)
                    output = tmp / "recording"
                    if requested:
                        env.update(SR_ADHOC_ENABLED="1", SR_ADHOC_SERVER="127.0.0.1",
                                   SR_VIDEOREC_DIR=str(output))
                    run = subprocess.run([str(executable)], cwd=tmp, env=env,
                                         capture_output=True, text=True, timeout=20)
                    self.assertEqual(run.returncode, 0, run.stderr)
                    self.assertIn("sceNetAdhocPdpCreate (NID 0x6f92741b) returned 0x80010086", run.stderr)
                    self.assertEqual(run.stderr.count("LITE_VIDEOREC_UNAVAILABLE"), int(requested))
                    self.assertFalse(output.exists())
