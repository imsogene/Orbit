"""Bake Mercury ('rock', the Installers page) for the app from NASA's MESSENGER global mosaic: its
flat map (pdu_maps.PLANET_MAPS['rock'], at twice the usual size, like the Earth's and Neptune's,
so its craters stay sharp) and its still picture (pdu_art.PLANET_ART['planet_rock']['art']),
with the same light and tilt as the other planets.

    python tools/bake_mercury.py [--preview]

Source (NASA / Johns Hopkins APL / Carnegie Institution of Washington, public domain) in webui/maps:
    mercury_messenger_PIA17230.png   6132 x 3066 global mosaic, 100% of the surface in daylight
    (https://photojournal.jpl.nasa.gov/catalog/PIA17230; Wikimedia Commons'
    Mercury_global_map_2013-05-14_bright.png). It is greyscale: a faint warm tint is laid on,
    as Mercury looks from space. --preview writes art/planets/rock.png only."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import bake_saturn as B  # noqa: E402
import bake_neptune as N  # noqa: E402  (put_size)

SRC = "mercury_messenger_PIA17230.png"
W, H = 1024, 512
TINT = (1.03, 0.985, 0.93)            # Mercury's faint warm grey
GAIN = 1.06
TURN = 0.25                           # the map turned a quarter: the still picture's side away from the
                                      # mosaic's low-sun strip (long crater shadows) at 0


def main():
    rgba = B.resized(os.path.join(B.MAPS, SRC), W, H)
    rgb = bytes(max(0, min(255, int(rgba[k] * GAIN * TINT[c]))) for k0 in range(0, len(rgba), 4)
                for c, k in enumerate((k0, k0 + 1, k0 + 2)))
    sh = int(W * TURN) * 3                       # (turn it: roll each row)
    rgb = b"".join(rgb[y * W * 3:(y + 1) * W * 3][sh:] + rgb[y * W * 3:(y + 1) * W * 3][:sh] for y in range(H))
    B.MAP_W, B.MAP_H = W, H                      # (the globe samples this bigger map)
    w, h, pic = B.globe(rgb, air=(0.9, 0.86, 0.8))
    data = B.png(w, h, pic)
    os.makedirs(B.OUT, exist_ok=True)
    with open(os.path.join(B.OUT, "rock.png"), "wb") as fh:
        fh.write(data)
    if "--preview" in sys.argv:
        print("art/planets/rock.png written", flush=True)
        return
    B.put_map(rgb, "rock")
    N.put_size("rock", W, H)
    B.put_art({"art": data}, "rock")
    print("pdu_maps.py and pdu_art.py updated", flush=True)


if __name__ == "__main__":
    main()
