# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Nakagawa Lite's build-time settings (#3492): a Lite runtime fixes an Authentic launch.

A Lite build (``make LITE_PROFILE=1``, ``SR_LITE_PROFILE``) is one game with no launcher to
export its settings. ``ace_lite_profile_apply`` (``src/rt/ace.c``) sets each variable the
player's launcher exports for an Authentic launch at native resolution, before the runtime reads
any, and names each one the environment had set otherwise.

The harness links ``ace.c`` alone, as ``make ace-selftest`` does, starts from an environment that
asks for an Enhanced run at 4x with a retired part switch and a private texture-pack folder, and
checks that the profile leaves an Authentic run that starts: Ace stays off, the retired switch no
longer stops the run, and no inherited value reaches the log. Text checks hold every variable the
launcher writes to the table or to a named list of those a Lite build leaves alone, keep the table in
step with the launcher's values and the retired-switch list, and keep the call ahead of every reader
in the runtime's main.
"""

from pathlib import Path
import os
import re
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parent.parent
RT = ROOT / "src" / "rt"
ACE_C = RT / "ace.c"
DRIVER_C = RT / "driver.c"
LAUNCH_C = ROOT / "src" / "core" / "nk_launch.c"
PLATFORM_H = LAUNCH_C.with_name("nk_platform.h")
CC = shutil.which("gcc") or shutil.which("cc") or shutil.which("clang")
MAKE = shutil.which("mingw32-make") or shutil.which("make")

# The table, as ace.c fixes it: name -> value ("" is exported empty).
FIXED = {
    "SR_ACE": "off",
    "SR_ACE_LOAD_AUTO": "0",
    "SR_ACE_REPORT": "",
    "SR_EXPERIMENTAL_60HZ": "0",
    "SR_PRESENT_UPSCALE": "off",
    "SR_MOVIE_UPSCALE": "off",
    "SR_HDR": "off",
    "SR_LOW_LATENCY": "off",
    "SR_GPU_GE": "1",
    "SR_GPU_SCALE": "",
    "SR_RESOLUTION_SCALE": "1",
    "SR_FPS_CAP": "native",
    "SR_NOVBPACE": "",
    "SR_MUSIC_DUMP": "",
    "SR_MUSIC_PACK": "",
    "SR_TEX_DUMP": "",
    "SR_TEX_REPLACE": "",
    "SR_GLYPHS": "",
    "SR_TEX_SCALE": "",
    "SR_SMART_2D": "",
    "SR_ADHOC_ENABLED": "0",
    "SR_CHEATS": "0",
    "SR_MODS": "",
    "SR_DEVELOPER_MODE": "0",
}

# What the launcher writes for an Authentic launch with these settings off
# (src/core/nk_launch.c). A change there must be considered here.
LAUNCHER_AUTHENTIC_EXPORTS = (
    "SR_PRESENT_UPSCALE=off",
    "SR_MOVIE_UPSCALE=off",
    "SR_HDR=off",
    "SR_LOW_LATENCY=off",
    "SR_ACE_LOAD_AUTO=0",
    "SR_EXPERIMENTAL_60HZ=0",
    "SR_DEVELOPER_MODE=0",
    "SR_CHEATS=0",
    "SR_TEX_DUMP=",
    "SR_GLYPHS=",
    "SR_TEX_SCALE=",
    "SR_SMART_2D=",
)

# Every SR_* name and the Android panel size the launcher writes into the child's environment, with a value or bare (which
# removes it), is either fixed by the table or named here with why a Lite build leaves it alone.
# A name the launcher starts to write fails test_every_launcher_variable_is_fixed_or_left_alone.
LEFT_ALONE = {
    # How this host shows and sounds the game, not how it plays: the player's own choices.
    "host preferences": ("SR_CONFIRM_BUTTON", "SR_FULLSCREEN", "SR_LAUNCHER_DISPLAY_BOUNDS", "SR_MASTER_VOLUME",
                         "SR_HIGH_CONTRAST_FOCUS", "SR_PAUSE_IN_BACKGROUND", "SR_PRESENT_SCALING", "SR_REDUCE_MOTION",
                         "SR_VSYNC"),
    # What a PSP's owner sets on the console itself.
    "console settings": ("SR_GAME_LANGUAGE", "SR_HOST_TIME_ZONE", "SR_NICKNAME"),
    # Inert while the table fixes SR_ADHOC_ENABLED=0 and SR_CHEATS=0.
    "online-play and cheat details": ("SR_ADHOC_BUILD", "SR_ADHOC_CROSS_PLAY", "SR_ADHOC_NAME_MARK",
                                      "SR_ADHOC_OFF_FILE", "SR_ADHOC_PORT_OFFSET",
                                      "SR_ADHOC_ROOM_TAG", "SR_ADHOC_SERVER",
                                      "SR_CHEATS_CHOICES", "SR_CHEATS_FILE",
                                      "SR_LOCAL_PLAY_HOST", "SR_OFFLINE_FILE"),
    "unused while SR_MODS is empty": ("SR_MODS_DIR",),
    # Neither setting is read while the table fixes SR_ACE=off.
    "play mode details": ("SR_FAST_FORWARD_SPEED", "SR_MOVIE_CAPTIONS"),
    # The game a Lite build is, and the folders and files it runs from and writes to.
    "the game and its paths": ("SR_BOOT_EVENT_FILE", "SR_BOOT_PATH", "SR_CODE_CAPTURE", "SR_DATAROOT",
                               "SR_DISC_DIGEST", "SR_DISC_ID", "SR_FONTDIR", "SR_FSDIR", "SR_GAME_TITLE",
                               "SR_LOOSE_CONTENT_ROOTS", "SR_MEMSTICK", "SR_MISS_SEEDS", "SR_MODULE_DIR",
                               "SR_SAVES_CLAIMS", "SR_UI_ROOT", "SR_USER_DATA_ROOT"),
    # Routes only a launcher has: the benchmark's logging, headless acceptance, the player's
    # guest-memory channel (a name no player serves is refused by name, gui.c), whether it keeps
    # the pause menu's render scale (it only picks the row's words), and the stop when no window
    # opens for a game the player started (#5083).
    "launcher-only routes": ("NK_ANDROID_STATUS", "SR_DEBUG", "SR_GUEST_MEMORY_CHANNEL",
                             "SR_HEADLESS_ACCEPT_PRESENTED_FRAMES",
                             "SR_RENDER_SCALE_NOT_KEPT", "SR_VIDEO", "SR_WINDOW_REQUIRED"),
    # One session a person asks to record (#4969), and the other recording modes it clears.
    "session recording": ("SR_DETERMINISTIC_CLOCK", "SR_LOADSTATE", "SR_RECORD", "SR_RECORD_PLAYED",
                          "SR_REPLAY", "SR_REPLAY_CHECKPOINT_EVERY", "SR_SAVESTATE_AT", "SR_SAVESTATE_DIR"),
}

# Fixed although the launcher never writes it: the runtime reads SR_GPU_SCALE before
# SR_RESOLUTION_SCALE, so an inherited one would undo native resolution.
FIXED_BEYOND_LAUNCHER = ("SR_GPU_SCALE",)

# A "NAME=..." literal or format names an export; a bare "NAME" written into envp removes it.
EXPORT_RE = re.compile(r'"(SR_[A-Z0-9_]+|NK_ANDROID_STATUS)=')
ENVP_WRITE_RE = re.compile(r"\benvp\[env_count\+\+\]\s*=([^;]*);")
BARE_NAME_RE = re.compile(r'"(SR_[A-Z0-9_]+)"')

# An inherited environment that asks for everything a Lite build refuses.
INHERITED = {
    "SR_ACE": "v1;tier=enhanced;af=16;text=on;readout=off;notice=on;wide=off;smooth=x2;sas=off;tess=off;twin=off",
    "SR_RESOLUTION_SCALE": "4",
    "SR_GPU_SCALE": "2",
    "SR_GPU_GE": "0",
    "SR_MUSIC_DUMP": "1",
    "SR_MUSIC_PACK": "1",
    "SR_GLYPHS": "on",
    "SR_TEX_REPLACE": "texture-packs/a-synthetic-pack",
    "SR_FPS_CAP": "60",
    "SR_NOVBPACE": "1",
    "SR_PRESENT_UPSCALE": "fsr1",
    "SR_CHEATS": "1",
    "SR_MODS": "text",
    "SR_ADHOC_ENABLED": "1",
}

HARNESS = r'''
#include "ace.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc > 1 && strcmp(argv[1], "--table") == 0) {
        for (size_t i = 0; i < ace_lite_fixed_count(); i++)
            printf("FIXED %s=%s\n", ace_lite_fixed_name(i), ace_lite_fixed_value(i));
        for (size_t i = 0; i < ace_retired_env_count(); i++) printf("RETIRED %s\n", ace_retired_env_name(i));
        if (ace_lite_fixed_name(ace_lite_fixed_count()) || ace_lite_fixed_value(ace_lite_fixed_count()))
            return 3;
        return 0;
    }
    int replaced = ace_lite_profile_apply();
    printf("REPLACED %d\n", replaced);
    for (size_t i = 0; i < ace_lite_fixed_count(); i++) {
        const char *v = getenv(ace_lite_fixed_name(i));
        printf("AFTER %s=%s\n", ace_lite_fixed_name(i), v ? v : "");
    }
    fflush(stdout);
    /* The run's switch, read as the runtime reads it after the profile. A retired switch still
       set would stop here with exit 1. */
    int on = ace_init_from_env();
    printf("ACE %d\n", on);
    return 0;
}
'''


def _harness(tmp: Path) -> Path:
    if CC is None:
        raise unittest.SkipTest("TOOLCHAIN_MISSING: no C compiler on PATH")
    source = tmp / "lite_profile_harness.c"
    source.write_text(HARNESS, encoding="utf-8")
    exe = tmp / "lite_profile_harness.exe"
    build = subprocess.run(
        [CC, "-std=c99", "-O2", "-Wall", "-Wextra", "-Wpedantic", "-Werror", f"-I{RT}", "-o", str(exe),
         str(source), str(ACE_C)],
        capture_output=True, text=True, timeout=300,
    )
    if build.returncode != 0:
        raise AssertionError(f"harness did not build:\n{build.stdout}{build.stderr}")
    return exe


def _clean_env() -> dict[str, str]:
    env = {k: v for k, v in os.environ.items() if not k.startswith("SR_")}
    return env


@unittest.skipUnless(CC, "TOOLCHAIN_MISSING: no C compiler on PATH")
class LiteProfileHarnessTests(unittest.TestCase):
    def test_table_is_the_fixed_authentic_launch(self) -> None:
        with tempfile.TemporaryDirectory(prefix="nk-lite-profile-") as tmp:
            run = subprocess.run([str(_harness(Path(tmp))), "--table"], capture_output=True, text=True,
                                 timeout=60, env=_clean_env())
        self.assertEqual(run.returncode, 0, run.stderr)
        fixed = dict(line[len("FIXED "):].split("=", 1) for line in run.stdout.splitlines()
                     if line.startswith("FIXED "))
        self.assertEqual(fixed, FIXED)
        retired = {line[len("RETIRED "):] for line in run.stdout.splitlines() if line.startswith("RETIRED ")}
        self.assertTrue(retired, "ace.c lists no retired switches")
        self.assertLessEqual(retired, {name for name, value in FIXED.items() if value == ""},
                             "a retired part switch is not cleared by the Lite profile")

    def test_an_enhanced_environment_becomes_an_authentic_run(self) -> None:
        env = _clean_env()
        env.update(INHERITED)
        with tempfile.TemporaryDirectory(prefix="nk-lite-profile-") as tmp:
            run = subprocess.run([str(_harness(Path(tmp)))], capture_output=True, text=True, timeout=60,
                                 env=env)
        self.assertEqual(run.returncode, 0, f"{run.stdout}{run.stderr}")
        after = dict(line[len("AFTER "):].split("=", 1) for line in run.stdout.splitlines()
                     if line.startswith("AFTER "))
        self.assertEqual(after, FIXED)
        self.assertIn("ACE 0", run.stdout.splitlines())
        self.assertNotIn("ACE_MODE: on", run.stderr)
        named = sorted(re.findall(r"^LITE_PROFILE: (SR_[A-Z0-9_]+) ignored", run.stderr, re.MULTILINE))
        self.assertEqual(named, sorted(INHERITED))
        self.assertIn(f"REPLACED {len(INHERITED)}", run.stdout.splitlines())
        self.assertIn(f"LITE_PROFILE: on ({len(FIXED)} settings fixed at build time, "
                      f"{len(INHERITED)} inherited values replaced)", run.stderr)
        for name in ("SR_ACE", "SR_TEX_REPLACE"):
            self.assertNotIn(INHERITED[name], run.stderr, f"the inherited {name} reached the log")

    def test_an_authentic_environment_replaces_nothing(self) -> None:
        env = _clean_env()
        env.update({name: value for name, value in FIXED.items() if value})
        with tempfile.TemporaryDirectory(prefix="nk-lite-profile-") as tmp:
            run = subprocess.run([str(_harness(Path(tmp)))], capture_output=True, text=True, timeout=60,
                                 env=env)
        self.assertEqual(run.returncode, 0, f"{run.stdout}{run.stderr}")
        self.assertIn("REPLACED 0", run.stdout.splitlines())
        self.assertNotIn(" ignored", run.stderr)


class LiteProfileSourceTests(unittest.TestCase):
    def test_the_launcher_still_exports_these_authentic_values(self) -> None:
        launcher = LAUNCH_C.read_text(encoding="utf-8")
        for export in LAUNCHER_AUTHENTIC_EXPORTS:
            with self.subTest(export=export):
                self.assertIn(f'"{export}"', launcher)
                name, value = export.split("=", 1)
                self.assertEqual(FIXED[name], value)

    def test_the_launcher_exports_the_lite_gpu_ge_default(self) -> None:
        launcher = LAUNCH_C.read_text(encoding="utf-8")
        self.assertEqual(FIXED["SR_GPU_GE"], "1")
        self.assertIn("envp[env_count++] = env_ge;", launcher)
        shared_default = 'snprintf(env_ge, sizeof(env_ge), "SR_GPU_GE=%s", NK_PLAY_GPU_GE);'
        if shared_default in launcher:
            platform = PLATFORM_H.read_text(encoding="utf-8")
            definitions = re.findall(
                r'^#define[ \t]+NK_PLAY_GPU_GE[ \t]+"([^"\n]*)"[ \t]*$', platform, re.MULTILINE
            )
            self.assertEqual(definitions, ["1"])
        else:
            self.assertIn('snprintf(env_ge, sizeof(env_ge), "SR_GPU_GE=1");', launcher)

    def test_every_launcher_variable_is_fixed_or_left_alone(self) -> None:
        launcher = LAUNCH_C.read_text(encoding="utf-8")
        removed = {name for statement in ENVP_WRITE_RE.findall(launcher)
                   for name in BARE_NAME_RE.findall(statement)}
        written = set(EXPORT_RE.findall(launcher)) | removed
        self.assertIn("SR_ACE", written, "no export was found in nk_launch.c")
        left_alone = {name for names in LEFT_ALONE.values() for name in names}
        self.assertEqual(sorted(written - set(FIXED) - left_alone), [],
                         "the launcher writes these, but the Lite table neither fixes them nor LEFT_ALONE names them")
        self.assertEqual(sorted(left_alone - written), [], "LEFT_ALONE names what the launcher no longer writes")
        self.assertEqual(sorted(left_alone & set(FIXED)), [], "both fixed and left alone")
        self.assertEqual(sorted(set(FIXED) - written), sorted(FIXED_BEYOND_LAUNCHER),
                         "the table fixes these, but the launcher does not write them")
        for name in sorted(removed & set(FIXED)):
            with self.subTest(removed=name):
                self.assertEqual(FIXED[name], "", f"the launcher removes {name}; the table must clear it")

    def test_the_runtime_applies_the_profile_before_any_setting_is_read(self) -> None:
        text = DRIVER_C.read_text(encoding="utf-8")
        main = text[text.index("int main(int argc, char **argv) {"):]
        guarded = re.search(r"#ifdef SR_LITE_PROFILE\n(.*?)#endif", main, re.DOTALL)
        self.assertIsNotNone(guarded, "the runtime's main does not apply the Lite profile")
        assert guarded is not None
        self.assertIn("if (ace_lite_profile_apply() < 0) return 1;", guarded.group(1))
        start = guarded.start()
        for reader in ("sr_flight_init();", "getenv(", "sr_debug_init()", "ace_init_from_env()"):
            with self.subTest(reader=reader):
                self.assertLess(start, main.index(reader), f"{reader} runs before the Lite profile")


def _make_cflags(*assignments: str) -> list[str]:
    """The CFLAGS words of the root Makefile's final database, read without building."""
    with tempfile.TemporaryDirectory(prefix="nk-lite-profile-make-") as tmp:
        proc = subprocess.run(
            [str(MAKE), "-pq", f"BUILD_ROOT={Path(tmp).as_posix()}", *assignments, "nk-lite-profile-no-such-target"],
            cwd=ROOT, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=300,
        )
    marker = "# Make data base, printed on"
    database = proc.stdout[proc.stdout.rfind(marker):] if marker in proc.stdout else proc.stdout
    words: list[str] = []
    for line in database.splitlines():
        for op in (" := ", " = "):
            if line.startswith("CFLAGS" + op):
                words.extend(line[len("CFLAGS") + len(op):].split())
    return words


@unittest.skipUnless(MAKE, "TOOLCHAIN_MISSING: no make on PATH")
class LiteProfileMakeSwitchTests(unittest.TestCase):
    def test_only_the_switch_defines_the_profile(self) -> None:
        self.assertNotIn("-DSR_LITE_PROFILE", _make_cflags())
        self.assertIn("-DSR_LITE_PROFILE", _make_cflags("LITE_PROFILE=1"))
        self.assertNotIn("-DSR_LITE_PROFILE", _make_cflags("LITE_PROFILE=0"))


if __name__ == "__main__":
    unittest.main()
