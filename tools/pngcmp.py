# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors

"""Compare two framebuffer PNGs written by tools/ppm2png.py.

Route evidence for a visual issue is only as good as the comparison behind it, and
"they look the same to me" is not a comparison. This decodes both images and reports
per-pixel agreement over an optional crop, so a claim that a scene renders identically
across two routes can be stated as a number.

Supports non-interlaced 8-bit RGB with filter type 0 on every scanline, including
a single compressed stream split across multiple IDAT chunks. The file and the
filtered scanlines are each limited to 128 MiB, and each axis to 8192 pixels.

Usage:
  python tools/pngcmp.py a.png b.png [--crop x0,y0,x1,y1] [--tolerance N]
"""

import argparse
import io
import struct
import sys
from typing import BinaryIO, Callable
import zlib


PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"
# This offline comparison budget includes 8K RGB images and existing capture output.
MAX_FILE_BYTES = 128 * 1024 * 1024
MAX_FILTERED_BYTES = 128 * 1024 * 1024
MAX_AXIS = 8192
_BLOCK_BYTES = 64 * 1024


def _decode_rows(stream: BinaryIO, path, emit_row: Callable[[bytes], object],
                 observe_input: Callable[[bytes], object] | None = None) -> tuple[int, int]:
    """Consume a PNG after its signature, delivering each checked RGB row."""
    file_remaining = MAX_FILE_BYTES - len(PNG_SIGNATURE)

    def read_exact(size: int) -> bytes:
        nonlocal file_remaining
        if size > file_remaining:
            raise SystemExit(f"{path}: PNG exceeds the file byte limit of {MAX_FILE_BYTES} bytes")
        data = stream.read(size)
        if len(data) != size:
            raise SystemExit(f"{path}: truncated PNG chunk")
        file_remaining -= size
        if observe_input is not None:
            observe_input(data)
        return data

    length, tag = struct.unpack(">I4s", read_exact(8))
    if tag != b"IHDR" or length != 13:
        raise SystemExit(f"{path}: missing or invalid initial IHDR")
    w, h, depth, color, comp, filt, interlace = struct.unpack(">IIBBBBB", read_exact(13))
    read_exact(4)  # Consume CRC framing without validating the checksum.
    if (depth, color, comp, filt, interlace) != (8, 2, 0, 0, 0):
        raise SystemExit(f"{path}: unsupported PNG (depth={depth} color={color} compression={comp} "
                         f"filter={filt} interlace={interlace})")
    if w == 0 or h == 0:
        raise SystemExit(f"{path}: empty image ({w}x{h})")
    if w > MAX_AXIS or h > MAX_AXIS:
        raise SystemExit(f"{path}: PNG geometry {w}x{h} exceeds the {MAX_AXIS}-pixel axis limit")
    row_size = 1 + w * 3
    decoded_remaining = h * row_size
    if decoded_remaining > MAX_FILTERED_BYTES:
        raise SystemExit(f"{path}: PNG geometry {w}x{h} exceeds the decoded byte limit of {MAX_FILTERED_BYTES} bytes")

    inflater = zlib.decompressobj()
    pending = bytearray()
    row = 0

    def feed_idat(data: bytes) -> None:
        nonlocal decoded_remaining, row
        while True:
            # A positive maximum is mandatory. One extra byte detects excess
            # without materializing any more of an overlong stream.
            output_limit = min(_BLOCK_BYTES, decoded_remaining + 1)
            try:
                raw = inflater.decompress(data, output_limit)
            except zlib.error:
                raise SystemExit(f"{path}: invalid PNG image data") from None
            if len(raw) > decoded_remaining:
                raise SystemExit(f"{path}: PNG image data exceeds the declared {w}x{h} RGB image")
            if inflater.unused_data:
                raise SystemExit(f"{path}: extra PNG image data after the IDAT stream")
            decoded_remaining -= len(raw)
            pending.extend(raw)
            complete = len(pending) // row_size * row_size
            for offset in range(0, complete, row_size):
                if pending[offset] != 0:
                    raise SystemExit(f"{path}: row {row} uses filter {pending[offset]}; only filter 0 is supported")
                emit_row(bytes(pending[offset + 1:offset + row_size]))
                row += 1
            del pending[:complete]
            data = inflater.unconsumed_tail
            # A capped call can have more buffered output even after consuming
            # its input. Drain it with another bounded call, never flush().
            if not data and (inflater.eof or len(raw) < output_limit):
                return

    while True:
        length, tag = struct.unpack(">I4s", read_exact(8))
        if length + 4 > file_remaining:
            raise SystemExit(f"{path}: PNG exceeds the file byte limit of {MAX_FILE_BYTES} bytes")
        if tag == b"IEND":
            if length != 0:
                raise SystemExit(f"{path}: invalid PNG IEND")
            read_exact(4)
            break
        if tag == b"IHDR":
            raise SystemExit(f"{path}: duplicate PNG IHDR")
        while length:
            data = read_exact(min(length, _BLOCK_BYTES))
            if tag == b"IDAT":
                feed_idat(data)
            length -= len(data)
        read_exact(4)
    if not inflater.eof or decoded_remaining != 0:
        raise SystemExit(f"{path}: incomplete PNG image data for the declared {w}x{h} RGB image")
    if stream.read(1):
        raise SystemExit(f"{path}: extra PNG file data after IEND")
    return w, h


def decode(path):
    rows = []
    with open(path, "rb") as stream:
        if stream.read(len(PNG_SIGNATURE)) != PNG_SIGNATURE:
            raise SystemExit(f"{path}: not a PNG")
        w, h = _decode_rows(stream, path, rows.append)
    return w, h, rows


def decode_pixels(stream: BinaryIO, path,
                  observe_input: Callable[[bytes], object] | None = None) -> tuple[int, int, bytes]:
    """Read a PNG after its signature, with an optional observer of the encoded bytes."""
    with io.BytesIO() as pixels:
        w, h = _decode_rows(stream, path, pixels.write, observe_input)
        return w, h, pixels.getvalue()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("a")
    ap.add_argument("b")
    ap.add_argument("--crop", help="x0,y0,x1,y1 (exclusive right/bottom)")
    ap.add_argument("--tolerance", type=int, default=0,
                    help="max per-channel absolute difference still counted as equal")
    args = ap.parse_args()

    wa, ha, ra = decode(args.a)
    wb, hb, rb = decode(args.b)
    if (wa, ha) != (wb, hb):
        raise SystemExit(f"size mismatch: {wa}x{ha} vs {wb}x{hb}")

    x0, y0, x1, y1 = 0, 0, wa, ha
    if args.crop:
        x0, y0, x1, y1 = (int(v) for v in args.crop.split(","))
        x0, y0 = max(0, x0), max(0, y0)
        x1, y1 = min(wa, x1), min(ha, y1)
    if x1 <= x0 or y1 <= y0:
        raise SystemExit("empty crop")

    total = same = 0
    worst = 0
    for y in range(y0, y1):
        row_a, row_b = ra[y], rb[y]
        for x in range(x0, x1):
            i = x * 3
            d = max(abs(row_a[i + c] - row_b[i + c]) for c in range(3))
            total += 1
            if d <= args.tolerance:
                same += 1
            if d > worst:
                worst = d
    pct = 100.0 * same / total if total else 0.0
    print(f"region=({x0},{y0})-({x1},{y1}) pixels={total} "
          f"identical={same} ({pct:.2f}%) worst_channel_delta={worst} tolerance={args.tolerance}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
