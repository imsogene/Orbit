"""Bake the Moon ('moon', the Shutdown page) for the app from NASA's CGI Moon Kit: its flat map
(pdu_maps.PLANET_MAPS['moon'], at 2048 x 1024, four times the usual size, so the craters and
maria stay sharp on the big Shutdown moon) and its still picture
(pdu_art.PLANET_ART['planet_moon']['art']), with the same light and tilt as the other planets.

    python tools/bake_moon.py [--preview]

Source (NASA's Scientific Visualization Studio, public domain) in webui/maps:
    moon_lroc_cgimoonkit_4k.jpg   4096 x 2048 colour map from the Lunar Reconnaissance Orbiter
    Camera (LROC), poles filled in (https://svs.gsfc.nasa.gov/4720, lroc_color_poles_4k.tif,
    saved as a quality-95 JPEG). --preview writes art/planets/moon.png only."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402
import bake_neptune as N  # noqa: E402  (put_size)

SRC = "moon_lroc_cgimoonkit_4k.jpg"
W, H = 2048, 1024
GAIN = 1.08
TURN = float(os.environ.get("MOON_TURN", "0.0"))   # the map rolled by this share of a turn


def main():
    rgba = B.resized(os.path.join(B.MAPS, SRC), W, H)
    rgb = bytes(max(0, min(255, int(rgba[k] * GAIN))) for k0 in range(0, len(rgba), 4)
                for k in (k0, k0 + 1, k0 + 2))
    sh = int(W * TURN) * 3                       # (turn it: roll each row)
    if sh:
        rgb = b"".join(rgb[y * W * 3:(y + 1) * W * 3][sh:] + rgb[y * W * 3:(y + 1) * W * 3][:sh] for y in range(H))
    B.MAP_W, B.MAP_H = W, H                      # (the globe samples this bigger map)
    w, h, pic = B.globe(rgb, air=(0.9, 0.9, 0.92))
    data = B.png(w, h, pic)
    os.makedirs(B.OUT, exist_ok=True)
    with open(os.path.join(B.OUT, "moon.png"), "wb") as fh:
        fh.write(data)
    if "--preview" in sys.argv:
        print("art/planets/moon.png written", flush=True)
        return
    B.put_map(rgb, "moon")
    N.put_size("moon", W, H)
    B.put_art({"art": data}, "moon")
    print("pdu_maps.py and pdu_art.py updated", flush=True)


if __name__ == "__main__":
    main()
