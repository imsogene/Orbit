"""Bake Neptune for the app: its flat map (pdu_maps.PLANET_MAPS['neptune'], at twice the usual
size, like the Earth's, so its storms and bands stay sharp) and its still picture
(pdu_art.PLANET_ART['planet_neptune']['art']), with the same light and tilt as the other planets.

    python tools/bake_neptune.py [--preview]

Source (Solar System Scope, CC BY 4.0, based on NASA Voyager 2 data) in webui/maps:
    neptune_2k.jpg   2048 x 1024 map, with the Great Dark Spot and its bright companion clouds
No true photo map of Neptune exists (Voyager 2 saw too little of it in 1989): this is the
closest to the real planet. --preview writes art/planets/neptune.png only.
Uses the helpers in bake_saturn.py (System.Drawing resizing, the globe's lighting, the tables)."""
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402

SRC = "neptune_2k.jpg"
W, H = 1024, 512


def put_size(name, w, h):
    """Record a map's own size in pdu_maps.MAP_SIZES (keeping the other entries)."""
    path = os.path.join(B.ROOT, "pdu_maps.py")
    src = open(path, encoding="utf-8").read()
    m = re.search(r"MAP_SIZES = (\{[^}]*\})(.*)\n", src)
    sizes = dict(eval(m.group(1))) if m else {}       # (a literal dict of tuples, written by these tools)
    sizes[name] = (w, h)
    line = "MAP_SIZES = {" + ", ".join(f"{k!r}: {v!r}" for k, v in sizes.items()) + "}" + \
           "   # (maps not at MAP_W x MAP_H: tools/bake_earth_map.py, bake_neptune.py)\n"
    if m:
        src = src[:m.start()] + line + src[m.end():]
    else:
        src = re.sub(r"(MAP_W, MAP_H = .*\n)", lambda mm: mm.group(1) + line, src, count=1)
    open(path, "w", encoding="utf-8", newline="\n").write(src)


def main():
    rgba = B.resized(os.path.join(B.MAPS, SRC), W, H)
    rgb = bytes(b for k in range(0, len(rgba), 4) for b in rgba[k:k + 3])
    B.MAP_W, B.MAP_H = W, H                      # (the globe samples this bigger map)
    w, h, pic = B.globe(rgb, air=(0.55, 0.7, 1.0))
    data = B.png(w, h, pic)
    os.makedirs(B.OUT, exist_ok=True)
    with open(os.path.join(B.OUT, "neptune.png"), "wb") as fh:
        fh.write(data)
    if "--preview" in sys.argv:
        print("art/planets/neptune.png written", flush=True)
        return
    B.put_map(rgb, "neptune")
    put_size("neptune", W, H)
    B.put_art({"art": data}, "neptune")
    print("pdu_maps.py and pdu_art.py updated", flush=True)


if __name__ == "__main__":
    main()
