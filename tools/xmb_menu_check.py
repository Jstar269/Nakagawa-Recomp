#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Check a private XMB route and its cancel action. See docs/DEBUGGING.md."""

import argparse
import json
import os
from pathlib import Path
import re
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))

import frame_capture_check as capture
import picture_gate as picture


class Inconclusive(Exception):
    """The run cannot identify a unique screen."""


def pad_script(path, cancel, limit, within):
    """Wait for each screen, release the pad while sampling it, then confirm it."""
    if not isinstance(path, list) or not 2 <= len(path) <= 32 or cancel not in ("CROSS", "CIRCLE"):
        raise Inconclusive("invalid path or cancel")
    lines = ["SAMPLE_EVERY 1"]
    for i, screen in enumerate(path):
        signature = screen["signature"]
        if not re.fullmatch(r"[0-9a-fA-F]{576}", signature):
            raise Inconclusive("invalid signature")
        tolerance = screen.get("tolerance", 0)
        if type(tolerance) is not int or not 0 <= tolerance <= 255:
            raise Inconclusive("invalid signature tolerance")
        lines.append(f"CHECKPOINT X{i} tol={tolerance} {signature}")

    visits = list(range(len(path))) + [len(path) - 2]
    for step, index in enumerate(visits):
        if step:
            button = cancel if step == len(path) else path[index]["press"]
            if button not in ("LEFT", "RIGHT", "UP", "DOWN", "CROSS", "CIRCLE"):
                raise Inconclusive("invalid button")
            lines.append(f"PRESS {button} 1")
        lines.extend((f"WAIT X{index} {within if step else limit}", "DELAY 8", f"EXPECT X{index}"))
    return "\n".join([*lines, "END", ""]), visits


def observations(log, visits, limit, within):
    """Keep only successful presents strictly inside each WAIT to EXPECT interval."""
    markers = []
    frames = {}
    with log.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "ROUTE_FAIL:" in line:
                raise Inconclusive("route failed")
            if line.startswith(("ROUTE: reached ", "ROUTE: confirmed ", "ROUTE_OK:")):
                markers.append(line.strip())
            result = capture.RE_RESULT.search(line)
            if result:
                v = int(result[1])
                if v in frames or result[3] != "1" or result[2] != f"frame_v{v}.ppm":
                    raise Inconclusive("invalid capture")
                frames[v] = result[2]

    if len(markers) != 2 * len(visits) + 1:
        raise Inconclusive("incomplete route")

    def marker(line, verb, index, pc):
        match = re.fullmatch(rf"ROUTE: {verb} X{index} at vblank (\d+) \(step {pc}, d=\d+\)", line)
        if not match:
            raise Inconclusive("invalid readiness marker")
        return int(match[1])

    previous = 0
    windows = []
    for step, index in enumerate(visits):
        # The route counts WAIT, DELAY, EXPECT and then PRESS (or END) from zero.
        start = marker(markers[2 * step], "reached", index, 4 * step)
        end = marker(markers[2 * step + 1], "confirmed", index, 4 * step + 2)
        if not previous < start < end <= limit:
            raise Inconclusive("invalid readiness marker")
        if step and start - previous > within:
            raise Inconclusive("late transition")
        windows.append([name for v, name in frames.items() if start < v < end])
        previous = end
    if markers[-1] != f"ROUTE_OK: {4 * len(visits)} steps completed by vblank {previous}":
        raise Inconclusive("incomplete route")
    return windows


def identify(frame, references, threshold, label):
    matches = []
    for i, ref in enumerate(references):
        delta = picture.compare_frames(ref, frame, threshold)
        if delta.status != picture.PASS:
            raise Inconclusive(f"{label} size mismatch")
        if not delta.over:
            matches.append(i)
    if len(matches) != 1:
        raise Inconclusive(f"{label} ambiguous screen")
    return matches[0]


def check(profile, base, command):
    path, neighbors = profile["path"], profile["neighbors"]
    limit, within = profile["limit"], profile["within"]
    if type(limit) is not int or type(within) is not int or not 1 <= within <= limit < 2**31:
        raise Inconclusive("invalid timing")
    if not isinstance(neighbors, list) or not neighbors:
        raise Inconclusive("missing neighbors")
    threshold = profile.get("threshold", 0)
    if type(threshold) is not int or not 0 <= threshold < picture.MAX_RGB_DISTANCE:
        raise Inconclusive("invalid threshold")
    script, visits = pad_script(path, profile["cancel"], limit, within)
    with tempfile.TemporaryDirectory() as temp:
        pad = Path(temp) / "menu.pad"
        pad.write_text(script, encoding="ascii")
        run = Path(temp) / "run"
        env = picture.sandbox_env(os.environ, {}, 1, limit, pad)
        frame, reason = picture.run_capture(command, env, run, 1, picture.DEFAULT_TIMEOUT_SECONDS)
        if frame is None:
            raise Inconclusive(reason)
        windows = observations(run / "stderr.log", visits, limit, within)
        images = [screen["image"] for screen in path] + neighbors
        references = [picture.load_picture(base / name) for name in images]
        for step, (index, files) in enumerate(zip(visits, windows, strict=True)):
            label = "cancel" if step == len(path) else f"step {step}"
            if len(files) < 2:
                raise Inconclusive(f"{label} missing presents")
            for name in files:
                got = picture.load_picture(frame.parent / name)
                if identify(got, references, threshold, label) != index:
                    print(f"FAIL {label} wrong screen")
                    return 1
    print("PASS")
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profiles", type=Path)
    parser.add_argument("model")
    parser.add_argument("command", nargs=argparse.REMAINDER, help="absolute runtime path and arguments")
    args = parser.parse_args(argv)
    if not args.command:
        parser.error("missing runtime command")
    try:
        models = json.loads(args.profiles.read_text(encoding="utf-8"))
        if not isinstance(models, dict) or args.model not in models:
            raise Inconclusive("unknown model")
        return check(models[args.model], args.profiles.parent, args.command)
    except Inconclusive as exc:
        print(f"Inconclusive {exc}")
    except (OSError, ValueError, KeyError, TypeError, picture.PictureError):
        print("Inconclusive invalid profile or picture")
    return 3


if __name__ == "__main__":
    sys.exit(main())
