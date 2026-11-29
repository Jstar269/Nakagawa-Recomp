# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2025-2026 the psp-recomp authors
# Copyright (C) 2026 the Nakagawa Recomp authors
# Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
# Modified by Nakagawa Recomp contributors, 2026-08-10.
# See NOTICE.md for upstream lineage and modification provenance.

"""
Usage: python tools/ppmdiff.py [--threshold N] [--watch] [dirA] [dirB]
Compare frames in dirA and dirB.
With --watch, watch the directories and keep a live visual_regression_report.json; a comparison
that fails coverage removes the report, so no stale pass is left behind. Watch mode is chosen
only by --watch: SR_FBSNAP is the runtime's capture setting and never changes how this tool runs.
Otherwise, perform a single comparison run and output the JSON report.
Exit code in one-shot mode:
  0 = all frames passed with complete coverage
  1 = any failure (missing dir, empty dirs, coverage gap, comparison failure)
"""
import os
import sys
import json
import time
import argparse


# Same axis limit as tools/pngcmp.py; header and block caps keep PPM reads bounded.
MAX_PPM_AXIS = 8192
MAX_PPM_HEADER_BYTES = 64 * 1024
_PPM_BLOCK_BYTES = 64 * 1024


class CoverageError(Exception):
    """Raised when framebuffer comparison coverage is incomplete."""


def read_ppm(path):
    """Read a P6 PPM file.  Returns (pixels_bytes, width, height).

    Raises ``CoverageError`` on any I/O, format, or truncation problem so that
    callers can never silently lose coverage.
    """
    try:
        with open(path, "rb") as f:
            header_bytes = 0
            pending = b""

            def next_byte():
                nonlocal header_bytes, pending
                if pending:
                    b, pending = pending[:1], pending[1:]
                    return b
                if header_bytes >= MAX_PPM_HEADER_BYTES:
                    raise CoverageError(
                        f"PPM header exceeds {MAX_PPM_HEADER_BYTES} bytes in {path}"
                    )
                b = f.read(1)
                header_bytes += len(b)
                return b

            tokens = []
            while len(tokens) < 4:
                b = next_byte()
                while b and b in (b" ", b"\t", b"\r", b"\n"):
                    b = next_byte()
                if not b:
                    break
                if b == b"#":
                    while b and b != b"\n":
                        b = next_byte()
                    continue
                token = bytearray(b)
                while True:
                    tb = next_byte()
                    if not tb or tb in (b" ", b"\t", b"\r", b"\n", b"#"):
                        if tb:
                            pending = tb
                        break
                    token.extend(tb)
                token_bytes = bytes(token)
                if not tokens and token_bytes != b"P6":
                    raise CoverageError(f"not a P6 PPM file: {path}")
                tokens.append(token_bytes)

            if len(tokens) < 4:
                raise CoverageError(f"malformed PPM header in {path}: too few header tokens")

            try:
                w = int(tokens[1])
                h = int(tokens[2])
            except (ValueError, IndexError) as exc:
                raise CoverageError(f"bad dimensions in {path}: {exc}") from exc

            if w <= 0 or h <= 0:
                raise CoverageError(f"non-positive dimensions {w}x{h} in {path}")
            if w > MAX_PPM_AXIS or h > MAX_PPM_AXIS:
                raise CoverageError(
                    f"PPM dimensions {w}x{h} exceed the {MAX_PPM_AXIS}-pixel axis limit in {path}"
                )

            maxval = tokens[3]
            if maxval != b"255":
                raise CoverageError(f"unsupported maxval {maxval!r} in {path}")

            sep = next_byte()
            if not sep or sep not in (b" ", b"\t", b"\r", b"\n"):
                raise CoverageError(
                    f"malformed PPM header in {path}: missing whitespace after maxval"
                )
            initial = b""
            if sep == b"\r":
                after_cr = f.read(1)
                if after_cr and after_cr != b"\n":
                    initial = after_cr

            expected = w * h * 3
            payload = bytearray(initial)
            remaining = expected - len(payload)
            while remaining > 0:
                chunk = f.read(min(remaining, _PPM_BLOCK_BYTES))
                if not chunk:
                    raise CoverageError(
                        f"truncated payload in {path}: expected {expected} bytes, got {len(payload)}"
                    )
                payload.extend(chunk)
                remaining -= len(chunk)

            if f.read(1):
                raise CoverageError(
                    f"extra payload bytes in {path}: expected {expected} bytes"
                )

            return bytes(payload), w, h
    except OSError as exc:
        raise CoverageError(f"cannot read {path}: {exc}") from exc


