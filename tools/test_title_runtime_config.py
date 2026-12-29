#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Tests for the runtime title configuration path.

Two separable claims are covered here:

* the manifest's ``runtime_bindings`` block fails closed on every malformed shape, and
* the generic runtime source no longer contains the guest addresses it used to hardcode.

The second is deliberately a source-shape (tier-4) check. The executable proof that a
binding acts only where it is configured lives in the three-configuration
``make sched-selftest`` matrix, which builds the same scheduler source against a
generic, a fixture-A, and a fixture-B configuration.
"""

from __future__ import annotations

import ast
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from typing import Any, cast

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

import compat_overrides  # noqa: E402
import title_manifest  # noqa: E402
import hle_sources  # noqa: E402
import title_runtime_config  # noqa: E402
import test_public_title_isolation  # noqa: E402
from makefile_text import read_makefile  # noqa: E402

FIXTURE_A = ROOT / "assets" / "titles" / "pspdev-phase5.json"
FIXTURE_B = ROOT / "assets" / "titles" / "synthetic.json"

#: Guest addresses the generic runtime hardcoded before this configuration path existed.
#: They are title data and must not reappear in generic runtime sources.
RETIRED_RUNTIME_ADDRESSES = {
    "fallback entry": ("0x0029a060", "0x29a060"),
    "worker thread entry": ("0x000468c8", "0x468c8"),
    "launcher thread entry": ("0x0029a174", "0x29a174"),
    "vblank frame counter": ("0x0031101c", "0x31101c"),
    "vblank vsync counter": ("0x0031105c", "0x31105c"),
}

#: Guest addresses that generic DISPATCH hardcoded before the typed collections existed.
#: Migrated 2026-08-21 into a dispatch-alias and a forced-completion collection of
#: runtime_bindings. #363 has since retired both collections; the retired sites stay
#: policed.
RETIRED_DISPATCH_ADDRESSES = {
    "dispatch alias source": ("0x00030950", "0x30950"),
    "dispatch alias target": ("0x00030948", "0x30948"),
    "null forced-completion ra": ("0x0003e06c", "0x3e06c"),
    "minus-one forced-completion pc": ("0x00292fa0", "0x292fa0"),
    "minus-one forced-completion ra": ("0x00047a0c", "0x47a0c"),
}

#: Generic runtime sources that must no longer name any of the addresses above.
#:
#: tests/native/dispatch_isolation_selftest.c is deliberately NOT here: it is the test that
#: proves those addresses are inert, and it can only state that claim by naming them.
#: DispatchAddressCensus asserts both halves -- absent from the sources below, and still
#: present in the selftest that proves inertness.
GENERIC_RUNTIME_SOURCES = ("src/rt/driver.c", "src/rt/sched.c", "src/rt/recomp.c",
                           "src/rt/title_config.c", "src/rt/title_config.h")


def runtime_link_operands(python_source: str) -> set[str]:
    """The src/rt files a Python harness passes to its compiler as ``str(RT / "<file>")`` or
    ``os.path.join(rt, "<file>")`` in code. Comments, docstrings and other strings are not
    operands, so naming a file in prose links nothing."""
    names: set[str] = set()
    for node in ast.walk(ast.parse(python_source)):
        if not isinstance(node, ast.Call) or not node.args:
            continue
        last = node.args[-1]
        if (isinstance(node.func, ast.Name) and node.func.id == "str" and len(node.args) == 1
                and isinstance(last, ast.BinOp) and isinstance(last.op, ast.Div)
                and isinstance(last.left, ast.Name) and last.left.id == "RT"
                and isinstance(last.right, ast.Constant) and isinstance(last.right.value, str)):
            names.add(last.right.value)
        elif (isinstance(node.func, ast.Attribute) and node.func.attr == "join"
              and ast.unparse(node.func.value) == "os.path" and len(node.args) == 2
              and isinstance(node.args[0], ast.Name) and node.args[0].id == "rt"
              and isinstance(last, ast.Constant) and isinstance(last.value, str)):
            names.add(last.value)
    return names


def base_manifest(**bindings: object) -> dict:
    manifest = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
    if bindings:
        manifest["runtime_bindings"] = {"schema_version": 1, **bindings}
    else:
        manifest.pop("runtime_bindings", None)
    returned: dict[str, Any] = manifest
    return returned


class RuntimeBindingValidation(unittest.TestCase):
    def assert_rejected(self, manifest: dict, fragment: str) -> None:
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(manifest)
        self.assertIn(fragment, str(caught.exception))

    def test_public_fixtures_validate_and_carry_distinct_bindings(self) -> None:
        a = title_manifest.validate_manifest(json.loads(FIXTURE_A.read_text(encoding="utf-8")))
        b = title_manifest.validate_manifest(json.loads(FIXTURE_B.read_text(encoding="utf-8")))
        left = a["runtime_bindings"]
        right = b["runtime_bindings"]
        self.assertEqual(set(left), set(right))
        # Only scalar fields that are present in both fixtures must be distinct.
        # Migrated compat fields (libfont, frame) are optional and not yet in the
        # public fixtures, which is the generic/title separation we want.
        for field in title_manifest.RUNTIME_BINDING_FIELDS:
            if field not in left or field not in right:
                continue
            self.assertNotEqual(
                left[field], right[field],
                f"the two public fixtures must not share {field}; multi-title behavior "
                "cannot be distinguished from a single parameterization otherwise",
            )

    def test_public_fixtures_use_no_retired_address(self) -> None:
        """A public fixture that reused a retired address would make every isolation
        assertion ambiguous: a match could mean "configured correctly" or "the old
        hardcoded value survived"."""
        retired = {int(spellings[0], 16)
                   for spellings in (*RETIRED_RUNTIME_ADDRESSES.values(),
                                     *RETIRED_DISPATCH_ADDRESSES.values())}
        for fixture in (FIXTURE_A, FIXTURE_B):
            bindings = title_manifest.validate_manifest(
                json.loads(fixture.read_text(encoding="utf-8"))
            )["runtime_bindings"]
            used = {value for value in bindings.values() if isinstance(value, int)}
            overlap = used & retired
            self.assertEqual(
                overlap, set(),
                f"{fixture.name} reuses retired address(es): "
                f"{sorted(hex(a) for a in overlap)}",
            )

    def test_manifest_without_the_block_is_valid_and_configures_nothing(self) -> None:
        normalized = title_manifest.validate_manifest(base_manifest())
        self.assertNotIn("runtime_bindings", normalized)
        config = title_runtime_config.bindings_from_manifest(normalized)
        self.assertEqual(config["bindings"], {})

    def test_unknown_field_is_rejected(self) -> None:
        manifest = base_manifest(worker_thread_entry=0x08804200)
        manifest["runtime_bindings"]["turbo_mode"] = True
        self.assert_rejected(manifest, "unknown field(s): turbo_mode")

    def test_missing_or_wrong_schema_version_is_rejected(self) -> None:
        manifest = base_manifest(worker_thread_entry=0x08804200)
        del manifest["runtime_bindings"]["schema_version"]
        self.assert_rejected(manifest, "missing required field(s): schema_version")
        manifest = base_manifest(worker_thread_entry=0x08804200)
        manifest["runtime_bindings"]["schema_version"] = 2
        self.assert_rejected(manifest, "only runtime-binding schema version 1 is supported")

    def test_empty_block_is_rejected(self) -> None:
        manifest = base_manifest(worker_thread_entry=0x08804200)
        manifest["runtime_bindings"] = {"schema_version": 1}
        self.assert_rejected(manifest, "must configure at least one binding")

    def test_malformed_addresses_are_rejected(self) -> None:
        for value, fragment in (
            ("0x08804200", "must be an integer"),
            (True, "must be an integer"),
            (0x08804201, "must be 4-byte aligned"),
            (0, "must not be zero"),
            (-4, "must be in range"),
            (0x1_0000_0000, "must be in range"),
        ):
            with self.subTest(value=value):
                self.assert_rejected(base_manifest(worker_thread_entry=value), fragment)

    def test_retired_vblank_counter_fields_are_rejected(self) -> None:
        self.assert_rejected(
            base_manifest(vblank_frame_counter_addr=0x08820000),
            "vblank_frame_counter_addr is retired",
        )
        self.assert_rejected(
            base_manifest(vblank_vsync_counter_addr=0x08820004),
            "vblank_vsync_counter_addr is retired",
        )
        self.assert_rejected(
            base_manifest(
                vblank_frame_counter_addr=0x08820000,
                vblank_vsync_counter_addr=0x08820004,
            ),
            "retired",
        )

    def test_identical_worker_and_launcher_roles_are_rejected(self) -> None:
        self.assert_rejected(
            base_manifest(
                worker_thread_entry=0x08804200,
                launcher_thread_entry=0x08804200,
            ),
            "must be distinct roles",
        )

    def test_a_single_binding_is_accepted(self) -> None:
        normalized = title_manifest.validate_manifest(base_manifest(fallback_entry=0x08804100))
        self.assertEqual(
            normalized["runtime_bindings"],
            {"schema_version": 1, "fallback_entry": 0x08804100},
        )

    def test_json_schema_publishes_the_same_binding_vocabulary(self) -> None:
        schema = json.loads(
            (ROOT / "assets" / "title_manifest.schema.json").read_text(encoding="utf-8")
        )
        block = schema["$defs"]["runtimeBindings"]
        self.assertFalse(block["additionalProperties"])
        published = set(block["properties"]) - {"schema_version"}
        self.assertEqual(
            published,
            set(title_manifest.RUNTIME_BINDING_FIELDS)
            | set(title_manifest.RUNTIME_BINDING_COLLECTIONS)
            | set(title_manifest.RUNTIME_BINDING_OBJECTS)
            | set(title_manifest.RUNTIME_BINDING_COUNTS),
            "the schema binding vocabulary drifted from the Python validator",
        )
        self.assertIn("runtime_bindings", schema["properties"])

