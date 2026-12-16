"""Parity check for Insights: the C++ port (Orbit.Tests.exe --insights ...) against the Python app's
pdu_insights scans, on this PC's own event logs, registry and drives. Read-only on both sides.

Crashes: every finding (kind, severity, title, why, advice, count, key and the rest, and its time to the
second) and the summary. Boot: the boots and what slowed them (or both needing administrator rights).
Privacy: every row. Health: every drive's figures and the battery.

    py -3.14 native/tools/parity/check_insights.py [Debug|Release]
"""
import datetime as dt
import json
import os
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CONFIG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", CONFIG, "Orbit.Tests", "Orbit.Tests.exe")
sys.path.insert(0, ROOT)
import pdu_insights as I  # noqa: E402  # pyright: ignore[reportMissingImports]


def stamp(t):
    if t is None:
        return None
    if isinstance(t, (int, float)):
        t = dt.datetime.fromtimestamp(t)
    return t.strftime("%Y-%m-%d %H:%M:%S")


def cpp(which):
    t0 = time.time()
    r = json.loads(subprocess.run([EXE, "--insights", which], capture_output=True, check=True).stdout.decode("utf-8"))
    return r, time.time() - t0


def compare(name, want, have):
    bad = 0
    if len(want) != len(have):
        print(f"  {name}: python {len(want)} rows, c++ {len(have)} rows")
        bad += 1
    for n, (a, b) in enumerate(zip(want, have)):
        if a != b:
            bad += 1
            if bad <= 6:
                print(f"  {name} #{n} DIFFERENT")
                for k in sorted(set(a) | set(b)):
                    if a.get(k) != b.get(k):
                        print(f"     {k}: python={a.get(k)!r}  c++={b.get(k)!r}")
    print(f"{name}: {len(want)} rows {'IDENTICAL' if not bad else 'DIFFERENT'}")
    return bad


CRASH_KEYS = ("kind", "severity", "title", "why", "advice", "count", "key", "code", "dump", "module", "exception", "path", "apic")


def main():
    if not os.path.exists(EXE):
        sys.exit(f"Build first: {EXE}")
    bad = 0
    # crashes
    t0 = time.time()
    found, summary = I.scan_crashes()
    py_s = time.time() - t0
    got, c_s = cpp("crashes")
    want = [dict({k: f.get(k) for k in CRASH_KEYS}, when=stamp(f.get("when"))) for f in found]
    have = [dict({k: f.get(k) for k in CRASH_KEYS}, when=stamp(f.get("when"))) for f in got["found"]]
    bad += compare("crashes", want, have)
    s1 = {k: v for k, v in summary.items()}
    s2 = {k: got["summary"].get(k) for k in s1}
    if s1 != s2:
        bad += 1
        print("  summary python", s1, "\n          c++   ", s2)
    print(f"   time: python {py_s:.1f} s, c++ {c_s:.1f} s")
    # boot
    try:
        boots, slow = I.scan_boot()
        py_boot = {"boots": [dict(b, when=stamp(b["when"])) for b in boots],
                   "slow": [dict(g, last=stamp(g["last"])) for g in slow]}
    except I.NeedsAdmin:
        py_boot = "needs admin"
    got, _ = cpp("boot")
    c_boot = "needs admin" if "needs_admin" in got else {
        "boots": [dict(b, when=stamp(b["when"])) for b in got["boots"]], "slow": [dict(g, last=stamp(g["last"])) for g in got["slow"]]}
    if isinstance(py_boot, str) or isinstance(c_boot, str):
        same = py_boot == c_boot
        print(f"boot: python {py_boot if isinstance(py_boot, str) else 'read'}, c++ {c_boot if isinstance(c_boot, str) else 'read'}: "
              f"{'IDENTICAL' if same else 'DIFFERENT'}")
        bad += not same
    else:
        bad += compare("boot", py_boot["boots"], c_boot["boots"])
        bad += compare("boot slowdowns", py_boot["slow"], c_boot["slow"])
    # privacy
    t0 = time.time()
    uses = I.scan_privacy()
    py_s = time.time() - t0
    got, c_s = cpp("privacy")
    keys = ("cap", "cap_label", "app", "path", "packaged", "live", "allowed", "machine", "times")
    want = [dict({k: u.get(k) for k in keys}, start=stamp(u["start"]), stop=stamp(u["stop"])) for u in uses]
    have = [dict({k: u.get(k) for k in keys}, start=stamp(u["start"]), stop=stamp(u["stop"])) for u in got["uses"]]
    bad += compare("privacy", want, have)
    print(f"   time: python {py_s:.1f} s, c++ {c_s:.1f} s")
    # health
    t0 = time.time()
    h = I.scan_health()
    py_s = time.time() - t0
    got, c_s = cpp("health")
    dkeys = ("name", "media", "bus", "health", "op", "size", "id", "wear", "temp", "tempmax", "hours", "rerr", "werr", "starts", "denied", "life_hours")
    bad += compare("drives", [{k: d.get(k) for k in dkeys} for d in h["disks"]], [{k: d.get(k) for k in dkeys} for d in got["disks"]])
    if h["battery"] != got["battery"] or h["admin_needed"] != got["admin_needed"]:
        bad += 1
        print("  battery/admin python", h["battery"], h["admin_needed"], "c++", got["battery"], got["admin_needed"])
    print(f"   time: python {py_s:.1f} s, c++ {c_s:.1f} s")
    print("ALL IDENTICAL" if not bad else f"{bad} DIFFERENT")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
