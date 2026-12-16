"""Parity check for the registry cleaner: the C++ port (Orbit.Tests.exe --registry-scan) against the
Python app's pdu_registry.scan(), on this PC's real registry. Read-only on both sides: a scan only
reads the registry and asks Windows whether files exist; nothing is changed or written.

Every finding is compared field by field, in order (with the places merged into it), and the scan
reports line by line (except the time and the scan time).

    py -3.14 native/tools/parity/check_registry.py [Debug|Release]
"""
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
CONFIG = sys.argv[1] if len(sys.argv) > 1 and not sys.argv[1].startswith("--") else "Debug"
EXE = os.path.join(ROOT, "native", "bin", "x64", CONFIG, "Orbit.Tests", "Orbit.Tests.exe")
sys.path.insert(0, ROOT)
import pdu_registry as R  # noqa: E402  # pyright: ignore[reportMissingImports]

FIELDS = ("cat", "hive", "path", "value", "title", "why", "target", "alt", "kind", "group", "risk", "confidence", "owner",
          "service", "id", "machine", "tick", "locked", "deps")


def plain(i):
    d = {k: i.get(k) for k in FIELDS}
    d["hive"] = {R.HKCU: "HKCU", R.HKLM: "HKLM"}.get(i["hive"], i["hive"])
    d["locked"] = bool(i.get("locked"))
    d["also"] = [a["id"] for a in i.get("also", [])]
    return d


def report_lines(text):
    return [l for l in text.replace("\r\n", "\n").split("\n")[3:] if not l.startswith("Scan time:")]


def main():
    if not os.path.exists(EXE):
        sys.exit(f"Build first: {EXE}")
    py_issues, py_report = R.scan()
    got = json.loads(subprocess.run([EXE, "--registry-scan"], capture_output=True, check=True).stdout.decode("utf-8"))
    want = [plain(i) for i in py_issues]
    have = []
    for i in got["issues"]:
        d = {k: i.get(k) for k in FIELDS}
        d["locked"] = bool(i.get("locked"))
        d["also"] = [a["id"] for a in i.get("also", [])]
        have.append(d)
    print(f"Python: {len(want)} findings; C++: {len(have)} findings")
    bad = 0
    for n in range(max(len(want), len(have))):
        a = want[n] if n < len(want) else None
        b = have[n] if n < len(have) else None
        if a != b:
            bad += 1
            if bad <= 8:
                print(f"#{n} DIFFERENT")
                for k in FIELDS + ("also",):
                    va, vb = (a or {}).get(k), (b or {}).get(k)
                    if va != vb:
                        print(f"   {k}: python={va!r}  c++={vb!r}")
    ra, rb = report_lines(py_report), report_lines(got["report"])
    rep_same = ra == rb
    if not rep_same:
        for x, y in zip(ra, rb):
            if x != y:
                print("report: python", repr(x), "\n        c++   ", repr(y))
                break
        if len(ra) != len(rb):
            print("report lengths", len(ra), len(rb))
    by_cat = {}
    for i in want:
        by_cat[i["cat"]] = by_cat.get(i["cat"], 0) + 1
    print("by rule:", by_cat)
    print(f"findings: {'IDENTICAL' if not bad else f'{bad} DIFFERENT'}; report: {'IDENTICAL' if rep_same else 'DIFFERENT'}")
    sys.exit(0 if not bad and rep_same else 1)


if __name__ == "__main__":
    main()