class RetiredDispatchAliasCollection(unittest.TestCase):
    """The dispatch-alias collection is deleted (#363, maintainer's decision 2026-11-30).

    No title declared an alias after Hot Shots Tennis dropped its own, so the collection,
    its schema entry, its generated macros, its runtime accessor and the lookup in
    dispatch() are gone. A manifest that still carries the key is refused by name, never
    read as an unknown extra or silently dropped: a build that ignored it would run
    without a redirect its author believes is in force."""

    ALIASES = [{"from": 0x08808000, "to": 0x08808100}]

    def rejection(self, manifest: dict) -> str:
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(manifest)
        return str(caught.exception)

    def test_a_manifest_that_carries_the_key_is_refused_by_name(self) -> None:
        manifest = base_manifest(worker_thread_entry=0x08804200)
        manifest["runtime_bindings"]["dispatch_aliases"] = self.ALIASES
        message = self.rejection(manifest)
        self.assertIn("$.runtime_bindings.dispatch_aliases", message)
        self.assertIn("DISPATCH_ALIAS_RETIRED", message)

    def test_the_key_is_refused_whatever_it_holds(self) -> None:
        """The refusal names the key before it looks at the value, so no shape of it --
        empty, malformed, or the only entry in the block -- reaches another message."""
        values: tuple[object, ...] = ([], self.ALIASES, None, 0, {}, "0x08808000")
        for value in values:
            with self.subTest(value=value):
                manifest = base_manifest(worker_thread_entry=0x08804200)
                manifest["runtime_bindings"]["dispatch_aliases"] = value
                self.assertIn("DISPATCH_ALIAS_RETIRED", self.rejection(manifest))
        alone = base_manifest()
        alone["runtime_bindings"] = {"schema_version": 1, "dispatch_aliases": self.ALIASES}
        self.assertIn("DISPATCH_ALIAS_RETIRED", self.rejection(alone))

    def test_requiring_the_family_is_refused_by_name(self) -> None:
        manifest = base_manifest(worker_thread_entry=0x08804200)
        manifest["required_runtime_bindings"] = ["dispatch_aliases"]
        message = self.rejection(manifest)
        self.assertIn("$.required_runtime_bindings[0]", message)
        self.assertIn("DISPATCH_ALIAS_RETIRED", message)

    def test_the_generator_cli_refuses_the_key_and_writes_nothing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            carried = Path(tmp) / "carried.json"
            manifest = base_manifest(worker_thread_entry=0x08804200)
            manifest["runtime_bindings"]["dispatch_aliases"] = self.ALIASES
            carried.write_text(json.dumps(manifest), encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "title_runtime_config.py"),
                 "--manifest", str(carried), "--output", str(Path(tmp) / "out.h")],
                capture_output=True, text=True, cwd=ROOT,
            )
            self.assertEqual(proc.returncode, 2, proc.stdout + proc.stderr)
            self.assertIn("DISPATCH_ALIAS_RETIRED", proc.stderr)
            self.assertFalse((Path(tmp) / "out.h").exists())

    def test_the_generator_refuses_a_hand_built_alias_binding(self) -> None:
        """A binding set that bypassed the validator must not become a header either."""
        with self.assertRaises(title_runtime_config.TitleRuntimeConfigError) as caught:
            title_runtime_config.render_header(
                {"source_id": "x", "bindings": {"dispatch_aliases": self.ALIASES}})
        self.assertIn("dispatch_aliases", str(caught.exception))

    def test_the_json_schema_refuses_the_key(self) -> None:
        schema = json.loads(
            (ROOT / "assets" / "title_manifest.schema.json").read_text(encoding="utf-8"))
        block = schema["$defs"]["runtimeBindings"]
        self.assertFalse(block["additionalProperties"])
        self.assertNotIn("dispatch_aliases", block["properties"])
        self.assertNotIn(
            "dispatch_aliases",
            schema["properties"]["required_runtime_bindings"]["items"]["enum"])
        self.assertNotIn("dispatchAlias", schema["$defs"])

    def test_no_tracked_title_manifest_carries_the_key(self) -> None:
        titles = test_public_title_isolation.tracked_titles()
        self.assertTrue(titles, "no tracked title manifest was examined")
        for path in titles:
            with self.subTest(manifest=path.name):
                self.assertNotIn("dispatch_aliases", path.read_text(encoding="utf-8"))

    def test_no_generated_header_states_an_alias(self) -> None:
        hst = ROOT / "assets" / "titles" / "hst-ucus98701.json"
        for path in (None, FIXTURE_A, FIXTURE_B, hst):
            with self.subTest(manifest=None if path is None else path.name):
                manifest = None if path is None else json.loads(path.read_text(encoding="utf-8"))
                header = title_runtime_config.render_header(
                    title_runtime_config.bindings_from_manifest(manifest))
                self.assertNotIn("ALIAS", header)

    def test_the_runtime_interface_has_no_alias_accessor(self) -> None:
        for relative in ("src/rt/title_config.h", "src/rt/title_config.c"):
            with self.subTest(source=relative):
                text = (ROOT / relative).read_text(encoding="utf-8").casefold()
                self.assertNotIn("dispatch_alias", text)
                self.assertNotIn("sr_title_cfg_alias", text)


class DispatchReadsNoTitleConfiguration(unittest.TestCase):
    """dispatch() consults no title configuration (#363).

    The alias lookup was the last title-configuration read in src/rt/recomp.c. With it
    gone, a build of the dispatch source against a title fixture behaves exactly as the
    generic build does, so `make dispatch-isolation-selftest` builds the generic
    configuration only: a fixture-a and a fixture-b build would pass while proving
    nothing.

    These tests pin that fact. If a change gives recomp.c a title-configuration read
    again, do not relax them: bring back the fixture-a and fixture-b builds of the
    selftest together with a test that proves the new binding acts only where the build's
    own configuration names it, and only then re-aim this class at the new accessor."""

    #: Every spelling through which a C source can reach the title configuration: the
    #: interface header, an accessor or its type, a validity bit, a generated macro.
    TITLE_CONFIGURATION = re.compile(r"title_config|SrTitle|SR_TITLE_C(?:FG|ONFIG)", re.IGNORECASE)

    def test_dispatch_source_reads_no_title_configuration(self) -> None:
        lines = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8").splitlines()
        found = [f"src/rt/recomp.c:{number}: {line.strip()}"
                 for number, line in enumerate(lines, 1)
                 if self.TITLE_CONFIGURATION.search(line)]
        self.assertEqual(
            found, [],
            "src/rt/recomp.c reads title configuration again. The dispatch isolation "
            "selftest builds only the generic configuration because dispatch() had no "
            "such read (#363); restore its fixture-a/fixture-b builds and an isolation "
            "test for this binding before changing this check:\n" + "\n".join(found))

    def test_the_check_would_catch_each_way_back_in(self) -> None:
        """Negative control: the scan above is not vacuous."""
        for sample in (
            '#include "title_config.h"',
            "        if (sr_title_config_dispatch_alias(target, &alias_target)) {",
            "    const SrTitleRuntimeConfig *cfg = sr_title_config();",
            "    if (valid & SR_TITLE_CFG_WORKER_ENTRY) return 1;",
            "#if SR_TITLE_CONFIG_COMPAT_PROFILE",
            '#include "sr_title_config.h"',
        ):
            with self.subTest(sample=sample):
                self.assertRegex(sample, self.TITLE_CONFIGURATION)

    def test_the_dispatch_selftest_builds_the_generic_configuration_only(self) -> None:
        makefile = read_makefile(ROOT)
        nothing_to_prove = ("the dispatch isolation selftest is built against a title "
                            "fixture, but dispatch() reads no title configuration, so that "
                            "build proves nothing")
        self.assertEqual(
            re.findall(r"(?m)^DISPATCH_ISO_CONFIGS :=[ \t]*(.*?)[ \t]*$", makefile),
            ["generic"], nothing_to_prove)
        self.assertEqual(
            re.findall(r"(?m)^DISPATCH_ISO_MANIFEST_(\S+) :=[ \t]*(.*?)[ \t]*$", makefile),
            [("generic", "")], nothing_to_prove)

    def test_the_selftest_refuses_a_configured_build(self) -> None:
        """The same fact from the native side: the selftest itself fails by name when it
        is built against anything but the generic configuration."""
        text = (ROOT / "tests" / "native" / "dispatch_isolation_selftest.c").read_text(
            encoding="utf-8")
        self.assertIn("static void test_selftest_is_built_generic(void)", text)
        self.assertRegex(text, r"(?m)^    test_selftest_is_built_generic\(\);$")
        self.assertNotIn("dispatch_alias", text.casefold())


