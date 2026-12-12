"""Bake Pluto for the app: its flat map (pdu_maps.PLANET_MAPS['pluto']) and its still picture
(pdu_art.PLANET_ART['planet_pluto']['art']), with the same light and tilt as the other planets.

    python tools/bake_pluto.py [--preview]

Source (NASA/JHUAPL/SwRI, New Horizons, public domain) in webui/maps:
    pluto_newhorizons_PIA11707.jpg   5926 x 2963 global colour mosaic from the July 2015 flyby
    (https://www.jpl.nasa.gov/images/pia11707-pluto-color-map/), Sputnik Planitia (the heart) in
    the middle.
New Horizons never saw Pluto's far south (it was in polar night), so the map is black there. That
part is filled: the colours just north of the gap, mirrored south, fading into Pluto's average tone
and softly blurred, so the globe shows shadowed ground there instead of a hole. --preview writes
the filled map and the picture to art/planets/ only (pluto_map_preview.png, pluto.png).
Uses the helpers in bake_saturn.py (System.Drawing resizing, the globe's lighting, the tables)."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402

SRC = "pluto_newhorizons_PIA11707.jpg"
W, H = 1024, 512                       # worked at twice the app's map, then halved


def missing(r, g, b):
    return r + g + b < 36


def filled(rgba):
    """The map as rows of [r, g, b] floats, its black (never seen) parts filled."""
    px = [[list(rgba[(y * W + x) * 4:(y * W + x) * 4 + 3]) for x in range(W)] for y in range(H)]
    for row in px:
        for p in row:
            p[:] = [float(v) for v in p]
    # each column: the last row seen before the black run at the bottom
    edge = []
    for x in range(W):
        y = H - 1
        while y > 0 and missing(*px[y][x]):
            y -= 1
        edge.append(y)
    # small holes above that edge (a thin unseen strip inside the map): from their neighbours
    for _ in range(12):
        todo = [(y, x) for x in range(W) for y in range(edge[x]) if missing(*px[y][x])]
        if not todo:
            break
        for y, x in todo:
            ns = [px[yy][xx % W] for yy, xx in ((y - 1, x), (y + 1, x), (y, x - 1), (y, x + 1))
                  if 0 <= yy < H and yy <= edge[xx % W] and not missing(*px[yy][xx % W])]
            if ns:
                px[y][x] = [sum(n[c] for n in ns) / len(ns) for c in range(3)]
    # Pluto's average tone near the gap (a little darker: ground nobody saw lit)
    band = [px[y][x] for x in range(W) for y in range(max(0, edge[x] - 40), edge[x] + 1)]
    tone = [0.82 * sum(p[c] for p in band) / len(band) for c in range(3)]
    fade = H * 0.16
    seen = [[y <= edge[x] for x in range(W)] for y in range(H)]
    for x in range(W):
        e = edge[x]
        for y in range(e + 1, H):
            d = y - e
            src = px[max(0, e - d)][x]                     # mirrored across the edge
            k = min(1.0, d / fade)
            k = k * k * (3 - 2 * k)
            px[y][x] = [src[c] * (1 - k) + tone[c] * k for c in range(3)]
    # blur what was filled (and a few rows over the seam), wide across and a little down
    def blur_rows(rad):
        out = [row[:] for row in px]
        for y in range(H):
            if all(seen[y][x] and y < edge[x] - 3 for x in range(W)):
                continue
            row = px[y]
            for x in range(W):
                if seen[y][x] and y < edge[x] - 3:
                    continue
                acc = [0.0, 0.0, 0.0]
                for dx in range(-rad, rad + 1):
                    q = row[(x + dx) % W]
                    for c in range(3):
                        acc[c] += q[c]
                n = 2 * rad + 1
                out[y][x] = [acc[c] / n for c in range(3)]
        return out

    def blur_cols(rad):
        out = [row[:] for row in px]
        for x in range(W):
            for y in range(max(0, edge[x] - 3), H):
                acc, n = [0.0, 0.0, 0.0], 0
                for dy in range(-rad, rad + 1):
                    yy = y + dy
                    if 0 <= yy < H:
                        for c in range(3):
                            acc[c] += px[yy][x][c]
                        n += 1
                out[y][x] = [acc[c] / n for c in range(3)]
        return out
    for rad in (10, 6):
        px = blur_rows(rad)
        px = blur_cols(rad // 2)
    return px


def halved(px):
    out = bytearray()
    for y in range(0, H, 2):
        for x in range(0, W, 2):
            for c in range(3):
                v = (px[y][x][c] + px[y][x + 1][c] + px[y + 1][x][c] + px[y + 1][x + 1][c]) / 4
                out.append(max(0, min(255, int(round(v)))))
    return bytes(out)


def main():
    rgba = B.resized(os.path.join(B.MAPS, SRC), W, H)
    rgb = halved(filled(rgba))
    assert len(rgb) == B.MAP_W * B.MAP_H * 3
    os.makedirs(B.OUT, exist_ok=True)
    flat = bytes(v for k in range(0, len(rgb), 3) for v in (*rgb[k:k + 3], 255))
    w, h, pic = B.globe(rgb, air=(0.86, 0.80, 0.82))
    data = B.png(w, h, pic)
    with open(os.path.join(B.OUT, "pluto.png"), "wb") as fh:
        fh.write(data)
    if "--preview" in sys.argv:
        with open(os.path.join(B.OUT, "pluto_map_preview.png"), "wb") as fh:
            fh.write(B.png(B.MAP_W, B.MAP_H, flat))
        print("previews written to art/planets", flush=True)
        return
    B.put_map(rgb, "pluto")
    B.put_art({"art": data}, "pluto")
    print("pdu_maps.py and pdu_art.py updated", flush=True)


if __name__ == "__main__":
    main()
