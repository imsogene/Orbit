"""Parity of the release-notes and version rules: random notes bodies and version strings through
driver_updater.release_notes_lines / pdu_core.vkey and the C++ port (Orbit.Tests --update-parity).
Usage: py -3.14 native/tools/parity/check_update.py [Debug|Release]
"""
import json, os, random, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, ROOT)
os.environ["DRIVER_UPDATER_SETTINGS"] = os.path.join(tempfile.mkdtemp(), "settings.json")
import driver_updater as du  # noqa: E402
import pdu_core  # noqa: E402

cfg = sys.argv[1] if len(sys.argv) > 1 else "Debug"
exe = os.path.join(ROOT, "native", "bin", "x64", cfg, "Orbit.Tests", "Orbit.Tests.exe")
rnd = random.Random(5)
bits = ["## Heading", "# Big", "- item", "* star", "+ plus", "1. one", "2) two", "  - indented", "**bold** text",
        "`code` here", "[link](https://x.y) words", "_under_ score", "plain line", "", "   ", "\r", "Ünïcödé ✓ line",
        "x" * 130, "word " * 30, "- [a](b) and [c](d)", "#notheading?", "3.no space", "-dash-no-space"]
bodies = ["\n".join(rnd.choice(bits) for _ in range(rnd.randint(0, 9))) for _ in range(600)]
vparts = ["1", "2", "10", "0", "v2", "2.0", "2.0.1", "8.0.11-rc.1", "1.2.3.4.5", "abc", "", "3.14.0b1", "10.0.26100", "1-2-3", "v1.2-beta.3"]
versions = [rnd.choice(vparts) + rnd.choice(["", ".1", ".99", "-x.2"]) for _ in range(600)]
fd, path = tempfile.mkstemp(suffix=".json")
with os.fdopen(fd, "w", encoding="utf-8") as f:
    json.dump({"notes": bodies, "vkey": versions}, f)
got = json.loads(subprocess.run([exe, "--update-parity", path], capture_output=True, text=True, encoding="utf-8").stdout)
os.unlink(path)
bad = 0
for b, g in zip(bodies, got["notes"]):
    e = du.release_notes_lines(b)
    if e != g:
        bad += 1
        if bad <= 5:
            print("DIFF notes", repr(b)[:200], "\n  python:", e, "\n  c++:   ", g)
for v, g in zip(versions, got["vkey"]):
    e = list(pdu_core.vkey(v))
    if e != g:
        bad += 1
        if bad <= 10:
            print("DIFF vkey", repr(v), e, g)
print(f"notes {len(bodies)} cases, vkey {len(versions)} cases")
print("ALL IDENTICAL" if not bad else f"{bad} differ")
