"""Prepare the planet textures for the native app's 3D renderer: native/assets/maps/<name>.jpg|png.

    py -3.14 native/tools/prepare_maps.py

Sources are the same NASA / JPL / Solar System Scope maps the Python app bakes from (webui/maps, see
its README.txt for credits), with the same corrections the Python bake tools make, but kept at the
sources' own resolution instead of the Python app's smaller maps:
  - Mercury: MESSENGER's greyscale mosaic, warm tint and gain, turned a quarter (tools/bake_mercury.py)
  - Pluto: New Horizons' map, its never-seen south filled in (tools/bake_pluto.py)
  - Io, Europa, Ganymede, Callisto, Iapetus: tinted, Io's black corners filled, seams eased
    (tools/bake_moons.py)
  - Earth's cloud map: the cloud cover is its alpha channel, saved as a greyscale picture
  - everything else is copied as it is (the Sun's extra brightness and the rings' sand tint are
    applied in the shaders)
Resizing and JPEG saving use System.Drawing (through PowerShell), like the Python bake tools.
"""
import os
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))
sys.path.insert(0, os.path.join(ROOT, "tools"))
import bake_saturn as B  # noqa: E402  (resized, MAPS)
import bake_moons as M  # noqa: E402
import bake_pluto as P  # noqa: E402
import bake_mercury as ME  # noqa: E402

OUT = os.path.join(ROOT, "native", "assets", "maps")
QUALITY = 92

SAVE_JPEG = r"""
param([string]$Raw, [int]$W, [int]$H, [string]$Out, [int]$Q)
Add-Type -AssemblyName System.Drawing
$bytes = [System.IO.File]::ReadAllBytes($Raw)
$bmp = New-Object System.Drawing.Bitmap($W, $H, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
$rect = New-Object System.Drawing.Rectangle(0, 0, $W, $H)
$data = $bmp.LockBits($rect, [System.Drawing.Imaging.ImageLockMode]::WriteOnly, [System.Drawing.Imaging.PixelFormat]::Format24bppRgb)
for ($y = 0; $y -lt $H; $y++) {
    [System.Runtime.InteropServices.Marshal]::Copy($bytes, $y * $W * 3, [IntPtr]($data.Scan0.ToInt64() + $y * $data.Stride), $W * 3)
}
$bmp.UnlockBits($data)
$codec = [System.Drawing.Imaging.ImageCodecInfo]::GetImageEncoders() | Where-Object { $_.MimeType -eq 'image/jpeg' }
$params = New-Object System.Drawing.Imaging.EncoderParameters(1)
$params.Param[0] = New-Object System.Drawing.Imaging.EncoderParameter([System.Drawing.Imaging.Encoder]::Quality, [long]$Q)
$bmp.Save($Out, $codec, $params)
"""


def save_jpeg(rgb, w, h, name):
    """Save RGB bytes (w x h) as native/assets/maps/<name>.jpg."""
    assert len(rgb) == w * h * 3, (name, len(rgb), w, h)
    tmp = tempfile.mkdtemp()
    ps, raw = os.path.join(tmp, "s.ps1"), os.path.join(tmp, "s.bgr")
    with open(ps, "w", encoding="utf-8") as fh:
        fh.write(SAVE_JPEG)
    b = bytearray(rgb)
    b[0::3], b[2::3] = b[2::3], b[0::3]          # System.Drawing's 24-bit pixels are BGR
    with open(raw, "wb") as fh:
        fh.write(b)
    out = os.path.join(OUT, name + ".jpg")
    subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", ps, "-Raw", raw,
                    "-W", str(w), "-H", str(h), "-Out", out, "-Q", str(QUALITY)], check=True, capture_output=True)
    shutil.rmtree(tmp, ignore_errors=True)
    print(f"  {name}.jpg  {w} x {h}  {os.path.getsize(out) // 1024} KB", flush=True)


def rgb_of(rgba):
    return bytes(v for k in range(0, len(rgba), 4) for v in rgba[k:k + 3])


