# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors

import contextlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import padscript_from_log as padscript


class TestPadscriptFromLog(unittest.TestCase):
    def test_short_press_is_expanded(self):
        transitions = padscript.parse_transitions(
            [
                "ctrl_latch: vcount=3191 buttons 0x0000 -> 0x4000 lx=128 ly=128\n",
                "ctrl_latch: vcount=3192 buttons 0x4000 -> 0x0000 lx=128 ly=128\n",
            ]
        )
        self.assertEqual(
            padscript.pulses_from_transitions(transitions),
            [padscript.Pulse(3191, 0x4000, 8)],
        )

    def test_long_press_keeps_recorded_width(self):
        transitions = [
            padscript.Transition(10, 0, 0x8),
            padscript.Transition(30, 0x8, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=4),
            [padscript.Pulse(10, 0x8, 20)],
        )

    def test_mask_change_splits_spans(self):
        transitions = [
            padscript.Transition(10, 0, 0x10),
            padscript.Transition(12, 0x10, 0x50),
            padscript.Transition(15, 0x50, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=1),
            [
                padscript.Pulse(10, 0x10, 2),
                padscript.Pulse(12, 0x50, 3),
            ],
        )

    def test_widened_press_never_overlaps_the_next_press_into_a_chord(self):
        # X tapped at 10, O at 12: widening X to 8 vblanks would replay X+O at 12..17.
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(11, 0x4000, 0),
            padscript.Transition(12, 0, 0x2000),
            padscript.Transition(13, 0x2000, 0),
        ]
        pulses = padscript.pulses_from_transitions(transitions, minimum_width=8)
        self.assertEqual(pulses, [padscript.Pulse(10, 0x4000, 2), padscript.Pulse(12, 0x2000, 8)])
        self.assertLessEqual(pulses[0].frame + pulses[0].width, pulses[1].frame)

    def test_double_tap_keeps_a_released_vblank_between_the_presses(self):
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(11, 0x4000, 0),
            padscript.Transition(12, 0, 0x4000),
            padscript.Transition(13, 0x4000, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=8),
            [padscript.Pulse(10, 0x4000, 1), padscript.Pulse(12, 0x4000, 8)],
        )

    def test_backwards_vcount_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "moved backwards"):
            padscript.parse_transitions(
                [
                    "ctrl_latch: vcount=20 buttons 0x0000 -> 0x0008\n",
                    "ctrl_latch: vcount=10 buttons 0x0008 -> 0x0000\n",
                ]
            )

    def test_render_is_accepted_comment_free_format(self):
        self.assertEqual(
            padscript.render_padscript([padscript.Pulse(42, 0x4000, 12)]),
            "42 0x4000 12\n",
        )

    def test_adjacent_identical_states_are_coalesced(self):
        transitions = [
            padscript.Transition(10, 0, 0x8),
            padscript.Transition(20, 0x8, 0x8),
            padscript.Transition(30, 0x8, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions),
            [padscript.Pulse(10, 0x8, 20)],
        )

    def test_duplicate_vcount_transitions_do_not_emit_zero_width_spans(self):
        # The zero-width 0x8 press is kept for one vblank, not dropped. It is not expanded to the
        # minimum width: the 0x10 row starts at the same vcount, and the runtime ORs overlapping
        # rows, so a wider 0x8 row would replay the 0x18 chord for vblanks the recording never held.
        transitions = [
            padscript.Transition(10, 0, 0x8),
            padscript.Transition(10, 0x8, 0x10),
            padscript.Transition(20, 0x10, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions),
            [padscript.Pulse(10, 0x8, 1), padscript.Pulse(10, 0x10, 10)],
        )

    def test_same_vcount_press_and_release_is_expanded_not_dropped(self):
        transitions = [
            padscript.Transition(5, 0, 0x8),
            padscript.Transition(5, 0x8, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions),
            [padscript.Pulse(5, 0x8, 8)],
        )

    def test_stick_only_move_becomes_a_row_with_stick_columns(self):
        transitions = padscript.parse_transitions(
            [
                "ctrl_latch: vcount=10 buttons 0x0000 -> 0x0000 lx=255 ly=128\n",
                "ctrl_latch: vcount=30 buttons 0x0000 -> 0x0000 lx=128 ly=128\n",
            ]
        )
        pulses = padscript.pulses_from_transitions(transitions)
        self.assertEqual(pulses, [padscript.Pulse(10, 0, 20, 255, 128)])
        self.assertEqual(padscript.render_padscript(pulses), "10 0x0000 20 255 128\n")

    def test_centred_stick_keeps_the_three_column_rows(self):
        transitions = padscript.parse_transitions(
            [
                "ctrl_latch: vcount=10 buttons 0x0000 -> 0x4000 lx=128 ly=128\n",
                "ctrl_latch: vcount=30 buttons 0x4000 -> 0x0000 lx=128 ly=128\n",
            ]
        )
        self.assertEqual(
            padscript.render_padscript(padscript.pulses_from_transitions(transitions)),
            "10 0x4000 20\n",
        )

    def test_stick_move_during_a_press_splits_it_without_lengthening_it(self):
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(15, 0x4000, 0x4000, 0, 128),
            padscript.Transition(17, 0x4000, 0),
        ]
        pulses = padscript.pulses_from_transitions(transitions, minimum_width=8)
        self.assertEqual(
            pulses,
            [padscript.Pulse(10, 0x4000, 5), padscript.Pulse(15, 0x4000, 3, 0, 128)],
        )
        # The press as a whole lasts the minimum width, as an unsplit press would.
        self.assertEqual(max(p.frame + p.width for p in pulses), 18)

    def test_stick_sweep_keeps_the_positions_the_stick_stayed_at(self):
        lines = [
            f"ctrl_latch: vcount={10 + i} buttons 0x0000 -> 0x0000 lx={130 + i} ly=128\n"
            for i in range(6)
        ]
        lines.append("ctrl_latch: vcount=40 buttons 0x0000 -> 0x0000 lx=128 ly=128\n")
        pulses = padscript.pulses_from_transitions(padscript.parse_transitions(lines))
        self.assertEqual(
            pulses,
            [padscript.Pulse(10, 0, 4, 133, 128), padscript.Pulse(14, 0, 26, 135, 128)],
        )
        exact = padscript.pulses_from_transitions(
            padscript.parse_transitions(lines), stick_min_width=1
        )
        self.assertEqual(len(exact), 6)

    def test_stick_jitter_back_to_the_same_position_is_dropped(self):
        transitions = [
            padscript.Transition(10, 0, 0, 200, 128),
            padscript.Transition(20, 0, 0, 201, 128),
            padscript.Transition(21, 0, 0, 200, 128),
            padscript.Transition(40, 0, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions),
            [padscript.Pulse(10, 0, 30, 200, 128)],
        )

    def test_stick_min_width_below_one_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "stick_min_width must be at least 1"):
            padscript.pulses_from_transitions([], stick_min_width=0)

    def test_log_that_ends_with_the_stick_held_keeps_a_minimum_width_row(self):
        transitions = [padscript.Transition(10, 0, 0, 0, 255)]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=6),
            [padscript.Pulse(10, 0, 6, 0, 255)],
        )

    def test_log_that_ends_inside_a_split_press_holds_the_press_its_minimum(self):
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(15, 0x4000, 0x4000, 255, 128),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=8),
            [padscript.Pulse(10, 0x4000, 5), padscript.Pulse(15, 0x4000, 3, 255, 128)],
        )

    def test_command_line_writes_stick_columns_and_honours_stick_min_width(self):
        lines = [
            "ctrl_latch: vcount=10 buttons 0x0000 -> 0x0000 lx=200 ly=128\n",
            "ctrl_latch: vcount=11 buttons 0x0000 -> 0x0000 lx=255 ly=128\n",
            "ctrl_latch: vcount=30 buttons 0x0000 -> 0x0000 lx=128 ly=128\n",
        ]
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "stderr.log"
            log.write_text("".join(lines), encoding="utf-8")
            for extra, expected in (
                ([], "10 0x0000 20 255 128\n"),
                (["--stick-min-width", "1"], "10 0x0000 1 200 128\n11 0x0000 19 255 128\n"),
            ):
                out = Path(temp) / "route.pad"
                argv = ["padscript_from_log.py", str(log), "-o", str(out), *extra]
                with mock.patch.object(sys, "argv", argv):
                    self.assertEqual(padscript.main(), 0)
                self.assertEqual(out.read_text(encoding="utf-8"), expected)

    def test_out_of_range_stick_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "stick position out of range"):
            padscript.parse_transitions(
                ["ctrl_latch: vcount=10 buttons 0x0000 -> 0x0000 lx=256 ly=128\n"]
            )

    def test_out_of_range_mask_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "out of range"):
            padscript.parse_transitions(
                ["ctrl_latch: vcount=10 buttons 0x0000 -> 0x100000000\n"]
            )

    def test_log_ending_held_warns_on_stderr_and_keeps_default_output(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "stderr.log"
            out = Path(temp) / "route.pad"
            log.write_text(
                "ctrl_latch: vcount=100 buttons 0x0000 -> 0x4000 lx=128 ly=128\n",
                encoding="utf-8",
            )
            argv = ["padscript_from_log.py", str(log), "-o", str(out)]
            stderr = io.StringIO()
            with mock.patch.object(sys, "argv", argv), contextlib.redirect_stderr(stderr):
                self.assertEqual(padscript.main(), 0)
            self.assertEqual(out.read_text(encoding="utf-8"), "100 0x4000 8\n")
            self.assertIn("100", stderr.getvalue())
            self.assertIn("0x4000", stderr.getvalue())

    def test_end_vcount_holds_unreleased_press_and_off_centre_stick_without_warning(self):
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "press.log"
            out = Path(temp) / "press.pad"
            log.write_text(
                "ctrl_latch: vcount=100 buttons 0x0000 -> 0x4000 lx=128 ly=128\n",
                encoding="utf-8",
            )
            argv = ["padscript_from_log.py", str(log), "-o", str(out), "--end-vcount", "5000"]
            stderr = io.StringIO()
            with mock.patch.object(sys, "argv", argv), contextlib.redirect_stderr(stderr):
                self.assertEqual(padscript.main(), 0)
            self.assertEqual(out.read_text(encoding="utf-8"), "100 0x4000 4900\n")
            self.assertEqual(stderr.getvalue(), "")

            stick_log = Path(temp) / "stick.log"
            stick_out = Path(temp) / "stick.pad"
            stick_log.write_text(
                "ctrl_latch: vcount=100 buttons 0x0000 -> 0x0000 lx=0 ly=255\n",
                encoding="utf-8",
            )
            stick_argv = [
                "padscript_from_log.py",
                str(stick_log),
                "-o",
                str(stick_out),
                "--end-vcount",
                "5000",
            ]
            stick_stderr = io.StringIO()
            with (
                mock.patch.object(sys, "argv", stick_argv),
                contextlib.redirect_stderr(stick_stderr),
            ):
                self.assertEqual(padscript.main(), 0)
            self.assertEqual(stick_out.read_text(encoding="utf-8"), "100 0x0000 4900 0 255\n")
            self.assertEqual(stick_stderr.getvalue(), "")

    def test_end_vcount_before_last_transition_is_rejected(self):
        transitions = [padscript.Transition(100, 0, 0x4000)]
        with self.assertRaisesRegex(ValueError, "end_vcount"):
            padscript.pulses_from_transitions(transitions, end_vcount=50)
        with self.assertRaisesRegex(ValueError, "end_vcount"):
            padscript.pulses_from_transitions([], end_vcount=-1)

    def test_parse_transitions_skips_noise_and_reads_prefixed_uppercase_hex_lines(self):
        """Stderr logs mix noise lines, prefixes, uppercase hex masks, and same-vcount latches."""
        transitions = padscript.parse_transitions(
            [
                "boot: initializing controller\n",
                "[hle] ctrl_latch: vcount=10 buttons 0x000A -> 0x00BC lx=128 ly=128\n",
                "debug: unrelated message\n",
                "ctrl_latch: vcount=10 buttons 0x00BC -> 0x0000 lx=128 ly=128\n",
            ]
        )
        self.assertEqual(
            transitions,
            [
                padscript.Transition(10, 0x000A, 0x00BC, 128, 128),
                padscript.Transition(10, 0x00BC, 0x0000, 128, 128),
            ],
        )

    def test_parse_transitions_defaults_missing_stick_columns_to_centre(self):
        """Log lines without lx/ly columns must default both stick axes to centred (128)."""
        transitions = padscript.parse_transitions(
            [
                "ctrl_latch: vcount=10 buttons 0x0000 -> 0x4000\n",
                "ctrl_latch: vcount=20 buttons 0x4000 -> 0x0000\n",
            ]
        )
        self.assertEqual(
            transitions,
            [
                padscript.Transition(10, 0x0000, 0x4000, 128, 128),
                padscript.Transition(20, 0x4000, 0x0000, 128, 128),
            ],
        )

    def test_parse_transitions_validates_mask_and_stick_bounds_with_line_numbers(self):
        """Range checks must accept max valid values, reject bad old_mask/ly, and report 1-based lines."""
        valid = padscript.parse_transitions(
            ["ctrl_latch: vcount=10 buttons 0xFFFFFFFF -> 0xFFFFFFFF lx=255 ly=255\n"]
        )
        self.assertEqual(valid, [padscript.Transition(10, 0xFFFFFFFF, 0xFFFFFFFF, 255, 255)])

        with self.assertRaisesRegex(ValueError, "button mask out of range at input line 2"):
            padscript.parse_transitions(
                [
                    "noise line\n",
                    "ctrl_latch: vcount=10 buttons 0x100000000 -> 0x0000\n",
                ]
            )
        with self.assertRaisesRegex(ValueError, "stick position out of range at input line 2"):
            padscript.parse_transitions(
                [
                    "noise line\n",
                    "ctrl_latch: vcount=10 buttons 0x0000 -> 0x0000 lx=128 ly=256\n",
                ]
            )

    def test_leading_centred_release_does_not_shift_following_stick_move(self):
        """A leading released+centred latch must not fold into and shift an early stick move."""
        transitions = [
            padscript.Transition(10, 0, 0, 128, 128),
            padscript.Transition(12, 0, 0, 200, 128),
            padscript.Transition(30, 0, 0, 128, 128),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, stick_min_width=4),
            [padscript.Pulse(12, 0, 18, 200, 128)],
        )

    def test_redundant_state_before_stick_move_does_not_shift_stick_start(self):
        """Identical states must coalesce before folding so a following stick move keeps its start frame."""
        transitions = [
            padscript.Transition(10, 0, 0x8, 128, 128),
            padscript.Transition(14, 0x8, 0x8, 128, 128),
            padscript.Transition(16, 0x8, 0x8, 200, 128),
            padscript.Transition(30, 0x8, 0, 128, 128),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=1, stick_min_width=4),
            [
                padscript.Pulse(10, 0x8, 6, 128, 128),
                padscript.Pulse(16, 0x8, 14, 200, 128),
            ],
        )

    def test_minimum_width_below_one_is_rejected(self):
        """A minimum_width below 1 cannot emit valid replay rows and must fail fast."""
        with self.assertRaisesRegex(ValueError, "minimum_width must be at least 1"):
            padscript.pulses_from_transitions([], minimum_width=0)

    def test_end_vcount_boundary_and_generator_input(self):
        """Single-use iterators and end_vcount equal to 0 or the final transition must work."""
        self.assertEqual(padscript.pulses_from_transitions(iter([]), end_vcount=0), [])

        stick_at_zero = (t for t in [padscript.Transition(0, 0, 0, 255, 128)])
        self.assertEqual(
            padscript.pulses_from_transitions(stick_at_zero, end_vcount=0),
            [padscript.Pulse(0, 0, 1, 255, 128)],
        )

        stick_at_end = (t for t in [padscript.Transition(50, 0, 0, 200, 128)])
        self.assertEqual(
            padscript.pulses_from_transitions(stick_at_end, end_vcount=50),
            [padscript.Pulse(50, 0, 1, 200, 128)],
        )

    def test_end_vcount_short_hold_widens_button_but_not_stick_only(self):
        """With a short end_vcount, a held button still meets minimum_width while a stick-only row stops at end_vcount."""
        button = [padscript.Transition(100, 0, 0x4000)]
        self.assertEqual(
            padscript.pulses_from_transitions(button, minimum_width=8, end_vcount=102),
            [padscript.Pulse(100, 0x4000, 8)],
        )

        stick = [padscript.Transition(100, 0, 0, 255, 128)]
        self.assertEqual(
            padscript.pulses_from_transitions(stick, minimum_width=8, end_vcount=102),
            [padscript.Pulse(100, 0, 2, 255, 128)],
        )

    def test_long_split_press_held_at_end_of_log_keeps_positive_width(self):
        """A trailing split of a press that already met minimum_width must still keep width >= 1."""
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(20, 0x4000, 0x4000, 255, 128),
        ]
        warning = io.StringIO()
        self.assertEqual(
            padscript.pulses_from_transitions(
                transitions, minimum_width=8, warning_stream=warning
            ),
            [
                padscript.Pulse(10, 0x4000, 10),
                padscript.Pulse(20, 0x4000, 1, 255, 128),
            ],
        )

    def test_held_at_end_warning_honours_warning_stream_and_reports_stick(self):
        """Held-at-end warnings must go to warning_stream and include off-centre stick coordinates."""
        transitions = [padscript.Transition(25, 0, 0, 10, 240)]
        warning = io.StringIO()
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            pulses = padscript.pulses_from_transitions(
                transitions, minimum_width=6, warning_stream=warning
            )
        self.assertEqual(pulses, [padscript.Pulse(25, 0, 6, 10, 240)])
        self.assertEqual(stderr.getvalue(), "")
        self.assertIn("vcount=25", warning.getvalue())
        self.assertIn("lx=10 ly=240", warning.getvalue())

    def test_widened_press_stops_before_later_stick_only_row(self):
        """Widening a short press must stop before a subsequent stick-only row to avoid overlap."""
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(11, 0x4000, 0),
            padscript.Transition(15, 0, 0, 255, 128),
            padscript.Transition(25, 0, 0, 128, 128),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=8),
            [
                padscript.Pulse(10, 0x4000, 5),
                padscript.Pulse(15, 0, 10, 255, 128),
            ],
        )

    def test_widened_press_leaves_released_vblank_before_overlapping_chord(self):
        """A widened press must leave a released vblank before a later chord sharing any button bit."""
        transitions = [
            padscript.Transition(10, 0, 0x4000),
            padscript.Transition(11, 0x4000, 0),
            padscript.Transition(13, 0, 0x6000),
            padscript.Transition(25, 0x6000, 0),
        ]
        self.assertEqual(
            padscript.pulses_from_transitions(transitions, minimum_width=8),
            [
                padscript.Pulse(10, 0x4000, 2),
                padscript.Pulse(13, 0x6000, 12),
            ],
        )

    def test_render_padscript_handles_empty_list_and_ly_only_offset(self):
        """Empty pulse lists render to empty strings, and ly-only offsets still emit five columns."""
        self.assertEqual(padscript.render_padscript([]), "")
        self.assertEqual(
            padscript.render_padscript([padscript.Pulse(10, 0, 5, 128, 255)]),
            "10 0x0000 5 128 255\n",
        )

    def test_command_line_stdout_minimum_width_and_invalid_utf8(self):
        """CLI must tolerate non-UTF-8 bytes in logs, honour --minimum-width, and write exact stdout."""
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "stderr.log"
            log.write_bytes(
                b"noise \xff\xfe bytes\n"
                b"ctrl_latch: vcount=10 buttons 0x0000 -> 0x4000 lx=128 ly=128\n"
                b"ctrl_latch: vcount=11 buttons 0x4000 -> 0x0000 lx=128 ly=128\n"
            )
            argv = ["padscript_from_log.py", str(log), "--minimum-width", "5"]
            stdout = io.StringIO()
            with mock.patch.object(sys, "argv", argv), contextlib.redirect_stdout(stdout):
                self.assertEqual(padscript.main(), 0)
            self.assertEqual(stdout.getvalue(), "10 0x4000 5\n")

    def test_command_line_creates_output_parent_dirs_and_reports_missing_input(self):
        """CLI must create missing parent directories for -o and report missing inputs via argparse."""
        with tempfile.TemporaryDirectory() as temp:
            log = Path(temp) / "stderr.log"
            log.write_text(
                "ctrl_latch: vcount=10 buttons 0x0000 -> 0x4000\n"
                "ctrl_latch: vcount=20 buttons 0x4000 -> 0x0000\n",
                encoding="utf-8",
            )
            out = Path(temp) / "nested" / "dir" / "route.pad"
            argv = ["padscript_from_log.py", str(log), "-o", str(out)]
            with mock.patch.object(sys, "argv", argv):
                self.assertEqual(padscript.main(), 0)
            self.assertEqual(out.read_text(encoding="utf-8"), "10 0x4000 10\n")

            missing = Path(temp) / "does_not_exist.log"
            stderr = io.StringIO()
            with (
                mock.patch.object(sys, "argv", ["padscript_from_log.py", str(missing)]),
                contextlib.redirect_stderr(stderr),
                self.assertRaises(SystemExit) as ctx,
            ):
                padscript.main()
            self.assertEqual(ctx.exception.code, 2)
            self.assertIn("error:", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
