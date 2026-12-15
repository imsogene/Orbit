"""Bake Jupiter's four big moons for the Insights pages (and Saturn's Iapetus for Move): each one's flat map
(pdu_maps.PLANET_MAPS[name], 1024 x 512 like Mercury's) and its still picture
(pdu_art.PLANET_ART['planet_' + name]['art']), with the same light and tilt as the other planets.

    python tools/bake_moons.py [--preview] [io europa ganymede callisto]

Sources (NASA / JPL / USGS, public domain) in webui/maps, from the JPL Solar System Simulator's
Jupiter maps (https://maps.jpl.nasa.gov/tmaps/jupiter.html), Voyager and Galileo mosaics in simple
cylindrical projection, 1440 x 720, the "cleaned up" versions (jup1vuu2 .. jup4vuu2):
    io_voyager_galileo_jpl.jpg        Io (colour; its unmapped polar corners are black and are filled)
    europa_voyager_galileo_jpl.jpg    Europa (greyscale; tinted ice with rust-brown lineae)
    ganymede_voyager_galileo_jpl.jpg  Ganymede (greyscale; tinted grey-brown)
    callisto_voyager_galileo_jpl.jpg  Callisto (greyscale; tinted dark brown with bright craters)
    iapetus_voyager_cassini_jpl.jpg   Saturn's moon Iapetus, from the Saturn maps page (sat8vuu2): one side dark,
                                      one side bright (greyscale; tinted red-brown and ice)
The greyscale maps are stretched (their darkest and brightest 1% set the range) and coloured between
two tones, as each moon looks in NASA's colour pictures. --preview writes art/planets/<name>.png only.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402
import bake_neptune as N  # noqa: E402  (put_size)

W, H = 1024, 512
MOONS = {   # name: source, dark tone, bright tone (None: keep its own colour), gain, turn, air
    "io": ("io_voyager_galileo_jpl.jpg", None, None, 1.08, 0.25, (1.0, 0.9, 0.55)),
    "europa": ("europa_voyager_galileo_jpl.jpg", (0.60, 0.42, 0.32), (1.00, 0.98, 0.95), 1.0, 0.0, (0.85, 0.9, 1.0)),
    "ganymede": ("ganymede_voyager_galileo_jpl.jpg", (0.36, 0.32, 0.28), (0.93, 0.90, 0.86), 1.0, 0.0, (0.8, 0.82, 0.86)),
    "callisto": ("callisto_voyager_galileo_jpl.jpg", (0.22, 0.18, 0.15), (0.86, 0.80, 0.70), 1.0, 0.0, (0.8, 0.76, 0.7)),
    "iapetus": ("iapetus_voyager_cassini_jpl.jpg", (0.20, 0.13, 0.09), (0.93, 0.90, 0.85), 1.0, 0.0, (0.85, 0.82, 0.78)),
}


def fill_black(rgb):
    """Io's map has black, never-mapped corners at the top and bottom: each such pixel takes the
    nearest mapped one in its column."""
    px = bytearray(rgb)

    def dark(i):
        return px[i] + px[i + 1] + px[i + 2] < 30
    for x in range(W):
        col = [(y * W + x) * 3 for y in range(H)]
        good = [i for i in col if not dark(i)]
        if not good:
            continue
        top, bot = good[0], good[-1]
        for i in col:
            if i < top:
                px[i:i + 3] = px[top:top + 3]
            elif i > bot:
                px[i:i + 3] = px[bot:bot + 3]
            else:
                break
        for i in reversed(col):
            if i > bot:
                px[i:i + 3] = px[bot:bot + 3]
            else:
                break
    return bytes(px)


def seamless(rgb, band=24):
    """The map's left and right edges meet on the globe: each row eases into the average of its
    two edge pixels over `band` pixels on both sides, so no straight seam shows where they join."""
    px = bytearray(rgb)

    def ease(t):
        return t * t * (3 - 2 * t)
    for y in range(H):
        row = y * W * 3
        e = [(px[row + c] + px[row + (W - 1) * 3 + c]) / 2 for c in range(3)]
        for i in range(band):
            wr = ease((i + 1) / band)                  # right side: 0 inside .. 1 at the edge
            wl = ease(1 - i / band)                    # left side: 1 at the edge .. 0 inside
            a, b = row + (W - band + i) * 3, row + i * 3
            for c in range(3):
                px[a + c] = int(round(px[a + c] + (e[c] - px[a + c]) * wr))
                px[b + c] = int(round(px[b + c] + (e[c] - px[b + c]) * wl))
    return bytes(px)


def tinted(rgb, lo_col, hi_col):
    g = [(rgb[k] + rgb[k + 1] + rgb[k + 2]) / 3 for k in range(0, len(rgb), 3)]
    s = sorted(g)
    lo, hi = s[len(s) // 100], s[-len(s) // 100 - 1]
    span = max(1.0, hi - lo)
    out = bytearray()
    for v in g:
        t = max(0.0, min(1.0, (v - lo) / span))
        t = t ** 0.9
        for c in range(3):
            out.append(max(0, min(255, int(255 * (lo_col[c] + (hi_col[c] - lo_col[c]) * t)))))
    return bytes(out)


def bake(name, preview):
    src, lo_col, hi_col, gain, turn, air = MOONS[name]
    rgba = B.resized(os.path.join(B.MAPS, src), W, H)
    rgb = bytes(v for k in range(0, len(rgba), 4) for v in rgba[k:k + 3])
    if lo_col is None:
        rgb = fill_black(rgb)
        rgb = bytes(min(255, int(v * gain)) for v in rgb)
    else:
        rgb = tinted(rgb, lo_col, hi_col)
    rgb = seamless(rgb)
    if turn:
        sh = int(W * turn) * 3
        rgb = b"".join(rgb[y * W * 3:(y + 1) * W * 3][sh:] + rgb[y * W * 3:(y + 1) * W * 3][:sh] for y in range(H))
    B.MAP_W, B.MAP_H = W, H
    w, h, pic = B.globe(rgb, air=air)
    data = B.png(w, h, pic)
    os.makedirs(B.OUT, exist_ok=True)
    with open(os.path.join(B.OUT, name + ".png"), "wb") as fh:
        fh.write(data)
    if preview:
        flat = bytes(v for k in range(0, len(rgb), 3) for v in (*rgb[k:k + 3], 255))
        with open(os.path.join(B.OUT, name + "_map_preview.png"), "wb") as fh:
            fh.write(B.png(W, H, flat))
        print(f"art/planets/{name}.png written", flush=True)
        return
    B.put_map(rgb, name)
    N.put_size(name, W, H)
    B.put_art({"art": data}, name)
    print(f"{name}: pdu_maps.py and pdu_art.py updated", flush=True)


def main():
    names = [a for a in sys.argv[1:] if not a.startswith("--")] or list(MOONS)
    for n in names:
        bake(n, "--preview" in sys.argv)


if __name__ == "__main__":
    main()