def rolled(rgb, w, h, turn):
    sh = int(w * turn) * 3
    return b"".join(rgb[y * w * 3:(y + 1) * w * 3][sh:] + rgb[y * w * 3:(y + 1) * w * 3][:sh] for y in range(h))


def copy(src, name):
    ext = os.path.splitext(src)[1]
    dst = os.path.join(OUT, name + ext)
    shutil.copyfile(os.path.join(B.MAPS, src), dst)
    print(f"  {name}{ext}  (copied)  {os.path.getsize(dst) // 1024} KB", flush=True)


def mercury():
    w, h = 4096, 2048
    rgba = B.resized(os.path.join(B.MAPS, ME.SRC), w, h)
    rgb = bytes(max(0, min(255, int(rgba[k] * ME.GAIN * ME.TINT[c]))) for k0 in range(0, len(rgba), 4)
                for c, k in enumerate((k0, k0 + 1, k0 + 2)))
    save_jpeg(rolled(rgb, w, h, ME.TURN), w, h, "rock")


def pluto():
    w, h = 2048, 1024
    P.W, P.H = w, h                              # (filled() works at the module's size)
    rgba = B.resized(os.path.join(B.MAPS, P.SRC), w, h)
    px = P.filled(rgba)
    rgb = bytes(max(0, min(255, int(round(v)))) for row in px for p in row for v in p)
    save_jpeg(rgb, w, h, "pluto")


def moon_of_jupiter(name):
    w, h = 1440, 720                             # the JPL sources' own size
    M.W, M.H = w, h
    src, lo_col, hi_col, gain, turn, _air = M.MOONS[name]
    rgb = rgb_of(B.resized(os.path.join(B.MAPS, src), w, h))
    if lo_col is None:
        rgb = M.fill_black(rgb)
        rgb = bytes(min(255, int(v * gain)) for v in rgb)
    else:
        rgb = M.tinted(rgb, lo_col, hi_col)
    rgb = M.seamless(rgb, band=round(24 * w / 1024))
    if turn:
        rgb = rolled(rgb, w, h, turn)
    save_jpeg(rgb, w, h, name)


def earth_clouds():
    w, h = 2048, 1024
    rgba = B.resized(os.path.join(B.MAPS, "earth_clouds_2048.png"), w, h)
    a = rgba[3::4]
    save_jpeg(bytes(v for x in a for v in (x, x, x)), w, h, "ocean_clouds")


def main():
    os.makedirs(OUT, exist_ok=True)
    only = set(sys.argv[1:])
    jobs = [
        ("ocean", lambda: copy("earth_atmos_2048.jpg", "ocean")),
        ("ocean_normal", lambda: copy("earth_normal_2048.jpg", "ocean_normal")),
        ("ocean_specular", lambda: copy("earth_specular_2048.jpg", "ocean_specular")),
        ("ocean_lights", lambda: save_jpeg(rgb_of(B.resized(os.path.join(B.MAPS, "earth_lights_2048.png"), 2048, 1024)),
                                           2048, 1024, "ocean_lights")),
        ("ocean_clouds", earth_clouds),
        ("moon", lambda: copy("moon_lroc_cgimoonkit_4k.jpg", "moon")),
        ("rust", lambda: copy("mars_2k.jpg", "rust")),
        ("venus", lambda: copy("venus_atmosphere_2k.jpg", "venus")),
        ("jupiter", lambda: copy("jupiter_2k.jpg", "jupiter")),
        ("saturn", lambda: copy("saturn_2k.jpg", "saturn")),
        ("saturn_ring", lambda: copy("saturn_ring_alpha_2k.png", "saturn_ring")),
        ("ice", lambda: copy("uranus_2k.jpg", "ice")),
        ("neptune", lambda: copy("neptune_2k.jpg", "neptune")),
        ("sun", lambda: copy("sun_2k.jpg", "sun")),
        ("rock", mercury),
        ("pluto", pluto),
    ] + [(n, (lambda n=n: moon_of_jupiter(n))) for n in M.MOONS]
    for name, job in jobs:
        if not only or name in only:
            job()


if __name__ == "__main__":
    main()
