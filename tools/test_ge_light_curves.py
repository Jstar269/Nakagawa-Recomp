# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 the Nakagawa Recomp authors
"""PSP readbacks from hrydgard/pspautotests c7536502bdaacb085d696e89ecfc079a9d508050, tests/gpu.

That project names no licence yet (its LICENSE.txt is a placeholder). Here are the results a PSP gave,
as numbers, and the values that each scene needs to be the recorded one. The lists are written here.
Set PSPAUTOTESTS_GPU to that directory for the numeric inputs of the exact jobs and of the two
box pictures. Set GE_VULKAN_TEST to gpu_coherence_selftest.exe to check the same lists on Vulkan. The
Vulkan values below are lavapipe's (Mesa 25.0.7); a real card may round another way.
A run without one of the two says NOT_RUN for what needs it and checks the rest.
GeLightPowSharedTextTests needs none of this: it holds ge.c and the shader to one text of the lights' power.
"""

import hashlib
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_ge_nonfinite_vertex import CC, GE_HARNESS_PRELUDE_C, compile_ge_harness  # noqa: E402

HARNESS = GE_HARNESS_PRELUDE_C + r"""
int main(void) {
    uint8_t *arena = calloc(0x0C000000u, 1);
    if (!arena) return 1;
    g_mem = arena + 0x08000000u;
    FILE *in = fopen("light-curves.bin", "rb");
    if (!in) return 1;
    int ok = fread(SR_HOST(0x08100000u), 1, 524288, in) == 524288;
    if (fclose(in) || !ok || ge_run_list(0x08100000u, 0) || s_oor) return 1;
    FILE *out = fopen("frame.bin", "wbx");
    if (!out) return 1;
    ok = fwrite(SR_HOST(0x04000000u), 4, 512 * 272, out) == 512 * 272 &&
         fwrite(ge_zbuf_ptr(), 2, 512 * 272, out) == 512 * 272;
    free(arena);
    return fclose(out) || !ok;
}
"""


def words(*values):
    return struct.pack(f"<{len(values)}I", *values)


def f24(x):
    return int.from_bytes(struct.pack("<f", x), "little") >> 8


class Scene:
    """One fresh GE list at 08100000, with room for matrices, vertices and textures."""

    def __init__(self):
        self.data = bytearray()
        self.cmd = [
            0x10080000, 0x9C000000, 0x9D040200, 0x9E088000, 0x9F040200, 0xD2000003,
            0x15000000, 0x16043DDF, 0xD4000000, 0xD5043DDF, 0xD700FFFF, 0x50000001,
            0x4C007100, 0x4D007780, 0x1C000001, 0x483F8000, 0x493F8000,
        ]
        self.vector(0x42, (240, -136, -32767.5, 2048, 2048, 32767.5))
        for op, rows in ((0x3A, 3), (0x3C, 3), (0x3E, 4)):
            self.matrix(op, [int(col == row) for col in range(4) for row in range(rows)])

    def matrix(self, op, values):
        self.cmd.append(op << 24)
        self.cmd.extend(((op + 1) << 24) | f24(v) for v in values)

    def vector(self, op, values):
        self.cmd.extend(((op + i) << 24) | f24(v) for i, v in enumerate(values))

    def store(self, data):
        addr = 0x120000 + len(self.data)
        self.data.extend(data)
        self.data.extend(bytes(-len(data) % 16))
        return addr

    def draw(self, fmt, vertices, op):
        self.cmd.extend((0x12000000 | fmt, 0x01000000 | self.store(vertices), op))

    def binary(self):
        code = words(*self.cmd, 0x0F000000, 0x0C000000)
        return code + bytes(131072 - len(code)) + self.data + bytes(393216 - len(self.data))


