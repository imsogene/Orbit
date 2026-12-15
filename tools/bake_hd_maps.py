"""Bake the older planets' turning maps in HD: Saturn and the Sun at their sources' full 2048 x 1024;
Jupiter, Mars and Venus at 1536 x 768 (they are drawn largest, and a 2048 map made each frame about
2.5 ms slower, too slow for 120 fps; 1536 is still three times the old detail); Uranus at 1024 x 512
(it has almost no detail to show). Only the flat
maps the turning planets sample change (pdu_maps.PLANET_MAPS and MAP_SIZES); the still pictures
are kept.

    python tools/bake_hd_maps.py [name ...]

Sources in webui/maps (Solar System Scope, CC BY 4.0, from NASA data): jupiter_2k.jpg,
saturn_2k.jpg, mars_2k.jpg, venus_atmosphere_2k.jpg, sun_2k.jpg, uranus_2k.jpg.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402
import bake_neptune as N  # noqa: E402  (put_size)

MAPS = {   # app name: (source, width, height, brightness)
    "jupiter": ("jupiter_2k.jpg", 1536, 768, 1.0),
    "saturn": ("saturn_2k.jpg", 2048, 1024, 1.0),
    "rust": ("mars_2k.jpg", 1536, 768, 1.0),
    "venus": ("venus_atmosphere_2k.jpg", 1536, 768, 1.0),
    "sun": ("sun_2k.jpg", 2048, 1024, 1.38),
    "ice": ("uranus_2k.jpg", 1024, 512, 1.0),
}


def main():
    names = sys.argv[1:] or list(MAPS)
    for name in names:
        src, w, h, gain = MAPS[name]
        rgba = B.resized(os.path.join(B.MAPS, src), w, h)
        rgb = bytes(min(255, int(rgba[k + c] * gain)) for k in range(0, len(rgba), 4) for c in range(3))
        B.put_map(rgb, name)
        N.put_size(name, w, h)
        print(f"{name}: {w} x {h}", flush=True)


if __name__ == "__main__":
    main()