class GeneratedConfiguration(unittest.TestCase):
    def test_synthetic_title_switch(self) -> None:
        # Enhancement Contract 5 and 10.1. The hook belongs to the synthetic game.
        import title_catalog_codegen

        game = json.loads(FIXTURE_B.read_text(encoding="utf-8"))
        before = title_runtime_config.bindings_from_manifest(game)
        game["tweaks"] = [{"id": "bright_dot", "title": 'Light "A"', "description": "Light the dot."}]
        config = title_runtime_config.bindings_from_manifest(game)
        self.assertNotEqual(title_runtime_config.config_digest(before), title_runtime_config.config_digest(config))
        harness = r"""
#include "ace.h"
#include "title_config.h"
#include "nk_title_catalog.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static void hook(unsigned char *picture, unsigned char *sound) {
    if (ace_tweak_on("bright_dot")) {
        picture[1] = 255;
        sound[0] = 0;
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const NkTitleEntry *entry = nk_title_catalog_entries;
    assert(entry->tweak_count == 1 && !strcmp(entry->tweaks[0].title, "Light \"A\""));
    assert(!strcmp(entry->tweaks[0].id, "bright_dot"));
    const unsigned char input[] = {1, 2, 3, 4, 5, 6};
    unsigned char frame[4], sound[2];
    memcpy(frame, input, sizeof(frame));
    memcpy(sound, input + sizeof(frame), sizeof(sound));
    (void)ace_init_spec(argv[1], NULL);
    assert(!ace_tweak_on("bright_dot"));
    if (!ace_start_tweaks(sr_title_config_tweaks())) {
        assert(!ace_tweak_on("bright_dot"));
        return 1;
    }
    assert(!ace_tweak_on("dot") && !ace_tweak_on("bright") && !ace_tweak_on(NULL));
    hook(frame, sound);
    if (!strcmp(argv[1], "off")) {
        assert(!memcmp(frame, input, sizeof(frame)));
        assert(!memcmp(sound, input + sizeof(frame), sizeof(sound)));
    }
    printf("%d %d %d %d %d %d\n", frame[0], frame[1], frame[2], frame[3], sound[0], sound[1]);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as folder:
            tmp = Path(folder)
            (tmp / "sr_title_config.h").write_text(title_runtime_config.render_header(config), encoding="utf-8")
            for suffix, render in (("h", title_catalog_codegen.generate_header),
                                   ("c", title_catalog_codegen.generate_source)):
                (tmp / f"nk_title_catalog.{suffix}").write_text(render("test", [game]), encoding="utf-8")
            exe = tmp / "dot.exe"
            subprocess.run(["gcc", "-std=c99", "-Isrc/rt", "-I", folder, "src/rt/ace.c", "src/rt/title_config.c",
                            str(tmp / "nk_title_catalog.c"), "-x", "c", "-", "-o", str(exe)],
                           input=harness, text=True, check=True, cwd=ROOT)
            base = "v1;tier=ace;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off"
            plain = "1 2 3 4 5 6"
            for line, output in (("off", plain), (base, plain), (base + ";tweaks=bright_dot", "1 255 3 4 0 6")):
                run = subprocess.run([str(exe), line], capture_output=True, text=True, check=True)
                self.assertEqual(run.stdout, output + "\n")
            refused = subprocess.run([str(exe), base + ";tweaks=bright_dot,missing"], capture_output=True, text=True)
            self.assertEqual(refused.returncode, 1)
            self.assertIn("does not declare switch missing", refused.stderr)
            self.assertEqual(refused.stdout, "")

    def test_generic_configuration_disables_every_binding(self) -> None:
        config = title_runtime_config.bindings_from_manifest(None)
        self.assertEqual(config["source_id"], "none")
        self.assertEqual(config["bindings"], {})
        header = title_runtime_config.render_header(config)
        self.assertIn("#define SR_TITLE_CONFIG_VALID (0u)", header)
        self.assertIn('#define SR_TITLE_CONFIG_SOURCE_ID "none"', header)
        for macro in (
            "SR_TITLE_CONFIG_FALLBACK_ENTRY",
            "SR_TITLE_CONFIG_WORKER_THREAD_ENTRY",
            "SR_TITLE_CONFIG_LAUNCHER_THREAD_ENTRY",
        ):
            self.assertIn(f"#define {macro} 0x00000000u", header)
        self.assertNotIn("SR_TITLE_CONFIG_VBLANK_FRAME_COUNTER_ADDR", header)
        self.assertNotIn("SR_TITLE_CONFIG_VBLANK_VSYNC_COUNTER_ADDR", header)

    def test_the_diagnostic_and_compatibility_profile_gates_are_separate_macros(self) -> None:
        """Two gates, one validated profile (#363).

        The diagnostic gate names the operator opt-in for title-scoped reads. The
        compatibility gate names the ones that change LIVE runtime behavior, which a
        "DIAGNOSTICS" label misrepresents. Both must be emitted, so neither can be
        silently reused for the other job."""
        def profile_bits(codegen_profile: str | None) -> tuple[str, str]:
            manifest = base_manifest()
            if codegen_profile is not None:
                manifest["codegen_profile"] = codegen_profile
            header = title_runtime_config.render_header(
                title_runtime_config.bindings_from_manifest(manifest))
            bits: list[str] = []
            for macro in ("SR_TITLE_CONFIG_DIAGNOSTICS_PROFILE",
                          "SR_TITLE_CONFIG_COMPAT_PROFILE"):
                emitted = re.search(rf"#define {macro} ([01])$", header, re.MULTILINE)
                self.assertIsNotNone(emitted, f"{macro} is not emitted at all")
                assert emitted is not None
                bits.append(emitted.group(1))
            return cast(tuple[str, str], tuple(bits))  # The loop above visits exactly the two profile macros.

        self.assertEqual(profile_bits(None), ("0", "0"))
        self.assertEqual(profile_bits("none"), ("0", "0"))
        self.assertEqual(profile_bits("hst"), ("1", "1"))

    def test_only_the_diagnostic_predicate_is_gated_as_a_diagnostic(self) -> None:
        """The C source-shape half of the same split.

        sr_title_config_diagnostics_enabled() is a genuine diagnostic: the profile bit
        plus SR_HLE_DIAGNOSTICS. The live-behavior gates that used to sit beside it (the
        HST reent bindings and the callee-saved restore) are retired (#363), so no
        accessor is gated on the compatibility profile any more."""
        source = (ROOT / "src" / "rt" / "title_config.c").read_text(encoding="utf-8")
        for retired in ("sr_title_config_reent_bindings",
                        "sr_title_config_preserve_callee_saved_at_calls"):
            self.assertNotIn(retired, source)
        self.assertNotIn("#if SR_TITLE_CONFIG_COMPAT_PROFILE", source)
        predicate = source.split("int sr_title_config_diagnostics_enabled(void) {", 1)[1]
        predicate = predicate.split("\n}", 1)[0]
        self.assertIn("SR_TITLE_CONFIG_DIAGNOSTICS_PROFILE != 0", predicate)

    def test_the_hst_profile_header_compiles_its_compatibility_arms(self) -> None:
        """The split is only real if the hst artifact, with both profile bits set,
        still builds title_config.c."""
        manifest = base_manifest()
        manifest["codegen_profile"] = "hst"
        header = title_runtime_config.render_header(
            title_runtime_config.bindings_from_manifest(manifest))
        self.assertIn("#define SR_TITLE_CONFIG_COMPAT_PROFILE 1", header)
        built = self._compile_title_config(header)
        self.assertEqual(built.returncode, 0,
                         "the hst generated artifact must compile: " + built.stderr)

    def test_every_emitted_field_has_a_validity_bit(self) -> None:
        self.assertEqual(
            set(title_runtime_config.FIELD_BITS),
            set(title_manifest.RUNTIME_BINDING_FIELDS),
            "a manifest binding without a runtime representation would be silently dropped",
        )

    def test_paired_counters_share_one_validity_bit(self) -> None:
        for left, right in title_manifest.RUNTIME_BINDING_PAIRS:
            self.assertEqual(
                title_runtime_config.FIELD_BITS[left],
                title_runtime_config.FIELD_BITS[right],
                "a paired binding must be all-or-nothing at the C boundary too",
            )

    def test_digest_and_header_are_deterministic_and_configuration_specific(self) -> None:
        digests = {}
        headers = {}
        for label, path in (("none", None), ("a", FIXTURE_A), ("b", FIXTURE_B)):
            manifest = None if path is None else json.loads(path.read_text(encoding="utf-8"))
            config = title_runtime_config.bindings_from_manifest(manifest)
            digests[label] = title_runtime_config.config_digest(config)
            headers[label] = title_runtime_config.render_header(config)
            # Determinism: a second pass over the same input reproduces both exactly.
            again = title_runtime_config.bindings_from_manifest(manifest)
            self.assertEqual(digests[label], title_runtime_config.config_digest(again))
            self.assertEqual(headers[label], title_runtime_config.render_header(again))
        self.assertEqual(len(set(digests.values())), 3, "digests must separate configurations")
        self.assertEqual(len(set(headers.values())), 3, "headers must separate configurations")

    def test_generator_needs_no_game_input(self) -> None:
        """The generic artifact is producible from the tool alone."""
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "sr_title_config.h"
            code = title_runtime_config.main(["--output", str(out)])
            self.assertEqual(code, 0)
            self.assertIn(
                f"SR_TITLE_CONFIG_SCHEMA_VERSION "
                f"{title_runtime_config.GENERATED_SCHEMA_VERSION}",
                out.read_text(encoding="utf-8"),
            )

    def test_the_runtime_refuses_a_different_generated_schema_version(self) -> None:
        """title_config.c must fail the BUILD on a stale artifact rather than compile
        against a macro contract it no longer understands."""
        source = (ROOT / "src" / "rt" / "title_config.c").read_text(encoding="utf-8")
        self.assertIn(
            f"#if SR_TITLE_CONFIG_SCHEMA_VERSION != "
            f"{title_runtime_config.GENERATED_SCHEMA_VERSION}",
            source,
            "the runtime schema guard drifted from the generator",
        )
        self.assertIn("#error", source)

    def _compile_title_config(self, header_text: str) -> subprocess.CompletedProcess:
        """Compile src/rt/title_config.c against a supplied generated artifact."""
        compiler = shutil.which(os.environ.get("CC") or "") or shutil.which("gcc") or shutil.which("cc")
        if not compiler:
            self.skipTest("TOOLCHAIN_MISSING: no C compiler on PATH; the compile-time contract cannot be exercised")
        with tempfile.TemporaryDirectory() as tmp:
            gen = Path(tmp) / "sr_title_config.h"
            gen.write_text(header_text, encoding="utf-8")
            return subprocess.run(
                [compiler, "-c", "-std=c11", "-I", str(ROOT / "src" / "rt"), "-I", tmp,
                 str(ROOT / "src" / "rt" / "title_config.c"), "-o", str(Path(tmp) / "tc.o")],
                capture_output=True, text=True,
            )

    def test_a_generated_list_shorter_than_its_count_fails_the_build(self) -> None:
        """A generated artifact whose guest-module count exceeds its list would zero-pad
        the array if title_config.c sized the array by the count, and the count would
        then claim a module that was never declared.

        title_config.c sizes the array from the list, so _Static_assert turns that
        disagreement into a compile error. This asserts the honest build compiles AND
        that the mutated one does not -- a green result here has to be earned."""
        good = title_runtime_config.render_header(
            title_runtime_config.load_config(None))
        ok = self._compile_title_config(good)
        self.assertEqual(ok.returncode, 0,
                         "the generic generated artifact must compile: " + ok.stderr)

        for macro in ("SR_TITLE_CONFIG_GUEST_MODULE_COUNT",):
            with self.subTest(macro=macro):
                mutated = good.replace(f"#define {macro} 0", f"#define {macro} 1")
                self.assertNotEqual(mutated, good, "the count macro moved")
                bad = self._compile_title_config(mutated)
                self.assertNotEqual(
                    bad.returncode, 0,
                    f"{macro} declaring more entries than the list supplies must fail "
                    "the build, but it compiled")
                self.assertIn("does not match its declared count", bad.stderr)

    def test_rewrite_is_a_no_op_when_the_configuration_is_unchanged(self) -> None:
        config = title_runtime_config.bindings_from_manifest(
            json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        )
        rendered = title_runtime_config.render_header(config)
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp) / "sr_title_config.h"
            self.assertTrue(title_runtime_config.write_if_changed(out, rendered))
            self.assertFalse(title_runtime_config.write_if_changed(out, rendered))

    def test_cli_rejects_a_malformed_manifest(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            bad = Path(tmp) / "bad.json"
            manifest = base_manifest(worker_thread_entry=0x08804201)
            bad.write_text(json.dumps(manifest), encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "title_runtime_config.py"),
                 "--manifest", str(bad), "--output", str(Path(tmp) / "out.h")],
                capture_output=True, text=True, cwd=ROOT,
            )
            self.assertEqual(proc.returncode, 2)
            self.assertIn("4-byte aligned", proc.stderr)
            self.assertFalse((Path(tmp) / "out.h").exists())


class GeneratedCollections(unittest.TestCase):
    """No binding collection remains (#363); the generator still fails closed on one."""

    def config(self, path: Path | None) -> dict:
        manifest = None if path is None else json.loads(path.read_text(encoding="utf-8"))
        returned: dict[str, Any] = title_runtime_config.bindings_from_manifest(manifest)
        return returned

    def test_every_collection_has_a_validity_bit(self) -> None:
        self.assertEqual(
            set(title_runtime_config.COLLECTION_BITS),
            set(title_manifest.RUNTIME_BINDING_COLLECTIONS),
            "a manifest collection with no runtime representation would be dropped",
        )

    def test_a_collection_without_a_runtime_representation_is_refused(self) -> None:
        """Fail-closed guard: a future manifest field must not reach the runtime with
        no C binding. The validator blocks it first, so this drives the generator."""
        with self.assertRaises(title_runtime_config.TitleRuntimeConfigError):
            title_runtime_config.render_header({
                "source_id": "x", "bindings": {"telemetry_hooks": [{"from": 4}]},
            })

    def test_a_changed_binding_changes_the_digest(self) -> None:
        """The build binds this digest into RUNTIME_PROFILE_HASH, so a changed binding
        must invalidate stale runtime objects instead of relinking silently."""
        manifest = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        before = title_runtime_config.config_digest(
            title_runtime_config.bindings_from_manifest(manifest))
        manifest["runtime_bindings"]["fallback_entry"] += 4
        after = title_runtime_config.config_digest(
            title_runtime_config.bindings_from_manifest(manifest))
        self.assertNotEqual(before, after, "a binding change left the digest unchanged")


class DispatchAddressCensus(unittest.TestCase):
    """Source-shape gate (tier 4) over the addresses generic dispatch used to hardcode.

    SCOPE, stated honestly: this is a literal-text census over a fixed list of numbers
    in a fixed list of files. It catches a reintroduced literal, which is the realistic
    regression, and it is what makes the executable matrix's zero-collision claim hold
    for the whole file rather than only the probes it runs. It is NOT a proof about
    arbitrary C: a value assembled at run time, or spelled some other way, would pass
    this check. The executable proof is `make dispatch-isolation-selftest`.
    """

    SELFTEST = "tests/native/dispatch_isolation_selftest.c"

    def test_generic_runtime_sources_name_no_retired_dispatch_address(self) -> None:
        for relative in GENERIC_RUNTIME_SOURCES:
            lines = (ROOT / relative).read_text(encoding="utf-8").splitlines()
            for label, spellings in RETIRED_DISPATCH_ADDRESSES.items():
                # Report the offending LINES, not the whole file: assertNotIn against a
                # source text prints the entire container and buries the finding.
                found = [
                    f"{relative}:{number}: {line.strip()}"
                    for number, line in enumerate(lines, 1)
                    if any(s.casefold() in line.casefold() for s in spellings)
                ]
                self.assertEqual(
                    found, [],
                    f"the retired {label} address is named in generic runtime code; it "
                    "belongs in a validated title manifest, not in generic dispatch:\n"
                    + "\n".join(found),
                )

    def test_the_census_would_catch_each_reintroduction(self) -> None:
        """Negative control, one per migrated binding: the check above is not vacuous.
        Each sample is the literal shape the migrated code actually had."""
        samples = {
            "dispatch alias source":
                "    { 0x00030950u, 0xFFFFFFFFu, \"TC30950\", hook_call_0x30948 },",
            "null forced-completion ra":
                "    if (target == 0u && s->r[31] == 0x0003e06cu) { s->r[2] = 1u; }",
            "minus-one forced-completion pc":
                "    if (target == UINT32_MAX && s->pc == 0x00292fa0u) { s->r[2] = 1u; }",
        }
        for label, sample in samples.items():
            with self.subTest(label=label):
                hits = {
                    found
                    for found, spellings in RETIRED_DISPATCH_ADDRESSES.items()
                    if any(s.casefold() in sample.casefold() for s in spellings)
                }
                self.assertIn(label, hits,
                              f"the census would not have noticed: {sample}")

    def test_the_isolation_selftest_still_proves_the_addresses_are_inert(self) -> None:
        """The other half of the census. Excluding the selftest from the scan above is
        only sound while the selftest actually exercises those addresses -- otherwise
        the numbers could quietly vanish from the tree along with the proof."""
        text = (ROOT / self.SELFTEST).read_text(encoding="utf-8").casefold()
        for label, spellings in RETIRED_DISPATCH_ADDRESSES.items():
            self.assertTrue(
                any(spelling.casefold() in text for spelling in spellings),
                f"{self.SELFTEST} no longer probes the retired {label} address, so "
                "nothing proves it is inert",
            )
        self.assertIn("test_retired_bindings_are_inert", text)

    def test_the_inventory_and_the_census_police_the_same_addresses(self) -> None:
        """Two independent hardcoded lists now name these addresses: the
        compatibility-override inventory in tools/compat_overrides.py, which states the
        remaining semantic debt and its retirement criterion, and RETIRED_DISPATCH_ADDRESSES
        above, which enforces their absence from generic runtime code.

        Nothing tied them together. An address could be dropped from the census while the
        inventory kept claiming a gate that no longer existed, or added to the inventory
        without ever being policed -- which is exactly the "moved a literal from one
        hardcoded table into another" failure this whole migration exists to avoid.
        """
        inventoried = ({int(o["address"]) for o in compat_overrides.TITLE_CONFIGURED_DISPATCH}
                       | set(compat_overrides.RETIRED_TITLE_CONFIGURED_DISPATCH))
        self.assertTrue(inventoried,
                        "no live or retired title-configured dispatch address is inventoried; "
                        "the assertion below would be vacuous")
        policed = {int(spellings[0], 16) for spellings in RETIRED_DISPATCH_ADDRESSES.values()}
        self.assertEqual(
            inventoried - policed, set(),
            "tools/compat_overrides.py inventories title-configured dispatch address(es) "
            "that this census does not police, so nothing enforces their absence from "
            f"generic runtime code: {sorted(hex(a) for a in inventoried - policed)}")

    def test_the_dispatch_inventory_is_empty(self) -> None:
        """An inventory entry is prose unless it points at something real, and nothing
        real is left to point at: no binding collection exists and dispatch() reads no
        title configuration (DispatchReadsNoTitleConfiguration), so a
        TITLE_CONFIGURED_DISPATCH entry would describe a mechanism that is not there."""
        self.assertEqual(title_manifest.RUNTIME_BINDING_COLLECTIONS, ())
        self.assertEqual(
            compat_overrides.TITLE_CONFIGURED_DISPATCH, [],
            "tools/compat_overrides.py inventories a title-configured dispatch binding, "
            "but the manifest can declare none")

    def test_dispatch_does_not_include_the_generated_artifact(self) -> None:
        recomp = (ROOT / "src" / "rt" / "recomp.c").read_text(encoding="utf-8")
        self.assertNotIn(
            "sr_title_config.h", recomp,
            "recomp.c must not include the build-local generated artifact; only "
            "title_config.c may see it",
        )

    def test_targets_that_compile_dispatch_link_the_title_configuration(self) -> None:
        """These targets link title_config.c against a generated artifact. recomp.c
        called its accessors until #363 removed the last one; the link lines are kept
        uniform with the hosted-CI commands the next test reads, which state the same
        requirement."""
        makefile = read_makefile(ROOT)
        for target in ("heap-selftest:", "profiler-selftest:", "vfpu-interp-selftest:",
                       "dispatch-isolation-selftest-one:"):
            recipe = makefile.split(target, 1)[1].split("\n\n", 1)[0]
            with self.subTest(target=target):
                self.assertIn("src/rt/title_config.c", recipe)
                self.assertRegex(recipe, r"-I\$\((GENERIC_TITLE_CONFIG_DIR|DISPATCH_ISO_DIR)\)")

    def test_every_recomp_runtime_surface_links_guest_interp(self) -> None:
        """Every surface that links recomp.c must also link guest_interp.c.

        recomp.c's sr_lookup()/dispatch() consult the exec-span registry and
        interpreter floor implemented in src/rt/guest_interp.c. PR #118 added
        that dependency but three link surfaces kept their stale copies of the
        recipe (the same drift #97 caused for title_config.c). The earlier
        draft-suppressed workflow hid all three until a Ready transition:

            undefined reference to `sr_exec_span_owns_fetch'
            undefined reference to `sr_guest_interp_run'

        Cover the three places a runtime link surface has historically lived:
        Makefile targets, hosted-CI inline compile commands, and Python-driven
        harnesses (tools/codegen_gate.py builds its own gcc command).
        """
        makefile = read_makefile(ROOT)
        for target in ("heap-selftest:", "profiler-selftest:", "vfpu-interp-selftest:",
                       "dispatch-isolation-selftest-one:"):
            recipe = makefile.split(target, 1)[1].split("\n\n", 1)[0]
            with self.subTest(surface="Makefile", target=target):
                self.assertIn(
                    "src/rt/guest_interp.c", recipe,
                    f"Makefile target {target} compiles recomp.c (directly or via a "
                    "white-box include) but does not link src/rt/guest_interp.c")

        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        logical = workflow.replace("\\\n", " ")
        pulls_in_recomp = {
            path.relative_to(ROOT).as_posix()
            for path in [*(ROOT / "src" / "rt").glob("*.c"), *(ROOT / "tests" / "native").glob("*.c")]
            if '#include "recomp.c"' in path.read_text(encoding="utf-8", errors="replace")
        } | {"src/rt/recomp.c"}
        checked = 0
        for line in logical.splitlines():
            stripped = line.strip()
            if not re.match(r"^(gcc|cc|clang|\$\{?CC)\b", stripped):
                continue
            operands = set(re.findall(r"(?:src/rt|tests/native)/[\w./-]+\.c", stripped))
            if not operands & pulls_in_recomp:
                continue
            checked += 1
            with self.subTest(surface="ci.yml", command=stripped[:80]):
                self.assertIn(
                    "src/rt/guest_interp.c", operands,
                    "a CI compile command builds a translation unit that pulls in "
                    "recomp.c but does not link src/rt/guest_interp.c:\n  " + stripped)
        self.assertGreater(
            checked, 0,
            "no CI compile command was examined -- the parser has gone stale and "
            "this assertion is vacuous")

        harnesses = 0
        for py in sorted((ROOT / "tools").glob("*.py")):
            operands = runtime_link_operands(py.read_text(encoding="utf-8", errors="replace"))
            if "recomp.c" not in operands:
                continue
            harnesses += 1
            with self.subTest(surface="python-harness", path=py.name):
                self.assertIn(
                    "guest_interp.c", operands,
                    f"{py.name} links src/rt/recomp.c but not src/rt/guest_interp.c, so "
                    "sr_exec_span_owns_fetch/sr_guest_interp_run can stay unresolved; a "
                    "comment or string naming the file is not a link operand")
        self.assertGreater(harnesses, 0, "no Python harness links recomp.c -- the scan has gone stale")

    def test_a_link_operand_is_code_not_prose(self) -> None:
        """runtime_link_operands counts a file only where the harness passes it to the compiler."""
        linked = 'cmd = [CC, str(RT / "recomp.c"), os.path.join(rt, "guest_interp.c")]\n'
        self.assertEqual(runtime_link_operands(linked), {"recomp.c", "guest_interp.c"})
        for prose in (
            '# links str(RT / "guest_interp.c") too\ncmd = [CC, str(RT / "recomp.c")]\n',
            'NOTE = \'str(RT / "guest_interp.c")\'\ncmd = [CC, str(RT / "recomp.c")]\n',
            'cmd = [CC, str(RT / "recomp.c"), str(ROOT / "guest_interp.c")]\n',
            'cmd = [CC, str(RT / "recomp.c"), (RT / "guest_interp.c").read_text()]\n',
        ):
            with self.subTest(source=prose):
                self.assertEqual(runtime_link_operands(prose), {"recomp.c"})

    def test_ci_compiles_dispatch_the_same_way_the_makefile_does(self) -> None:
        """The Makefile is not the only place that compiles these translation units.

        .github/workflows/ci.yml re-states some of the same compile commands by hand,
        and the assertion above knows nothing about them -- so #97 updated the Makefile
        target, CI kept its stale copy, and the hosted run failed to link:

            undefined reference to `sr_title_config_dispatch_alias'

        The invariant is the same wherever it is written down: a compile command whose
        translation unit pulls in recomp.c must also supply title_config.c and a
        generated artifact to compile it against. recomp.c itself no longer calls an
        accessor (#363); the commands and this check are kept as they were.
        """
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        # Join shell line continuations so one compile command is one logical line.
        logical = workflow.replace("\\\n", " ")
        pulls_in_dispatch = {
            path.relative_to(ROOT).as_posix()
            for path in [*(ROOT / "src" / "rt").glob("*.c"), *(ROOT / "tests" / "native").glob("*.c")]
            if '#include "recomp.c"' in path.read_text(encoding="utf-8", errors="replace")
        } | {"src/rt/recomp.c"}

        checked = 0
        for line in logical.splitlines():
            stripped = line.strip()
            if not re.match(r"^(gcc|cc|clang|\$\{?CC)\b", stripped):
                continue
            operands = set(re.findall(r"(?:src/rt|tests/native)/[\w./-]+\.c", stripped))
            if not operands & pulls_in_dispatch:
                continue
            checked += 1
            with self.subTest(command=stripped[:80]):
                self.assertIn(
                    "src/rt/title_config.c", operands,
                    "a CI compile command builds a translation unit that pulls in "
                    "recomp.c but does not link src/rt/title_config.c; it will fail to "
                    f"resolve the generic accessors:\n  {stripped}")
                self.assertRegex(
                    stripped, r"-I\s*\S*title-config\S*",
                    "a CI compile command links title_config.c without an include path "
                    f"for the generated artifact it needs:\n  {stripped}")
        self.assertGreater(
            checked, 0,
            "no CI compile command was examined -- either ci.yml stopped compiling these "
            "translation units directly, or the parser stopped recognising them; either "
            "way this assertion has become vacuous and must be re-aimed")

    def test_ci_runs_the_dispatch_isolation_matrix(self) -> None:
        """A gate that only ever runs on a developer's machine is not a gate. The
        isolation matrix is the executable half of this whole migration's claim, so
        hosted CI has to run it."""
        workflow = (ROOT / ".github" / "workflows" / "ci.yml").read_text(encoding="utf-8")
        self.assertIn(
            "dispatch-isolation-selftest", workflow,
            ".github/workflows/ci.yml does not run make dispatch-isolation-selftest, so "
            "nothing enforces the isolation claim on a pull request")


class GenericRuntimeCarriesNoTitleAddress(unittest.TestCase):
    def test_generic_runtime_sources_name_no_retired_address(self) -> None:
        for relative in GENERIC_RUNTIME_SOURCES:
            text = (ROOT / relative).read_text(encoding="utf-8").casefold()
            for label, spellings in RETIRED_RUNTIME_ADDRESSES.items():
                for spelling in spellings:
                    self.assertNotIn(
                        spelling.casefold(), text,
                        f"{relative} still names the retired {label} address {spelling}",
                    )

    def test_the_guard_would_catch_a_reintroduced_literal(self) -> None:
        """A negative control: the check above is not vacuous."""
        sample = "    if (entry == 0x000468c8u) { claim_worker(); }".casefold()
        hits = [
            label
            for label, spellings in RETIRED_RUNTIME_ADDRESSES.items()
            if any(spelling.casefold() in sample for spelling in spellings)
        ]
        self.assertEqual(hits, ["worker thread entry"])

    def test_the_runtime_reads_the_bindings_only_through_the_generic_accessors(self) -> None:
        accessors = (
            "sr_title_config_fallback_entry",
            "sr_title_config_is_worker_entry",
            "sr_title_config_is_launcher_entry",
        )
        header = (ROOT / "src" / "rt" / "title_config.h").read_text(encoding="utf-8")
        for name in accessors:
            self.assertIn(name, header)
        driver = (ROOT / "src" / "rt" / "driver.c").read_text(encoding="utf-8")
        sched = (ROOT / "src" / "rt" / "sched.c").read_text(encoding="utf-8")
        self.assertIn("sr_title_config_fallback_entry()", driver)
        for name in ("sr_title_config_is_worker_entry", "sr_title_config_is_launcher_entry"):
            self.assertIn(name, sched)
        # The VBLANK counter binding is retired (#643): neither header nor sched carries it.
        self.assertNotIn("sr_title_config_vblank_counters", header)
        self.assertNotIn("sr_title_config_vblank_counters", sched)
        # Only title_config.c may see the generated artifact.
        for relative in ("src/rt/driver.c", "src/rt/sched.c"):
            self.assertNotIn(
                "sr_title_config.h", (ROOT / relative).read_text(encoding="utf-8"),
                f"{relative} must not include the build-local generated artifact",
            )

    def test_makefile_binds_the_configuration_into_the_runtime_profile(self) -> None:
        makefile = read_makefile(ROOT)
        # Build parses write the exported entries once and hash all profiles
        # in one helper process.
        hash_lines = [
            line for line in makefile.splitlines()
            if line.startswith("RUNTIME_PROFILE_HASH :=")
        ]
        self.assertEqual(hash_lines, ["RUNTIME_PROFILE_HASH := $(word 2,$(_PROFILE_HASHES))"])
        self.assertIn(
            "$(file >$(BUILD_DIR)/.runtime-profile-entries,$(NK_RUNTIME_PROFILE_ENTRIES))",
            makefile,
        )
        self.assertTrue(any(
            "hash-profiles" in line
            and '--runtime-entries-file "$(BUILD_DIR)/.runtime-profile-entries"' in line
            for line in makefile.splitlines()
        ))
        record_line = next(
            line for line in makefile.splitlines()
            if "--section runtime" in line
        )
        self.assertIn("--entries-env NK_RUNTIME_PROFILE_ENTRIES", record_line)
        # The digest travels through the newline-joined export rather than a
        # quoted --entry word, so a spaced value cannot split the argv (#667).
        export_line = next(
            line for line in makefile.splitlines()
            if line.startswith("export NK_RUNTIME_PROFILE_ENTRIES :=")
        )
        self.assertIn("TITLE_CONFIG_DIGEST=$(TITLE_CONFIG_DIGEST)", export_line)
        # The UI and overlay objects compile with or without NK_UI_WITH_SDL_TTF.
        self.assertIn("SDL3_TTF=$(SDL3_TTF_AVAILABLE)", export_line)
        self.assertIn("SDL3_TTF_CFLAGS=$(SDL3_TTF_CFLAGS)", export_line)
        # The generic build must not default to a title manifest.
        self.assertRegex(makefile, r"(?m)^TITLE_MANIFEST \?=\s*$")
        # The scheduler matrix must cover a generic build and two distinct fixtures.
        self.assertIn("SCHED_SELFTEST_CONFIGS := generic fixture-a fixture-b", makefile)
        self.assertRegex(makefile, r"(?m)^SCHED_SELFTEST_MANIFEST_generic :=\s*$")
        fixtures = set(re.findall(r"(?m)^SCHED_SELFTEST_MANIFEST_fixture-\w+ := (\S+)$", makefile))
        self.assertEqual(len(fixtures), 2, "the matrix must use two distinct fixtures")

    def test_sdl3_ttf_availability_changes_the_runtime_profile(self) -> None:
        """Installing or removing sdl3-ttf must rebuild the UI and overlay objects.

        RT_NK_UI_FLAGS adds -DNK_UI_WITH_SDL_TTF and SDL3_TTF_CFLAGS only when SDL3_ttf is
        found, and those objects' only profile prerequisite is the runtime profile stamp, so
        the parse-time runtime profile hash must change with them.
        """
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            self.skipTest("GNU Make is required for the parse-time profile check")
        probe = "nk-print-runtime-profile: ; @echo NK_RUNTIME_PROFILE_HASH=$(RUNTIME_PROFILE_HASH)"
        hashes: dict[tuple[str, str], str] = {}
        with tempfile.TemporaryDirectory() as tmp:
            build_root = Path(tmp) / "build"
            for available, cflags in (("yes", "-I/nk-ttf-a"), ("yes", "-I/nk-ttf-b"), ("", "")):
                proc = subprocess.run(
                    [make, "--no-print-directory", "-s", "--eval", probe, "nk-print-runtime-profile",
                     f"BUILD_ROOT={build_root.as_posix()}", f"BUILD_DIR={(build_root / 'ttf').as_posix()}",
                     f"SDL3_TTF_AVAILABLE={available}", f"SDL3_TTF_CFLAGS={cflags}"],
                    cwd=ROOT, capture_output=True, text=True, timeout=300,
                )
                self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)
                found = re.findall(r"(?m)^NK_RUNTIME_PROFILE_HASH=(\S+)$", proc.stdout)
                self.assertEqual(len(found), 1, proc.stdout)
                hashes[(available, cflags)] = found[0]
        self.assertEqual(len(set(hashes.values())), 3, hashes)

    def test_an_explicit_hst_build_without_a_manifest_fails_closed(self):
        """GAME_NAME=hst with no title configuration must refuse, not build generically."""
        makefile = read_makefile(ROOT)
        self.assertIn("TITLE_CONFIG_HST_UNBOUND := 1", makefile)
        # The refusal is attached to the generated artifact, so it fires exactly when a
        # runtime object would be produced -- never for diagnostics or cleanup.
        rule = makefile.split("$(TITLE_CONFIG_HEADER): ", 1)[1].split("\n\n", 1)[0]
        self.assertIn("ifeq ($(TITLE_CONFIG_HST_UNBOUND),1)", rule)
        self.assertIn("$(error", rule)
        self.assertIn("TITLE_MANIFEST=<path>", rule)
        # The game-input-free selftests must not be dragged into that requirement.
        self.assertIn("GENERIC_TITLE_CONFIG_HEADER", makefile)
        # The thread selftest compiles and links with HLE_THREAD_SELFTEST_CFLAGS (#4169).
        thread_flags = makefile.split("\nHLE_THREAD_SELFTEST_CFLAGS =", 1)[1].split("\n\n", 1)[0]
        thread_link = makefile.split("\nHLE_THREAD_SELFTEST_LINK =", 1)[1].split("\n", 1)[0]
        self.assertIn("$(HLE_THREAD_SELFTEST_CFLAGS)", thread_link)
        for target, recipe in (("hle-thread-selftest-build", thread_flags),
                               ("$(PSP_ORACLE_SMOKE_EXE)",
                                makefile.split("$(PSP_ORACLE_SMOKE_EXE):", 1)[1].split("\n\n", 1)[0])):
            self.assertIn("$(GENERIC_TITLE_CONFIG_DIR)", recipe,
                          f"{target} must build against a title-neutral configuration")


class RoleUidsAreOutcomesNotConfiguration(unittest.TestCase):
    """The role UIDs must never be title configuration, nor a numeric default."""

    SCHED = ROOT / "src" / "rt" / "sched.c"

    def test_role_uids_are_not_manifest_fields(self):
        published = set(title_manifest.RUNTIME_BINDING_FIELDS)
        for forbidden in ("root_uid", "worker_uid", "launcher_uid", "root_thread_uid"):
            self.assertNotIn(
                forbidden, published,
                "a role UID is an outcome of allocation and must not become title configuration",
            )

    def test_role_globals_start_uncaptured(self):
        source = self.SCHED.read_text(encoding="utf-8")
        for role in ("g_root_uid", "g_worker_uid", "g_launcher_uid"):
            self.assertRegex(
                source, rf"(?m)^uint32_t\s+{role}\s*=\s*SR_ROLE_UID_NONE;",
                f"{role} must not be seeded with a UID the allocator can hand out",
            )
        for historical in ("0x110u", "0x111u", "0x114u"):
            self.assertNotRegex(
                source, rf"(?m)^uint32_t\s+g_\w+_uid\s*=\s*{historical};",
                "a historical allocation must not be a role default",
            )

    def test_the_uid_pool_never_produces_the_absent_marker(self):
        hle = hle_sources.text()
        allocator = hle.split("uint32_t sr_alloc_uid(void) {", 1)[1].split("}", 1)[0]
        self.assertIn("SR_ROLE_UID_NONE", allocator)
        self.assertIn("s_uid == 0u", allocator)

    def test_the_headless_gate_stub_reports_no_role_and_agrees_on_the_marker(self):
        """The gate has no scheduler, so it cannot have earned a role identity."""
        stub = (ROOT / "tools" / "gate_stub.c").read_text(encoding="utf-8")
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        marker = re.search(r"#define SR_ROLE_UID_NONE (\S+)", header).group(1)
        self.assertEqual(
            re.search(r"#define SR_ROLE_UID_NONE (\S+)", stub).group(1), marker,
            "gate_stub.c restates SR_ROLE_UID_NONE; it must match recomp.h",
        )
        for accessor in ("sched_root_uid", "sched_worker_uid", "sched_launcher_uid"):
            self.assertRegex(
                stub, rf"uint32_t {accessor}\(void\)\s*{{\s*return SR_ROLE_UID_NONE;",
                f"{accessor} in the headless gate must report an uncaptured role",
            )

    def test_role_questions_go_through_failclosed_predicates(self):
        header = (ROOT / "src" / "rt" / "recomp.h").read_text(encoding="utf-8")
        for name in ("sched_uid_is_root", "sched_uid_is_worker", "sched_uid_is_launcher",
                     "sched_current_is_worker", "sched_current_is_launcher",
                     "sched_role_uid_captured", "SR_ROLE_UID_NONE"):
            self.assertIn(name, header)
        # UID 0 is PSP's "current thread" value; it must be rejected by the matcher, so a
        # role question asked with no current thread can never answer yes.
        matcher = self.SCHED.read_text(encoding="utf-8")
        matcher = matcher.split("static int role_uid_matches(", 1)[1].split("\n}", 1)[0]
        self.assertIn("uid == 0u", matcher)
        self.assertIn("role_uid == SR_ROLE_UID_NONE", matcher)


class TitleConfigIdentityIsLoadBearing(unittest.TestCase):
    """The generated header must be regenerated by every change of effective configuration.

    The rest of this file checks the *shape* of the fail-closed refusal. That is not the
    same claim: a refusal written into a recipe only fires when Make decides to run that
    recipe. These tests drive the real Makefile across real transitions and read the
    artifact it leaves behind, because the defect they exist for was invisible to every
    source-shape assertion -- an incremental build simply did not run the recipe.

    Before the title-config identity stamp, `make GAME_NAME=hst` with no TITLE_MANIFEST
    exited 0 on an incremental tree, recorded the generic digest in runtime_profile.json,
    and recompiled title_config.o against the previous title's header.
    """
    make: str

    @classmethod
    def setUpClass(cls) -> None:
        make = shutil.which("mingw32-make") or shutil.which("make")
        if not make:
            raise unittest.SkipTest("GNU Make is required")
        cls.make = make

    def setUp(self) -> None:
        self.temp = tempfile.TemporaryDirectory(prefix="nakagawa-title-identity-")
        self.addCleanup(self.temp.cleanup)
        self.build = Path(self.temp.name) / "b"
        self.build.mkdir()
        # Work on copies. These tests deliberately manipulate manifest mtimes and bodies,
        # and a tracked fixture left edited by an interrupted run would corrupt every
        # other assertion in this file.
        self.fixture_a = Path(self.temp.name) / FIXTURE_A.name
        self.fixture_b = Path(self.temp.name) / FIXTURE_B.name
        shutil.copyfile(FIXTURE_A, self.fixture_a)
        shutil.copyfile(FIXTURE_B, self.fixture_b)

    @property
    def header(self) -> Path:
        return self.build / "sr_title_config.h"

    def make_header(self, *, game: str, manifest: Path | None):
        """Ask Make for the generated header alone. No compiler is involved."""
        argv = [self.make, "--no-print-directory", f"GAME_NAME={game}",
                f"BUILD_ROOT={self.build.as_posix()}", f"BUILD_DIR={self.build.as_posix()}"]
        if manifest is not None:
            argv.append(f"TITLE_MANIFEST={manifest.as_posix()}")
        argv.append((self.build / "sr_title_config.h").as_posix())
        return subprocess.run(argv, capture_output=True, text=True, cwd=ROOT)

    def source_id(self) -> str:
        match = re.search(r'#define SR_TITLE_CONFIG_SOURCE_ID "([^"]*)"',
                          self.header.read_text(encoding="utf-8"))
        self.assertIsNotNone(match, "the generated header must name its source")
        assert match is not None
        return match.group(1)

    def title_id(self, manifest: Path) -> str:
        returned: str = json.loads(manifest.read_text(encoding="utf-8"))["id"]
        return returned

    def test_a_bound_build_produces_that_title_s_configuration(self) -> None:
        self.assertEqual(self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
        self.assertEqual(self.source_id(), self.title_id(self.fixture_a))

    def test_an_incremental_hst_build_without_a_manifest_still_fails_closed(self) -> None:
        """The regression. A tree that already holds a title-bound header must not let
        GAME_NAME=hst build generically just because the header looks up to date."""
        self.assertEqual(self.make_header(game="hst", manifest=self.fixture_a).returncode, 0)
        self.assertEqual(self.source_id(), self.title_id(self.fixture_a))

        unbound = self.make_header(game="hst", manifest=None)
        self.assertNotEqual(unbound.returncode, 0,
                            "an incremental unbound HST build must refuse, not succeed")
        self.assertIn("needs a validated title manifest", unbound.stderr + unbound.stdout)

    def test_an_incremental_generic_header_is_not_reused_by_a_bound_build(self) -> None:
        """The other direction, and the one that silently ships a runtime with no
        bindings: a manifest older than an existing generic header used to leave that
        header in place while the runtime profile recorded the title's digest."""
        self.assertEqual(self.make_header(game="fixture", manifest=None).returncode, 0)
        self.assertEqual(self.source_id(), "none")

        # Force the pathological mtime order the defect depended on.
        stale = self.header.stat().st_mtime - 86400
        os.utime(self.fixture_a, (stale, stale))
        try:
            self.assertEqual(
                self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
            self.assertEqual(
                self.source_id(), self.title_id(self.fixture_a),
                "a generic header was reused for a title-bound build")
        finally:
            now = time.time()
            os.utime(self.fixture_a, (now, now))

    def test_switching_between_two_titles_regenerates_the_header(self) -> None:
        for fixture in (self.fixture_a, self.fixture_b, self.fixture_a):
            with self.subTest(fixture=fixture.name):
                self.assertEqual(
                    self.make_header(game="fixture", manifest=fixture).returncode, 0)
                self.assertEqual(self.source_id(), self.title_id(fixture))

    def test_an_unchanged_configuration_is_not_regenerated(self) -> None:
        """The stamp must not turn every build into a rewrite: a regenerated header would
        recompile title_config.o, and through the profile hash, every runtime object."""
        self.assertEqual(self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
        before = self.header.stat().st_mtime_ns
        second = self.make_header(game="fixture", manifest=self.fixture_a)
        self.assertEqual(second.returncode, 0)
        self.assertEqual(self.header.stat().st_mtime_ns, before,
                         "an unchanged configuration must not rewrite the header")
        self.assertNotIn("title runtime config:", second.stdout,
                         "the generator must not run for an unchanged configuration")

    def test_touching_the_manifest_without_changing_it_is_not_a_new_configuration(self):
        """Identity is content-addressed, so an mtime bump alone must be inert."""
        self.assertEqual(self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
        before = self.header.stat().st_mtime_ns
        now = time.time()
        os.utime(self.fixture_a, (now, now))
        self.assertEqual(self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
        self.assertEqual(self.header.stat().st_mtime_ns, before)

    def test_a_changed_manifest_body_is_a_new_configuration(self) -> None:
        self.assertEqual(self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
        original = self.fixture_a.read_bytes()
        edited = json.loads(original.decode("utf-8"))
        edited["runtime_bindings"]["fallback_entry"] += 4
        expected = f"0x{edited['runtime_bindings']['fallback_entry']:08x}u"
        self.fixture_a.write_bytes(
            (json.dumps(edited, indent=2) + "\n").encode("utf-8"))
        try:
            self.assertEqual(
                self.make_header(game="fixture", manifest=self.fixture_a).returncode, 0)
            self.assertIn(f"#define SR_TITLE_CONFIG_FALLBACK_ENTRY {expected}",
                          self.header.read_text(encoding="utf-8"))
        finally:
            self.fixture_a.write_bytes(original)


class TitleConfigIdentityWiring(unittest.TestCase):
    """Source-shape guards for the parts of the mechanism the transitions rely on.

    These fail fast and everywhere, including where GNU Make is unavailable. They are
    tier-4 and do not substitute for TitleConfigIdentityIsLoadBearing above.
    """

    def setUp(self) -> None:
        self.makefile = read_makefile(ROOT)

    def test_the_identity_includes_the_configuration_digest_and_the_unbound_state(self):
        line = next(line for line in self.makefile.splitlines()
                    if line.startswith("TITLE_CONFIG_IDENTITY :="))
        self.assertIn("$(TITLE_CONFIG_DIGEST)", line)
        # The HST-unbound state shares the GENERIC digest, so the digest alone cannot
        # distinguish "generic build" from "HST build that must refuse".
        self.assertIn("TITLE_CONFIG_HST_UNBOUND", line)

    def test_the_generated_header_depends_on_the_identity_stamp(self) -> None:
        rule = self.makefile.split("$(TITLE_CONFIG_HEADER): ", 1)[1].split("\n\n", 1)[0]
        prerequisites = rule.splitlines()[0]
        self.assertIn("$(TITLE_CONFIG_STAMP)", prerequisites)
        # Prerequisite on the manifest FILE is not a substitute and must not be relied on:
        # it disappears entirely from this line when TITLE_MANIFEST is empty.
        self.assertNotIn("$(strip $(TITLE_MANIFEST))", prerequisites)

    def test_the_stamp_deletes_the_header_it_supersedes(self) -> None:
        """Freshness by deletion, not by mtime: a changed identity and a regenerated
        header can land inside one filesystem timestamp tick."""
        rule = self.makefile.split("$(TITLE_CONFIG_STAMP): ", 1)[1].split("\n\n", 1)[0]
        self.assertIn('--invalidate "$(TITLE_CONFIG_HEADER)"', rule)
        self.assertIn('--stale-glob ".title-config-*"', rule)

    def test_the_stamp_is_included_so_make_restarts_before_judging_freshness(self) -> None:
        line = next(line for line in self.makefile.splitlines()
                    if line.startswith("-include $(CODEGEN_PROFILE_STAMP)"))
        self.assertIn("$(TITLE_CONFIG_STAMP)", line)

    def test_the_stamp_subcommand_actually_supports_invalidation(self) -> None:
        """The Makefile above passes --invalidate to `build_profile.py stamp`. If that
        option were dropped the build would fail loudly -- but a silently ignored option
        would not, so assert the tool really deletes the named file."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            victim = root / "sr_title_config.h"
            victim.write_text("stale\n", encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "build_profile.py"), "stamp",
                 "--output", str(root / ".title-config-one"),
                 "--stale-glob", ".title-config-*", "--value", "one",
                 "--invalidate", str(victim)],
                capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertFalse(victim.exists(), "--invalidate must delete the named file")
            # A repeat activation of the SAME flavour must be inert, or every build would
            # delete a header it is about to need.
            victim.write_text("fresh\n", encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(ROOT / "tools" / "build_profile.py"), "stamp",
                 "--output", str(root / ".title-config-one"),
                 "--stale-glob", ".title-config-*", "--value", "one",
                 "--invalidate", str(victim)],
                capture_output=True, text=True, cwd=ROOT)
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertTrue(victim.exists(),
                            "an unchanged flavour must not invalidate anything")


class RetiredHleAssistBindingTests(unittest.TestCase):
    """The frame-latch, display bring-up and runtime-sync assists are retired (#363).

    Their reserved-target, duplicate-mode and distinct-address rules left with them. What
    stays pinned is the migration contract: a manifest that still names one fails with
    the named HLE_TITLE_ASSIST_RETIRED error, the schema and the generator no longer
    publish any of them, and no generated header carries their macros or validity bits.
    """

    #: The shapes these fields had while they were live, so the refusal is shown for a
    #: manifest that WAS valid and not for a malformed one. Synthetic addresses only.
    LEGACY = {
        "frame_ready_latch_addr": 0x08905004,
        "display_bringup": {
            "malloc_entry": 0x08901000,
            "vblank_device_init_entry": 0x08901010,
            "render_context_init_entry": 0x08901020,
            "render_context_magic_addr": 0x08902000,
            "render_table_ready_flag_addr": 0x08902004,
            "render_context_word_addr": 0x08902008,
        },
        "runtime_sync": {
            "config_base": 0x08903000,
            "sema_name_ptr": 0x08903020,
            "wrappers": [{"mode": 0, "enter": 0x08904000, "leave": 0x08904004}],
        },
    }

    #: Substrings of the macros and validity bits the generated header used to carry.
    RETIRED_HEADER_TOKENS = ("FRAME_READY_LATCH", "FRAME_LATCH", "DISPLAY_BRINGUP",
                             "RUNTIME_SYNC")

    def assert_retired(self, manifest: dict, path: str) -> None:
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(manifest)
        self.assertIn(path, str(caught.exception))
        self.assertIn(title_manifest.HLE_ASSIST_RETIRED_MESSAGE, str(caught.exception))

    def test_every_retired_field_is_refused_with_the_named_error(self) -> None:
        self.assertEqual(set(self.LEGACY), set(title_manifest.RETIRED_HLE_ASSIST_BINDINGS))
        self.assertTrue(
            title_manifest.HLE_ASSIST_RETIRED_MESSAGE.startswith("HLE_TITLE_ASSIST_RETIRED:"))
        for field, value in self.LEGACY.items():
            with self.subTest(field=field):
                self.assertEqual(title_manifest.retired_binding_message(field),
                                 title_manifest.HLE_ASSIST_RETIRED_MESSAGE)
                # Beside a live binding, and alone in the block: the migration error
                # wins over both "unknown field" and "configure at least one binding".
                beside = base_manifest(fallback_entry=0x08900100)
                beside["runtime_bindings"][field] = value
                self.assert_retired(beside, f"runtime_bindings.{field}")
                self.assert_retired(base_manifest(**{field: value}), f"runtime_bindings.{field}")

    def test_retired_fields_cannot_be_declared_required(self) -> None:
        for field in self.LEGACY:
            with self.subTest(field=field):
                manifest = base_manifest(fallback_entry=0x08900100)
                manifest["required_runtime_bindings"] = [field]
                self.assert_retired(manifest, "required_runtime_bindings[0]")

    def test_schema_and_generator_no_longer_publish_them(self) -> None:
        schema = json.loads(
            (ROOT / "assets" / "title_manifest.schema.json").read_text(encoding="utf-8"))
        for name in ("displayBringup", "runtimeSync", "runtimeSyncWrapper"):
            self.assertNotIn(name, schema["$defs"])
        published = set(schema["$defs"]["runtimeBindings"]["properties"])
        declarable = set(schema["properties"]["required_runtime_bindings"]["items"]["enum"])
        generated = set(title_runtime_config.FIELD_BITS) | set(title_runtime_config.OBJECT_BITS)
        for field in self.LEGACY:
            with self.subTest(field=field):
                self.assertIn(field, title_manifest.RETIRED_RUNTIME_BINDING_FIELDS)
                self.assertNotIn(field, published)
                self.assertNotIn(field, declarable)
                self.assertNotIn(field, title_manifest.DECLARABLE_BINDING_FAMILIES)
                self.assertNotIn(field, generated)
        self.assertEqual(title_manifest.RUNTIME_BINDING_OBJECTS, ())
        self.assertEqual(title_runtime_config.OBJECT_BITS, {})

    def test_generated_headers_carry_no_retired_macro_or_validity_bit(self) -> None:
        self.assertGreaterEqual(title_runtime_config.GENERATED_SCHEMA_VERSION, 11,
                                "the header contract must have moved past the version "
                                "that carried the retired assists")
        for label, manifest in (
                ("generic", None),
                (FIXTURE_A.name, json.loads(FIXTURE_A.read_text(encoding="utf-8"))),
                (FIXTURE_B.name, json.loads(FIXTURE_B.read_text(encoding="utf-8")))):
            with self.subTest(config=label):
                header = title_runtime_config.render_header(
                    title_runtime_config.bindings_from_manifest(manifest))
                for token in self.RETIRED_HEADER_TOKENS:
                    self.assertNotIn(token, header)

    def test_the_generator_refuses_a_retired_binding_that_bypassed_validation(self) -> None:
        for field, value in self.LEGACY.items():
            with self.subTest(field=field):
                config = title_runtime_config.bindings_from_manifest(None)
                config["bindings"][field] = value
                with self.assertRaises(title_runtime_config.TitleRuntimeConfigError) as caught:
                    title_runtime_config.render_header(config)
                self.assertIn("no runtime representation", str(caught.exception))
                self.assertIn(field, str(caught.exception))


class RequiredRuntimeBindingsTests(unittest.TestCase):
    """The whole-family omission hole, and the declaration that closes it.

    Every test here is a FAIL-BEFORE test in the strict sense: each manifest
    below is accepted by the validator WITHOUT the ``required_runtime_bindings``
    key -- that is the shape the regression shipped in -- and rejected with it.
    ``test_omission_is_still_legal_without_the_declaration`` pins the "before"
    half so the pair cannot rot into a vacuous assertion.
    """

    #: A complete, valid binding set, used as what is configured while another family
    #: goes missing. Addresses are synthetic fixture values, not any title's.
    CONFIGURED = {"schema_version": 1, "fallback_entry": 0x08900100}

    def manifest(self, *, bindings=None, required=None):
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        if bindings is None:
            m.pop("runtime_bindings", None)
        else:
            m["runtime_bindings"] = bindings
        if required is not None:
            m["required_runtime_bindings"] = required
        return m

    def assert_rejects(self, manifest, fragment):
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(manifest)
        self.assertIn(fragment, str(caught.exception))

    # ---- the "before" half: this is exactly what used to pass silently ----

    def test_omission_is_still_legal_without_the_declaration(self) -> None:
        """No declaration: every omission shape validates, as it always has.

        This is the regression's actual shape. It stays legal on purpose --
        a title that does not need these facilities must remain valid -- which
        is why the declaration, not a global mandate, is the fix.
        """
        for label, bindings in (
            ("whole block absent", None),
            ("family absent", dict(self.CONFIGURED)),
        ):
            with self.subTest(shape=label):
                normalized = title_manifest.validate_manifest(self.manifest(bindings=bindings))
                self.assertNotIn("worker_thread_entry", normalized.get("runtime_bindings") or {})

    def test_omitted_family_generates_a_disabled_binding(self) -> None:
        """And it generates cleanly, which is why the runtime never noticed."""
        config = title_runtime_config.bindings_from_manifest(
            self.manifest(bindings=dict(self.CONFIGURED)))
        self.assertNotIn("worker_thread_entry", config["bindings"])
        self.assertIn("#define SR_TITLE_CONFIG_WORKER_THREAD_ENTRY 0x00000000u",
                      title_runtime_config.render_header(config))

    # ---- the "after" half: the same shapes, now declared and refused ----

    def test_absent_family_rejected_when_required(self) -> None:
        self.assert_rejects(
            self.manifest(bindings=dict(self.CONFIGURED), required=["worker_thread_entry"]),
            "does not configure: worker_thread_entry")

    def test_absent_runtime_bindings_block_rejected_when_required(self) -> None:
        """The widest shape: no bindings block at all."""
        self.assert_rejects(
            self.manifest(bindings=None,
                          required=["launcher_thread_entry", "worker_thread_entry"]),
            "does not configure: launcher_thread_entry, worker_thread_entry")

    def test_absent_scalar_binding_rejected_when_required(self) -> None:
        for field in ("fallback_entry", "worker_thread_entry", "launcher_thread_entry",
                      "expected_data_file_count"):
            with self.subTest(field=field):
                # Something else is configured, so only the required field is missing.
                other = ({"schema_version": 1, "worker_thread_entry": 0x08900200}
                         if field == "fallback_entry" else dict(self.CONFIGURED))
                self.assert_rejects(
                    self.manifest(bindings=other, required=[field]),
                    f"does not configure: {field}")

    def test_retired_libfont_ready_binding_has_named_error(self) -> None:
        manifest = self.manifest(bindings={"schema_version": 1, "fallback_entry": 0x08900100})
        manifest["runtime_bindings"]["libfont_ready_flag_addr"] = 0x08900200
        self.assert_rejects(
            manifest,
            "LIBFONT_READY_FLAG_RETIRED: host readiness injection is not supported yet",
        )

    def test_zero_required_scalar_rejected(self) -> None:
        self.assert_rejects(
            self.manifest(bindings={"schema_version": 1, "fallback_entry": 0x08900100,
                                    "worker_thread_entry": 0},
                          required=["worker_thread_entry"]),
            "must not be zero")

    def test_generation_refuses_a_required_family_it_cannot_emit(self) -> None:
        """The generator is a second gate, so no build path emits zero macros
        for a family the title says it requires."""
        manifest = self.manifest(bindings=dict(self.CONFIGURED),
                                 required=["worker_thread_entry"])
        with self.assertRaises((title_manifest.TitleManifestError,
                                title_runtime_config.TitleRuntimeConfigError)) as caught:
            title_runtime_config.bindings_from_manifest(manifest)
        self.assertIn("worker_thread_entry", str(caught.exception))

    # ---- the declaration itself must fail closed ----

    def test_complete_required_family_accepted(self) -> None:
        normalized = title_manifest.validate_manifest(
            self.manifest(bindings=dict(self.CONFIGURED), required=["fallback_entry"]))
        self.assertEqual(normalized["required_runtime_bindings"], ["fallback_entry"])
        self.assertIn("fallback_entry", normalized["runtime_bindings"])

    def test_unknown_family_name_rejected(self) -> None:
        """A typo must not silently declare nothing and reopen the hole."""
        for name in ("fallback_entries", "fallbackentry", "not_a_family"):
            with self.subTest(name=name):
                self.assert_rejects(
                    self.manifest(bindings=dict(self.CONFIGURED), required=[name]),
                    "is not a runtime binding family")

    def test_duplicate_and_malformed_declarations_rejected(self) -> None:
        self.assert_rejects(
            self.manifest(bindings=dict(self.CONFIGURED),
                          required=["fallback_entry", "fallback_entry"]),
            "duplicate required binding family")
        bad_values: tuple[object, ...] = ({}, "fallback_entry", 7, [5], [None])
        for bad in bad_values:
            with self.subTest(value=bad):
                with self.assertRaises(title_manifest.TitleManifestError):
                    title_manifest.validate_manifest(
                        self.manifest(bindings=dict(self.CONFIGURED), required=bad))

    def test_empty_declaration_is_legal_and_requires_nothing(self) -> None:
        normalized = title_manifest.validate_manifest(self.manifest(bindings=None, required=[]))
        self.assertEqual(normalized["required_runtime_bindings"], [])

    def test_every_declarable_family_can_actually_be_satisfied(self) -> None:
        """The declarable set is the schema's own family list, so no name in it
        can be impossible to configure."""
        self.assertEqual(
            set(title_manifest.DECLARABLE_BINDING_FAMILIES),
            set(title_manifest.RUNTIME_BINDING_FIELDS)
            | set(title_manifest.RUNTIME_BINDING_COUNTS)
            | set(title_manifest.RUNTIME_BINDING_COLLECTIONS)
            | set(title_manifest.RUNTIME_BINDING_OBJECTS))


class ExpectedDataFileCountTests(unittest.TestCase):
    """Slice B hardening: bounded, zero-disabled, malformed/absurd, mismatch."""

    def test_positive_bounded(self) -> None:
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": 56672}
        normalized = title_manifest.validate_manifest(m)
        self.assertEqual(normalized["runtime_bindings"]["expected_data_file_count"], 56672)
        cfg = title_runtime_config.bindings_from_manifest(m)
        header = title_runtime_config.render_header(cfg)
        self.assertIn("#define SR_TITLE_CONFIG_EXPECTED_DATA_FILE_COUNT 56672u", header)
        self.assertIn("SR_TITLE_CFG_EXPECTED_DATA_FILE_COUNT", header)

    def test_zero_means_disabled_only_for_generic(self) -> None:
        cfg = title_runtime_config.bindings_from_manifest(None)
        header = title_runtime_config.render_header(cfg)
        self.assertIn("#define SR_TITLE_CONFIG_EXPECTED_DATA_FILE_COUNT 0u", header)
        self.assertNotIn("SR_TITLE_CFG_EXPECTED_DATA_FILE_COUNT", header)
        self.assertEqual(title_runtime_config.bindings_from_manifest(None)["bindings"], {})

    def test_zero_explicitly_rejected(self) -> None:
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": 0}
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(m)
        self.assertIn("must be > 0", str(caught.exception))

    def test_malformed_rejected(self) -> None:
        for bad, fragment in (("56672", "must be an integer"), (56672.0, "must be an integer"), (-1, "must be in range")):
            with self.subTest(bad=bad):
                m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
                m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": bad}
                with self.assertRaises(title_manifest.TitleManifestError) as caught:
                    title_manifest.validate_manifest(m)
                self.assertIn(fragment, str(caught.exception))

    def test_absurd_rejected(self) -> None:
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": 2000000}
        with self.assertRaises(title_manifest.TitleManifestError) as caught:
            title_manifest.validate_manifest(m)
        self.assertIn("must be in range", str(caught.exception))

    def test_configured_count_reaches_the_runtime_header(self) -> None:
        # This pins only the hand-off: the configured count reaches the generated header the
        # runtime accessor reads, so the census is not silently disabled. The mismatch itself
        # is refused in src/rt/hle_data.c (data_validate_index, data_validate_archive_index);
        # tools.test_hle_title_config_behavior's configured run executes that refusal for a
        # loose root and an archive (TITLE_CONFIG_DATA_CENSUS ... loose=refused archive=refused).
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": 56672}
        cfg = title_runtime_config.bindings_from_manifest(m)
        self.assertEqual(cfg["bindings"]["expected_data_file_count"], 56672)
        header = title_runtime_config.render_header(cfg)
        self.assertIn("56672u", header)
        # A different enumerated count must not be silently accepted — the runtime will
        # compare index.count against this value and fail closed (see src/rt/hle.c).

    def test_absence_cannot_weaken_validation_for_declared_binding(self) -> None:
        # A manifest that declares the binding must be validated; omitting it is a
        # different configuration, not a way to weaken the declared one.
        m = json.loads(FIXTURE_A.read_text(encoding="utf-8"))
        m["runtime_bindings"] = {"schema_version": 1, "expected_data_file_count": 56672}
        normalized = title_manifest.validate_manifest(m)
        self.assertIn("expected_data_file_count", normalized["runtime_bindings"])
        # Generic (no block) has no expectation — 0 — but HST's explicit GAME_NAME=hst
        # without a manifest is a build-time refusal, not a silent generic fallback.


class GuestModuleList(unittest.TestCase):
    """The runtime half of the one-source module base: same list the recompiler uses."""

    def test_generic_build_has_no_guest_modules(self) -> None:
        header = title_runtime_config.render_header(title_runtime_config.bindings_from_manifest(None))
        self.assertIn("#define SR_TITLE_CONFIG_GUEST_MODULE_COUNT 0", header)

    def test_guest_modules_render_with_path_and_base(self) -> None:
        config = title_runtime_config.bindings_from_manifest(None)
        config["guest_modules"] = [{
            "name": "a.prx", "guest_path": "disc0:/m/a.prx",
            "load_address": 0x09EC7F00, "required": True,
        }]
        header = title_runtime_config.render_header(config)
        self.assertIn("#define SR_TITLE_CONFIG_GUEST_MODULE_COUNT 1", header)
        self.assertIn('SR_TITLE_CFG_GUEST_MODULE("a.prx", "disc0:/m/a.prx", 0x09ec7f00u, 1u, 0u)', header)
        other = dict(config, guest_modules=[dict(config["guest_modules"][0], load_address=0x09EC8000)])
        self.assertNotEqual(title_runtime_config.config_digest(config), title_runtime_config.config_digest(other))

    def test_runtime_placed_module_renders_without_a_base(self) -> None:
        manifest = title_manifest.load_manifest(ROOT / "assets" / "titles" / "synthetic.json")
        manifest["modules"] = [{
            "name": "level01.prx", "required": True, "role": "guest-prx", "placement": "runtime",
            "guest_path": "disc0:/PSP_GAME/USRDIR/level01.prx",
        }]
        config = title_runtime_config.bindings_from_manifest(manifest)
        self.assertEqual(config["guest_modules"], [{
            "name": "level01.prx", "load_address": 0, "guest_path": "disc0:/PSP_GAME/USRDIR/level01.prx",
            "required": True, "placement": "runtime",
        }])
        header = title_runtime_config.render_header(config)
        self.assertIn('SR_TITLE_CFG_GUEST_MODULE("level01.prx", "disc0:/PSP_GAME/USRDIR/level01.prx", '
                      '0x00000000u, 1u, 1u)', header)
        fixed = title_runtime_config.bindings_from_manifest(
            title_manifest.load_manifest(ROOT / "assets" / "titles" / "synthetic.json"))
        self.assertEqual(fixed["guest_modules"][0]["placement"], "fixed")
        self.assertNotEqual(title_runtime_config.config_digest(config),
                            title_runtime_config.config_digest(fixed))

    def test_unembeddable_strings_are_refused(self) -> None:
        config = title_runtime_config.bindings_from_manifest(None)
        config["guest_modules"] = [{
            "name": 'a"b.prx', "guest_path": "", "load_address": 0x09EC7F00,
            "required": False,
        }]
        with self.assertRaises(title_runtime_config.TitleRuntimeConfigError):
            title_runtime_config.render_header(config)


if __name__ == "__main__":
    unittest.main()
