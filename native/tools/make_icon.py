"""Draws Orbit's icon: a white Saturn (planet and tilted ring) on a see-through background, filling
the square. Writes native/Orbit.App/Orbit.ico (16-256 px) and native/Orbit.App/Assets/OrbitMark.png
(256 px), with OrbitMarkDark.png, a dark grey copy for the app's light theme. Pure Python (no Pillow): every pixel is supersampled 5 x 5.

    py -3.14 native/tools/make_icon.py
"""
import math
import struct
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
APP = HERE.parent / "Orbit.App"

TILT = math.radians(22)      # the ring rises to the right
R = 0.50                     # planet radius (the square is -1..1)
A, B = 0.97, 0.31            # the ring's half-axes
SCALE = 0.985                # (keeps the ring's ends just inside the square)
LIGHT = (-0.45, -0.55, 0.70)  # from the top left, towards the viewer
SS = 5


def _norm(v):
    n = math.sqrt(sum(c * c for c in v))
    return tuple(c / n for c in v)


L = _norm(LIGHT)
COS_T, SIN_T = math.cos(TILT), math.sin(TILT)


def smoothstep(e0, e1, x):
    t = min(1.0, max(0.0, (x - e0) / (e1 - e0)))
    return t * t * (3 - 2 * t)


def sample(u, v, stroke, gap):
    """(brightness, alpha) at a point of the square (y down)."""
    u /= SCALE
    v /= SCALE
    # the ring's own axes
    x = u * COS_T - v * SIN_T
    y = u * SIN_T + v * COS_T
    q = math.sqrt((x / A) ** 2 + (y / B) ** 2)
    if q > 1e-9:
        gx, gy = x / (A * A * q), y / (B * B * q)
        d = abs(q - 1) / max(1e-9, math.hypot(gx, gy))   # distance to the ring's middle line
    else:
        d = 1e9
    r2 = u * u + v * v
    in_planet = r2 < R * R
    on_ring = d < stroke / 2
    front = y > 0
    if on_ring and front:
        return 1.0, 1.0
    if in_planet:
        if front and d < stroke / 2 + gap:
            return 0.0, 0.0              # the see-through gap that lifts the ring off the planet
        z = math.sqrt(max(0.0, R * R - r2))
        nx, ny, nz = u / R, v / R, z / R
        lit = max(0.0, nx * L[0] + ny * L[1] + nz * L[2])
        return 0.74 + 0.26 * lit, 1.0
    if on_ring:
        return 0.86 + 0.14 * smoothstep(-0.12, 0.0, y), 1.0
    return 0.0, 0.0


def render(size, dark=False):
    px = 2.0 / size                      # one pixel in square units
    stroke = max(0.085, 1.6 * px)
    gap = max(0.045, 0.9 * px)
    rows = []
    for j in range(size):
        row = bytearray()
        for i in range(size):
            lum = alpha = 0.0
            for sj in range(SS):
                v = -1 + (j + (sj + 0.5) / SS) * px
                for si in range(SS):
                    u = -1 + (i + (si + 0.5) / SS) * px
                    b, a = sample(u, v, stroke, gap)
                    lum += b * a
                    alpha += a
            n = SS * SS
            a = alpha / n
            c = (lum / alpha) if alpha > 0 else 0.0
            if dark:
                c = 0.02 + 0.07 * c
            # brightness is linear light: store it as sRGB
            s = 1.055 * c ** (1 / 2.4) - 0.055 if c > 0.0031308 else 12.92 * c
            g = round(max(0.0, min(1.0, s)) * 255)
            row += bytes((g, g, g, round(a * 255)))
        rows.append(bytes(row))
    return rows


def png(rows, size):
    raw = b"".join(b"\x00" + r for r in rows)

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)

    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def ico(images):
    head = struct.pack("<HHH", 0, 1, len(images))
    off = 6 + 16 * len(images)
    entries, data = b"", b""
    for size, blob in images:
        entries += struct.pack("<BBBBHHII", size % 256, size % 256, 0, 0, 1, 32, len(blob), off + len(data))
        data += blob
    return head + entries + data


def main():
    images = []
    for size in (16, 20, 24, 32, 40, 48, 64, 128, 256):
        images.append((size, png(render(size), size)))
        print("drew", size)
    (APP / "Orbit.ico").write_bytes(ico(images))
    (APP / "Assets" / "OrbitMark.png").write_bytes(images[-1][1])
    (APP / "Assets" / "OrbitMarkDark.png").write_bytes(png(render(256, dark=True), 256))
    print("wrote", APP / "Orbit.ico", "and Assets/OrbitMark.png, OrbitMarkDark.png")


if __name__ == "__main__":
    main()
