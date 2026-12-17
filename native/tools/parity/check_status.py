"""Read-only parity: the C++ monitor (Orbit.Tests --status) against driver_updater.py's samplers.

Compares the system summary, the power plans and the graphics sensors. Nothing is changed.
Usage: py -3.14 native/tools/parity/check_status.py [Debug|Release]
"""
import json, os, subprocess, sys, tempfile

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", "..", ".."))
sys.path.insert(0, ROOT)
os.environ["DRIVER_UPDATER_SETTINGS"] = os.path.join(tempfile.mkdtemp(), "settings.json")
import driver_updater as du  # noqa: E402

cfg = sys.argv[1] if len(sys.argv) > 1 else "Debug"
exe = os.path.join(ROOT, "native", "bin", "x64", cfg, "Orbit.Tests", "Orbit.Tests.exe")


def cpp(which):
    return json.loads(subprocess.run([exe, "--status", which], capture_output=True, text=True, encoding="utf-8").stdout)


bad = 0


def same(label, a, b):
    global bad
    ok = a == b
    bad += not ok
    print(("SAME  " if ok else "DIFF  ") + label + ("" if ok else f"\n   python: {a!r}\n   c++:    {b!r}"))


py = du.read_system_specs()
c = cpp("specs")
for k in sorted(set(py) | set(c)):
    if k == "ms":
        continue
    a, b = py.get(k), c.get(k)
    if k not in py and k in ("ram_total",):   # C++-only extras
        print(f"EXTRA specs.{k} = {b!r}")
        continue
    if k == "disks" and isinstance(a, dict):
        a = {d: {"kind": v.get("kind"), "model": v.get("model")} for d, v in a.items()}
    same(f"specs.{k}", a, b)

active, name, plans = du.read_power_plans()
c = cpp("power")
same("power.active", active, c.get("active"))
same("power.name", name, c.get("name"))
same("power.plans", plans, c.get("plans"))

s = du.read_sensors()
cs = cpp("sensors")["gpus"]
same("sensors.gpu names", [g["name"] for g in s["gpus"]], [g["name"] for g in cs])
same("sensors.gpu mem_total", [g["mem_total"] for g in s["gpus"]], [g["mem_total"] for g in cs])
for a, b in zip(s["gpus"], cs):   # live figures: within a small margin
    ok = abs((a["temp"] or 0) - b["temp"]) <= 3 and abs((a["mem_used"] or 0) - b["mem_used"]) <= 400
    bad += not ok
    print(("CLOSE " if ok else "DIFF  ") + f"sensors.live  python {a}  c++ {b}")
t = cpp("sample")["rates"].get("cpu_temp")
ok = (s["cpu_temp"] is None) == (t is None) and (t is None or abs(s["cpu_temp"] - t) <= 3)
bad += not ok
print(("CLOSE " if ok else "DIFF  ") + f"cpu_temp python {s['cpu_temp']} c++ {t}")
print("ALL IDENTICAL" if not bad else f"{bad} differ")