def run_diff(da, db, threshold):
    """Compare PPM frames in *da* vs *db*.

    Returns ``(report_dict, ok)`` where *ok* is ``True`` only when every
    coverage requirement is met and zero frames failed.
    """
    # --- coverage gate: both dirs must exist ---
    if not os.path.isdir(da):
        raise CoverageError(f"directory A does not exist: {da}")
    if not os.path.isdir(db):
        raise CoverageError(f"directory B does not exist: {db}")

    filesA = {n for n in os.listdir(da) if os.path.isfile(os.path.join(da, n))}
    filesB = {n for n in os.listdir(db) if os.path.isfile(os.path.join(db, n))}

    # --- coverage gate: at least one frame ---
    if not filesA and not filesB:
        raise CoverageError("both directories are empty — zero coverage")

    # --- coverage gate: sets must match exactly ---
    a_only = sorted(filesA - filesB)
    b_only = sorted(filesB - filesA)
    coverage_ok = True
    coverage_errors = []

    if a_only:
        coverage_ok = False
        coverage_errors.append(f"A-only frames: {a_only}")
    if b_only:
        coverage_ok = False
        coverage_errors.append(f"B-only frames: {b_only}")

    matched = sorted(
        filesA & filesB,
        key=lambda n: int("".join(c for c in n if c.isdigit()) or 0),
    )

    if not matched and (filesA or filesB):
        raise CoverageError(
            f"disjoint frame sets — zero comparisons. {'; '.join(coverage_errors)}"
        )

    frames_report = []
    passed = 0
    failed = 0

    for n in matched:
        pathA = os.path.join(da, n)
        pathB = os.path.join(db, n)

        # read_ppm raises CoverageError on any problem
        a, wa, ha = read_ppm(pathA)
        b, wb, hb = read_ppm(pathB)

        if wa != wb or ha != hb:
            raise CoverageError(
                f"dimension mismatch for {n}: A={wa}x{ha}, B={wb}x{hb}"
            )

        npx = wa * ha
        diff = 0
        big = 0
        maxd = 0

        for i in range(0, npx * 3, 3):
            d = max(
                abs(a[i] - b[i]),
                abs(a[i + 1] - b[i + 1]),
                abs(a[i + 2] - b[i + 2]),
            )
            if d:
                diff += 1
                if d > threshold:
                    big += 1
                if d > maxd:
                    maxd = d

        status = "pass" if big == 0 else "fail"
        if status == "pass":
            passed += 1
        else:
            failed += 1

        frames_report.append({
            "filename": n,
            "width": wa,
            "height": ha,
            "total_pixels": npx,
            "diff_pixels": diff,
            "diff_pct": round(100.0 * diff / npx, 4) if npx else 0.0,
            "big_diff_pixels": big,
            "big_diff_pct": round(100.0 * big / npx, 4) if npx else 0.0,
            "max_delta": maxd,
            "status": status,
        })

    # Build unmatched frame entries (always "fail")
    for n in a_only:
        frames_report.append({
            "filename": n,
            "status": "fail",
            "reason": "A-only (missing from B)",
        })
        failed += 1

    for n in b_only:
        frames_report.append({
            "filename": n,
            "status": "fail",
            "reason": "B-only (missing from A)",
        })
        failed += 1

    total = passed + failed
    pass_rate = round(100.0 * passed / total, 2) if total else 0.0

    ok = coverage_ok and failed == 0

    report = {
        "timestamp": time.time(),
        "threshold": threshold,
        "summary": {
            "total_frames": total,
            "passed_frames": passed,
            "failed_frames": failed,
            "pass_rate": pass_rate,
            "coverage_ok": coverage_ok,
        },
        "frames": frames_report,
    }

    if coverage_errors:
        report["coverage_errors"] = coverage_errors

    return report, ok


def regenerate_watch_report(da, db, threshold, report_path):
    """One watch-mode comparison. Returns True when a report was written.

    A coverage failure removes the previous report instead of leaving its result in place, so
    anything reading the live report never sees an old pass after the frames diverged.
    """
    try:
        report, _ = run_diff(da, db, threshold)
    except CoverageError as exc:
        print(f"Coverage problem: {exc}", file=sys.stderr)
        try:
            os.remove(report_path)
        except FileNotFoundError:
            pass
        else:
            print(f"Removed the stale {report_path}", file=sys.stderr)
        return False
    with open(report_path, "w") as f:
        json.dump(report, f, indent=2)
    return True


def main():
    ap = argparse.ArgumentParser(description="PPM framebuffer diff reporter")
    ap.add_argument("--threshold", type=int, default=3,
                    help="per-channel delta considered 'big' (default: 3, was 8)")
    ap.add_argument("--watch", action="store_true",
                    help="automatically watch directories and generate live reports")
    ap.add_argument("dirA", nargs="?", default="build/snapshots")
    ap.add_argument("dirB", nargs="?", default="build/golden")
    args = ap.parse_args()

    da = args.dirA
    db = args.dirB
    threshold = args.threshold
    watch_mode = args.watch

    report_path = "visual_regression_report.json"

    if not watch_mode:
        try:
            report, ok = run_diff(da, db, threshold)
        except CoverageError as exc:
            print(f"COVERAGE FAILURE: {exc}", file=sys.stderr)
            sys.exit(1)

        with open(report_path, "w") as f:
            json.dump(report, f, indent=2)
        print(f"Report written to {report_path}")
        for fr in report["frames"]:
            if "reason" in fr:
                print(f"{fr['filename']}: {fr['status']} — {fr['reason']}")
            else:
                print(f"{fr['filename']}: {fr['total_pixels']}px diff={fr['diff_pixels']} "
                      f"({fr['diff_pct']}%) big(>{threshold})={fr['big_diff_pixels']} "
                      f"({fr['big_diff_pct']}%) maxdelta={fr['max_delta']}")

        if not ok:
            sys.exit(1)
        return

    # --- watch mode ---
    print(f"Watching {da} and {db} for changes...")
    last_mtimes = {}

    while True:
        try:
            if not os.path.exists(da) or not os.path.exists(db):
                time.sleep(1.0)
                continue

            current_mtimes = {}
            for d in (da, db):
                for n in os.listdir(d):
                    p = os.path.join(d, n)
                    if os.path.isfile(p):
                        try:
                            current_mtimes[p] = os.path.getmtime(p)
                        except OSError:
                            pass  # Ignore file being deleted or locked

            if current_mtimes != last_mtimes:
                print("Change detected. Regenerating report...")
                regenerate_watch_report(da, db, threshold, report_path)
                last_mtimes = current_mtimes

            time.sleep(0.5)
        except KeyboardInterrupt:
            print("\nExiting watch mode.")
            break
        except Exception as e:
            print(f"Error in watch loop: {e}", file=sys.stderr)
            time.sleep(2.0)


if __name__ == "__main__":
    main()