def picture(spline):
    # primitives/{bezier,spline}.expected.bmp. Eleven patches per row, 40 pixels apart.
    s = Scene()
    tex = s.store(bytes(17) + b"\1\1" + bytes(14) + b"\1\1" + bytes(29))
    palette = s.store(words(0xFF0000FF, 0xFF00FF00, 0xFFFF0000, 0xFF00FFFF) + bytes(16))
    s.cmd.extend((0xA0000000 | tex, 0xA8080010, 0xB8000101, 0xC3000005, 0xC9000001,
                  0xB0000000 | palette, 0xB1080000, 0xC500FF03, 0xC4000001))
    # First and following row colours, in GE byte order.
    red, blue, white = 0x0000FF, 0xFF0000, 0xFFFFFF
    colors = [(red, red), None, (red, blue)] + [(red, 0x00FFFF)] * 5 + [(red, 0xFF00FF)] * 3
    colors += [(red, 0xFFFF00)] * 3 + [(blue, c) for c in (white, 0x777777, 0x007FFF)]
    colors += [(red, 0x77), (red, 0x7700), (blue, 0x770000), (blue, 0x777700), (blue, 0x7777)]
    if spline:
        colors += [(white, c) for c in (0x9999FF, 0x993366, 0xFFFFCC, 0x660066, 0xFF8080, 0x0066CC)]
    for n, pair in enumerate(colors, 1):
        x, y = 10 + (n - 1) % 11 * 40, 10 + (n - 1) // 11 * 40
        index = {15: 1, 16: 2, 17: 3, 20: 1, 21: 1}.get(n, int(n > 22))
        rows = {12: [0, 30], 13: [0, 5, 10, 20, 30], 14: [0, 4, 8, 12, 16, 20, 25, 30],
                22: [0, 10, 25, 30]}.get(n, [0, 20, 25, 30] if 4 <= n <= 11 else [0, 10, 20, 30])
        edges = [12, 13, 14, 3, 7, 11][n - 23] if n > 22 else 15
        op = (0x06000000 | edges << 16 if spline else 0x05000000) | len(rows) << 8 | 4
        if n not in (19, 21):  # These two rely on VADDR or IADDR advancing.
            div = 0x1010 if n <= 4 else {9: 0x101, 10: 0x201, 11: 0x202}.get(n, 0x404 if n < 22 else 0)
            s.cmd.extend((0x36000000 | div, 0x37000000 | (n - 4 if 5 <= n <= 8 else 0),
                          0x50000000 | int(n not in (9, 10, 11, 22)), 0x1E000000 | int(n == 2)))
            if index:
                ids = [i // 8 * 2 + i % 4 // 2 for i in range(32 if n == 20 else 16)]
                s.cmd.append(0x02000000 | s.store(struct.pack("<" + " BHI"[index] * len(ids), *ids)))
            s.cmd.extend((0x12800100 | index << 11 | (2 if n == 2 else 28), 0x01000000 | (0x120000 + len(s.data))))
        for j, dy in enumerate([0, 30] if index else rows):
            for i, dx in enumerate([0, 30] if index else [0, 10, 20, 30]):
                if pair:
                    s.data.extend(struct.pack("<I3hxx", 0xFF000000 | pair[j != 0], x + dx, y + dy, 0))
                else:
                    s.data.extend(struct.pack("<5h", min(i, 2), min(j, 2), x + dx, y + dy, 0))
        s.cmd.append(op)
    return s


def tiles(frame, count):
    # BMP stores BGR. Compare the visible RGB, including the black border around each patch.
    for i in range(count):
        x, y = 5 + i % 11 * 40, 5 + i // 11 * 40
        yield b"".join(frame[(r * 512 + x) * 4 + k:(r * 512 + x + 40) * 4:4]
                       for r in range(y, y + 40) for k in range(3))


def render(command, scene):
    with tempfile.TemporaryDirectory() as tmp:
        Path(tmp, "light-curves.bin").write_bytes(scene.binary())
        env = {k: v for k, v in os.environ.items() if not k.startswith("SR_")}
        result = subprocess.run(command, cwd=tmp, capture_output=True, text=True, env=env)
        if result.returncode:
            raise AssertionError(f"{command} exited {result.returncode}\n{result.stdout}{result.stderr}")
        frame = Path(tmp, "frame.bin").read_bytes()
        if len(frame) != 512 * 272 * 6:
            raise AssertionError("Incomplete GE readback")
        return frame


def exact_inputs(root, name):
    # Read only the numeric inputs. Never run an upstream list or include an upstream header.
    data = (root / "exact" / (name + "_jobs.h")).read_bytes()
    digest = {"curves": "14b0ac212b829252875dba0d2d0f13d2601d8b0fa22e7caf259ab899aac49036",
              "lighting": "faf66f2727e57729e6a922ed28927664d4303ff52b5316cae4e777492868372b"}
    if hashlib.sha256(data).hexdigest() != digest[name]:
        raise ValueError(f"Expected pspautotests c7536502 exact/{name}_jobs.h")
    d = [int(x, 16) for x in re.findall(rb"0x[0-9a-f]+", data)]
    pos = 1
    for _ in range(d[0]):
        # jobs.cpp describes the header and relocation offsets. Each relocation here names vertices.
        rows, size, readback, count = d[pos:pos+4]
        if rows != 272 or readback not in (0, 0xC0688000):
            raise ValueError("Unknown GE readback")
        pos += 4
        job = d[pos:pos+size]
        pos += size
        refs = d[pos:pos+count]
        pos += count + 3  # no preliminary list or VRAM writes
        yield job, refs, readback == 0xC0688000


def exact_curve(i, job, refs):
    s = Scene()
    normal = 7 <= i <= 9
    if i in (4, 5, 6, 10, 11, 12):
        s.matrix(0x3E, [1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, -0.75, 1])
        s.vector(0x44, (131072, 2048, 2048, 32768))
    else:
        s.vector(0x44, (32767.5, 2048, 2048, 32767.5))
    if i >= 13:
        s.vector(0x42, (256, 256))
    s.cmd.append(0x37000001 if i >= 13 else 0x37000002)
    if normal:
        s.cmd.extend((0x17000001, 0x18000001, 0x5D0000FF, 0x54010000, 0x580000FF,
                      0x56FFFFFF, 0x9000FFFF, 0x917F00FF, 0x713F8000, 0x7B3F8000, 0x8BBF8000))
        s.vector(0x63, [(1, 0, 0), (-1, 0, 0), (0, 1, 0)][i-7])
    else:
        s.cmd.extend((0x23000001, 0xDE000001))
    for ref in refs:
        # Patch size, boundary types and division vary independently in the same job.
        start = job[ref+1] // 4
        shape = job[ref+2] & 0xFFFFF
        count = (shape & 255) * (shape >> 8 & 255)
        spline = (10 <= i <= 12) or (i >= 13 and shape > 65535)
        s.cmd.append(0x36000000 | (job[ref-1] & 65535))
        points = job[start:start + count * (3 if normal else 4)]
        s.draw(0x180 if normal else 0x19C, words(*points), (0x06000000 if spline else 0x05000000) | shape)
    return s


def exact_light(i, job, refs):
    s = Scene()
    s.cmd.extend((0x17000001, 0x55FFFFFF, 0x580000FF, 0x5D0000FF, 0x5B3F8000))
    # exp153 uses one spot and either a skinned or a plain point. exp157 and exp158
    # use three lights and a new model and view for each point.
    begin = 0
    for ref in refs:
        params = {}
        matrices = {}
        for w in job[begin:ref]:
            op, value = w >> 24, w & 0xFFFFFF
            if op in (0x2A, 0x3A, 0x3C, 0x3E):
                matrices[op, value] = []
            elif op in (0x2B, 0x3B, 0x3D, 0x3F):
                matrices[op-1, params[op-1]].append(value)
            params[op] = value
        begin = ref + 3
        for (op, offset), values in sorted(matrices.items()):
            s.cmd.append(op << 24 | offset)
            s.cmd.extend((op + 1) << 24 | v for v in values)
        for k in range(1 if i < 6 else 3):
            s.cmd.extend(((0x18 + k) << 24 | 1, (0x5F + k) << 24 | (0x100 if i in (6, 7) else 0x200),
                          (0x8F + k * 3) << 24 | (0xFFFFFF if i < 6 else 255 << (k * 8))))
        for op in range(0x63, 0x8F):
            if op in params:
                s.cmd.append(op << 24 | params[op])
        start = job[ref+1] // 4
        s.draw(0xC300 if i in (0, 4) else 0x180, words(*job[start:start+3]), 0x04000001)
    return s


def checksum(frame, depth):
    # jobs.cpp hashes 480 pixels per row. The depth mirror gives linear 16-bit samples.
    stride = 512 * (2 if depth else 4)
    start = 512 * 272 * 4 if depth else 0
    return zlib.crc32(b"".join(frame[k:k + stride * 15 // 16] for k in range(start, start+272*stride, stride)))


def lights():
    # commands/light.cpp. The light tracks the centre of a two-pixel fan.
    # Both coordinates of its position use 480, even though the vertices use 272 for Y.
    front, rear, diagonal = (0, 0, 1), (0, 0, -1), (1, 1, 1)
    half, back, grazing = (1, 1, 0.817), (1, 1, -0.817), (0.5, 0.5, 0)
    s = Scene()
    s.cmd.extend((0x17000001, 0x18000001, 0x55FFFFFF, 0x56FFFFFF, 0x57FFFFFF,
                  0x8FFF0000, 0x9000FF00, 0x910000FF))
    x = 2

    def group(pos, modes=range(9), direction=front, power=1, cutoff=0, att=(1, 0, 0), exponent=1, nz=1):
        nonlocal x
        s.vector(0x6F, direction)
        s.vector(0x7B, att)
        s.vector(0x87, [power])
        s.vector(0x8B, [cutoff])
        s.vector(0x5B, [exponent])
        for k in modes:
            kind, comp = divmod(k, 3)
            s.cmd.append(0x5F000000 | kind << 8 | comp)
            # Round the centre to float before the addition, as on the PSP.
            centre = struct.unpack("<ff", struct.pack("<ff", (x+1)/240-1, 1-3/240))
            s.vector(0x63, (centre[0]+pos[0], centre[1]+pos[1], pos[2]) if kind else pos)
            v = b"".join(struct.pack("<I6h", 0xFFFFFFFF, 0, 0, nz, u*65536//480-32768, 32768-v*65536//272, 0)
                         for u, v in ((x, 2), (x+2, 2), (x+2, 4), (x, 4)))
            s.draw(0x15C, v, 0x04050004)
            x += 2

    for pos in (front, grazing, half, back):
        group(pos)
    group((0, 0, 2), att=(0, 1, 0))
    group((0, 0, 2), att=(0, 0, 1))
    group((0, 0, 0.001), att=(0, 1, 0), direction=diagonal)
    group((0, 0, 1000), att=(0, 1, 0))
    group(front, att=(-1, 0, 0))
    spot = range(6, 9)
    zero = (0, 0, 0)
    special = (math.nan, -math.nan, math.inf, -math.inf)
    for pos in (front, rear, diagonal):
        group(pos, spot, diagonal)
    group((1, 0, 0), spot)
    group(diagonal, spot, zero)
    for value in special:
        group(diagonal, spot, (value,)*3)
    for power in (2, 0.5, 0):
        group(front, spot, diagonal, power)
    group(front, spot, zero, 0)
    for power in special:
        group(front, spot, diagonal, power)
    for power in (0, 2):
        group(front, spot, rear, power, -100)
    for cutoff in (1, 2, -math.nan, -math.inf, math.nan, math.inf):
        group(front, spot, front, 0, cutoff)
    for pos, e in ((front, 1), (front, 0), (rear, 0), (rear, 2), (half, 2), (half, 0.5), (half, -1)):
        if pos == rear:
            group(pos, (2, 5, 8), diagonal, 0, -100, exponent=e)
        else:
            group(pos, (2, 5, 8), exponent=e)
    for pos, e, nz in ((grazing, 0, 1), (back, 0, 1), (half, 0.5, 1), (half, 2, 1), (half, -2, 1),
                       (back, 0, -1), (back, 1, -1), (back, 2, -1)):
        group(pos, (1, 4, 7), diagonal, 0, -100, exponent=e, nz=nz)
    return s


def pixel(frame, x, y):
    return struct.unpack_from("<I", frame, 4 * (y * 512 + x))[0] & 0xFFFFFF


# lighting/{specular,shademap}.expected: the low end of the recorded red range, and the sampled texel
# (T in the high byte). The normal of each box is read from the local copy (case_normals).
SPECULAR = [
    240, 220, 192, 228, 188, 132, 208, 128, 68, 160, 64, 16, 96, 12, 0, 196,
    112, 48, 248, 244, 236, 72, 212, 248, 96, 0, 196, 216, 108, 108, 212, 204,
]
SHADE = [
    0xc77e, 0xe2b1, 0xe4d5, 0xcbe6, 0xc7a6, 0xe2cf, 0xe4e4, 0xcee1, 0xc77e, 0xe2b1, 0xe4d5, 0xcbe6,
    0xc7a6, 0xe2cf, 0xe4e4, 0xcee1, 0xc7a6, 0xe2cf, 0xe4e4, 0xcee1, 0xc7c7, 0xe2e2, 0xe4e4, 0xcece,
    0xc7a6, 0xe2cf, 0xe4e4, 0xcee1, 0xd8bd, 0xe6dd, 0xd9e5, 0xbad6,
]


def case_normals(root, shade):
    """X and Z of the normal that each box was drawn with: the last three numbers of a row."""
    name = "shademap" if shade else "specular"
    data = (root / "lighting" / (name + "_cases.h")).read_bytes()
    digest = {"specular": "b53cc7014c7e1333ccfad083b55dd4bf3f971c065113052420db0d39783d455d",
              "shademap": "e4ce03ab93563cb85b606556a378b9e2fe6d678b9572274800b8dd04c1fffd46"}
    if hashlib.sha256(data).hexdigest() != digest[name]:
        raise ValueError(f"Expected pspautotests c7536502 lighting/{name}_cases.h")
    number = rb"(-?[0-9.]+)f?"
    rows = re.findall(rb"\{ " + number + rb", " + number + rb", " + number + rb" \} \},", data)
    return [(float(x), float(z)) for x, _, z in rows]


def boxes(shade, normals):
    s = Scene()
    if shade:
        tex = s.store(words(*(0xFF000000 + i for i in range(65536))))
        s.cmd.extend((0x1E000001, 0xA0000000 | tex, 0xA8080100, 0xB8000808, 0xC0000002,
                      0xC1000001, 0xC3000003, 0xC7000101, 0xC9000103))
    else:
        s.cmd.extend((0x17000001, 0x18000001, 0x56FFFFFF, 0x57FFFFFF, 0x91FFFFFF))
    for i, (nx, nz) in enumerate(normals):
        group = i // 4
        if shade:
            size = {5: 0, 6: 3}.get(group, 1)
            slant = 0.70710677 if size == 1 else size
            comp = {0: 0, 2: 2}.get(group, 1)
            s.cmd.extend((0x17000000 | (group != 3), 0x18000000 | (group != 4), 0x19000000 | (group != 4),
                          0x5F000000 | comp, 0x60000000 | comp))
            s.vector(0x63, (0, 0, size, slant, 0, slant))
        else:
            s.vector(0x5B, [(1, 2, 4, 8, 16, 5.1, 0.3)[i//3] if i < 21 else 4])
            s.vector(0x63, (0.70710677, 0, 0.70710677) if 21 <= i < 26 or i >= 29 else (0, 0, 1))
            s.cmd.extend((0x5F000002, 0x90FFFFFF) if i >= 29 else (0x5F000001, 0x90000000))
        # Rotate the viewer and undo the rotation in projection.
        turned = group == 7 if shade else 26 <= i < 29
        sn = 0.5 if turned else 0
        cs = math.sqrt(1 - sn*sn)
        s.matrix(0x3C, [cs, 0, -sn, 0, 1, 0, sn, 0, cs, 0, 0, 0])
        s.matrix(0x3E, [cs, 0, sn, 0, 0, 1, 0, 0, -sn, 0, cs, 0, 0, 0, 0, 1])
        v = b"".join(struct.pack("<6f", nx, 0.6 if shade else 0, nz, (u+12*i)/240-1, 1-y/136, 0)
                     for u,y in ((3,3),(7,3),(7,7),(3,7)))
        s.draw(0x1E0, v, 0x04050004)
    return s


# commands/light.expected, in print order. Each row is one group of fans.
LIGHT = """
ffff00 ffffff ffff00 ffff00 ffffff ffff00 ffff00 ffffff ffff00
ff0000 ff00b5 ff0000 ff0000 ff00b5 ff0000 000000 000000 000000
ff8000 ff80dd ff8000 ff7f00 ff7fdd ff7f00 7f3f00 7f3f6e 7f3f00
ff0000 ff0000 ff0000 ff0000 ff0000 ff0000 000000 000000 000000
ffff00 ffffff ffff00 808000 808080 808000 808000 808080 808000
ffff00 ffffff ffff00 3f3f00 3f3f3f 3f3f00 3f3f00 3f3f3f 3f3f00
ffff00 ffffff ffff00 ff2b00 ff2bc3 ff2b00 c52400 c52497 c52400
ffff00 ffffff ffff00 000000 000000 000000 000000 000000 000000
ffff00 ffffff ffff00 000000 000000 000000 000000 000000 000000
949400 949494 949400
000000 000000 000000
ff9300 ff93e3 ff9300
000000 000000 000000
000000 000000 000000
ff9300 ff93e3 ff9300
000000 000000 000000
ff9300 ff93e3 ff9300
000000 000000 000000
545400 545454 545400
caca00 cacaca caca00
ffff00 ffffff ffff00
ffff00 ffffff ffff00
000000 000000 000000
ffff00 ffffff ffff00
000000 000000 000000
ffff00 ffffff ffff00
ffff00 ffffff ffff00
000000 000000 000000
bfbf00 bfbfbf bfbf00
000000 000000 000000
ffff00 ffffff ffff00
ffff00 ffffff ffff00
000000 000000 000000
000000 000000 000000
ffff00 ffff00 ffff00
ffff00 ffff00 ffff00
ffff00 ffff00 ffff00
ff0000 ff0000 ff0000
ff4000 ff3f00 7f1f00
ffc000 ffbf00 7f5f00
ffff00 ffff00 7f7f00
ff00ff ff00ff ff00ff
ff0000 ff0000 ff0000
ff80ee ff7fee ff7fee
ff80bb ff7fbb ff7fbb
ff80ff ff7fff ff7fff
ff80ff ff7fff ff7fff
ff8000 ff7f00 ff7f00
ff8000 ff7f00 ff7f00
"""


# CRC32 of the RGB rows from each 40x40 tile, in draw order. The two pictures
# differ at the tall grids (13, 14). Only the spline picture has edge tests.
BEZIER = """
2030e281 3c13e321 3784ce02 94d59e43 23164033 fa1d0b25 fa1d0b25 c4cc2e8c a94801ff b7fe0e6f f565a82d
bf3ee216 c8def9bd 4199e03a 0d114027 bcfeafc3 d81b5980 3f6ab72a 6ff5b62b 247f47f7 67a4a334 8b647d3d
""".split()
SPLINE = BEZIER[:12] + ["8fb94068", "11ff2ebf"] + BEZIER[14:] + """
befbf8d4 b1581b95 15d69286 08c1f105 490a0c68 63ecc548
""".split()


# Zero-based print positions. Both paths use light_vertex. Its float products and final
# rounding miss by one. At cutoff 1 the normalized dot stays below 1 on all four corners.
LIGHT_DIFF = {
    10: 0xFF00B4, 13: 0xFF00B4,  # grazing highlight
    39: 0x7F7F00, 40: 0x7F7F7F, 41: 0x7F7F00, 42: 0x7F7F00, 43: 0x7F7F7F, 44: 0x7F7F00,  # linear
    48: 0x404000, 49: 0x404040, 50: 0x404000, 51: 0x404000, 52: 0x404040, 53: 0x404000,  # quadratic
    58: 0xFF2BC2, 60: 0xC52500, 61: 0xC52598, 62: 0xC52500,  # near point and spot
    88: 0xFF93E2, 97: 0xFF93E2, 103: 0xFF93E2,  # diagonal, NaN and infinite directions
    138: 0, 139: 0, 140: 0,  # cutoff 1
    171: 0xFFBF00, 187: 0xFF7FBA, 188: 0xFF7FBA,  # powered diffuse and highlights
}


def picture_diff(spline, vulkan):
    # 3 and 4: 16-way colour interpolation. 5: line endpoints and shading.
    # 26: closed V knots. Vulkan also rounds some interpolated channels differently.
    diff = {3: "0bbdf3c5", 4: "5097f6aa", 5: "0da55c4d"}
    if spline:
        diff[26] = "bf6c12d4"
    if vulkan:
        diff.update({3: "b358fd58", 8: "7e41cd0d", 14: "b840036f" if spline else "aef2ad20",
                     15: "4abf1975", 17: "71489123", 18: "213df5db", 19: "740468e7"})
        if spline:
            diff.update({24: "2790c9ec", 27: "83221072", 28: "00f6d2b6"})
    return diff


# exact/{lighting,curves}.expected. PSP CRC, then today's CRC for a named difference.
# A CRC alone cannot locate a rounding step. Both paths share the float transforms,
# patch evaluation and lighting. The PSP jobs exercise fixed-point arithmetic.
EXACT = {
    "lighting": [
        # exp153: spot power after skinning or world transform.
        ("01c5aef1", "34511a42"), ("01c5aef1", "34511a42"), ("34511a42", None),
        ("01c5aef1", "34511a42"), ("a05f1002", None), ("28b01f1b", "a05f1002"),
        # exp157 and exp158: subtracting large positions to get the light vector.
        ("a80a26b9", "3ec74bd0"), ("868d6de4", "1c89e5b2"), ("5e6d5a89", "5f34c2c3"),
    ],
    "curves": [
        # exp48: point placement and depth. exp139: full resolution, mixed exponents.
        ("3cfb65ba", None), ("9265c920", "69d3865c"), ("368e3159", "da7d4011"), ("936bd17d", "9ca4da5c"),
        ("35776b44", "e7c6e1b1"), ("faeb79f1", "61739179"), ("61c16eaa", None),
        # exp142: normals from tangents. exp144 and exp145: spline weights and depth.
        ("86cb8a0e", "62a2ac19"), ("a66929bf", "951e7d55"), ("7c7ac4f9", "2e9c24a3"),
        ("f029fd81", "f1f50547"), ("69c3aa49", "a738190f"), ("3158264d", "7eab4133"),
        # exp175: line coverage and colours at three subpixel offsets.
        ("04286c8a", "65e31b5c"), ("dd17a7b4", "855c03ca"), ("3ce6b102", "ad67dd47"),
    ],
}


# ---- ge_light_pow: one text in src/rt/ge.c, shaders/psp_tnl.vert and shaders/psp.frag (#318, #5687, #6401) ----

RT = Path(__file__).resolve().parents[1] / "src" / "rt"
GE_C = RT / "ge.c"
TNL_VERT = RT / "gpu_sdl3vk" / "shaders" / "psp_tnl.vert"
PSP_FRAG = RT / "gpu_sdl3vk" / "shaders" / "psp.frag"
POW_BEGIN, POW_END = "/* ---- BEGIN ge_light_pow", "/* ---- END ge_light_pow ---- */"


def _pow_block(text: str) -> str:
    start = text.find(POW_BEGIN)
    stop = text.find(POW_END, start)
    return text[start:stop + len(POW_END)] if start >= 0 and stop >= 0 else ""


# The shader's copy compiled as C, linked with the production ge.c.
POW_HARNESS_C = r"""
#define GE_POW_FN static
static int floatBitsToInt(float f) { int32_t i; memcpy(&i, &f, 4); return i; }
static float intBitsToFloat(int i) { float f; memcpy(&f, &i, 4); return f; }
static float ge_f(int i) { return (float)i; }
static int ge_i(float f) { return (int)f; }
@POW@

static uint32_t s_seed = 0x5687u;
static uint32_t rnd(void) { s_seed = s_seed * 1664525u + 1013904223u; return s_seed; }

int main(void) {
    unsigned long n = 2000000ul, differ = 0, range = 0;
    for (unsigned long k = 0; k < n; k++) {
        uint32_t xb = (k & 1u) ? 0x3F000000u + (rnd() & 0x7FFFFFu) : rnd() % 0x3F800001u;
        uint32_t eb = 0x20000000u + rnd() % 0x3F800000u;      /* 2^-63 to 2^64 */
        float x = intBitsToFloat((int)xb), e = intBitsToFloat((int)eb);
        if (k % 7u == 0u) e = -e;
        float a = ge_light_pow_for_test(x, e), b = ge_light_pow(x, e);
        if (memcmp(&a, &b, 4) != 0) differ++;
        if (!(a >= 0.0f && a <= 1.0f)) range++;
    }
    printf("RANDOM n=%lu differ=%lu out_of_range=%lu\n", n, differ, range);
    return 0;
}
"""


class GeLightPowSharedTextTests(unittest.TestCase):
    def test_ge_c_and_the_shaders_carry_one_text(self) -> None:
        ge_block = _pow_block(GE_C.read_text(encoding="utf-8"))
        self.assertTrue(ge_block, "ge.c lacks the ge_light_pow shared text")
        self.assertEqual(ge_block, _pow_block(TNL_VERT.read_text(encoding="utf-8")))
        self.assertEqual(ge_block, _pow_block(PSP_FRAG.read_text(encoding="utf-8")))
        # No library call, and one float operation (the product): nothing the two languages could
        # round differently or fuse.
        code = re.sub(r"/\*.*?\*/", "", ge_block, flags=re.S)
        self.assertIsNone(re.search(r"\b(?:powf?|expf?|logf?|exp2f?|log2f?|fmaf?|sqrtf?)\s*\(", code))
        self.assertEqual(re.findall(r"\bfloat\s+\w+\s*=[^;]*;", code), ["float p = ge_f(l) * e;"])

    @unittest.skipUnless(CC, "no C compiler on PATH")
    def test_shader_copy_gives_ge_c_bits(self) -> None:
        source = GE_HARNESS_PRELUDE_C + POW_HARNESS_C.replace(
            "@POW@", _pow_block(TNL_VERT.read_text(encoding="utf-8")))
        with tempfile.TemporaryDirectory(prefix="nakagawa-ge-light-pow-") as temp_name:
            exe = compile_ge_harness(Path(temp_name), source, "ge_light_pow_harness")
            run = subprocess.run([os.fspath(exe)], capture_output=True, text=True, check=True)
        self.assertIn("RANDOM n=2000000 differ=0 out_of_range=0", run.stdout, run.stdout)


class LightCurves(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        if CC is None:
            raise unittest.SkipTest("The software GE test needs a C compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.cpu = [compile_ge_harness(Path(tmp.name), HARNESS, "light_curves")]

    def check_boxes(self, command, root):
        for shade in (False, True):
            recorded = SHADE if shade else SPECULAR
            normals = case_normals(root, shade)
            self.assertEqual((len(recorded), len(normals)), (32, 32))
            b = render(command, boxes(shade, normals))
            for i, n in enumerate(recorded):
                with self.subTest(recording="shademap" if shade else "specular", cell=i):
                    value = pixel(b, 4 + i * 12, 4)
                    self.assertEqual(value & (65535 if shade else 252), n)

    def check_scene(self, command, vulkan):
        b = render(command, lights())
        self.assertEqual(len(LIGHT.split()), 201)
        for i, text in enumerate(LIGHT.split()):
            with self.subTest(recording="commands/light", cell=i):
                self.assertEqual(pixel(b, 2 + i*2, 2), LIGHT_DIFF.get(i, int(text, 16)), f"PSP {text}")
        for spline, recording in enumerate((BEZIER, SPLINE)):
            diff = picture_diff(spline, vulkan)
            frame = render(command, picture(spline))
            # Outside the tiles both recorded pictures are black.
            for row in range(272):
                width = 40 * min(11, max(0, len(recording) - (row-5)//40 * 11)) if row >= 5 else 0
                line = frame[row*2048:row*2048+1920]
                border = line[:20] + line[20+width*4:]
                self.assertFalse(any(any(border[c::4]) for c in range(3)), f"stray pixel in row {row}")
            for i, tile in enumerate(tiles(frame, len(recording)), 1):
                with self.subTest(recording="spline" if spline else "bezier", patch=i):
                    psp = recording[i-1]
                    self.assertEqual(f"{zlib.crc32(tile):08x}", diff.get(i, psp), f"PSP {psp}")

    def check_exact(self, command, root):
        for name, build in (("lighting", exact_light), ("curves", exact_curve)):
            jobs = list(exact_inputs(root, name))
            self.assertEqual(len(jobs), len(EXACT[name]))
            for i, (job, refs, depth) in enumerate(jobs):
                psp, difference = EXACT[name][i]
                with self.subTest(recording="exact/" + name, job=i, psp=psp):
                    frame = render(command, build(i, job, refs))
                    self.assertEqual(f"{checksum(frame, depth):08x}", difference or psp)

    def test_recordings(self):
        renderers = [("software", self.cpu)]
        if "GE_VULKAN_TEST" in os.environ:
            renderers.append(("Vulkan", [Path(os.environ["GE_VULKAN_TEST"]).resolve(), "--case", "light-curves"]))
        else:
            print("NOT_RUN: Vulkan, because GE_VULKAN_TEST is not set", file=sys.stderr)
        root = os.environ.get("PSPAUTOTESTS_GPU")
        if root is None:
            print("NOT_RUN: the box pictures and exact jobs, because PSPAUTOTESTS_GPU is not set", file=sys.stderr)
        for name, command in renderers:
            with self.subTest(renderer=name):
                self.check_scene(command, name == "Vulkan")
                if root is not None:
                    self.check_boxes(command, Path(root))
                    self.check_exact(command, Path(root))
